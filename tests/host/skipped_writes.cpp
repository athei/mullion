// contract: a pixel shader's run whose writes do not count writes no device memory, and a loop that repeats a
// compare-exchange ends in the run of another sample than the pixel's first. Metal runs a pixel shader that writes
// memory once for each covered sample, D3D once for the pixel (D3D11.3 16.2), so only the run of the first covered
// sample writes. nor does a run write after its discard, and of a coarse pixel (variable rate shading) one lane writes,
// until it discards. a 64-bit atomic is several instructions under a lock word: a run that takes the lock and leaves
// out its release hangs every later one, and the GPU with them, so this is checked in the converted module and not on a
// GPU. each case is a ps_6_6 shader made here that does one operation on u0, a raw or typed buffer. what the run is, is
// put into its module: the sample and coverage of a run that does not count, a helper lane, which leads no coarse
// pixel, or a discard before the operation. folded with it, the shader must be left without a write, and the second
// sample's without the loop. the first sample's run keeps its write. what a compare-exchange returns after a discard is
// undefined (D3D11.3 22.17.23), and a loop may go on by it
#include "DXBCParser/BlobContainer.h"
#include "airconv_public.h"
#include "converted.hpp"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/SCCP.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace llvm;

// DxilConstants.h ResourceKind of a UAV and ComponentType of a typed one's element
enum : uint32_t { kTypedBuffer = 10, kRawBuffer = 11 };
enum : uint32_t { kU32 = 5, kU64 = 7 };

struct Case {
  const char *name;
  uint32_t kind, element;
  // the operation is in a loop
  bool loops;
  // the operation on u0, the handle given, and the instruction its module must have
  std::function<void(IRBuilder<> &, Module &, Value *)> body;
  std::function<bool(const Instruction &)> wanted;
};

static bool
device(const Value *pointer) {
  auto type = dyn_cast<PointerType>(pointer->getType());
  return type && type->getAddressSpace() == 1;
}

// a DXIL part's program: a ps_6_6 shader without inputs or outputs
static std::vector<uint32_t>
pixel_shader(const Case &c, bool discards) {
  LLVMContext context;
  Module module("dxil", context);
  module.setTargetTriple(Triple("dxil-ms-dx"));
  IRBuilder<> ir(context);
  auto i32 = ir.getInt32Ty();
  auto handle = StructType::create(context, {ir.getPtrTy()}, "dx.types.Handle");
  auto main = Function::Create(FunctionType::get(ir.getVoidTy(), false), Function::ExternalLinkage, "main", module);
  ir.SetInsertPoint(BasicBlock::Create(context, "", main));
  // dx.op.createHandle: opcode, resource class (1, a UAV), range, index, non-uniform
  auto create = module.getOrInsertFunction("dx.op.createHandle", handle, i32, ir.getInt8Ty(), i32, i32, ir.getInt1Ty());
  // dx.op.discard: opcode, condition
  if (discards)
    ir.CreateCall(module.getOrInsertFunction("dx.op.discard", ir.getVoidTy(), i32, ir.getInt1Ty()),
                  {ir.getInt32(82), ir.getTrue()});
  c.body(ir, module,
         ir.CreateCall(create, {ir.getInt32(57), ir.getInt8(1), ir.getInt32(0), ir.getInt32(0), ir.getFalse()}));
  ir.CreateRetVoid();

  auto number = [&](uint32_t n) { return ConstantAsMetadata::get(ir.getInt32(n)); };
  auto flag = [&](bool b) { return ConstantAsMetadata::get(ir.getInt1(b)); };
  auto node = [&](ArrayRef<Metadata *> of) { return MDNode::get(context, of); };
  auto text = [&](const char *s) { return MDString::get(context, s); };
  // DxilMDHelper's record of a UAV: ID, variable, name, space, lower bound, count, kind, globally coherent, counter,
  // rasterizer ordered, and its tags, of which 0 is the element's type
  auto variable = ConstantAsMetadata::get(UndefValue::get(ir.getPtrTy()));
  auto uav = node({number(0), variable, text("u0"), number(0), number(0), number(1), number(c.kind), flag(false),
                   flag(false), flag(false), c.kind == kTypedBuffer ? node({number(0), number(c.element)}) : nullptr});
  auto resources = node({nullptr, node({uav}), nullptr, nullptr});
  module.getOrInsertNamedMetadata("dx.shaderModel")->addOperand(node({text("ps"), number(6), number(6)}));
  module.getOrInsertNamedMetadata("dx.resources")->addOperand(resources);
  module.getOrInsertNamedMetadata("dx.entryPoints")
      ->addOperand(node({ConstantAsMetadata::get(main), text("main"), nullptr, resources, nullptr}));

  SmallVector<char, 0> bitcode;
  raw_svector_ostream stream(bitcode);
  WriteBitcodeToFile(module, stream);
  bitcode.resize((bitcode.size() + 3) / 4 * 4);
  // DxilProgramHeader (ps_6_6, the program's words) and DxilBitcodeHeader ('DXIL', 1.6, the bitcode's place and size)
  const uint32_t words = bitcode.size() / 4;
  std::vector<uint32_t> program{0u << 16 | 0x66, 6 + words, 0x4c495844, 0x106, 16, uint32_t(bitcode.size())};
  program.resize(6 + words);
  memcpy(program.data() + 6, bitcode.data(), bitcode.size());
  return program;
}

// a container of the given parts
static std::vector<uint8_t>
container(std::initializer_list<std::pair<microsoft::DXBCFourCC, std::vector<uint32_t>>> parts) {
  using namespace microsoft;
  std::vector<uint8_t> out(sizeof(DXBCHeader) + parts.size() * sizeof(uint32_t));
  std::vector<uint32_t> offsets;
  for (auto &[fourcc, words] : parts) {
    offsets.push_back(out.size());
    DXBCBlobHeader header{fourcc, uint32_t(words.size() * sizeof(uint32_t))};
    out.insert(out.end(), (const uint8_t *)&header, (const uint8_t *)(&header + 1));
    out.insert(out.end(), (const uint8_t *)words.data(), (const uint8_t *)(words.data() + words.size()));
  }
  DXBCHeader header{};
  header.DXBCHeaderFourCC = DXBC_FOURCC_NAME;
  header.Version = {DXBC_MAJOR_VERSION, DXBC_MINOR_VERSION};
  header.ContainerSizeInBytes = out.size();
  header.BlobCount = parts.size();
  memcpy(out.data(), &header, sizeof(header));
  memcpy(out.data() + sizeof(header), offsets.data(), offsets.size() * sizeof(uint32_t));
  return out;
}

// a root signature 1.0 (RTS0) of one descriptor table, visible to all stages, of one UAV range at u0
// (texel_residency.cpp): with one, a shader has the device's lock table
static const std::vector<uint32_t> root_signature = {1, 1, 24, 0, 0, 0, 0, 0, 36, 1, 44, 1, 1, 0, 0, 0};

static bool
writes(const Instruction &i) {
  if (!i.mayWriteToMemory() || isa<LoadInst>(i))
    return false;
  if (auto call = dyn_cast<CallBase>(&i)) {
    auto called = call->getCalledFunction();
    // the converter's own functions get a typed buffer's address as a number
    if (called && !called->isDeclaration())
      return any_of(instructions(*called), writes);
    auto name = called ? called->getName() : StringRef();
    return !name.contains(".load.") && !name.contains("fence") &&
           any_of(call->args(), [&](const Use &argument) {
             return device(argument) && !call->onlyReadsMemory(call->getArgOperandNo(&argument));
           });
  }
  auto written = MemoryLocation::getOrNone(&i);
  return written && device(written->Ptr);
}

// the run of one of four covered samples, in place of what Metal gives the function
static void
run_the_sample(Module &module, unsigned sample) {
  for (auto entry : module.getNamedMetadata("air.fragment")->operands()) {
    auto function = mdconst::extract<Function>(entry->getOperand(0));
    for (auto &operand : cast<MDNode>(entry->getOperand(2))->operands()) {
      auto input = cast<MDNode>(operand);
      auto argument = function->getArg(mdconst::extract<ConstantInt>(input->getOperand(0))->getZExtValue());
      for (auto &part : input->operands())
        if (auto name = dyn_cast<MDString>(part)) {
          if (name->getString() == "air.sample_id")
            argument->replaceAllUsesWith(ConstantInt::get(argument->getType(), sample));
          if (name->getString() == "air.sample_mask_in")
            argument->replaceAllUsesWith(ConstantInt::get(argument->getType(), 0xf));
        }
    }
    // a covered run is no helper lane
    for (auto &i : instructions(function))
      if (auto call = dyn_cast<CallInst>(&i); call && call->getCalledFunction()) {
        auto name = call->getCalledFunction()->getName();
        if (name == "air.get_num_samples.i32")
          call->replaceAllUsesWith(ConstantInt::get(call->getType(), 4));
        if (name == "air.simd_is_helper_thread")
          call->replaceAllUsesWith(ConstantInt::getFalse(call->getType()));
      }
  }
}

// the run of a coarse pixel's lane that does not lead it
static void
run_a_helper(Module &module) {
  if (auto helper = module.getFunction("air.simd_is_helper_thread"))
    for (auto call : helper->users())
      call->replaceAllUsesWith(ConstantInt::getTrue(call->getType()));
}

static void
fold(Function &function) {
  LoopAnalysisManager loops;
  FunctionAnalysisManager functions;
  CGSCCAnalysisManager calls;
  ModuleAnalysisManager modules;
  PassBuilder builder;
  builder.registerModuleAnalyses(modules);
  builder.registerCGSCCAnalyses(calls);
  builder.registerFunctionAnalyses(functions);
  builder.registerLoopAnalyses(loops);
  builder.crossRegisterProxies(loops, functions, calls, modules);
  FunctionPassManager passes;
  for (unsigned i = 0; i < 3; i++) {
    passes.addPass(SROAPass(SROAOptions::PreserveCFG));
    passes.addPass(EarlyCSEPass());
    passes.addPass(SCCPPass());
    passes.addPass(InstCombinePass());
    passes.addPass(SimplifyCFGPass());
  }
  passes.run(function, functions);
}

// what each turn of a case's loop asks of its quad, which nothing folds
static bool
turn(const Instruction &i) {
  auto call = dyn_cast<CallInst>(&i);
  return call && call->getCalledFunction() && call->getCalledFunction()->getName().starts_with("air.quad_");
}

enum Mode { kFirstSample, kSecondSample, kDiscarded, kCoarse, kFollows, kModes };
static const char *const modes[] = {"the run of the first sample", "the run of a second sample",
                                    "a run after its discard",
                                    "a coarse pixel's run after its discard",
                                    "a coarse pixel's run that does not lead it"};

int
main() {
  // dx.op.atomicBinOp: opcode, handle, operation (0, an add), three coordinates, value; its result is written back
  auto add = [](IRBuilder<> &ir, Module &module, Value *u0) {
    auto i32 = ir.getInt32Ty(), i64 = ir.getInt64Ty();
    auto atomic = module.getOrInsertFunction("dx.op.atomicBinOp.i64", i64, i32, u0->getType(), i32, i32, i32, i32, i64);
    auto zero = ir.getInt32(0);
    auto old = ir.CreateCall(atomic, {ir.getInt32(78), u0, zero, zero, zero, zero, ir.getInt64(1)});
    ir.CreateCall(atomic, {ir.getInt32(78), u0, zero, ir.getInt32(8), zero, zero, old});
  };
  // a loop until the word held 5, or a lane of the quad is at turn 1000. dx.op.atomicCompareExchange: opcode, handle,
  // three coordinates, compared value, value. dx.op.quadReadLaneAt: opcode, value, lane
  auto exchange = [](IRBuilder<> &ir, Module &module, Value *u0) {
    auto i32 = ir.getInt32Ty(), i64 = ir.getInt64Ty();
    auto atomic =
        module.getOrInsertFunction("dx.op.atomicCompareExchange.i64", i64, i32, u0->getType(), i32, i32, i32, i64, i64);
    auto zero = ir.getInt32(0);
    auto head = ir.GetInsertBlock();
    auto loop = BasicBlock::Create(module.getContext(), "", head->getParent());
    auto end = BasicBlock::Create(module.getContext(), "", head->getParent());
    ir.CreateBr(loop);
    ir.SetInsertPoint(loop);
    auto turns = ir.CreatePHI(i32, 2);
    turns->addIncoming(zero, head);
    auto old = ir.CreateCall(atomic, {ir.getInt32(79), u0, zero, zero, zero, ir.getInt64(5), ir.getInt64(6)});
    auto quad = module.getOrInsertFunction("dx.op.quadReadLaneAt.i32", i32, i32, i32, i32);
    auto other = ir.CreateCall(quad, {ir.getInt32(122), turns, zero});
    turns->addIncoming(ir.CreateAdd(turns, ir.getInt32(1)), loop);
    auto ends = ir.CreateOr(ir.CreateICmpEQ(old, ir.getInt64(5)), ir.CreateICmpEQ(other, ir.getInt32(1000)));
    ir.CreateCondBr(ends, end, loop);
    ir.SetInsertPoint(end);
  };
  // dx.op.bufferStore: opcode, handle, two coordinates, four values, their mask
  auto store = [](IRBuilder<> &ir, Module &module, Value *u0) {
    auto i32 = ir.getInt32Ty();
    auto stores = module.getOrInsertFunction("dx.op.bufferStore.i32", ir.getVoidTy(), i32, u0->getType(), i32, i32, i32,
                                             i32, i32, i32, ir.getInt8Ty());
    auto one = ir.getInt32(1);
    ir.CreateCall(stores,
                  {ir.getInt32(69), u0, ir.getInt32(0), UndefValue::get(i32), one, one, one, one, ir.getInt8(15)});
  };
  auto lock = [](const Instruction &i) {
    auto taken = dyn_cast<AtomicCmpXchgInst>(&i);
    return taken && device(taken->getPointerOperand());
  };
  // where the view has no Metal texture
  auto texel_write = [](const Instruction &i) {
    auto call = dyn_cast<CallInst>(&i);
    return call && call->getCalledFunction() && !call->getCalledFunction()->isDeclaration() && writes(i);
  };
  const Case cases[] = {
      {"InterlockedAdd64 on a raw buffer", kRawBuffer, 0, false, add, lock},
      {"InterlockedCompareExchange64 on a raw buffer", kRawBuffer, 0, true, exchange, lock},
      {"InterlockedCompareExchange on a RWBuffer<uint64_t>", kTypedBuffer, kU64, true, exchange, lock},
      {"a store to a RWBuffer<uint>", kTypedBuffer, kU32, false, store, texel_write},
  };
  auto root = container({{microsoft::DXBC_RootSignature, root_signature}});
  SM50_SHADER_ROOT_SIGNATURE_DATA rootsig{nullptr, SM50_SHADER_ROOT_SIGNATURE, root.data(), root.size()};
  SM50_SHADER_PSO_PIXEL_SHADER_DATA coarse{};
  coarse.next = &rootsig, coarse.type = SM50_SHADER_PSO_PIXEL_SHADER;
  coarse.sample_mask = ~0u, coarse.coarse_shading = true;
  unsigned wrong = 0;
  for (auto &c : cases)
    for (auto [version, named] :
         {std::pair{SM50_SHADER_METAL_320, "Metal 3.2"}, std::pair{SM50_SHADER_METAL_400, "Metal 4"}})
      for (unsigned mode = 0; mode < kModes; mode++)
        // as it is, which must have the instruction the case is for, and folded with the run
        for (bool folded : {false, true}) {
          auto say = [&](const std::string &what) {
            printf("wrong: %s for %s, %s%s: %s\n", c.name, named, folded ? "" : "without ", modes[mode], what.c_str());
            wrong++;
          };
          std::string message;
          auto bitcode = convert(
              container({{microsoft::DXBC_InputSignature, {0, 8}},
                         {microsoft::DXBC_OutputSignature, {0, 8}},
                         {microsoft::DXBC_DXIL, pixel_shader(c, folded && (mode == kDiscarded || mode == kCoarse))}}),
              version, message, mode >= kCoarse ? (void *)&coarse : &rootsig
          );
          if (bitcode.empty()) {
            say(message);
            continue;
          }
          LLVMContext context;
          auto module = parseBitcodeFile(MemoryBufferRef(bitcode, "converted"), context);
          if (!module) {
            say(toString(module.takeError()));
            continue;
          }
          if (folded && mode <= kSecondSample)
            run_the_sample(**module, mode);
          if (folded && mode == kFollows)
            run_a_helper(**module);
          unsigned wanted = 0, looped = 0;
          for (auto &function : **module) {
            // what the shader calls is told by the calls
            if (function.isDeclaration() || function.hasLocalLinkage())
              continue;
            if (folded)
              fold(function);
            DominatorTree tree(function);
            LoopInfo loops(tree);
            for (auto &i : instructions(function)) {
              std::string text;
              raw_string_ostream(text) << i;
              wanted += c.wanted(i);
              if (folded && mode != kFirstSample && writes(i))
                say("does" + text);
              looped += turn(i) && loops.getLoopFor(i.getParent());
            }
          }
          if (getenv("SKIPPED_WRITES_PRINT"))
            (*module)->print(outs(), nullptr);
          if (!folded && !wanted)
            say("does not convert to the instruction the case is for");
          if (folded && mode == kFirstSample && !wanted)
            say("leaves out its write");
          if (!folded && c.loops && !looped)
            say("has no loop");
          if (folded && mode == kSecondSample && looped)
            say("does not leave the loop");
        }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
