// contract: Mullion emulates warp-coherent threadgroup reads (simdgroup_implicit_membarrier.hpp).
// the Metal Shading Language specification, Synchronization Functions, gives mem_threadgroup ordering
// for threadgroup memory. a workgroup barrier with that flag covers the load at the join only on the
// paths which execute it. the condition models a uniform branch across the workgroup.
// the fence of a GroupMemoryBarrier() orders the threads of a group and not those reads: the pass adds the same barriers
// with it as without.
#include "nt/air_builder.hpp"
#include "transforms/simdgroup_implicit_membarrier.hpp"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/SourceMgr.h"
#include <cstdio>
#include <string>

using namespace llvm;

static void
run(Function &kernel) {
  LoopAnalysisManager loops;
  FunctionAnalysisManager functions;
  CGSCCAnalysisManager sccs;
  ModuleAnalysisManager modules;
  PassBuilder passes;
  passes.registerModuleAnalyses(modules);
  passes.registerCGSCCAnalyses(sccs);
  passes.registerFunctionAnalyses(functions);
  passes.registerLoopAnalyses(loops);
  passes.crossRegisterProxies(loops, functions, sccs, modules);
  air::SimdgroupImplicitMemBarrierPass().run(kernel, functions);
}

static bool
check(air::MemFlags left, air::MemFlags right, unsigned expected, bool overwrite = false) {
  LLVMContext context;
  Module module("barriers", context);
  module.getOrInsertNamedMetadata("air.kernel");
  IRBuilder<> builder(context);
  auto type = builder.getInt32Ty();
  auto shared = new GlobalVariable(module, type, false, GlobalValue::InternalLinkage, UndefValue::get(type), "g0",
                                   nullptr, GlobalValue::NotThreadLocal, 3);
  auto kernel = Function::Create(FunctionType::get(type, {builder.getInt1Ty()}, false), GlobalValue::ExternalLinkage,
                                 "kernel", module);
  auto entry = BasicBlock::Create(context, "entry", kernel);
  auto first = BasicBlock::Create(context, "first", kernel);
  auto second = BasicBlock::Create(context, "second", kernel);
  auto join = BasicBlock::Create(context, "join", kernel);
  builder.SetInsertPoint(entry);
  auto store = builder.CreateStore(builder.getInt32(1), shared);
  builder.CreateCondBr(kernel->getArg(0), first, second);
  air::AIRBuilder air(builder, errs());
  for (auto [block, flags] : {std::pair{first, left}, std::pair{second, right}}) {
    builder.SetInsertPoint(block);
    if (overwrite && block == first)
      builder.CreateStore(builder.getInt32(2), shared);
    if (flags != air::MemFlags::None)
      air.CreateBarrier(flags);
    builder.CreateBr(join);
  }
  builder.SetInsertPoint(join);
  builder.CreateRet(builder.CreateLoad(type, shared));

  run(*kernel);
  auto barrier = module.getFunction("air.simdgroup.barrier");
  auto count = barrier ? barrier->getNumUses() : 0;
  if (!verifyModule(module, &errs()) && count == expected &&
      (!expected || *barrier->user_begin() == store->getNextNode()))
    return true;
  std::printf("branch flags %u/%u: found %u implicit barriers, want %u immediately after the store\n",
              unsigned(left), unsigned(right), count, expected);
  return false;
}

static const struct {
  const char *name;
  unsigned barriers;
  const char *body;
} fenced[] = {
    {"a load behind the fence", 1, R"(
  FENCE
  FENCE
  %v = load i32, ptr addrspace(3) %p
  br label %end
end:
  ret i32 %v)"},
    {"a loop that waits with the fence in each turn", 1, R"(
  br label %loop
loop:
  %t = phi i32 [ 0, %entry ], [ %u, %loop ]
  FENCE
  %v = load i32, ptr addrspace(3) %p
  %u = add i32 %t, 1
  %c = icmp eq i32 %v, 7
  br i1 %c, label %end, label %loop
end:
  ret i32 %v)"},
    {"a load behind a loop with the fence in each turn", 1, R"(
  br label %loop
loop:
  %t = phi i32 [ 0, %entry ], [ %u, %loop ]
  FENCE
  %u = add i32 %t, 1
  %c = icmp eq i32 %u, 1000
  br i1 %c, label %end, label %loop
end:
  %v = load i32, ptr addrspace(3) %p
  ret i32 %v)"},
    {"a load behind the fence in a branch of a branch", 1, R"(
  %c = icmp eq i32 %n, 7
  br i1 %c, label %arm, label %end
arm:
  %d = icmp eq i32 %m, 7
  br i1 %d, label %in, label %out
in:
  FENCE
  br label %out
out:
  br label %end
end:
  %v = load i32, ptr addrspace(3) %p
  ret i32 %v)"},
    {"a load behind the fence and a barrier of the group", 0, R"(
  FENCE
  call void @air.wg.barrier(i32 2, i32 1)
  FENCE
  %v = load i32, ptr addrspace(3) %p
  ret i32 %v)"},
};

// the function with the fence, without what the pass added, is the one it was given
static bool
check_fences(const char *name, unsigned barriers, std::string body) {
  const std::string fence = "call void @air.atomic.fence(i32 2, i32 5, i32 1)";
  bool right = true;
  for (bool with : {true, false}) {
    std::string text = body;
    for (size_t at; (at = text.find("FENCE")) != text.npos;)
      text.replace(at, 5, with ? fence : "");
    LLVMContext context;
    SMDiagnostic error;
    auto module = parseAssemblyString(
        "@a = internal addrspace(3) global i32 undef\ndeclare void @air.atomic.fence(i32, i32, i32)\n"
        "declare void @air.wg.barrier(i32, i32) convergent\n"
        "define i32 @kernel(ptr addrspace(3) %p, i32 %n, i32 %m) {\nentry:\n"
        "  store i32 %n, ptr addrspace(3) @a\n" + text + "\n}\n!air.kernel = !{!0}\n!0 = !{ptr @kernel}\n",
        error, context
    );
    if (!module) {
      error.print(name, errs());
      return false;
    }
    auto print = [&] {
      std::string out;
      raw_string_ostream(out) << *module->getFunction("kernel");
      return out;
    };
    const auto before = print();
    run(*module->getFunction("kernel"));
    unsigned count = 0;
    if (auto *barrier = module->getFunction("air.simdgroup.barrier"))
      for (auto *user : make_early_inc_range(barrier->users()))
        cast<Instruction>(user)->eraseFromParent(), count++;
    if (verifyModule(*module, &errs()) || count != barriers || print() != before) {
      printf("%s, %s the fence: %u implicit barriers, want %u%s\n", name, with ? "with" : "without", count, barriers,
             print() == before ? "" : ", and other code");
      right = false;
    }
  }
  return right;
}

int
main() {
  using air::MemFlags;
  unsigned wrong = !check(MemFlags::Threadgroup, MemFlags::Threadgroup, 0);
  wrong += !check(MemFlags::Threadgroup, MemFlags::None, 1);
  wrong += !check(MemFlags::None, MemFlags::Threadgroup, 1);
  wrong += !check(MemFlags::Device, MemFlags::Threadgroup, 1);
  wrong += !check(MemFlags::None, MemFlags::None, 1);
  // only stores shared by both paths qualify for a barrier before the branch.
  wrong += !check(MemFlags::None, MemFlags::Threadgroup, 0, true);
  for (auto &[name, barriers, body] : fenced)
    wrong += !check_fences(name, barriers, body);
  std::printf("%u of %zu wrong\n", wrong, 6 + std::size(fenced));
  return wrong != 0;
}
