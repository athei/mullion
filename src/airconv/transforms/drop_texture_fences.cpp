#include "drop_texture_fences.hpp"
#include "../nt/air_builder.hpp"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include <map>

namespace llvm::air {

using namespace PatternMatch;

static StringRef
Callee(const CallInst &Call) {
  auto *F = Call.getCalledFunction();
  return F ? F->getName() : "";
}

static bool
IsStore(const CallInst &Call) {
  return Callee(Call).starts_with("air.write_texture");
}

// whether the GPU starts the function itself, once for a thread. a visible function is a ray tracing shader, before and
// after which other shaders run on the thread, or a dispatcher of them
static bool
StartsThread(const Function &F) {
  for (auto *Stage : {"air.kernel", "air.vertex", "air.fragment", "air.object", "air.mesh"})
    if (auto *Entries = F.getParent()->getNamedMetadata(Stage))
      for (auto *Entry : Entries->operands())
        if (mdconst::dyn_extract_or_null<Function>(Entry->getOperand(0)) == &F)
          return true;
  return false;
}

// whether both are the same pointer. one loaded from the constant address space, where the root arguments and most
// descriptor tables are, is the same each time it is loaded: the loads are not merged across a store
static bool
SamePointer(const Value *A, const Value *B, const DataLayout &DL) {
  if (A == B)
    return true;
  auto *LoadA = dyn_cast<LoadInst>(A), *LoadB = dyn_cast<LoadInst>(B);
  if (!LoadA || !LoadB || LoadA->getPointerAddressSpace() != 2 || LoadB->getPointerAddressSpace() != 2)
    return false;
  int64_t OffsetA = 0, OffsetB = 0;
  auto *BaseA = GetPointerBaseWithConstantOffset(LoadA->getPointerOperand(), OffsetA, DL);
  auto *BaseB = GetPointerBaseWithConstantOffset(LoadB->getPointerOperand(), OffsetB, DL);
  return OffsetA == OffsetB && SamePointer(BaseA, BaseB, DL);
}

// whether the handles are read from different descriptors of one table or from the tables of different root parameters.
// they are taken to be of different textures, as two UAVs of a shader are by the converter: two descriptors of one
// texture keep the order of a thread's stores only where the shader stores to one of them twice
static bool
DifferentSlots(const Value *A, const Value *B, const DataLayout &DL) {
  auto *LoadA = dyn_cast<LoadInst>(A), *LoadB = dyn_cast<LoadInst>(B);
  if (!LoadA || !LoadB)
    return false;
  int64_t OffsetA = 0, OffsetB = 0;
  auto *BaseA = GetPointerBaseWithConstantOffset(LoadA->getPointerOperand(), OffsetA, DL);
  auto *BaseB = GetPointerBaseWithConstantOffset(LoadB->getPointerOperand(), OffsetB, DL);
  return SamePointer(BaseA, BaseB, DL) ? OffsetA != OffsetB : DifferentSlots(BaseA, BaseB, DL);
}

// whether one thread can run B after A
static bool
Follows(CallInst *A, CallInst *B, LoopInfo &LI) {
  return A == B ? LI.getLoopFor(A->getParent()) != nullptr : isPotentiallyReachable(A, B, nullptr, nullptr, &LI);
}

// whether every turn of the loop has the same value: one from before the loop, from memory that does not change, or
// computed from such. Seen holds the values that are looked at already
static bool
SameInLoop(const Value *V, const Loop &L, SmallPtrSetImpl<const Value *> &Seen) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || !L.contains(I) || !Seen.insert(I).second)
    return true;
  if (isa<PHINode, CallBase, AllocaInst>(I) || I->mayWriteToMemory())
    return false;
  if (auto *Load = dyn_cast<LoadInst>(I); I->mayReadFromMemory() && !(Load && Load->getPointerAddressSpace() == 2))
    return false;
  return all_of(I->operands(), [&](const Use &Operand) { return SameInLoop(Operand, L, Seen); });
}

// whether both stores are through one view, each time they run in the loop, the outermost one A is in, or null
static bool
SameView(const CallInst &A, const CallInst &B, const Loop *L, const DataLayout &DL) {
  const Value *View = A.getArgOperand(0);
  SmallPtrSet<const Value *, 8> Seen;
  return SamePointer(View, B.getArgOperand(0), DL) && (!L || SameInLoop(View, *L, Seen));
}

namespace {
class Texels {
public:
  Texels(ScalarEvolution &SE, LoopInfo &LI, const DataLayout &DL) : SE(SE), LI(LI), DL(DL) {}

  ~Texels() {
    for (auto *Element : Elements)
      Element->eraseFromParent();
  }

  // whether B's texel is another than A's each time B runs after A. Outermost is the loop
  // around all others A is in, or null
  bool
  Apart(CallInst *A, CallInst *B, const Loop *Outermost) {
    SmallVector<Loop *, 4> Common, Other;
    for (auto *L = LI.getLoopFor(A->getParent()); L; L = L->getParentLoop())
      (L->contains(B->getParent()) ? Common : Other).push_back(L);
    for (auto *L = LI.getLoopFor(B->getParent()); L; L = L->getParentLoop())
      if (!L->contains(A->getParent()))
        Other.push_back(L);
    if (A == B && Common.empty())
      return false;

    // the coordinates that stay the same in the loops only one of the two is in
    SmallVector<std::pair<const SCEV *, const SCEV *>, 4> Pairs;
    const bool Slices = SameView(*A, *B, Outermost, DL);
    for (auto [CoordA, CoordB] : zip(Coordinates(A, Slices), Coordinates(B, Slices)))
      if (CoordA && CoordB && FixedIn(CoordA, Other) && FixedIn(CoordB, Other))
        Pairs.push_back({CoordA, CoordB});

    // in one turn of the loops they share, a coordinate is a constant apart
    auto ConstantApart = [&](auto &Pair) {
      auto *Distance = dyn_cast<SCEVConstant>(SE.getMinusSCEV(Pair.first, Pair.second));
      return Distance && !Distance->isZero();
    };
    if (A != B && none_of(Pairs, ConstantApart))
      return false;
    // in any two turns, one that no loop changes is
    if (any_of(Pairs, [&](auto &Pair) {
          return FixedIn(Pair.first, Common) && FixedIn(Pair.second, Common) && ConstantApart(Pair);
        }))
      return true;
    // or two turns differ in one of the loops, and a coordinate that only this loop changes differs with it
    return all_of(Common, [&](Loop *L) {
      return any_of(Pairs, [&](auto &Pair) {
        auto *StepA = Step(Pair.first, L, Common), *StepB = Step(Pair.second, L, Common);
        if (!StepA || StepA != StepB)
          return false;
        auto *Distance = dyn_cast<SCEVConstant>(SE.getMinusSCEV(Pair.first, Pair.second));
        return Distance && (Distance->isZero() || Distance->getAPInt().srem(StepA->getAPInt()) != 0);
      });
    });
  }

private:
  ScalarEvolution &SE;
  LoopInfo &LI;
  const DataLayout &DL;
  std::map<std::pair<Value *, unsigned>, const SCEV *> Components;
  SmallVector<Instruction *, 8> Elements;

  bool
  FixedIn(const SCEV *S, ArrayRef<Loop *> Loops) {
    return all_of(Loops, [&](Loop *L) { return SE.isLoopInvariant(S, L); });
  }

  // what each turn of L adds to the coordinate, a constant, or null where another of the loops changes it as well. a
  // step past any texture's size could come around to a texel again within the turns a thread can take
  const SCEVConstant *
  Step(const SCEV *S, Loop *L, ArrayRef<Loop *> Loops) {
    auto *Sum = dyn_cast<SCEVAddRecExpr>(S);
    if (!Sum || Sum->getLoop() != L || !Sum->isAffine())
      return nullptr;
    auto *Each = dyn_cast<SCEVConstant>(Sum->getStepRecurrence(SE).getPointer());
    if (!Each || Each->isZero() || Each->getAPInt().abs().ugt(1 << 14))
      return nullptr;
    for (auto *Outer : Loops)
      if (Outer != L && !SE.isLoopInvariant(Sum->getStart(), Outer))
        return nullptr;
    return Each;
  }

  // InstCombine writes a sum without a carry as an or, which ScalarEvolution follows only below the lowest set bit
  bool
  IsSum(Value *V, Value *&A, Value *&B) {
    return match(V, m_AddLike(m_Value(A), m_Value(B))) ||
           (match(V, m_Or(m_Value(A), m_Value(B))) && haveNoCommonBitsSet(A, B, SimplifyQuery(DL)));
  }

  const SCEV *
  Scalar(Value *V) {
    Value *A, *B;
    ConstantInt *At;
    if (match(V, m_ExtractElt(m_Value(A), m_ConstantInt(At))) && !isa<Constant>(A))
      if (auto *Element = Component(A, At->getZExtValue()))
        return Element;
    if (match(V, m_Or(m_Value(), m_Value())) && IsSum(V, A, B))
      return SE.getAddExpr(Scalar(A), Scalar(B));
    return SE.getSCEV(V);
  }

  // ScalarEvolution knows no vectors: an element of one that is not followed further is the value that extracts it, or
  // one that does while the analysis runs. it takes a value outside a loop for one the loop does not change, so an
  // extract after the loop V is in does not stand for V
  const SCEV *
  Element(Value *V, unsigned I) {
    auto *Def = dyn_cast<Instruction>(V);
    auto *Home = Def ? LI.getLoopFor(Def->getParent()) : nullptr;
    for (auto *User : V->users())
      if (match(User, m_ExtractElt(m_Specific(V), m_SpecificInt(I))) &&
          LI.getLoopFor(cast<Instruction>(User)->getParent()) == Home)
        return SE.getSCEV(User);
    auto &Block = Def ? *Def->getParent() : cast<Argument>(V)->getParent()->getEntryBlock();
    auto Before = Def && !isa<PHINode>(Def) ? std::next(Def->getIterator()) : Block.getFirstInsertionPt();
    Elements.push_back(
        ExtractElementInst::Create(V, ConstantInt::get(Type::getInt32Ty(V->getContext()), I), "", Before)
    );
    return SE.getSCEV(Elements.back());
  }

  const SCEV *
  Component(Value *V, unsigned I) {
    auto Seen = Components.find({V, I});
    if (Seen != Components.end())
      return Seen->second;
    auto *Found = Follow(V, I);
    Components[{V, I}] = Found;
    return Found;
  }

  const SCEV *
  Follow(Value *V, unsigned I) {
    if (auto *C = dyn_cast<Constant>(V)) {
      auto *Element = C->getAggregateElement(I);
      return Element ? SE.getSCEV(Element) : nullptr;
    }
    Value *A, *B;
    ConstantInt *At;
    if (match(V, m_InsertElt(m_Value(A), m_Value(B), m_ConstantInt(At))))
      return At->equalsInt(I) ? Scalar(B) : Component(A, I);
    if (auto *Shuffle = dyn_cast<ShuffleVectorInst>(V)) {
      int From = Shuffle->getMaskValue(I);
      int Size = cast<FixedVectorType>(Shuffle->getOperand(0)->getType())->getNumElements();
      if (From < 0)
        return nullptr;
      return From < Size ? Component(Shuffle->getOperand(0), From) : Component(Shuffle->getOperand(1), From - Size);
    }
    bool Sum = IsSum(V, A, B);
    if (Sum || match(V, m_Mul(m_Value(A), m_Value(B))) || match(V, m_Shl(m_Value(A), m_Value(B)))) {
      auto *Left = Component(A, I), *Right = Component(B, I);
      if (!Left || !Right)
        return nullptr;
      if (Sum)
        return SE.getAddExpr(Left, Right);
      if (cast<BinaryOperator>(V)->getOpcode() == Instruction::Mul)
        return SE.getMulExpr(Left, Right);
      // InstCombine writes a product with a power of two as a shift
      if (auto *Bits = dyn_cast<SCEVConstant>(Right); Bits && Bits->getAPInt().ult(32))
        return SE.getMulExpr(Left, SE.getConstant(APInt(32, 1) << Bits->getAPInt()));
    }
    return Element(V, I);
  }

  // the store's coordinates and, of an array, its layer. null is one the analysis does not follow. a layer, and z of a
  // 3D texture, counts from the first slice of its view, so without Slices, for two views, it is left out
  SmallVector<const SCEV *, 4>
  Coordinates(CallInst *Store, bool Slices) {
    SmallVector<const SCEV *, 4> All;
    Value *Position = Store->getArgOperand(1), *Inside;
    // the converter's bounds check: a store past the texture is dropped, so only the other address names a texel. below
    // a sum all ones can
    while (match(Position, m_Select(m_Value(), m_AllOnes(), m_Value(Inside))) ||
           match(Position, m_Select(m_Value(), m_Value(Inside), m_AllOnes())))
      Position = Inside;
    if (auto *Vector = dyn_cast<FixedVectorType>(Position->getType()))
      for (unsigned I = 0; I < (Slices ? Vector->getNumElements() : 2); I++)
        All.push_back(Component(Position, I));
    else
      All.push_back(Scalar(Position));
    if (auto *Layer = Store->getArgOperand(2); Slices && Layer->getType()->isIntegerTy())
      All.push_back(Scalar(Layer));
    return All;
  }
};
} // namespace

// the fences no store needs
static SmallVector<CallInst *, 8>
Needless(Function &F, ArrayRef<CallInst *> Fences, FunctionAnalysisManager &AM) {
  // what the thread stores before and after the function is not seen here
  if (!StartsThread(F))
    return {};
  SmallVector<CallInst *, 8> Stores;
  for (auto &I : instructions(F)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call || isa<IntrinsicInst>(Call))
      continue;
    // a texture reaches a function of the module through its arguments or through a table, which is not followed
    auto *Called = Call->getCalledFunction();
    if (!Called || (!Called->isDeclaration() && any_of(instructions(*Called), [](Instruction &Inner) {
          auto *Next = dyn_cast<CallInst>(&Inner);
          return Next && (!Next->getCalledFunction() || !Next->getCalledFunction()->isDeclaration() || IsStore(*Next));
        })))
      return {};
    if (IsStore(*Call))
      Stores.push_back(Call);
  }
  auto &LI = AM.getResult<LoopAnalysis>(F);
  // an irreducible cycle is no loop to LoopInfo
  ReversePostOrderTraversal<Function *> Order(&F);
  if (containsIrreducibleCFG<BasicBlock *>(Order, LI))
    return {};

  auto &DL = F.getParent()->getDataLayout();
  Texels Texels(AM.getResult<ScalarEvolutionAnalysis>(F), LI, DL);
  SmallVector<CallInst *, 8> Found;
  for (auto *Fence : Fences) {
    auto *Store = dyn_cast_or_null<CallInst>(Fence->getPrevNode());
    if (!Store || !IsStore(*Store) || Store->getArgOperand(0) != Fence->getArgOperand(0))
      continue;
    Loop *Outermost = nullptr;
    for (auto *L = LI.getLoopFor(Store->getParent()); L; L = L->getParentLoop())
      Outermost = L;
    if (none_of(Stores, [&](CallInst *Later) {
          return Follows(Store, Later, LI) && !DifferentSlots(Store->getArgOperand(0), Later->getArgOperand(0), DL) &&
                 !Texels.Apart(Store, Later, Outermost);
        }))
      Found.push_back(Fence);
  }
  return Found;
}

PreservedAnalyses
DropTextureFencesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto Kind = F.getContext().getMDKindID(StoreFenceMetadata);
  SmallVector<CallInst *, 8> Fences;
  for (auto &I : instructions(F))
    if (I.getMetadata(Kind))
      Fences.push_back(cast<CallInst>(&I));
  if (Fences.empty())
    return PreservedAnalyses::all();
  auto Dropped = Drop ? Needless(F, Fences, AM) : SmallVector<CallInst *, 8>{};
  for (auto *Fence : Fences)
    Fence->setMetadata(Kind, nullptr);
  for (auto *Fence : Dropped)
    Fence->eraseFromParent();
  PreservedAnalyses Kept;
  Kept.preserveSet<CFGAnalyses>();
  return Kept;
}

} // namespace llvm::air
