// contract: a DXIL shader may call functions of its module (DXIL.rst, Functions), which HLSL's [noinline] leaves there,
// and what they do happens at each call. a stage is one function of Metal, so the converter inlines them. each case is
// a ps_6_6 shader made here that calls a function twice: one of a single block, one of several with a loop, and one
// that calls the latter. the function adds to u0, a raw buffer, and the converted module must have that add at each
// call, in a loop where the function has one, and no call of a function of its own. a conversion that does not end is a
// failure: the test gives itself 20 s
#include "DXBCParser/BlobContainer.h"
#include "airconv_public.h"
#include "converted.hpp"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

using namespace llvm;

enum Callee { kOneBlock, kLoop, kNested, kCallees };
static const char *const callees[] = {
    "a function of one block", "a function with a loop", "a function that calls one with a loop"
};

// a DXIL part's program: a ps_6_6 shader without inputs or outputs that calls the function twice
static std::vector<uint32_t>
calling_shader(Callee callee) {
  LLVMContext context;
  Module module("dxil", context);
  module.setTargetTriple(Triple("dxil-ms-dx"));
  IRBuilder<> ir(context);
  auto i32 = ir.getInt32Ty();
  auto handle = StructType::create(context, {ir.getPtrTy()}, "dx.types.Handle");
  auto type = FunctionType::get(ir.getVoidTy(), false);
  // dx.op.atomicBinOp: opcode, handle, operation (0, an add), three coordinates, value
  auto atomic = module.getOrInsertFunction("dx.op.atomicBinOp.i32", i32, i32, handle, i32, i32, i32, i32, i32);
  // dx.op.createHandle: opcode, resource class (1, a UAV), range, index, non-uniform
  auto create = module.getOrInsertFunction("dx.op.createHandle", handle, i32, ir.getInt8Ty(), i32, i32, ir.getInt1Ty());
  auto add = [&] {
    auto zero = ir.getInt32(0);
    auto u0 = ir.CreateCall(create, {ir.getInt32(57), ir.getInt8(1), zero, zero, ir.getFalse()});
    return ir.CreateCall(atomic, {ir.getInt32(78), u0, zero, zero, zero, zero, ir.getInt32(1)});
  };
  auto function = Function::Create(type, Function::InternalLinkage, "adds", module);
  function->addFnAttr(Attribute::NoInline);
  ir.SetInsertPoint(BasicBlock::Create(context, "", function));
  if (callee == kOneBlock) {
    add();
    ir.CreateRetVoid();
  } else {
    // until the word held 5
    auto loop = BasicBlock::Create(context, "", function), end = BasicBlock::Create(context, "", function);
    ir.CreateBr(loop);
    ir.SetInsertPoint(loop);
    ir.CreateCondBr(ir.CreateICmpEQ(add(), ir.getInt32(5)), end, loop);
    ir.SetInsertPoint(end);
    ir.CreateRetVoid();
  }
  if (callee == kNested) {
    auto outer = Function::Create(type, Function::InternalLinkage, "calls", module);
    outer->addFnAttr(Attribute::NoInline);
    ir.SetInsertPoint(BasicBlock::Create(context, "", outer));
    ir.CreateCall(function);
    ir.CreateRetVoid();
    function = outer;
  }
  auto main = Function::Create(FunctionType::get(ir.getVoidTy(), false), Function::ExternalLinkage, "main", module);
  ir.SetInsertPoint(BasicBlock::Create(context, "", main));
  ir.CreateCall(function);
  ir.CreateCall(function);
  ir.CreateRetVoid();

  auto number = [&](uint32_t n) { return ConstantAsMetadata::get(ir.getInt32(n)); };
  auto flag = [&](bool b) { return ConstantAsMetadata::get(ir.getInt1(b)); };
  auto node = [&](ArrayRef<Metadata *> of) { return MDNode::get(context, of); };
  auto text = [&](const char *s) { return MDString::get(context, s); };
  // DxilMDHelper's record of a UAV: ID, variable, name, space, lower bound, count, kind (11, a raw buffer), globally
  // coherent, counter, rasterizer ordered, and its tags
  auto variable = ConstantAsMetadata::get(UndefValue::get(ir.getPtrTy()));
  auto uav = node(
      {number(0), variable, text("u0"), number(0), number(0), number(1), number(11), flag(false), flag(false),
       flag(false), nullptr}
  );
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

// a container of the program and two empty signatures
static std::vector<uint8_t>
container(const std::vector<uint32_t> &program) {
  using namespace microsoft;
  const std::pair<DXBCFourCC, std::vector<uint32_t>> parts[] = {
      {DXBC_InputSignature, {0, 8}}, {DXBC_OutputSignature, {0, 8}}, {DXBC_DXIL, program}
  };
  std::vector<uint8_t> out(sizeof(DXBCHeader) + std::size(parts) * sizeof(uint32_t));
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
  header.BlobCount = std::size(parts);
  memcpy(out.data(), &header, sizeof(header));
  memcpy(out.data() + sizeof(header), offsets.data(), offsets.size() * sizeof(uint32_t));
  return out;
}

int
main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  signal(SIGALRM, [](int) {
    static const char said[] = "failed: the conversion does not end\n";
    write(STDOUT_FILENO, said, sizeof(said) - 1);
    _exit(1);
  });
  alarm(20);
  unsigned wrong = 0;
  for (unsigned callee = 0; callee < kCallees; callee++) {
    printf("step: %s\n", callees[callee]);
    auto say = [&](const std::string &what) {
      printf("wrong: %s: %s\n", callees[callee], what.c_str());
      wrong++;
    };
    std::string message;
    auto bitcode = convert(container(calling_shader(Callee(callee))), SM50_SHADER_METAL_400, message);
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
    unsigned adds = 0, looped = 0;
    for (auto &function : **module) {
      if (function.isDeclaration())
        continue;
      DominatorTree tree(function);
      LoopInfo loops(tree);
      for (auto &i : instructions(function)) {
        auto call = dyn_cast<CallInst>(&i);
        if (!call || !call->getCalledFunction())
          continue;
        auto name = call->getCalledFunction()->getName();
        if (!call->getCalledFunction()->isDeclaration())
          say("calls " + name.str());
        if (name.starts_with("air.atomic.global.add")) {
          adds++;
          looped += loops.getLoopFor(i.getParent()) != nullptr;
        }
      }
    }
    const unsigned in_loops = callee == kOneBlock ? 0 : 2;
    if (adds != 2 || looped != in_loops)
      say("adds at " + std::to_string(adds) + " places, " + std::to_string(looped) + " in a loop, not at 2, " +
          std::to_string(in_loops) + " in a loop");
  }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
