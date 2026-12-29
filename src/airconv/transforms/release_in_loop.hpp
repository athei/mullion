#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Keeps the release of a lock in the loop that takes it:
 *
 *   for (;;) {
 *     InterlockedCompareExchange(lock[i], 0, 1, old);
 *     if (old == 0) {
 *       ...
 *       lock[i] = 0;
 *       break;
 *     }
 *   }
 *
 * Metal runs a block that only leads out of a loop once every thread of the SIMD-group has left the loop. The threads
 * that wait for the lock never do, as the one that has it does not get to the release. The pass gives the block a way
 * back into the loop behind the release, which no thread takes. One that has discarded its pixel is not always known as
 * a helper, so the pass keeps track of that in a shader with a discard. Such a thread does not take the lock either: the
 * converter leaves out its release, but not a 32-bit compare-exchange of a buffer.
 *
 * It does so where the result of an atomic, a coherent load or a load of groupshared memory in the loop decides the
 * branch out of it, and a block behind that branch writes to the same buffer, texture or groupshared variable, before
 * anything that needs the threads still in the loop, such as a barrier. An add or subtract of anything but 0 is no such
 * atomic: a shader takes a slot of a list with one, and counts it back where the list is full.
 *
 * A write behind another loop counts only if
 * - the number of turns of that loop is known before it: any other loop can wait for the threads that are still in the
 *   first one, so a lock that is held while the thread takes a second one or waits is not released in its loop
 * - every thread that has the lock comes to the write
 * - the write is known to go to the lock's own address or texel. For a typed buffer that is taken with an atomic and
 *   released with a store it never is, as the converter makes the two positions from different fields of the descriptor
 *
 * If it does not count, another write to the lock's resource before that loop still gets a way back, before the loop.
 * Vertex, object and mesh functions are not covered, nor is a release behind a discard that comes after the loop.
 */
class ReleaseInLoopPass : public PassInfoMixin<ReleaseInLoopPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
