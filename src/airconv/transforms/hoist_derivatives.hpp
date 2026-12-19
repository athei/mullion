#pragma once
#include "llvm/IR/PassManager.h"

/**
 * Makes a pixel shader's derivatives of inputs and constants defined where not every lane of the quad runs, as D3D
 * defines them (D3D11.3 16.8.2, and vkd3d-proton's test_derivative_hoisting of Windows' drivers): Metal's derivative
 * reads the other lanes, and a lane that left before it, as by returning, gives it no value. a derivative of a value
 * the same in every lane, one read from constant memory, becomes 0; one of a value the entry block already has, such as
 * an input or what is computed from inputs alone, is taken in the entry block, where every lane runs. a derivative in a
 * block every lane reaches once stays where it is.
 */

namespace llvm::air {
class HoistDerivativesPass : public PassInfoMixin<HoistDerivativesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
