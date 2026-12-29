// which loops with an exchange on a buffer are known to end in a run that leaves its other writes out
// (transforms/waiting_loops.cpp). a run of a pixel whose other run writes does such an exchange too: it can go on until
// no other run comes between, but not until another run stores. a loop taken for one that ends hangs the GPU, so these
// are checked here alone. the arguments are converted shaders of d3d12_exchange_loops and d3d12_own_reads, whose first
// line has what is known of their loop: the converter's own forms of an address and of its bounds are in these
#include "transforms/waiting_loops.hpp"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

using namespace llvm;

static const struct {
  const char *name;
  bool ends;
  const char *body;
  bool coherent = false; // whether it ends unless EndsWithoutWrites counts globallycoherent textures that are only read
} cases[] = {
    {"an exchange with the word loaded in each turn", true, R"(
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %word
  %new = add i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 %new monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange with the word loaded through an address of its own", true, R"(
  br label %loop
loop:
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %held = load i32, ptr addrspace(1) %from
  %new = add i32 %held, 1
  %to = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %done = icmp eq i32 %old, %held
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange with the word loaded at the end of the turn before", true, R"(
  br label %loop
loop:
  %held = phi i32 [ 0, %entry ], [ %next, %again ]
  %new = add i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 %new monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %again
again:
  %next = load i32, ptr addrspace(1) %word
  br label %loop
out:
  ret void
)"},
    {"an exchange with the value that the one before returned", true, R"(
  %start = load i32, ptr addrspace(1) %word
  br label %loop
loop:
  %held = phi i32 [ %start, %entry ], [ %old, %loop ]
  %new = add i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 %new monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %done = icmp eq i32 %old, %held
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    // the converter's address and value for a view of one word or none, whose table the loop reads
    {"an exchange in a view with the word loaded in each turn", true, R"(
  br label %loop
loop:
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %none, i32 0, i32 %load
  %new = add i32 %held, 1
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %done = icmp eq i32 %old, %held
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view with the bounds checked twice", true, R"(
  br label %loop
loop:
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %none, i32 0, i32 %load
  %new = add i32 %held, 1
  %again = icmp ult i32 %bytes, 4
  %to = select i1 %again, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view whose address is made before the loop", true, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %word
  br label %loop
loop:
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %none, i32 0, i32 %load
  %new = add i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    // of these only the store is left out in a run that writes nothing. the views can be of one buffer
    {"an exchange in a view, a store in another view since the load", true, R"(
  %of_word = getelementptr i8, ptr addrspace(2) %table, i64 16
  %in = load ptr addrspace(1), ptr addrspace(2) %of_word
  %of_other = getelementptr i8, ptr addrspace(2) %table, i64 24
  %beside = load ptr addrspace(1), ptr addrspace(2) %of_other
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %of_size = getelementptr i8, ptr addrspace(2) %table, i64 4
  %size = load i32, ptr addrspace(2) %of_size
  %outside = icmp ult i32 %size, 4
  br label %loop
loop:
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %in
  %to_other = select i1 %outside, ptr addrspace(1) null, ptr addrspace(1) %beside
  %load = load i32, ptr addrspace(1) %in
  %held = select i1 %none, i32 0, i32 %load
  store i32 1, ptr addrspace(1) %to_other
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view, one in another view since the load", false, R"(
  %of_word = getelementptr i8, ptr addrspace(2) %table, i64 16
  %in = load ptr addrspace(1), ptr addrspace(2) %of_word
  %of_other = getelementptr i8, ptr addrspace(2) %table, i64 24
  %beside = load ptr addrspace(1), ptr addrspace(2) %of_other
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %of_size = getelementptr i8, ptr addrspace(2) %table, i64 4
  %size = load i32, ptr addrspace(2) %of_size
  %outside = icmp ult i32 %size, 4
  br label %loop
loop:
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %in
  %to_other = select i1 %outside, ptr addrspace(1) null, ptr addrspace(1) %beside
  %load = load i32, ptr addrspace(1) %in
  %held = select i1 %none, i32 0, i32 %load
  %y = cmpxchg ptr addrspace(1) %to_other, i32 0, i32 1 monotonic monotonic
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view, a 16-bit store in another view since the load", false, R"(
  %of_word = getelementptr i8, ptr addrspace(2) %table, i64 16
  %in = load ptr addrspace(1), ptr addrspace(2) %of_word
  %of_other = getelementptr i8, ptr addrspace(2) %table, i64 24
  %beside = load ptr addrspace(1), ptr addrspace(2) %of_other
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %of_size = getelementptr i8, ptr addrspace(2) %table, i64 4
  %size = load i32, ptr addrspace(2) %of_size
  %outside = icmp ult i32 %size, 4
  br label %loop
loop:
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %in
  %to_other = select i1 %outside, ptr addrspace(1) null, ptr addrspace(1) %beside
  %load = load i32, ptr addrspace(1) %in
  %held = select i1 %none, i32 0, i32 %load
  call void @air.store.device_coherent.i16.p1i16(i16 1, ptr addrspace(1) %to_other)
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view with the bounds of another", false, R"(
  %place = getelementptr i32, ptr addrspace(2) %table, i32 4
  br label %loop
loop:
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %none, i32 0, i32 %load
  %size = load i32, ptr addrspace(2) %place
  %outside = icmp ult i32 %size, 4
  %to = select i1 %outside, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange in a view with other bounds for the load", false, R"(
  br label %loop
loop:
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %none, i32 0, i32 %load
  %outside = icmp ult i32 %bytes, 8
  %to = select i1 %outside, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    // what a buffer or another turn has is no value twice
    {"an exchange in a view with bounds that a buffer has, loaded twice", false, R"(
  br label %loop
loop:
  %bytes = load i32, ptr addrspace(1) %other
  %none = icmp ult i32 %bytes, 4
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %none, i32 0, i32 %load
  %size = load i32, ptr addrspace(1) %other
  %outside = icmp ult i32 %size, 4
  %to = select i1 %outside, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %other
  ret void
)"},
    {"an exchange in a view with the bounds of the turn before for the load", false, R"(
  br label %loop
loop:
  %bytes = phi i32 [ 0, %entry ], [ %next, %loop ]
  %before = phi i1 [ false, %entry ], [ %again, %loop ]
  %next = load i32, ptr addrspace(1) %other
  %none = icmp ult i32 %bytes, 4
  %again = icmp ult i32 %bytes, 4
  %load = load i32, ptr addrspace(1) %word
  %held = select i1 %before, i32 0, i32 %load
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %other
  ret void
)"},
    {"an exchange at an index that a buffer has, loaded twice", false, R"(
  br label %loop
loop:
  %index = load i32, ptr addrspace(1) %other
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %index
  %held = load i32, ptr addrspace(1) %from
  %again = load i32, ptr addrspace(1) %other
  %to = getelementptr i32, ptr addrspace(1) %word, i32 %again
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %other
  ret void
)"},
    // the load has the offset or 0, the exchange the address or null
    {"an exchange in a view at an index of the draw", true, R"(
  %size = load i32, ptr addrspace(2) %table
  br label %loop
loop:
  %offset = shl i32 %n, 2
  %first = and i32 %n, 1073741823
  %inside = icmp ult i32 %first, %size
  %at = select i1 %inside, i32 %offset, i32 0
  %from = getelementptr i8, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %inside, i32 %load, i32 0
  %new = add i32 %held, 1
  %second = and i32 %n, 1073741823
  %again = icmp ult i32 %second, %size
  %next = shl i32 %n, 2
  %address = getelementptr i8, ptr addrspace(1) %word, i32 %next
  %to = select i1 %again, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view at the index behind the one loaded", false, R"(
  %size = load i32, ptr addrspace(2) %table
  br label %loop
loop:
  %offset = shl i32 %n, 2
  %first = and i32 %n, 1073741823
  %inside = icmp ult i32 %first, %size
  %at = select i1 %inside, i32 %offset, i32 0
  %from = getelementptr i8, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %inside, i32 %load, i32 0
  %new = add i32 %held, 1
  %second = and i32 %n, 1073741823
  %again = icmp ult i32 %second, %size
  %next = add i32 %offset, 4
  %address = getelementptr i8, ptr addrspace(1) %word, i32 %next
  %to = select i1 %again, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index whose mask the bounds make needless", true, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %size = lshr i32 %bytes, 2
  br label %loop
loop:
  %inside = icmp ult i32 %n, %size
  %masked = and i32 %n, 1073741823
  %at = select i1 %inside, i32 %masked, i32 0
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %inside, i32 %load, i32 0
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %to = select i1 %inside, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index whose mask the bounds do not make needless", false, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %size = lshr i32 %bytes, 1
  br label %loop
loop:
  %inside = icmp ult i32 %n, %size
  %masked = and i32 %n, 1073741823
  %at = select i1 %inside, i32 %masked, i32 0
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %inside, i32 %load, i32 0
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %to = select i1 %inside, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index whose mask the bounds of another make needless", false, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %size = lshr i32 %bytes, 2
  br label %loop
loop:
  %second = add i32 %n, 1
  %inside = icmp ult i32 %second, %size
  %masked = and i32 %n, 1073741823
  %at = select i1 %inside, i32 %masked, i32 0
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %inside, i32 %load, i32 0
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %to = select i1 %inside, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index with a mask, outside of the bounds", false, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %size = lshr i32 %bytes, 2
  br label %loop
loop:
  %known = icmp ult i32 %n, %size
  %masked = and i32 %n, 1073741823
  %at = select i1 %known, i32 0, i32 %masked
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %known, i32 0, i32 %load
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %to = select i1 %known, ptr addrspace(1) null, ptr addrspace(1) %address
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index with a mask, above a bound", false, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %size = lshr i32 %bytes, 2
  br label %loop
loop:
  %known = icmp ugt i32 %n, %size
  %masked = and i32 %n, 1073741823
  %at = select i1 %known, i32 %masked, i32 0
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %known, i32 %load, i32 0
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %to = select i1 %known, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index in the bounds, the one behind it loaded with a mask", false, R"(
  %bytes = load i32, ptr addrspace(2) %table
  %size = lshr i32 %bytes, 2
  br label %loop
loop:
  %known = icmp ult i32 %n, %size
  %index = add i32 %n, 1
  %masked = and i32 %index, 1073741823
  %at = select i1 %known, i32 %masked, i32 0
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %known, i32 %load, i32 0
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %n
  %to = select i1 %known, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange in a view with the value that the one before returned", true, R"(
  br label %loop
loop:
  %held = phi i32 [ 0, %entry ], [ %old, %loop ]
  %at = getelementptr i8, ptr addrspace(2) %table, i32 8
  %view = load ptr addrspace(1), ptr addrspace(2) %at
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %new = add i32 %held, 1
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %view
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 %new monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %done = icmp eq i32 %old, %held
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    // the turn before the loop does what each turn does, and LLVM brings the results of the exchanges together
    {"an exchange with the value that the one before returned, whose results are one", true, R"(
  %start = load i32, ptr addrspace(1) %word
  %first = cmpxchg ptr addrspace(1) %word, i32 %start, i32 7 monotonic monotonic
  br label %loop
loop:
  %result = phi { i32, i1 } [ %first, %entry ], [ %x, %again ]
  %held = phi i32 [ %start, %entry ], [ %old, %again ]
  %old = extractvalue { i32, i1 } %result, 0
  %done = icmp eq i32 %old, %held
  br i1 %done, label %out, label %again
again:
  %x = cmpxchg ptr addrspace(1) %word, i32 %old, i32 7 monotonic monotonic
  br label %loop
out:
  ret void
)"},
    {"an exchange before the loop, whose result each turn looks at", false, R"(
  %held = load i32, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 7 monotonic monotonic
  br label %loop
loop:
  %took = extractvalue { i32, i1 } %x, 1
  %seen = load i32, ptr addrspace(1) %other
  %open = icmp ne i32 %seen, 0
  %done = or i1 %took, %open
  br i1 %done, label %out, label %loop
out:
  store i32 1, ptr addrspace(1) %other
  ret void
)"},
    {"an exchange in a view with 0, a lock", false, R"(
  br label %loop
loop:
  %bytes = load i32, ptr addrspace(2) %table
  %none = icmp ult i32 %bytes, 4
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %word
  %x = cmpxchg ptr addrspace(1) %to, i32 0, i32 1 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with a constant, a lock", false, R"(
  br label %loop
loop:
  %x = cmpxchg ptr addrspace(1) %word, i32 0, i32 1 monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %done = icmp eq i32 %old, 0
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with the word without its lowest bit, a lock", false, R"(
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %word
  %open = and i32 %held, -2
  %shut = or i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %open, i32 %shut monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with a value loaded before the loop", false, R"(
  %turn = load i32, ptr addrspace(1) %other
  br label %loop
loop:
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 %turn monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %done = icmp eq i32 %old, %turn
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with the same word loaded before the loop", false, R"(
  %turn = load i32, ptr addrspace(1) %word
  br label %loop
loop:
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 -1 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with an argument", false, R"(
  br label %loop
loop:
  %x = cmpxchg ptr addrspace(1) %word, i32 %n, i32 -1 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with a value of the draw that each turn computes", false, R"(
  br label %loop
loop:
  %turn = add i32 %n, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 -1 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with a word of another buffer loaded in each turn", false, R"(
  br label %loop
loop:
  %turn = load i32, ptr addrspace(1) %other
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 %turn monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with another word of the buffer loaded in each turn", false, R"(
  %next = getelementptr i32, ptr addrspace(1) %word, i32 1
  br label %loop
loop:
  %turn = load i32, ptr addrspace(1) %next
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 %turn monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with the word behind it, loaded in one vector", false, R"(
  br label %loop
loop:
  %both = load <2 x i32>, ptr addrspace(1) %word
  %turn = extractelement <2 x i32> %both, i32 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 %turn monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with the second word of a pair loaded in each turn", false, R"(
  br label %loop
loop:
  %both = load { i32, i32 }, ptr addrspace(1) %word
  %turn = extractvalue { i32, i32 } %both, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %turn, i32 %turn monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with the word that the turn before went to", false, R"(
  br label %loop
loop:
  %turn = phi i32 [ 0, %entry ], [ %next, %join ]
  %held = phi i32 [ 0, %entry ], [ %load, %join ]
  %odd = and i32 %turn, 1
  %is_odd = icmp ne i32 %odd, 0
  br i1 %is_odd, label %first, label %second
first:
  br label %join
second:
  br label %join
join:
  %at = phi i32 [ 0, %first ], [ 1, %second ]
  %to = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 -1 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  %load = load i32, ptr addrspace(1) %to
  %next = add i32 %turn, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    // each run does the first exchange, and a 16-bit store to a coherent view, so the word is no longer what the second
    // one compares with
    {"an exchange with what another one replaced", false, R"(
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %word
  %new = add i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 %new monotonic monotonic
  %y = cmpxchg ptr addrspace(1) %word, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %y, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with what another one returned", false, R"(
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %word
  %new = add i32 %held, 1
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 %new monotonic monotonic
  %old = extractvalue { i32, i1 } %x, 0
  %y = cmpxchg ptr addrspace(1) %word, i32 %old, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %y, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"an exchange with a word that a 16-bit store changed since", false, R"(
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %word
  call void @air.store.device_coherent.i16.p1i16(i16 1, ptr addrspace(1) %word)
  %x = cmpxchg ptr addrspace(1) %word, i32 %held, i32 -1 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  store i32 0, ptr addrspace(1) %word
  ret void
)"},
    {"a cycle with two entries that waits for the run's store", false, R"(
  store i32 1, ptr addrspace(1) %word
  %side = icmp eq i32 %n, 0
  br i1 %side, label %a, label %b
a:
  %of_a = load i32, ptr addrspace(1) %word
  %done_a = icmp ne i32 %of_a, 0
  br i1 %done_a, label %out, label %b
b:
  %of_b = load i32, ptr addrspace(1) %word
  %done_b = icmp ne i32 %of_b, 0
  br i1 %done_b, label %out, label %a
out:
  ret void
)"},
    // two parts of a vector are two values
    {"an exchange at y of a constant buffer's row with the word at x", false, R"(
  %row = load <2 x i32>, ptr addrspace(2) %table
  %i = extractelement <2 x i32> %row, i32 0
  %j = extractelement <2 x i32> %row, i32 1
  br label %loop
loop:
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %i
  %held = load i32, ptr addrspace(1) %from
  %to = getelementptr i32, ptr addrspace(1) %word, i32 %j
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at y of a vector shift with the word at x", false, R"(
  %row = load <2 x i32>, ptr addrspace(2) %table
  %bytes = shl <2 x i32> %row, <i32 2, i32 2>
  %i = extractelement <2 x i32> %bytes, i32 0
  %j = extractelement <2 x i32> %bytes, i32 1
  br label %loop
loop:
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %i
  %held = load i32, ptr addrspace(1) %from
  %to = getelementptr i32, ptr addrspace(1) %word, i32 %j
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index of 64 bits with the word at one of the same lower half", false, R"(
  %pair = insertelement <2 x i32> poison, i32 %n, i32 0
  %a = insertelement <2 x i32> %pair, i32 0, i32 1
  %b = insertelement <2 x i32> %pair, i32 1, i32 1
  %i = bitcast <2 x i32> %a to i64
  %j = bitcast <2 x i32> %b to i64
  br label %loop
loop:
  %from = getelementptr i32, ptr addrspace(1) %word, i64 %i
  %held = load i32, ptr addrspace(1) %from
  %to = getelementptr i32, ptr addrspace(1) %word, i64 %j
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at such an index that a variable has", false, R"(
  %pair = insertelement <2 x i32> poison, i32 %n, i32 0
  %a = insertelement <2 x i32> %pair, i32 0, i32 1
  %b = insertelement <2 x i32> %pair, i32 1, i32 1
  %of_a = alloca <2 x i32>
  %of_b = alloca <2 x i32>
  store <2 x i32> %a, ptr %of_a
  store <2 x i32> %b, ptr %of_b
  br label %loop
loop:
  %i = load i64, ptr %of_a
  %j = load i64, ptr %of_b
  %from = getelementptr i32, ptr addrspace(1) %word, i64 %i
  %held = load i32, ptr addrspace(1) %from
  %to = getelementptr i32, ptr addrspace(1) %word, i64 %j
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"an exchange at an index whose mask the bounds of y make needless", false, R"(
  %place = load <2 x i32>, ptr addrspace(2) %table
  %of_size = getelementptr i8, ptr addrspace(2) %table, i64 8
  %bytes = load <2 x i32>, ptr addrspace(2) %of_size
  %size = lshr <2 x i32> %bytes, <i32 2, i32 2>
  %index = extractelement <2 x i32> %place, i32 0
  br label %loop
loop:
  %both = icmp ult <2 x i32> %place, %size
  %inside = extractelement <2 x i1> %both, i32 1
  %masked = and i32 %index, 1073741823
  %at = select i1 %inside, i32 %masked, i32 0
  %from = getelementptr i32, ptr addrspace(1) %word, i32 %at
  %load = load i32, ptr addrspace(1) %from
  %held = select i1 %inside, i32 %load, i32 0
  %address = getelementptr i32, ptr addrspace(1) %word, i32 %index
  %to = select i1 %inside, ptr addrspace(1) %address, ptr addrspace(1) null
  %x = cmpxchg ptr addrspace(1) %to, i32 %held, i32 7 monotonic monotonic
  %done = extractvalue { i32, i1 } %x, 1
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"a wait that ends by two parts of one comparison", false, R"(
  store <2 x i32> <i32 1, i32 1>, ptr addrspace(1) %word
  br label %loop
loop:
  %both = load <2 x i32>, ptr addrspace(1) %word
  %set = icmp eq <2 x i32> %both, <i32 1, i32 0>
  %first = extractelement <2 x i1> %set, i32 0
  %second = extractelement <2 x i1> %set, i32 1
  br i1 %first, label %again, label %out
again:
  br i1 %second, label %out, label %loop
out:
  ret void
)"},
    // two views can be of one buffer
    {"a wait in a view for the run's store in another", false, R"(
  %first = load ptr addrspace(1), ptr addrspace(2) %table
  %of_second = getelementptr i8, ptr addrspace(2) %table, i64 16
  %second = load ptr addrspace(1), ptr addrspace(2) %of_second
  %none = icmp eq i32 %n, 0
  %to = select i1 %none, ptr addrspace(1) null, ptr addrspace(1) %first
  store i32 1, ptr addrspace(1) %to
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %second
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"a wait in a view without bounds for the run's store in another", false, R"(
  %first = load ptr addrspace(1), ptr addrspace(2) %table
  %of_second = getelementptr i8, ptr addrspace(2) %table, i64 16
  %second = load ptr addrspace(1), ptr addrspace(2) %of_second
  store i32 1, ptr addrspace(1) %first
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %second
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    // a typed buffer without a texture has functions of the converter's own, which get an address as a number
    {"a wait for the run's store in the converter's functions", false, R"(
  %at = load i64, ptr addrspace(2) %table
  call void @texel_write(i64 %at, i32 1)
  br label %loop
loop:
  %held = call i32 @texel_read(i64 %at)
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"a loop by what the converter's function reads, without a store", true, R"(
  %at = load i64, ptr addrspace(2) %table
  br label %loop
loop:
  %held = call i32 @texel_read(i64 %at)
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    // a texture that the shader only reads can be the one it writes in another view. the read need not see that without
    // globallycoherent, and does not while it is made once for all samples
    {"a wait in a globallycoherent view for the run's store in another", false, R"(
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %word, <2 x i32> zeroinitializer, <4 x i32> splat (i32 1), i32 0, i32 2)
  br label %loop
loop:
  %texel = call { <4 x i32>, i8 } @air.read_texture_2d.device_coherent.u.v4i32(ptr addrspace(1) %other, <2 x i32> zeroinitializer, i32 0, i32 1)
  %value = extractvalue { <4 x i32>, i8 } %texel, 0
  %held = extractelement <4 x i32> %value, i32 0
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)", true},
    {"a wait in a view that is only read for the run's store in another", true, R"(
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %word, <2 x i32> zeroinitializer, <4 x i32> splat (i32 1), i32 0, i32 2)
  br label %loop
loop:
  %texel = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %other, <2 x i32> zeroinitializer, i32 0, i32 1)
  %value = extractvalue { <4 x i32>, i8 } %texel, 0
  %held = extractelement <4 x i32> %value, i32 0
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
    {"a wait for the run's store", false, R"(
  store i32 1, ptr addrspace(1) %word
  br label %loop
loop:
  %held = load i32, ptr addrspace(1) %word
  %done = icmp ne i32 %held, 0
  br i1 %done, label %out, label %loop
out:
  ret void
)"},
};

// whether what is known of the loops of the first function with a body is not what it should be
static bool
is_wrong(const std::string &name, bool wanted, const std::string &text, bool coherent = false) {
  LLVMContext context;
  SMDiagnostic error;
  auto module = parseAssemblyString(text, error, context);
  if (!module || verifyModule(*module, &errs())) {
    error.print(name.c_str(), errs());
    return true;
  }
  LoopAnalysisManager loops;
  FunctionAnalysisManager functions;
  CGSCCAnalysisManager components;
  ModuleAnalysisManager modules;
  PassBuilder passes;
  passes.registerModuleAnalyses(modules);
  passes.registerCGSCCAnalyses(components);
  passes.registerFunctionAnalyses(functions);
  passes.registerLoopAnalyses(loops);
  passes.crossRegisterProxies(loops, functions, components, modules);
  auto &function = *find_if(*module, [](auto &each) { return !each.isDeclaration(); });
  const bool ends = air::EndsWithoutWrites(function, functions, coherent);
  if (ends != wanted)
    printf("FAIL %s: %s\n", name.c_str(), ends ? "taken for a loop that ends" : "not known to end");
  return ends != wanted;
}

int
main(int argc, char **argv) {
  unsigned wrong = 0;
  for (auto &each : cases) {
    // `f` is the first function with a body, as in a converted shader
    const auto text =
        std::string("declare void @air.store.device_coherent.i16.p1i16(i16, ptr addrspace(1))\n"
                    "declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)\n"
                    "declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32)\n"
                    "declare { <4 x i32>, i8 } @air.read_texture_2d.device_coherent.u.v4i32(ptr addrspace(1), "
                    "<2 x i32>, i32, i32)\n"
                    "define void @f(ptr addrspace(1) %word, ptr addrspace(1) %other, "
                    "ptr addrspace(2) %table, i32 %n) {\nentry:") +
            each.body +
            "}\n"
            "define internal i32 @texel_read(i64 %at) {\n"
            "  %from = inttoptr i64 %at to ptr addrspace(1)\n"
            "  %held = load i32, ptr addrspace(1) %from\n  ret i32 %held\n}\n"
            "define internal void @texel_write(i64 %at, i32 %value) {\n"
            "  %to = inttoptr i64 %at to ptr addrspace(1)\n"
            "  store i32 %value, ptr addrspace(1) %to\n  ret void\n}\n";
    wrong += is_wrong(each.name, each.ends || each.coherent, text);
    wrong += is_wrong(std::string(each.name) + ", with globallycoherent reads", each.ends, text, true);
  }
  for (int i = 1; i < argc; i++) {
    std::stringstream text;
    text << std::ifstream(argv[i]).rdbuf();
    const bool ends = text.str().starts_with("; ends: ");
    if (!ends && !text.str().starts_with("; waits: ")) {
      printf("FAIL %s: not a converted shader with what is known of it\n", argv[i]);
      return 1;
    }
    wrong += is_wrong(argv[i], ends, text.str());
  }
  printf("%zu loops, %u wrong\n", std::size(cases) + argc - 1, wrong);
  return wrong != 0;
}
