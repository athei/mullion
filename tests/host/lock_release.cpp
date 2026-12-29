// contract: ReleaseInLoopPass gives the block behind a loop a way back into it only where the block writes to the memory
// of the attempt that decides the way out (release_in_loop.hpp). every other loop keeps its code: a way back too many
// gives the right results too, so this is checked in the function and not on a GPU, where d3d12_lock_release has the
// locks. each case is a kernel with one loop, whose buffers' addresses are read from the descriptors at 0 and 8, and
// each shape a function of its own with the first two. behind a loop that has no limit of turns is the rest of the
// shader, where a way back can only be before what needs all threads
#include "transforms/release_in_loop.hpp"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdio>
#include <string>

using namespace llvm;

struct Case {
  const char *name;
  bool wanted; // a way back
  // the instructions before the loop, those that make %leaves in it, and those behind it
  const char *addresses, *attempt, *release;
};

struct Shape {
  const char *name;
  unsigned ways;
  // what the first way back has to be behind, and ahead of
  const char *behind, *ahead;
  const char *stage, *body;
  // what the first way back asks as well
  const char *asks = nullptr;
  // what the pass does not leave in the function
  const char *lacks = nullptr;
};

static const char declarations[] = R"(
@taken = internal addrspace(3) global i32 undef
@count = internal addrspace(3) global i32 undef
declare i32 @air.atomic.global.add.u.i32(ptr addrspace(1), i32, i32, i32, i1)
declare <4 x i32> @air.atomic_fetch_add_explicit_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare void @air.fence_texture_2d(ptr addrspace(1), i32)
declare i32 @air.atomic.global.load.i32(ptr addrspace(1), i32, i32, i1)
declare <4 x i32> @air.atomic_exchange_explicit_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare void @air.atomic_store_explicit_texture_2d.u.v4i32(ptr addrspace(1), <4 x i32>, <2 x i32>, i32, i32)
declare void @air.wg.barrier(i32, i32) convergent
declare i64 @air.simd_active_threads_mask.i64() convergent
declare i1 @air.simd_any(i1) convergent
declare i1 @air.simd_is_first() convergent
declare i32 @air.atomic.global.or.u.i32(ptr addrspace(1), i32, i32, i32, i1)
declare void @air.discard_fragment()
declare void @air.write_texture_buffer_1d.u.v4i32(ptr addrspace(1), i32, <4 x i32>, i32)
)";

// the converter's writes to a typed buffer, which have a body. the pass gets the module's first function
static const char converters[] = R"(
define internal void @mullion.raw_texel_write(i64 %view, i32 %at, i32 %components, <4 x i32> %value) {
  %address = inttoptr i64 %view to ptr addrspace(1)
  store i32 0, ptr addrspace(1) %address
  ret void
}
define internal void @mullion.sparse_texel_write.i32(i64 %base, i32 %format, i32 %at, <4 x i32> %value) {
  %address = inttoptr i64 %base to ptr addrspace(1)
  store i32 0, ptr addrspace(1) %address
  ret void
}
)";

static std::string
kernel(const Case &c) {
  return std::string(declarations) + R"(
define void @kernel(ptr addrspace(2) %first, i1 %short, i1 %other.short) {
entry:
  %second = getelementptr i8, ptr addrspace(2) %first, i64 8
)" + c.addresses + R"(
  br label %loop
loop:
  %turn = phi i32 [ 0, %entry ], [ %next, %wait ]
)" + c.attempt + R"(
  br i1 %leaves, label %behind, label %wait
wait:
  %next = add i32 %turn, 1
  %over = icmp eq i32 %next, 1000
  br i1 %over, label %end, label %loop
behind:
)" + c.release + R"(
  br label %end
end:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @kernel}
!1 = !{}
)" + converters;
}

static std::string
text(const Module &module) {
  std::string out;
  raw_string_ostream(out) << module;
  return out;
}

static std::string
function(const Shape &shape) {
  return std::string(declarations) + R"(
define void @f(ptr addrspace(2) %first, i32 %n) {
entry:
  %at = getelementptr i8, ptr addrspace(2) %first, i64 8
  %lock = load ptr addrspace(1), ptr addrspace(2) %first, !invariant.load !1
  %other = load ptr addrspace(1), ptr addrspace(2) %at, !invariant.load !1
  %second = getelementptr i32, ptr addrspace(1) %lock, i32 1
)" + shape.body + "\n}\n!air." + shape.stage + " = !{!0}\n!0 = !{ptr @f}\n!1 = !{}\n" + converters;
}

// a turn of a loop that takes the lock, with a limit of turns (limited) or without (endless)
#define TAKE                                                                                                           \
  "  %x = cmpxchg ptr addrspace(1) %lock, i32 0, i32 1 monotonic monotonic\n"                                          \
  "  %ok = extractvalue { i32, i1 } %x, 1\n"
#define ENDLESS "  br label %loop\nloop:\n" TAKE "  br i1 %ok, label %held, label %loop\nheld:\n"
#define LIMITED                                                                                                        \
  "  br label %loop\nloop:\n  %t = phi i32 [ 0, %entry ], [ %u, %wait ]\n" TAKE                                       \
  "  br i1 %ok, label %held, label %wait\nwait:\n  %u = add i32 %t, 1\n  %over = icmp eq i32 %u, 1000\n"              \
  "  br i1 %over, label %end, label %loop\nheld:\n"
#define RELEASE "store i32 0, ptr addrspace(1) %lock"
#define SYNC "call void @air.wg.barrier(i32 2, i32 1)"
#define FREE "  " RELEASE "\n"
#define BARRIER "  " SYNC "\n"
#define SECOND                                                                                                         \
  "  br label %again\nagain:\n  %y = cmpxchg ptr addrspace(1) %second, i32 0, i32 1 monotonic monotonic\n"            \
  "  %fine = extractvalue { i32, i1 } %y, 1\n  br i1 %fine, label %two, label %again\ntwo:\n"                         \
  "  store i32 0, ptr addrspace(1) %second\n  ret void\n"

// the words of the typed buffers' descriptors that hold an address as a number: the first and the last of four
#define WORD(name, offset)                                                                                             \
  "  %" name ".at = getelementptr i8, ptr addrspace(2) %first, i64 " offset "\n"                                       \
  "  %" name " = load i64, ptr addrspace(2) %" name ".at\n"
#define WORDS WORD("raw", "0") WORD("sparse", "24") WORD("next.raw", "32") WORD("next.sparse", "56")
#define RAW(view)                                                                                                      \
  "  call void @mullion.raw_texel_write(i64 " view ", i32 0, i32 1, <4 x i32> zeroinitializer)\n"
#define SPARSE(base)                                                                                                   \
  "  call void @mullion.sparse_texel_write.i32(i64 " base ", i32 53, i32 0, <4 x i32> zeroinitializer)\n"
#define WAYS(handle, view, base, behind)                                                                               \
  "  switch i32 %n, label %typed [ i32 1, label %of.view\n i32 2, label %reserved ]\nof.view:\n" RAW(view)             \
  "  br label " behind "\nreserved:\n" SPARSE(base) "  br label " behind "\ntyped:\n"                                  \
  "  call void @air.write_texture_buffer_1d.u.v4i32(ptr addrspace(1) " handle ", i32 0, <4 x i32> zeroinitializer,\n"  \
  "       i32 3)\n  br label " behind "\n"
#define TYPED(handle, view, base)                                                                                      \
  "  %next.at = getelementptr i8, ptr addrspace(2) %first, i64 32\n"                                                   \
  "  %next.lock = load ptr addrspace(1), ptr addrspace(2) %next.at, !invariant.load !1\n" LIMITED WORDS                \
  WAYS(handle, view, base, "%done") "done:\n  br label %end\nend:\n  ret void"

// a lock in the texel (1, 1), its handle read from the descriptor in each turn, and a store to the texel (x, 1)
#define TEXEL(handle, x)                                                                                               \
  "  call void @air.atomic_store_explicit_texture_2d.u.v4i32(ptr addrspace(1) " handle ", <4 x i32> zeroinitializer,\n" \
  "       <2 x i32> <i32 " x ", i32 1>, i32 0, i32 3)\n"
#define FREE_TEXEL(x) "  %again = load ptr addrspace(1), ptr addrspace(2) %first\n" TEXEL("%again", x)
#define TEXTURE                                                                                                        \
  "  br label %loop\nloop:\n  %image = load ptr addrspace(1), ptr addrspace(2) %first\n"                               \
  "  %x = call <4 x i32> @air.atomic_exchange_explicit_texture_2d.u.v4i32(ptr addrspace(1) %image,\n"                  \
  "       <2 x i32> <i32 1, i32 1>, <4 x i32> splat (i32 1), i32 0, i32 3)\n"                                          \
  "  %now = extractelement <4 x i32> %x, i32 0\n  %ok = icmp eq i32 %now, 0\n"                                         \
  "  br i1 %ok, label %held, label %loop\nheld:\n"
// loops that end at `done`: one that waits for the other threads, and one that writes to another buffer
#define WAIT WAIT_FOR("%other")
#define WAIT_FOR(count)                                                                                                \
  "  br label %wait.all\nwait.all:\n"                                                                                  \
  "  %seen = call i32 @air.atomic.global.load.i32(ptr addrspace(1) " count ", i32 0, i32 2, i1 true)\n"                \
  "  %all = icmp eq i32 %seen, 64\n  br i1 %all, label %done, label %wait.all\ndone:\n"
#define WORK                                                                                                           \
  "  br label %work\nwork:\n  %i = phi i32 [ 0, %held ], [ %j, %work ]\n"                                             \
  "  %p = getelementptr i32, ptr addrspace(1) %other, i32 %i\n  store i32 7, ptr addrspace(1) %p\n"                   \
  "  %j = add i32 %i, 1\n  %more = icmp ult i32 %j, %n\n  br i1 %more, label %work, label %done\ndone:\n"

// the converter's lock of a 64-bit atomic (locked in dxil_converter.cpp) on the word %other, in a pixel shader that can
// discard before it. entered from the block `from`. each thread that waits tries once a round, and then the first of
// them alone until it has the lock. a thread that has discarded takes no part, and %old is for it what a
// compare-exchange compares with
#define DISCARD                                                                                                        \
  "  %some = icmp eq i32 %n, 0\n  br i1 %some, label %drop, label %start\ndrop:\n"                                    \
  "  call void @air.discard_fragment()\n  br label %start\nstart:\n"                                                  \
  "  %live = phi i1 [ true, %entry ], [ false, %drop ]\n"
#define TRY(name, last)                                                                                                \
  "  %" name ".even = and i32 " last ", -2\n  %" name ".odd = or i32 " last ", 1\n"                                   \
  "  %" name ".x = cmpxchg ptr addrspace(1) %lock, i32 %" name ".even, i32 %" name ".odd monotonic monotonic\n"       \
  "  %" name ".seen = extractvalue { i32, i1 } %" name ".x, 0\n"                                                      \
  "  %" name ".ok = extractvalue { i32, i1 } %" name ".x, 1\n"
#define STEP(name)                                                                                                     \
  "  %" name ".word = call i32 @air.atomic.global.or.u.i32(ptr addrspace(1) %other, i32 0, i32 0, i32 2, i1 true)\n"  \
  "  store i32 1, ptr addrspace(1) %other\n"                                                                          \
  "  %" name ".free = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %lock, i32 1, i32 0, i32 2, i1 true)\n"
#define ATOMIC64(from)                                                                                                 \
  "  br label %atomic64\natomic64:\n  %pending = phi i1 [ %live, " from " ], [ %left, %round.end ]\n"                 \
  "  %old = phi i32 [ 0, " from " ], [ %got.end, %round.end ]\n"                                                      \
  "  %last = phi i32 [ 0, " from " ], [ %last.next, %round.end ]\n"                                                   \
  "  %tries = phi i32 [ 0, " from " ], [ %tries.end, %round.end ]\n"                                                  \
  "  %any = call i1 @air.simd_any(i1 %pending)\n  br i1 %any, label %attempt, label %done\n"                          \
  "attempt:\n  br i1 %pending, label %try, label %next\n"                                                             \
  "try:\n" TRY("one", "%last") "  %failed = add i32 %tries, %one.seen\n  br i1 %one.ok, label %held, label %next\n"   \
  "held:\n" STEP("one") "  br label %next\n"                                                                          \
  "next:\n  %waits = phi i1 [ false, %attempt ], [ true, %try ], [ false, %held ]\n"                                  \
  "  %got = phi i32 [ %old, %attempt ], [ %old, %try ], [ %one.word, %held ]\n"                                       \
  "  %last.next = phi i32 [ %last, %attempt ], [ %one.seen, %try ], [ %last, %held ]\n"                               \
  "  %tries.next = phi i32 [ %tries, %attempt ], [ %failed, %try ], [ %tries, %held ]\n"                              \
  "  br i1 %waits, label %chosen, label %round.end\n"                                                                 \
  "chosen:\n  %is.first = call i1 @air.simd_is_first()\n  br i1 %is.first, label %spin, label %round.end\n"           \
  "spin:\n  %spin.last = phi i32 [ %last.next, %chosen ], [ %two.seen, %spin.retry ]\n"                               \
  "  %spin.tries = phi i32 [ %tries.next, %chosen ], [ %spin.failed, %spin.retry ]\n" TRY("two", "%spin.last")        \
  "  br i1 %two.ok, label %spin.held, label %spin.retry\n"                                                            \
  "spin.retry:\n  %spin.failed = add i32 %spin.tries, %two.seen\n  %over = icmp ugt i32 %spin.failed, 32767\n"        \
  "  br i1 %over, label %round.end, label %spin\n"                                                                    \
  "spin.held:\n" STEP("two") "  br label %round.end\n"                                                                \
  "round.end:\n"                                                                                                      \
  "  %still = phi i1 [ false, %next ], [ true, %chosen ], [ false, %spin.retry ], [ false, %spin.held ]\n"            \
  "  %got.end = phi i32 [ %got, %next ], [ %got, %chosen ], [ 0, %spin.retry ], [ %two.word, %spin.held ]\n"          \
  "  %tries.end = phi i32 [ %tries.next, %next ], [ %tries.next, %chosen ], [ %spin.failed, %spin.retry ],\n"         \
  "       [ %spin.tries, %spin.held ]\n"                                                                              \
  "  %in.time = icmp ult i32 %tries.end, 32768\n  %left = and i1 %still, %in.time\n  br label %atomic64\ndone:\n"

static const Shape shapes[] = {
    {"no limit of turns, a barrier and another write behind the loop", 1, RELEASE, SYNC, "kernel",
     ENDLESS FREE BARRIER "  store i32 7, ptr addrspace(1) %second\n  ret void"},
    {"no limit of turns, a loop that writes to the buffer behind the loop", 1, RELEASE, "fill:", "kernel",
     ENDLESS FREE R"(
  br label %fill
fill:
  %i = phi i32 [ 0, %held ], [ %j, %fill ]
  %p = getelementptr i32, ptr addrspace(1) %lock, i32 %i
  store i32 7, ptr addrspace(1) %p
  %j = add i32 %i, 1
  %more = icmp ult i32 %j, %n
  br i1 %more, label %fill, label %end
end:
  ret void)"},
    {"two locks without a limit of turns", 2, RELEASE, "again:", "kernel", ENDLESS FREE SECOND},
    {"two locks without a limit of turns, a barrier between them", 2, RELEASE, SYNC, "kernel",
     ENDLESS FREE BARRIER SECOND},
    {"a barrier between taking and releasing", 0, nullptr, nullptr, "kernel", ENDLESS BARRIER FREE "  ret void"},
    {"a release on one way, a barrier on the other", 1, RELEASE, nullptr, "kernel", ENDLESS R"(
  %some = icmp eq i32 %n, 0
  br i1 %some, label %free, label %sync
free:
  store i32 0, ptr addrspace(1) %lock
  br label %end
sync:
  call void @air.wg.barrier(i32 2, i32 1)
  store i32 0, ptr addrspace(1) %lock
  br label %end
end:
  ret void)"},
    {"a loop between another write to the buffer and the release", 1, "done:", nullptr, "kernel", ENDLESS R"(
  store i32 5, ptr addrspace(1) %second
  br label %work
work:
  %i = phi i32 [ 0, %held ], [ %j, %work ]
  %p = getelementptr i32, ptr addrspace(1) %other, i32 %i
  store i32 7, ptr addrspace(1) %p
  %j = add i32 %i, 1
  %more = icmp ult i32 %j, %n
  br i1 %more, label %work, label %done
done:
  store i32 0, ptr addrspace(1) %lock
  ret void)"},
    {"a release on one way of two", 1, RELEASE, nullptr, "kernel", LIMITED R"(
  %some = icmp eq i32 %n, 0
  br i1 %some, label %free, label %end
free:
  store i32 0, ptr addrspace(1) %lock
  br label %end
end:
  ret void)"},
    {"a release on both ways", 1, nullptr, nullptr, "kernel", LIMITED R"(
  %some = icmp eq i32 %n, 0
  br i1 %some, label %free, label %count
free:
  store i32 0, ptr addrspace(1) %lock
  br label %end
count:
  store i32 0, ptr addrspace(1) %lock
  store i32 5, ptr addrspace(1) %other
  br label %end
end:
  %r = phi i32 [ 0, %wait ], [ 1, %free ], [ 2, %count ]
  store i32 %r, ptr addrspace(1) %other
  ret void)"},
    {"a lock in each turn of a loop, with a value carried out", 1, RELEASE, nullptr, "kernel", R"(
  br label %outer
outer:
  %k = phi i32 [ 0, %entry ], [ %l, %next ]
  %s = phi i32 [ 0, %entry ], [ %v, %next ]
  br label %loop
loop:
  %t = phi i32 [ 0, %outer ], [ %u, %wait ]
)" TAKE R"(
  br i1 %ok, label %held, label %wait
wait:
  %u = add i32 %t, 1
  %over = icmp eq i32 %u, 1000
  br i1 %over, label %next, label %loop
held:
  %c = load i32, ptr addrspace(1) %other
  store i32 0, ptr addrspace(1) %lock
  br label %next
next:
  %v = phi i32 [ %s, %wait ], [ %c, %held ]
  %l = add i32 %k, 1
  %done = icmp eq i32 %l, 4
  br i1 %done, label %end, label %outer
end:
  store i32 %v, ptr addrspace(1) %other
  ret void)"},
    {"two locks tried in one loop", 2, nullptr, nullptr, "kernel", R"(
  br label %loop
loop:
  %t = phi i32 [ 0, %entry ], [ %u, %wait ]
)" TAKE R"(
  br i1 %ok, label %held, label %try
try:
  %y = cmpxchg ptr addrspace(1) %second, i32 0, i32 1 monotonic monotonic
  %fine = extractvalue { i32, i1 } %y, 1
  br i1 %fine, label %two, label %wait
wait:
  %u = add i32 %t, 1
  %over = icmp eq i32 %u, 1000
  br i1 %over, label %end, label %loop
held:
  store i32 0, ptr addrspace(1) %lock
  br label %end
two:
  store i32 0, ptr addrspace(1) %second
  br label %end
end:
  ret void)"},
    {"a value stored beside the key that was inserted", 1, nullptr, nullptr, "kernel",
     LIMITED "  store i32 5, ptr addrspace(1) %second\n  br label %end\nend:\n  ret void"},
    {"a texture, the fence of the store behind it", 1, "call void @air.fence_texture_2d", nullptr, "kernel", R"(
  br label %loop
loop:
  %x = call <4 x i32> @air.atomic_fetch_add_explicit_texture_2d.u.v4i32(ptr addrspace(1) %lock, <2 x i32> <i32 1, i32 1>,
       <4 x i32> zeroinitializer, i32 0, i32 3)
  %now = extractelement <4 x i32> %x, i32 0
  %ok = icmp eq i32 %now, %n
  br i1 %ok, label %held, label %loop
held:
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %lock, <2 x i32> <i32 1, i32 1>, <4 x i32> splat (i32 9), i32 0,
       i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %lock, i32 1)
  ret void)"},
    {"an add to a texel at 0", 0, nullptr, nullptr, "kernel", R"(
  br label %loop
loop:
  %x = call <4 x i32> @air.atomic_fetch_add_explicit_texture_2d.u.v4i32(ptr addrspace(1) %lock, <2 x i32> zeroinitializer,
       <4 x i32> splat (i32 1), i32 0, i32 3)
  %now = extractelement <4 x i32> %x, i32 0
  %ok = icmp eq i32 %now, %n
  br i1 %ok, label %held, label %loop
held:
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %lock, <2 x i32> zeroinitializer, <4 x i32> splat (i32 9), i32 0,
       i32 3)
  ret void)"},
    {"the branch of CountExchangesPass before the release", 1, RELEASE, nullptr, "fragment", LIMITED R"(
  %active = call i64 @air.simd_active_threads_mask.i64()
  %none = icmp eq i64 %active, 0
  br i1 %none, label %never, label %free
never:
  %w = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %lock, i32 0, i32 0, i32 2, i1 true)
  br label %free
free:
  store i32 0, ptr addrspace(1) %lock
  br label %end
end:
  ret void)"},
    {"a discard before the loop", 1, RELEASE, nullptr, "fragment", R"(
  %some = icmp eq i32 %n, 0
  br i1 %some, label %drop, label %loop
drop:
  call void @air.discard_fragment()
  br label %loop
loop:
)" TAKE "  br i1 %ok, label %held, label %loop\nheld:\n" FREE "  ret void",
     "xor i1 ", "%lock, i32 0, i32 1 monotonic"},
    {"a discard before a loop that releases nothing", 0, nullptr, nullptr, "fragment", R"(
  %some = icmp eq i32 %n, 0
  br i1 %some, label %drop, label %loop
drop:
  call void @air.discard_fragment()
  br label %loop
loop:
)" TAKE "  br i1 %ok, label %held, label %loop\nheld:\n  store i32 0, ptr addrspace(1) %other\n  ret void"},
    {"a discard between the loop and the release", 0, nullptr, nullptr, "fragment",
     ENDLESS "  call void @air.discard_fragment()\n" FREE "  ret void"},
    // one thread of a SIMD group is in the loop behind simd_is_first, so none waits there for another of its group
    {"the lock of a 64-bit atomic behind a discard", 0, nullptr, nullptr, "fragment",
     DISCARD ATOMIC64("%start") "  ret void"},
    // a thread that has discarded leaves the loop with the value compared with, and has to get past the way back
    {"a lock taken with a 64-bit compare-exchange behind a discard", 1, "store i32 0, ptr addrspace(1) %other", nullptr,
     "fragment",
     DISCARD "  br label %user\nuser:\n" ATOMIC64("%user")
             "  %free = icmp eq i32 %old, 0\n  br i1 %free, label %mine, label %user\nmine:\n"
             "  store i32 0, ptr addrspace(1) %other\n  ret void",
     "xor i1 "},
    {"a typed buffer, the release one of three writes", 1, "done:", nullptr, "kernel", TYPED("%lock", "%raw", "%sparse")},
    {"a write to the typed buffer of the next descriptor", 0, nullptr, nullptr, "kernel",
     TYPED("%next.lock", "%next.raw", "%next.sparse")},
    {"a raw view's write alone", 1, "@mullion.raw_texel_write", nullptr, "kernel",
     LIMITED WORDS RAW("%raw") "  br label %end\nend:\n  ret void"},
    {"a reserved buffer's write alone", 1, "@mullion.sparse_texel_write.i32", nullptr, "kernel",
     LIMITED WORDS SPARSE("%sparse") "  br label %end\nend:\n  ret void"},
    {"a raw view's write to the next descriptor alone", 0, nullptr, nullptr, "kernel",
     LIMITED WORDS RAW("%next.raw") "  br label %end\nend:\n  ret void"},
    {"a reserved buffer's write to the next descriptor alone", 0, nullptr, nullptr, "kernel",
     LIMITED WORDS SPARSE("%next.sparse") "  br label %end\nend:\n  ret void"},
    {"a texture, the handle read again: a loop that waits between the release and another write", 1,
     "call void @air.atomic_store_explicit_texture_2d", "wait.all:", "kernel",
     TEXTURE FREE_TEXEL("1") WAIT TEXEL("%again", "2") "  ret void"},
    {"a texture: another texel, a loop, the release", 1, "done:", nullptr, "kernel",
     TEXTURE FREE_TEXEL("2") WORK TEXEL("%again", "1") "  ret void"},
    {"a texture: another texel, a loop that waits, a third texel", 1,
     "call void @air.atomic_store_explicit_texture_2d", "wait.all:", "kernel",
     TEXTURE FREE_TEXEL("2") WAIT TEXEL("%again", "3") "  ret void"},
    {"a texture: a loop that waits, another texel", 0, nullptr, nullptr, "kernel",
     TEXTURE "  %again = load ptr addrspace(1), ptr addrspace(2) %first\n" WAIT TEXEL("%again", "2") "  ret void"},
    {"a word beside the lock, a loop that waits, another word", 1, "store i32 5", "wait.all:", "kernel",
     ENDLESS "  store i32 5, ptr addrspace(1) %second\n" WAIT
             "  %third = getelementptr i32, ptr addrspace(1) %lock, i32 2\n"
             "  store i32 7, ptr addrspace(1) %third\n  ret void"},
    {"a word beside the lock, a loop, the release, a loop that waits, the release of the next turn", 1, "store i32 0",
     "wait.all:", "kernel",
     ENDLESS "  store i32 5, ptr addrspace(1) %second\n" WORK "  store i32 0, ptr addrspace(1) %lock\n"
             "  br label %wait.all\nwait.all:\n  %seen = load atomic i32, ptr addrspace(1) %other monotonic, align 4\n"
             "  %all = icmp eq i32 %seen, 64\n  br i1 %all, label %last, label %wait.all\nlast:\n"
             "  store i32 0, ptr addrspace(1) %lock\n  ret void"},
    {"a loop that waits on one way to the release", 1, "store i32 5", "wait.all:", "kernel",
     ENDLESS "  store i32 5, ptr addrspace(1) %second\n  %some = icmp eq i32 %n, 0\n"
             "  br i1 %some, label %go, label %past\ngo:\n" WAIT "  store i32 0, ptr addrspace(1) %lock\n"
             "  br label %past\npast:\n  ret void"},
    // the first counter is no lock, and its reset no release. the second wait has a way back of its own behind the reset
    {"a barrier of two counters: a wait for each, then the first is set back", 2, "ptr addrspace(1) %second, i32 1",
     "wait.all:", "kernel",
     "  %in = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %lock, i32 1, i32 0, i32 2, i1 true)\n"
     "  br label %loop\nloop:\n"
     "  %here = call i32 @air.atomic.global.load.i32(ptr addrspace(1) %lock, i32 0, i32 2, i1 true)\n"
     "  %ok = icmp eq i32 %here, 64\n  br i1 %ok, label %held, label %loop\nheld:\n"
     "  %out = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %second, i32 1, i32 0, i32 2, i1 true)\n"
     WAIT_FOR("%second") FREE "  ret void"},
    {"a lock held in a loop that waits", 0, nullptr, nullptr, "kernel", ENDLESS WAIT FREE "  ret void"},
    {"a lock held in a loop of work with a loop in it that waits", 0, nullptr, nullptr, "kernel", ENDLESS R"(
  br label %work
work:
  %i = phi i32 [ 0, %held ], [ %j, %worked ]
  br label %wait.all
wait.all:
  %seen = call i32 @air.atomic.global.load.i32(ptr addrspace(1) %other, i32 0, i32 2, i1 true)
  %all = icmp eq i32 %seen, 64
  br i1 %all, label %worked, label %wait.all
worked:
  %j = add i32 %i, 1
  %more = icmp ult i32 %j, %n
  br i1 %more, label %work, label %done
done:
)" FREE "  ret void"},
    // the converter's functions go to the block with the way back too, not to the end past it
    {"a typed buffer, the release on one way of two and a barrier on the other", 1,
     "<4 x i32> zeroinitializer)\n  br label %end.released\n", nullptr, "kernel",
     ENDLESS WORDS "  %some = icmp ugt i32 %n, 7\n  br i1 %some, label %go, label %sync\nsync:\n" BARRIER
     "  br label %end\ngo:\n" WAYS("%lock", "%raw", "%sparse", "%end") "end:\n  ret void"},
};

int
main() {
  const char *views = R"(
  %lock = load ptr addrspace(1), ptr addrspace(2) %first, !invariant.load !1
  %other = load ptr addrspace(1), ptr addrspace(2) %second, !invariant.load !1)";
  // null in place of an address outside of the view
  const char *checked = R"(
  %view = load ptr addrspace(1), ptr addrspace(2) %first, !invariant.load !1
  %other.view = load ptr addrspace(1), ptr addrspace(2) %second, !invariant.load !1
  %lock = select i1 %short, ptr addrspace(1) null, ptr addrspace(1) %view
  %other = select i1 %other.short, ptr addrspace(1) null, ptr addrspace(1) %other.view)";
  const char *numbers = R"(
  %number = load i64, ptr addrspace(2) %first, !invariant.load !1
  %other.number = load i64, ptr addrspace(2) %second, !invariant.load !1
  %lock = inttoptr i64 %number to ptr addrspace(1)
  %other = inttoptr i64 %other.number to ptr addrspace(1))";
  // two addresses in one vector, and one in the halves of another
  const char *lanes = R"(
  %numbers = load <2 x i64>, ptr addrspace(2) %first, !invariant.load !1
  %number = extractelement <2 x i64> %numbers, i32 0
  %other.number = extractelement <2 x i64> %numbers, i32 1
  %lock = inttoptr i64 %number to ptr addrspace(1)
  %other = inttoptr i64 %other.number to ptr addrspace(1))";
  const char *halves = R"(
  %words = load <2 x i32>, ptr addrspace(2) %first, !invariant.load !1
  %number = bitcast <2 x i32> %words to i64
  %again = load i64, ptr addrspace(2) %first, !invariant.load !1
  %lock = inttoptr i64 %number to ptr addrspace(1)
  %other = inttoptr i64 %again to ptr addrspace(1))";
  const char *exchange = R"(
  %was = cmpxchg ptr addrspace(1) %lock, i32 0, i32 1 monotonic monotonic
  %leaves = extractvalue { i32, i1 } %was, 1)";
  const char *shared_exchange = R"(
  %was = cmpxchg ptr addrspace(3) @taken, i32 0, i32 1 monotonic monotonic
  %leaves = extractvalue { i32, i1 } %was, 1)";
  const char *add = R"(
  %was = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %lock, i32 1, i32 0, i32 2, i1 true)
  %leaves = icmp ugt i32 %was, 8)";
  const char *add_nothing = R"(
  %was = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %lock, i32 0, i32 0, i32 2, i1 true)
  %leaves = icmp ugt i32 %was, 8)";
  const char *release = "store i32 0, ptr addrspace(1) %lock", *store = "store i32 0, ptr addrspace(1) %other";
  const Case cases[] = {
      {"a lock", true, views, exchange, release},
      {"a lock whose address can be null", true, checked, exchange, release},
      {"a lock whose address is a number", true, numbers, exchange, release},
      {"a groupshared lock", true, views, shared_exchange, "store i32 0, ptr addrspace(3) @taken"},
      {"a store to another buffer", false, views, exchange, store},
      {"a store to another buffer, addresses that can be null", false, checked, exchange, store},
      {"a store to another buffer, addresses that are numbers", false, numbers, exchange, store},
      {"a lock whose address is in a vector", true, lanes, exchange, release},
      // an address that is not followed to its descriptor counts as the lock's
      {"a store to the address in the vector's other lane", true, lanes, exchange, store},
      {"a lock whose address is made of two halves, released by the whole", true, halves, exchange, store},
      {"a store to another groupshared variable", false, views, shared_exchange, "store i32 0, ptr addrspace(3) @count"},
      {"an add", false, views, add, release},
      {"an add of 0", true, views, add_nothing, release},
      {"a loop that counts its turns", false, views, "%leaves = icmp eq i32 %turn, 8", release},
  };
  unsigned wrong = 0;
  auto check = [&](const char *name, const std::string &source, unsigned wanted, const char *behind, const char *ahead,
                   const char *asks, const char *lacks) {
    auto say = [&](const std::string &what) {
      printf("wrong: %s: %s\n", name, what.c_str());
      wrong++;
    };
    LLVMContext context;
    SMDiagnostic error;
    auto module = parseAssemblyString(source, error, context);
    if (!module) {
      say("does not parse, line " + std::to_string(error.getLineNo()) + ": " + error.getMessage().str());
      return;
    }
    const auto before = text(*module);
    auto mask = module->getFunction("air.simd_active_threads_mask.i64");
    const unsigned others = mask->getNumUses();

    LoopAnalysisManager loops;
    FunctionAnalysisManager functions;
    CGSCCAnalysisManager calls;
    ModuleAnalysisManager modules;
    PassBuilder passes;
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(calls);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, calls, modules);
    air::ReleaseInLoopPass().run(*find_if(*module, [](auto &F) { return !F.isDeclaration(); }), functions);

    std::string broken;
    raw_string_ostream out(broken);
    if (verifyModule(*module, &out))
      say("the function is broken: " + broken);
    const unsigned ways = mask->getNumUses() - others;
    const auto after = text(*module);
    if (ways != wanted)
      say(std::to_string(ways) + " ways back, not " + std::to_string(wanted));
    else if (!wanted && after != before)
      say("does not keep its code");
    // the blocks stay in their order
    const auto from = after.find(behind ? behind : "define"), to = ahead ? after.find(ahead, from) : after.size(),
               way = after.find("call i64 @air.simd_active_threads_mask.i64()", from);
    if (from == after.npos || to == after.npos)
      say("the function does not have what the way back is to be between");
    else if (ways && way > to)
      say("the way back is not between the release and what needs the others");
    else if (asks && after.find(asks, way) == after.npos)
      say("the way back does not let a thread leave that has discarded");
    if (lacks && after.find(lacks) != after.npos)
      say("a thread that has discarded takes the lock");
  };
  for (auto &c : cases)
    check(c.name, kernel(c), c.wanted, nullptr, nullptr, nullptr, nullptr);
  for (auto &shape : shapes)
    check(shape.name, function(shape), shape.ways, shape.behind, shape.ahead, shape.asks, shape.lacks);
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
