#pragma once
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"

/**
 * Drops the fence after a store to a texture the shader never reads when no later store of the same thread can name the
 * same texel. The converter fences every store to a texture that one thread stores to more than once
 * (UnorderedAccessViewInfo::stores_again), but most such threads store to texels of their own, as a downsampler does,
 * and a fence waits for the store before it: on an M5 Max, a pass of 16 stores a thread took 26.7 ms with a fence after
 * each and 1.4 ms without.
 *
 * Two stores of one value through one view need none either: a loop that clears a list of texels, which can name one
 * twice, has no fence.
 *
 * In a vertex, object or mesh function a long loop of fenced stores hangs the GPU (docs/workarounds.md). There one
 * fence behind the outermost loop takes the place of those in it. It keeps the order of a store in the loop and one
 * after it. Two stores to a texel within one loop keep none.
 *
 * Only a fence marked StoreFenceMetadata is touched (AIRBuilder::CreateWrite): the others are for a read. A ray tracing
 * shader keeps them all, as the shaders that run on its thread after it are not in its module. `Drop` false leaves
 * every fence. The marks are removed.
 */

namespace llvm::air {
constexpr const char *StoreFenceMetadata = "mullion.store_fence";

// marks a loop, by its branch back, each turn of which is another shader invocation: Direct3D does not order their
// stores
void MarkInvocationLoop(CondBrInst *Back);

class DropTextureFencesPass : public PassInfoMixin<DropTextureFencesPass> {
public:
  explicit DropTextureFencesPass(bool Drop = true) : Drop(Drop) {}
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);

private:
  bool Drop;
};
} // namespace llvm::air
