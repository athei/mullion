#include "release_in_loop.hpp"
#include "drop_texture_fences.hpp"
#include "waiting_loops.hpp"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

namespace llvm::air {

static constexpr unsigned ReadOnly = 2, Threadgroup = 3; // address spaces

static StringRef
Callee(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  return Call && Call->getCalledFunction() ? Call->getCalledFunction()->getName() : StringRef();
}

// whether it is an add or a subtract that changes something. shaders load with one of 0
static bool
Counts(const Instruction &I) {
  auto *Atomic = dyn_cast<AtomicRMWInst>(&I);
  auto Name = Callee(I);
  if (Atomic ? Atomic->getOperation() != AtomicRMWInst::Add && Atomic->getOperation() != AtomicRMWInst::Sub
             : none_of(ArrayRef{".add.", ".sub.", "_fetch_add_", "_fetch_sub_"}, [&](auto *Kind) {
                 return Name.contains(Kind);
               }))
    return false;
  // behind a texel's are the memory order and the access
  auto *Of = dyn_cast<Constant>(
      Atomic                            ? Atomic->getValOperand()
      : Name.starts_with("air.atomic_") ? I.getOperand(cast<CallInst>(I).arg_size() - 3)
                                        : I.getOperand(1)
  );
  auto *First = Of && Of->getType()->isVectorTy() ? Of->getAggregateElement(0u) : Of;
  return !First || !First->isNullValue();
}

// the address or texture handle of an atomic that can be an attempt to take a lock, made again in each turn until it
// succeeds, or of a load that can wait for the thread's turn to have it
static Value *
Attempted(Instruction &I) {
  if (auto *Load = dyn_cast<LoadInst>(&I))
    return Load->getPointerAddressSpace() == Threadgroup ? Load->getPointerOperand() : nullptr;
  auto Name = Callee(I);
  if (Name.starts_with("air.atomic.global.load.") || Name.starts_with("air.load.device_coherent") ||
      (Name.starts_with("air.read_texture") && Name.contains(".device_coherent")))
    return I.getOperand(0);
  if (I.getType()->isVoidTy() || !(isa<AtomicCmpXchgInst, AtomicRMWInst>(I) || Name.starts_with("air.atomic")))
    return nullptr;
  if (Counts(I))
    return nullptr;
  auto *Memory = Written(I);
  return Memory ? Memory : Written(I, Threadgroup);
}

// whether what the attempt returned decides the branch at the end of the loop's block. EndsWithoutWrites asks something
// else: whether any memory the shader writes can decide a way out, where a wrong yes does no harm. here it has to be
// this one attempt, as the release is of its memory, and groupshared memory counts
static bool
Decides(Instruction *Attempt, const Instruction *Branch, const Loop &L) {
  SmallPtrSet<Instruction *, 16> Seen{Attempt};
  SmallVector<Instruction *, 16> Next{Attempt};
  // the compare-exchange of a texture leaves what it found in a variable of the thread
  for (auto &Operand : Attempt->operands())
    if (auto *Variable = dyn_cast<AllocaInst>(getUnderlyingObject(Operand)))
      Next.push_back(Variable);
  while (!Next.empty())
    for (auto *User : Next.pop_back_val()->users()) {
      auto *I = cast<Instruction>(User);
      if (I == Branch)
        return true;
      auto *Load = dyn_cast<LoadInst>(I);
      const bool Follows =
          !I->mayReadOrWriteMemory() || (Load && isa<AllocaInst>(getUnderlyingObject(Load->getPointerOperand())));
      if (L.contains(I) && Follows && Seen.insert(I).second)
        Next.push_back(I);
    }
  return false;
}

// whether the call does something with the other threads of the SIMD-group or quad, which can still be in the loop. no
// shader has a barrier for a SIMD-group: SimdgroupImplicitMemBarrierPass puts it behind a store to groupshared memory, to
// order the thread's own accesses. the mask is of StayInLoop and CountExchangesPass, where any answer will do, and
// whether a thread is a helper does not depend on the others
static bool
NeedsOthers(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  if (!Call || isa<IntrinsicInst>(Call))
    return false;
  auto *Called = Call->getCalledFunction();
  if (is_contained(
          {"air.simdgroup.barrier", "air.simd_active_threads_mask.i64", "air.simd_is_helper_thread"}, Callee(I)
      ))
    return false;
  if (!Called || Call->isConvergent())
    return true;
  return Called->isDeclaration() ? Called->getName().starts_with("air.discard")
                                 : any_of(instructions(*Called), NeedsOthers);
}

// whether only one thread of a SIMD-group gets to the loop, so that none waits there for another of its group. the
// converter's lock of a 64-bit atomic is taken in such a loop
static bool
IsForOne(const Loop &L, const DominatorTree &DT) {
  for (auto *Node = DT.getNode(L.getHeader()); Node; Node = Node->getIDom()) {
    auto *Branch = dyn_cast<CondBrInst>(Node->getBlock()->getTerminator());
    auto *Asked = Branch ? dyn_cast<Instruction>(Branch->getCondition()) : nullptr;
    if (Asked && Callee(*Asked).starts_with("air.simd_is_first") &&
        DT.dominates(BasicBlockEdge(Node->getBlock(), Branch->getSuccessor(0)), L.getHeader()))
      return true;
  }
  return false;
}

// whether the two addresses or texture handles can be of one resource or groupshared variable. two descriptors are taken
// to be of two resources: a lock released through another view of its buffer stays as it was. EndsWithoutWrites cannot
// leave out null and numbers as this does, as a loop that waits for a store through another view would seem to end
static bool
MayBeOneLock(Value *A, Value *B, const DataLayout &DL, int64_t Behind = 0) {
  SmallVector<const Value *, 4> OfA, OfB;
  getUnderlyingObjects(A, OfA, nullptr, 0);
  getUnderlyingObjects(B, OfB, nullptr, 0);
  // a buffer's descriptor can hold the address as a number
  for (auto *Of : {&OfA, &OfB})
    for (auto *&Base : *Of)
      if (auto *Cast = dyn_cast<IntToPtrInst>(Base))
        Base = Cast->getOperand(0);
  // null is in place of an address outside of its view, and is no memory
  return any_of(OfA, [&](auto *BaseA) {
    return !isa<ConstantPointerNull>(BaseA) && any_of(OfB, [&](auto *BaseB) {
      if (isa<GlobalVariable>(BaseA) && isa<GlobalVariable>(BaseB))
        return BaseA == BaseB;
      return !isa<ConstantPointerNull>(BaseB) && !DifferentSlots(BaseA, BaseB, DL, Behind);
    });
  });
}

// whether the instruction can write to the lock. a write to a typed buffer is three, of which the descriptor picks one:
// through the texture handle in its first word, or by a function of the converter's (Converter::WriteTexel). that takes
// the buffer's address as a number, a raw view's from the first word too and a reserved buffer's from the last
static bool
MayRelease(Instruction &I, Value *Lock, const DataLayout &DL) {
  if (auto *Memory = Written(I, Lock->getType()->getPointerAddressSpace()))
    return MayBeOneLock(Memory, Lock, DL);
  const bool Sparse = Callee(I).starts_with("mullion.sparse_texel_write.");
  return (Sparse || Callee(I) == "mullion.raw_texel_write") &&
         Lock->getType()->getPointerAddressSpace() != Threadgroup &&
         MayBeOneLock(I.getOperand(0), Lock, DL, Sparse ? 3 * sizeof(uint64_t) : 0);
}

// whether the values are equal, by what they are made of: from DXBC a descriptor is read again behind each atomic. two
// loads are only of memory that does not change
static bool
IsSame(Value *A, Value *B) {
  SmallVector<std::pair<Value *, Value *>, 16> Next{{A, B}};
  SmallDenseSet<std::pair<Value *, Value *>, 16> Seen;
  while (!Next.empty()) {
    auto Pair = Next.pop_back_val();
    if (Pair.first == Pair.second || !Seen.insert(Pair).second)
      continue;
    auto *First = dyn_cast<Instruction>(Pair.first), *Second = dyn_cast<Instruction>(Pair.second);
    if (!First || !Second || isa<PHINode, AllocaInst>(First) || (isa<CallInst>(First) && !isa<IntrinsicInst>(First)) ||
        !First->isSameOperationAs(Second, Instruction::CompareIgnoringAlignment))
      return false;
    auto *Load = dyn_cast<LoadInst>(First);
    if (Load ? Load->getPointerAddressSpace() != ReadOnly : First->mayReadOrWriteMemory())
      return false;
    for (auto [Of, Other] : zip(First->operands(), Second->operands()))
      Next.push_back({Of.get(), Other.get()});
  }
  return true;
}

// where the instruction reads or writes the memory: the address, or a texture's handle, the position and the array index
static SmallVector<Value *, 3>
Place(Instruction &I, Value *Memory) {
  auto Name = Callee(I);
  if (!Name.contains("_texture_"))
    return {Memory};
  // a store has its value before the position, and from AIR 2.8 on a read has a sampler there
  const unsigned At = Name.starts_with("air.atomic_store_") || I.getOperand(1)->getType()->isPointerTy() ? 2 : 1;
  SmallVector<Value *, 3> Found{Memory, I.getOperand(At)};
  if (Name.contains("_array"))
    Found.push_back(I.getOperand(At + 1));
  return Found;
}

// the blocks that a thread gets to from Exit alone, while others are still in the loop, each with the instruction up to
// which it does: the first call that needs the others, or the block's last. none is behind such a call, in a loop or
// behind one. given SE, it can be behind a loop whose number of turns is known before it: no other loop is sure to end
// without the other threads
static MapVector<BasicBlock *, Instruction *>
AloneFrom(BasicBlock *Exit, ScalarEvolution *SE, const DominatorTree &DT, const LoopInfo &LI) {
  auto *Around = LI.getLoopFor(Exit);
  MapVector<BasicBlock *, Instruction *> Alone;
  SmallPtrSet<BasicBlock *, 8> Together;
  SmallVector<BasicBlock *, 8> Next{Exit}, Behind;
  while (!Next.empty()) {
    auto *Block = Next.pop_back_val();
    auto Needs = find_if(*Block, NeedsOthers);
    auto *Last = Needs == Block->end() ? Block->getTerminator() : &*Needs;
    if (!Alone.insert({Block, Last}).second)
      continue;
    auto *In = LI.getLoopFor(Block);
    const bool Stops =
        !Last->isTerminator() || (In != Around && !(SE && In && SE->hasLoopInvariantBackedgeTakenCount(In)));
    for (auto *To : successors(Block))
      if (DT.dominates(Exit, To))
        (Stops ? Behind : Next).push_back(To);
  }
  while (!Behind.empty())
    if (auto *Block = Behind.pop_back_val(); Together.insert(Block).second)
      for (auto *To : successors(Block))
        if (DT.dominates(Exit, To))
          Behind.push_back(To);
  Alone.remove_if([&](auto &Way) { return Together.contains(Way.first) || LI.getLoopFor(Way.first) != Around; });
  return Alone;
}

// the instructions before which the threads that leave the loop through Exit have written to the lock's memory and run
// the fence of that write, or none if there is no such write. it is one, or one on each way on from the writes. behind
// a loop without a limit of turns is the rest of the shader, so the writes are those a thread gets to alone. a loop
// there is gone past only if it cannot wait for the other threads and all come to a write to the lock itself behind it.
// what looks like the lock can be a counter that threads wait on, and the write behind a second wait its reset
static SmallVector<Instruction *, 2>
AfterRelease(
    BasicBlock *Exit, Instruction &Attempt, DominatorTree &DT, PostDominatorTree &PDT, LoopInfo &LI, ScalarEvolution &SE
) {
  auto &DL = Exit->getModule()->getDataLayout();
  auto *Lock = Attempted(Attempt);
  MapVector<BasicBlock *, Instruction *> Alone;
  SmallVector<Instruction *, 4> Releases;
  auto Find = [&](BasicBlock *From, ScalarEvolution *PastLoops) {
    Alone = AloneFrom(From, PastLoops, DT, LI);
    Releases.clear();
    for (auto [Block, Last] : Alone)
      for (auto &I : make_range(Block->begin(), Last->getIterator()))
        if (MayRelease(I, Lock, DL))
          Releases.push_back(&I);
  };
  auto IsOfLock = [&](Instruction *Release) {
    auto *Memory = Written(*Release, Lock->getType()->getPointerAddressSpace());
    return Memory && equal(Place(*Release, Memory), Place(Attempt, Lock), IsSame);
  };
  Find(Exit, nullptr);
  // what is written before a loop can be something else in the lock's buffer, and the release behind it
  if (none_of(Releases, IsOfLock)) {
    Find(Exit, &SE);
    BasicBlock *First = nullptr;
    for (auto *Release : Releases)
      if (auto *Block = Release->getParent();
          IsOfLock(Release) && PDT.dominates(Block, Exit) && (!First || DT.dominates(Block, First)))
        First = Block;
    Exit = First ? First : Exit;
    Find(Exit, nullptr);
  }
  if (Releases.empty())
    return {};
  auto *End = Exit;
  for (auto *Release : Releases)
    End = End ? PDT.findNearestCommonDominator(End, Release->getParent()) : nullptr;
  if (End && Alone.contains(End)) {
    auto *After = &*End->getFirstInsertionPt();
    for (auto *Release : Releases)
      if (Release->getParent() == End)
        After = Release->getNextNode();
    // with the fence of a texel's store behind the loop, some threads in the loop never see the store
    while (Callee(*After).starts_with("air.fence_texture"))
      After = After->getNextNode();
    return {After};
  }

  SmallSetVector<BasicBlock *, 8> Released;
  for (auto *Release : Releases)
    Released.insert(Release->getParent());
  SmallVector<Instruction *, 2> Found;
  MapVector<BasicBlock *, SmallVector<BasicBlock *, 4>> Out;
  for (unsigned At = 0; At < Released.size(); At++) {
    auto *Block = Released[At];
    auto *Last = Alone.lookup(Block);
    if (!Last->isTerminator() || succ_empty(Block)) {
      Found.push_back(Last);
      continue;
    }
    for (auto *To : successors(Block))
      if (Alone.contains(To))
        Released.insert(To);
      else if (!is_contained(Out[To], Block))
        Out[To].push_back(Block);
  }
  for (auto &[To, From] : Out)
    Found.push_back(SplitBlockPredecessors(To, From, ".released", &DT, &LI)->getTerminator());
  return Found;
}

// lets the thread go on in the loop from before the instruction, as if Branch had not taken it out. no thread does: an
// active one is in the mask, and a helper is told apart. one that has discarded its pixel can be neither, but has Live
// unset. Live is null in a function that discards nothing
static void
StayInLoop(
    CondBrInst *Branch, BasicBlock *Exit, Instruction *After, AllocaInst *Live, DominatorTree &DT, LoopInfo &LI
) {
  auto *Last = After->getParent(), *Stay = Branch->getSuccessor(Branch->getSuccessor(0) == Exit);
  auto *Rest = SplitBlock(Last, After, &DT, &LI);
  auto &Module = *Last->getModule();
  auto &Context = Module.getContext();
  IRBuilder<> Builder(Last->getTerminator());
  auto Attributes = AttributeList()
                        .addFnAttribute(Context, Attribute::Convergent)
                        .addFnAttribute(Context, Attribute::NoUnwind)
                        .addFnAttribute(Context, Attribute::WillReturn);
  auto Ask = [&](StringRef Name, Type *Returned) {
    auto *Call = Builder.CreateCall(Module.getOrInsertFunction(Name, FunctionType::get(Returned, false), Attributes));
    Call->setAttributes(Attributes);
    return Call;
  };
  auto *Leaves =
      Builder.CreateICmpNE(Ask("air.simd_active_threads_mask.i64", Builder.getInt64Ty()), Builder.getInt64(0));
  if (Module.getNamedMetadata("air.fragment"))
    Leaves = Builder.CreateOr(Leaves, Ask("air.simd_is_helper_thread", Builder.getInt1Ty()));
  if (Live)
    Leaves = Builder.CreateOr(Leaves, Builder.CreateNot(Builder.CreateLoad(Builder.getInt1Ty(), Live)));
  for (auto &Phi : Stay->phis())
    Phi.addIncoming(Phi.getIncomingValueForBlock(Branch->getParent()), Last);
  Builder.CreateCondBr(Leaves, Rest, Stay);
  Last->getTerminator()->eraseFromParent();
}

// a compare-exchange of a buffer that decides the branch leaves the word as it is once the thread has discarded its
// pixel. the converter leaves out its release then, but no exchange of a buffer (gate_writes), so the lock would stay
// taken
static void
TakeOnlyIfLive(ArrayRef<Instruction *> Attempts, const Instruction *Branch, const Loop &L, AllocaInst *Live) {
  for (auto *Attempt : Attempts) {
    auto *Exchange = dyn_cast<AtomicCmpXchgInst>(Attempt);
    if (!Exchange || !Written(*Exchange) || !Decides(Exchange, Branch, L))
      continue;
    IRBuilder<> Builder(Exchange);
    auto *IsLive = Builder.CreateLoad(Builder.getInt1Ty(), Live);
    Exchange->setOperand(2, Builder.CreateSelect(IsLive, Exchange->getNewValOperand(), Exchange->getCompareOperand()));
  }
}

// does so for one branch out of the loop, if it has one that needs it
static bool
KeepRelease(Function &F, const Loop &L, AllocaInst *Live, FunctionAnalysisManager &AM) {
  SmallVector<Instruction *, 4> Attempts;
  for (auto *Block : L.blocks())
    for (auto &I : *Block)
      if (Attempted(I))
        Attempts.push_back(&I);
  SmallVector<Loop::Edge, 4> Edges;
  L.getExitEdges(Edges);
  for (auto [From, Exit] : Edges) {
    auto *Branch = dyn_cast<CondBrInst>(From->getTerminator());
    // a block that others come to is not the thread's own way out
    if (!Branch || !Exit->getSinglePredecessor() || !L.contains(Branch->getSuccessor(Branch->getSuccessor(0) == Exit)))
      continue;
    for (auto *Attempt : Attempts) {
      if (!Decides(Attempt, Branch, L))
        continue;
      auto &LI = AM.getResult<LoopAnalysis>(F);
      auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
      auto &PDT = AM.getResult<PostDominatorTreeAnalysis>(F);
      auto Found = AfterRelease(Exit, *Attempt, DT, PDT, LI, AM.getResult<ScalarEvolutionAnalysis>(F));
      if (Live && !Found.empty())
        TakeOnlyIfLive(Attempts, Branch, L, Live);
      for (auto *After : Found)
        StayInLoop(Branch, Exit, After, Live, DT, LI);
      if (!Found.empty())
        return true;
    }
  }
  return false;
}

PreservedAnalyses
ReleaseInLoopPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (F.size() == 1 || !(F.getParent()->getNamedMetadata("air.kernel") || F.getParent()->getNamedMetadata("air.fragment")))
    return PreservedAnalyses::all();
  if (AM.getResult<LoopAnalysis>(F).empty())
    return PreservedAnalyses::all();
  SmallVector<Instruction *, 2> Discards;
  for (auto &I : instructions(F))
    if (Callee(I) == "air.discard_fragment")
      Discards.push_back(&I);
  // whether the thread has not discarded its pixel
  AllocaInst *Live = nullptr;
  if (!Discards.empty()) {
    IRBuilder<> Builder(&F.getEntryBlock(), F.getEntryBlock().getFirstInsertionPt());
    Live = Builder.CreateAlloca(Builder.getInt1Ty());
    Builder.CreateStore(Builder.getTrue(), Live);
    for (auto *Discard : Discards) {
      Builder.SetInsertPoint(Discard);
      Builder.CreateStore(Builder.getFalse(), Live);
    }
  }

  bool Changed = false;
  auto Keep = [&] {
    auto &LI = AM.getResult<LoopAnalysis>(F);
    return any_of(LI.getLoopsInPreorder(), [&](Loop *L) {
      return !IsForOne(*L, AM.getResult<DominatorTreeAnalysis>(F)) && KeepRelease(F, *L, Live, AM);
    });
  };
  while (Keep()) {
    Changed = true;
    AM.invalidate(F, PreservedAnalyses::none());
  }
  if (Live) {
    DominatorTree DT(F);
    PromoteMemToReg(Live, DT);
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
