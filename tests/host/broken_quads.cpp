// contract: SampleBrokenQuadsPass asks for the quad only in front of a sample at an input that not every lane of a quad
// may reach (sample_broken_quads.hpp): behind a return, in a branch or in a loop. the branches with which the converter
// chooses between Metal's implicit LOD and gradients keep a quad together, as a branch on a constant buffer does, and a
// check behind them gives the right picture at a cost, so this is looked for in the function and not on a GPU, where
// d3d12_broken_quads has the pictures. each case is the body of a pixel shader, whose call of @sample is replaced by a
// sample of the converter's
#include "air_typed.hpp"
#include "nt/air_builder.hpp"
#include "transforms/sample_broken_quads.hpp"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/SourceMgr.h"
#include <cstdio>
#include <string>

using namespace llvm;

struct Case {
  const char *name;
  unsigned asks; // for the quad, each with a sample that takes gradients
  const char *body;
  bool cleans = false; // a NaN of the gradients is read as 0
};

static const char head[] = R"(
declare <4 x float> @sample(<2 x float>)
declare i1 @air.quad_all(i1) #0
declare i1 @air.quad_any(i1) #0
define <4 x float> @main(ptr addrspace(1) %image, ptr addrspace(2) %sampler, ptr addrspace(2) %constants,
                         <2 x float> %uv, i32 %lane, i1 %leaves) {
entry:
)";

static const Case cases[] = {
    {"no branch", 0, R"(
  br label %next
next:
  %value = call <4 x float> @sample(<2 x float> %uv)
  ret <4 x float> %value)"},
    {"arms of nested branches of the quad", 0, R"(
  %first = call i1 @air.quad_all(i1 %leaves)
  br i1 %first, label %implicit, label %other
implicit:
  %one = call <4 x float> @sample(<2 x float> %uv)
  br label %join
other:
  %second = call i1 @air.quad_any(i1 %leaves)
  br i1 %second, label %fits, label %join
fits:
  %two = call <4 x float> @sample(<2 x float> %uv)
  br label %join
join:
  %value = phi <4 x float> [ %one, %implicit ], [ zeroinitializer, %other ], [ %two, %fits ]
  ret <4 x float> %value)"},
    {"branch on a constant", 0, R"(
  %constant = load i32, ptr addrspace(2) %constants
  %taken = icmp eq i32 %constant, 0
  br i1 %taken, label %sampled, label %join
sampled:
  %one = call <4 x float> @sample(<2 x float> %uv)
  br label %join
join:
  %value = phi <4 x float> [ zeroinitializer, %entry ], [ %one, %sampled ]
  ret <4 x float> %value)"},
    {"lanes that met again", 0, R"(
  br i1 %leaves, label %left, label %join
left:
  br label %join
join:
  %first = call i1 @air.quad_all(i1 %leaves)
  br i1 %first, label %implicit, label %end
implicit:
  %one = call <4 x float> @sample(<2 x float> %uv)
  br label %end
end:
  %value = phi <4 x float> [ zeroinitializer, %join ], [ %one, %implicit ]
  ret <4 x float> %value)"},
    {"behind a return", 1, R"(
  br i1 %leaves, label %return, label %next
return:
  ret <4 x float> zeroinitializer
next:
  %value = call <4 x float> @sample(<2 x float> %uv)
  ret <4 x float> %value)"},
    {"arm of the quad's branch behind a return", 1, R"(
  br i1 %leaves, label %return, label %next
return:
  ret <4 x float> zeroinitializer
next:
  %first = call i1 @air.quad_all(i1 %leaves)
  br i1 %first, label %implicit, label %return
implicit:
  %value = call <4 x float> @sample(<2 x float> %uv)
  ret <4 x float> %value)"},
    {"in a loop", 1, R"(
  br label %loop
loop:
  %turn = phi i32 [ 0, %entry ], [ %more, %loop ]
  %value = call <4 x float> @sample(<2 x float> %uv)
  %more = add i32 %turn, 1
  %goes = icmp ult i32 %more, %lane
  br i1 %goes, label %loop, label %end
end:
  ret <4 x float> %value)"},
    {"input with a NaN read as 0, by its bits", 1, R"(
  br i1 %leaves, label %return, label %next
return:
  ret <4 x float> zeroinitializer
next:
  %bits = bitcast <2 x float> %uv to <2 x i32>
  %magnitude = and <2 x i32> %bits, splat (i32 2147483647)
  %nan = icmp ugt <2 x i32> %magnitude, splat (i32 2139095040)
  %clean = select <2 x i1> %nan, <2 x float> zeroinitializer, <2 x float> %uv
  %value = call <4 x float> @sample(<2 x float> %clean)
  ret <4 x float> %value)", true},
    {"input with a NaN read as 0, by its magnitude", 1, R"(
  br i1 %leaves, label %return, label %next
return:
  ret <4 x float> zeroinitializer
next:
  %magnitude = call <2 x float> @llvm.fabs.v2f32(<2 x float> %uv)
  %bits = bitcast <2 x float> %magnitude to <2 x i32>
  %nan = icmp ugt <2 x i32> %bits, splat (i32 2139095040)
  %clean = select <2 x i1> %nan, <2 x float> zeroinitializer, <2 x float> %uv
  %value = call <4 x float> @sample(<2 x float> %clean)
  ret <4 x float> %value)", true},
    // as DXBC's movc makes one: computed, so it keeps the implicit LOD
    {"bits of the input or 0", 0, R"(
  br i1 %leaves, label %return, label %next
return:
  ret <4 x float> zeroinitializer
next:
  %bits = bitcast <2 x float> %uv to <2 x i32>
  %far = icmp ugt i32 %lane, 5
  %chosen = select i1 %far, <2 x i32> zeroinitializer, <2 x i32> %bits
  %address = bitcast <2 x i32> %chosen to <2 x float>
  %value = call <4 x float> @sample(<2 x float> %address)
  ret <4 x float> %value)"},
};

static void
run(Function &shader) {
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
  air::SampleBrokenQuadsPass().run(shader, functions);
}

static bool
check(const Case &c) {
  LLVMContext context;
  mullion::air::typed::Scope typed(context);
  SMDiagnostic error;
  auto module = parseAssemblyString(
      std::string(head) + c.body + "\n}\nattributes #0 = { convergent nounwind memory(none) }\n", error, context
  );
  if (!module) {
    error.print(c.name, errs());
    return false;
  }
  auto &shader = *module->getFunction("main");
  auto *marker = module->getFunction("sample");
  for (auto *user : make_early_inc_range(marker->users())) {
    auto *call = cast<CallInst>(user);
    IRBuilder<> builder(call);
    air::AIRBuilder air(builder, errs());
    const int32_t offset[3] = {};
    air::Texture texture{air::Texture::texture2d, air::Texture::sample_float, air::Texture::access_sample};
    auto value = air.CreateSample(texture, shader.getArg(0), shader.getArg(1), call->getArgOperand(0), nullptr, offset);
    call->replaceAllUsesWith(value.first);
    call->eraseFromParent();
  }
  run(shader);
  unsigned asks = 0, gradients = 0, cleaned = 0;
  for (auto &I : instructions(shader)) {
    auto *call = dyn_cast<CallInst>(&I);
    auto name = call && call->getCalledFunction() ? call->getCalledFunction()->getName() : StringRef();
    asks += name == "air.quad_active_threads_mask";
    if (name.starts_with("air.sample_texture_2d_grad.")) {
      gradients++;
      cleaned += isa<SelectInst>(call->getArgOperand(3)) && isa<SelectInst>(call->getArgOperand(4));
    }
  }
  bool right = !verifyFunction(shader, &errs()) && asks == c.asks && gradients == c.asks &&
               cleaned == (c.cleans ? gradients : 0);
  if (!right)
    printf(
        "wrong: %s: asks for the quad %u times, want %u, %u samples with gradients, %u without a NaN\n", c.name, asks,
        c.asks, gradients, cleaned
    );
  return right;
}

int
main() {
  unsigned wrong = 0;
  for (auto &c : cases)
    wrong += !check(c);
  printf("%u of %zu cases wrong\n", wrong, std::size(cases));
  return wrong != 0;
}
