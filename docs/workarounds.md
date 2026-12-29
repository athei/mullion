# Workarounds for Apple's Metal stack

Mullion works around some faults in macOS's Metal driver and shader compiler. Each workaround has a name, applies
only where its fault was seen, and can be turned off to check whether a macOS release or GPU still needs it:

```
MULLION_DISABLE_WORKAROUNDS=memory_limit wine game.exe     # one, or several separated by commas
MULLION_DISABLE_WORKAROUNDS=all wine game.exe              # every one
```

The first time a workaround changes what happens, the log says so once with a warning; `MULLION_TRACE_API=heavy`
logs every time. The registry is [`mullion_workarounds.hpp`](../src/mullion/mullion_workarounds.hpp): a new workaround
adds its name there, its row below, and a test that fails without it.

| Name | Fault | Where | What Mullion does |
|---|---|---|---|
| `memory_limit` | Allocating more than `recommendedMaxWorkingSetSize` and making it resident panics the kernel ([KosmicKrisp's KK_WORKAROUND_20](https://docs.mesa3d.org/drivers/kosmickrisp/workarounds.html), fixed in macOS 27) | macOS 26 and earlier | Refuses an application's buffer, texture, committed resource or heap that would take the device's allocated memory past 95% of the working set, with `E_OUTOFMEMORY` ([`mullion_memory.hpp`](../src/mullion/mullion_memory.hpp)). The budget DXGI reports is that 95% on every macOS |
| `resolve_samples` | A render pass that loads an attachment of 8 samples, draws, and resolves one of its attachments as it ends now and then stores a wrong block of 4x4 pixels in any of them. A Direct3D 11 program in DXMT, which resolved the same way, had 111 wrong frames of 55640, and none of 82970 with the resolves in passes of their own | M5 Max, macOS 27.3.1; not at 2 or 4 samples, and not in a pass that loads nothing | A resolve of 8 samples, by `ResolveSubresource`, `ResolveSubresourceRegion` or `EndRenderPass`, gets a pass of its own if the pass before it loaded an attachment ([`d3d12_resolve_samples`](../tests/d3d12/d3d12_resolve_samples.cpp)) |

## In the shader converter

The converter's workarounds change the shaders it writes, so they are named in `MULLION_AIRCONV_SKIP` (comma
separated), which also names its other optional steps, and a shader cache made with one left out is a cache of other
shaders: clear it, or use `MULLION_SHADER_CACHE=0`, when comparing. [`tests/fuzz.py`](../tests/fuzz.py) found these,
and [`tools/metal-bench/integer_miscompiles.swift`](../tools/metal-bench/integer_miscompiles.swift) shows each in plain
Metal, so a macOS release can be checked for it without Mullion.

| `MULLION_AIRCONV_SKIP` | Fault | Where | What the converter does |
|---|---|---|---|
| `sign-bit-counts` | Metal's compiler counts the leading zeros and the ones of a value it can tell is all ones or zero (a sign-extended bool) as if it were 16 bits wide: `clz(c == 0 ? ~0u : 0u)` is 16, `popcount` of it 16 | M6, macOS 27.3 | Every 32-bit `clz` is a `ctz` of the reversed bits, and every 32-bit `popcount` a `popcount` of them, which Metal does not fold back ([`airconv_context.cpp`](../src/airconv/airconv_context.cpp)) |
| `constant-dividends` | Metal's compiler divides a constant by a variable wrongly for some divisors, how many depending on the program around it: `0xfffffffe / 3` gives `0x55555555`, and over a million divisors `0xfffffffe / y` was wrong for 12% in one kernel (a division of two variables is right) | M6, macOS 27.3 | A 32-bit constant dividend goes through `reverse_bits` twice, which Metal does not fold, so the division is of two values |

A thread's stores to a texture have no order in Metal: it can keep the first of two to one texel, which Direct3D does
not allow. On an M5 Max, macOS 27.3, plain Metal kept it in 6 to 12% of the texels, on Metal 3 and Metal 4 queues; a
`texture.fence()` between the two keeps the second, `atomic_thread_fence(mem_flags::mem_texture)` does not. A typed
buffer is a texture in this too, but it loses stores rarely: in 53 to 114 of 20,000 dispatches of 256x256 threads while
another process kept the GPU busy, and in none without that process. The converter fences a store that another can
follow, except where it can tell that the other is to another texel, or of the same value through the same view
([`drop_texture_fences.cpp`](../src/airconv/transforms/drop_texture_fences.cpp)).

Vertex, hull, domain, geometry, amplification and mesh shaders become Metal vertex, object and mesh functions, and
there a loop of fenced stores hangs the GPU: on an M5 Max, 256 invocations of a vertex shader or 255 of a domain shader
that each store to 128x128 texels did in 9 of 12 runs, and in none without the fences. So no fence is in a loop of these
shaders. One behind the outermost loop keeps the order of a store in it and a later one, and runs only if a store in the
loop did. Without it, with 65536 invocations that store to 8 texels each in two loops, an M5 Max kept the first store in
4 to 5424 of 524288 texels in some draws of vertex shaders, alone and before a geometry or hull shader, and of hull and
domain shaders. A texture the shader also reads or changes with an atomic has its fences in loops too. Not ordered in
these stages are, for textures and typed buffers alike,

- two stores to a texel within one loop, which only a fence in each turn would order
- two stores in a row in a function that is called and not inlined, or one in it and one in its caller
- a store in a loop and a later one, if the loop picks the texture with an index the pass cannot tell is the same in
  every turn: one that changes, or one read from a buffer, chosen by a branch or returned by a call in the loop
- a store in a loop and a later one in a shader that calls a function with stores, or whose control flow has a cycle
  that is no loop to LLVM

`MULLION_AIRCONV_SKIP=drop-texture-fences` leaves out `drop_texture_fences.cpp`, not the fences: with it, the loops of
these stages can have fences too. The tests are [`d3d12_store_order`](../tests/d3d12/d3d12_store_order.cpp),
[`d3d12_ray_store_order`](../tests/d3d12/d3d12_ray_store_order.cpp) and, for each stage but amplification and mesh
shaders and a hull shader's control point phase, [`d3d12_stage_stores`](../tests/d3d12/d3d12_stage_stores.cpp).

Nor does Metal order a store to a texel after the same thread's atomic on it, with a `texture.fence()` between the two
or without: on an M5 Max, macOS 27.3, up to 99.8% of the texels kept the atomic's result. `texture.atomic_store()` in
place of `texture.write()` keeps the order and took 0.7 to 1.1 times as long. An
`atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device)` between the two keeps it as well;
over `mem_flags::mem_texture` alone it does not. On a texture with neither `MTLTextureUsageShaderAtomic` nor
`MTLTextureUsagePixelFormatView` every atomic store is lost, and Metal's API validation says nothing. So the converter
([`drop_texture_fences.cpp`](../src/airconv/transforms/drop_texture_fences.cpp), `OrderStoresAfterAtomicsPass`) writes
an atomic store only where the thread always runs an atomic through the same descriptor too, before or after it, and
puts the fence before every other store an atomic can precede: a 64-bit one, which Metal has no atomic store for, one
through another descriptor and one beside an atomic in a branch. An atomic store counts as an atomic here: a write after
one is not ordered either. Two UAVs of a shader are taken to be different textures here too.

A read of the texel has no order with the thread's own atomic either. After an atomic or an atomic store it returned the
old value in 95 to 99.8% of the texels while another process kept the GPU busy, with a `texture.fence()` between the two
as well. An `atomic_thread_fence` over `mem_flags::mem_device | mem_flags::mem_texture` at device scope keeps the order.
Before an atomic or an atomic store it returned the later value in 0.2 to 0.5%, and before a plain store in up to 45% on
a 2D texture and 61% on a typed buffer. There a `texture.fence()` between the two is enough, and through two views an
`atomic_thread_fence` over `mem_flags::mem_texture` at device scope, which keeps a read before a store but not, as said
above, a store before a store. An access that uses the value read needs no fence. `OrderReadsPass` puts these. Not
ordered is an access in a function that is called and not inlined.

The tests are [`d3d12_atomic_store_order`](../tests/d3d12/d3d12_atomic_store_order.cpp) and the `added` form of
[`d3d12_stage_stores`](../tests/d3d12/d3d12_stage_stores.cpp).

The fence is also there in a loop of a vertex, object or mesh function, and Metal aborts such a function after about
20 ms. In plain Metal a vertex function's loop over 128x128 texels with a 64-bit atomic and a store each took 4.0 ms with
it and 2.0 ms without. With it in each turn, a draw of 512 vertices that each store to 4096 texels and add to them ran,
and one with 6144 texels hung an M5 Max.

A loop that reads a `globallycoherent` texture or typed buffer until another threadgroup has stored to it may never see
that store: Metal does not read the texel again in each turn, with `memory_coherence_device` either. On an M5 Max, macOS
27.3, such loops still ran after 262144 turns. With a `texture.fence()` before the read they ended after at most 128.
`FenceCoherentReadsPass`
([`drop_texture_fences.cpp`](../src/airconv/transforms/drop_texture_fences.cpp)) puts it before each coherent read in a
loop that can wait for the value: one with a branch that depends on it, unless the loop never reads a texel twice. A
structured or raw buffer needs none, its coherent loads are atomic.

Metal ends a fragment function too, later than a vertex function. A loop of texture reads over 64x64 pixels or threads,
with the turns doubled until Metal reported a GPU hang, on an M5 Max, macOS 27.3:

| Stage | Aborted after | Turns without a fence | Turns with a fence in each |
|---|---|---|---|
| vertex, with the loop above | about 20 ms | not measured | not measured |
| fragment | about 50 ms | 262144 end (46 ms), 524288 do not | 65536 end (42 ms), 131072 do not |
| compute | not aborted | 4194304 end (358 ms) | 1048576 end (247 ms) |

A wait ends long before that, so fragment functions have the fence. Not covered are

- vertex, object and mesh functions, for their time limit
- a loop that waits for the value only through device memory it writes itself
- a texture the shader only reads through the descriptor of the loop, which has no `texture.fence()`: a store through
  another descriptor stays unseen
- a read in a function that is called in the loop and not inlined
- a fragment function that runs once for each sample, if the texel is the same for all samples and the function has no
  store, atomic or barrier that can come before the read: Metal's compiler moves the fence out of the loop with the
  read. At 4 samples no wait saw the store in 4096 turns, in all loops tried but one

The test is [`d3d12_coherent_waits`](../tests/d3d12/d3d12_coherent_waits.cpp).
[`host_coherent_waits`](../tests/host/coherent_waits.cpp) checks which functions get the fence.

In a fragment function that runs once for each sample, Metal's compiler does a texel read once for all samples of the
pixel if they have the coordinates in common. It moves the read ahead of the function's own writes and out of loops, and
neither a fence nor a barrier keeps it in place, so a shader does not see its own store, and a loop around a
compare-exchange gets the same old value each turn. `ReadPerSamplePass` adds `sample_id >> 8`, always 0, to the first
coordinate of a read that a write of the function to the same texture may come before. It takes two views for two
textures, so a read through one of them still misses the shader's store through the other.

A read of a `globallycoherent` texture or typed buffer gets the 0 behind any store, atomic or barrier of the function,
also where the function does not write the texture. What comes before it can be the look at a flag that another shader
raised behind its store to the texel. At 4 samples on an M5 Max, macOS 27.3, a draw that saw the flag and had a barrier
read the old value in nearly every run without it. A shader that only an input at the sample runs for each sample gets
the sample index for this. A typed buffer whose view has no Metal texture is read with plain loads, which get no 0.

A buffer's load leaves such a loop as well, in code from DXIL. There the pass adds the 0 to the address of a load in a
loop that does a compare-exchange on the same buffer. Other loads of buffers stay as they are.

A loop can end today by the old value alone. So the pass leaves a shader as it is unless `EndsWithoutWrites`
([`waiting_loops.hpp`](../src/airconv/transforms/waiting_loops.hpp)) finds that each of its loops also ends in a run that
writes nothing (below). In the others such a read stays wrong. There two views count as one memory if both are of
buffers or both are of textures. If a loop may not end only because it waits through a `globallycoherent` texture that
the function only reads, a `globallycoherent` read counts as any other: it gets the 0 only behind the function's own
write to the same texture.

A 32-bit compare-exchange on a buffer is done in every run. A loop around one ends if it compares with what the same
word held in that turn or the one before, and the run did no other such exchange and no 16-bit store to a
`globallycoherent` buffer since. These count on every view, as two can be of one buffer. A loop that compares with any
other value waits for another run to store it.

The tests are [`host_waiting_loops`](../tests/host/waiting_loops.cpp),
[`d3d12_own_reads`](../tests/d3d12/d3d12_own_reads.cpp),
[`d3d12_coherent_draws`](../tests/d3d12/d3d12_coherent_draws.cpp) and
[`d3d12_exchange_loops`](../tests/d3d12/d3d12_exchange_loops.cpp).

Metal runs a fragment function that writes memory once for each covered sample, where Direct3D runs a pixel shader once
for the pixel. A shader that Direct3D runs at sample frequency, for `SV_SampleIndex` or an input at the sample, writes in
every run. Of any other the converter lets the run of the first covered sample write. In its other runs

- a store is left out, and an atomic is too and returns 0
- a compare-exchange on a typed buffer or a texture is left out and returns the value it compares with
- a 64-bit atomic takes no lock and changes nothing. Its compare-exchange returns the value it compares with
- a 32-bit compare-exchange on a buffer, and a 16-bit store to a `globallycoherent` one, are done, after a discard too.
  One that takes a lock whose release is kept in its loop (below) leaves the word as it is after a discard

These stay wrong with it:

- An add made of 32-bit compare-exchanges on a buffer is there once for each covered sample.
- A run can take a lock with such an exchange, and its release is left out: a store, or an exchange on a typed buffer
  or a texture. A typed buffer's store is left out where its view has no Metal texture too, as a raw or structured
  view in its slot.
- A loop that waits for the run's own store does not end where that is left out, whatever the view.
- A loop that waits for what a left-out atomic returns, or for a turn it did not draw, does not end.
- A loop that waits for a 64-bit compare-exchange to return another value than it compares with does not end:
  `do InterlockedCompareExchange64(flag[0], 0, 0, old); while (old == 0);`. When such a run still took the lock, it could
  end at 2 samples, with the flag already set and a word for each pixel: the run read the flag and kept the lock. The next
  atomic on that lock waited until it gave up, which removes the device. At 4 samples one 64-bit compare-exchange on a
  buffer hung an M5 Max.
- A 64-bit atomic on a texture reads the texel under its lock, and at more than one sample Metal does not read it again
  there: 256 adds of 1 to a texel left it at 1, at 4 samples. In a shader that runs once for each sample adds are lost
  too. The same holds for a float exchange on a typed buffer or a texture, and for a 64-bit atomic on a typed buffer in
  a shader that runs once for the pixel and uses the result of one: from the buffer's memory each run would get a result
  of its own. Other 64-bit atomics on typed buffers work on that memory and count right, as those on raw and structured
  buffers do ([`d3d12_atomic64_samples`](../tests/d3d12/d3d12_atomic64_samples.cpp)).
- With `[earlydepthstencil]`, Metal has no run for a sample that fails the tests, but the coverage it gives the others
  still has it. The converter asks for `post_depth_coverage`, so the first sample that passes writes. A function has one
  coverage, and Metal takes its own centroids from it. So a pixel whose first covered sample fails still writes nothing
  in a shader that reads `SV_Coverage`, has an input at the centroid or evaluates one there, under conservative
  rasterization, with coarse pixels (variable rate shading), and in one with a loop that `EndsWithoutWrites` is not sure
  of. The test is [`d3d12_ps_writes`](../tests/d3d12/d3d12_ps_writes.cpp).

The test of the 64-bit ones is [`host_skipped_writes`](../tests/host/skipped_writes.cpp).

Metal does not count LLVM's `cmpxchg` as a write of a fragment function. One that writes memory with compare-exchanges on
buffers alone does not run where a later opaque draw to the same target or a nearer one hides the pixel: on an M5 Max,
macOS 27.3, all 4096 exchanges of a draw were lost. `CountExchangesPass`
([`count_exchanges.cpp`](../src/airconv/transforms/count_exchanges.cpp)) adds an atomic that Metal counts, in a branch
that no thread takes. Metal's own `atomic_compare_exchange_weak_explicit` counts too, but beside it the compiler takes
loads out of a loop that it leaves there beside `cmpxchg`. A loop that waits for something its pixel never gets now runs
in a hidden pixel as well.

The test is [`d3d12_hidden_exchanges`](../tests/d3d12/d3d12_hidden_exchanges.cpp).

Metal runs a block that only leads out of a loop once every thread of the SIMD group has left the loop. A thread that
takes a lock in a loop, releases it there and leaves with a `break` does not get to the release while others of its SIMD
group wait for it: 1984 of 2048 threads still waited after 4096 turns on an M5 Max, macOS 27.3. In plain Metal the loop
fails with a `break` and passes with `if ((ulong)simd_active_threads_mask()) break;`, which leaves the block a way back
into the loop. `ReleaseInLoopPass` ([`release_in_loop.cpp`](../src/airconv/transforms/release_in_loop.cpp)) adds that
condition where the result of an atomic or of a load that can wait decides the branch, and the block behind it writes to
the same resource. The way back is before the first call that needs the threads still in the loop, such as a barrier. It
is behind the `texture.fence()` of a store to a texture as well: with the fence outside of the loop, up to 22 of 8192
pixel shader threads read a free lock as taken for 16384 turns. A thread that has discarded its pixel is not always
known as a helper, so in a shader with a discard the condition also lets those threads leave. Its release is left out
(above), so it does not take the lock either: its compare-exchange stores the value it compares with. Not covered are

- vertex, object and mesh functions
- a release behind the loop
- a release behind another loop, unless the number of turns of that loop is known before it, every thread with the lock
  comes to the release, and it is known to write to the lock's own address or texel. So a lock that is held while the
  thread takes a second one or waits for others stays as it is, as does a typed buffer that is taken with an atomic and
  released with a store. Where another write to the lock's resource comes before that loop, the way back is there
- a release behind a discard that comes after the loop

The test is [`d3d12_lock_release`](../tests/d3d12/d3d12_lock_release.cpp).

Metal has no 64-bit atomic that returns the old value, so such an atomic takes a lock from a table, and so does every
64-bit atomic on a texture that Metal's own minimum and maximum do not do. In a pixel shader the thread that holds a lock
can stand still while threads of other SIMD groups try for it, and goes on once they stop. Metal ends a fragment
function after about 50 ms and the GPU restarts, so three things keep waits short:

- The table has 262144 locks. With 8192, pixels that work on elements of their own shared locks, and a draw of 1024x1024
  restarted an M5 Max. In plain Metal some pixels of such a draw stood still with 65536 locks, and none of up to
  4096x4096 with 262144.
- The threads of a SIMD group that add to one element (or do another operation, but no exchange) take one turn at the
  lock together.
- A minimum or maximum whose result the shader does not use reads the element before each try, and needs no lock once the
  element's high half is past its own. With equal high halves it takes the lock.

A pixel shader gives up after 4096 tries that see no other thread take a turn, or after 32768 turns, summed over all
atomics of its shader. A try that sees no turn counts as one, and several fit into one turn, so fewer than 32768 turns
may have passed. Its operation is lost, and so are those of the threads that left theirs to it for this turn. No other
is. Each gets 0, and the log has one warning for each device. A shader that repeats a compare-exchange with 0 until it
returns 0 takes this for success. Loops of the shader around an atomic are not bounded.

The limit counts tries, not time. In plain Metal a try took 1.2 to 1.5 µs, with which 32768 take 39 to 49 ms. In
Mullion, draws of adds on elements of their own beside the load below, in which a thread had tried 32768 times, took 13
ms at most. Draws of exchanges on one element, which lost 60 to 82%, took up to 39 ms with 256x256 pixels, 155 ms with
512x512 and 582 ms with 1024x1024, and the GPU did not restart. These are times of whole draws: how long a single pixel
waited was not measured. No draw was timed in which a pixel gave up on a minimum or maximum without a result, whose
tries read the element as well. A lower limit loses more: with 16384, exchanges of 64x64 pixels on one element lost 6 to
17%, with 32768 up to 0.1%.

All other stages wait for up to 16777216 tries that see no turn, however many turns pass, and giving up removes the
device. Compute shaders lost nothing in the cases below, of which exchanges on 1 element were run up to 256x256. Vertex,
object and mesh functions were not measured: Metal aborts them after about 20 ms, so many of them on one element can
still restart the GPU.

Work of other programs or queues on the GPU can stop the thread that holds a lock, and then pixels on elements of their
own lose operations too. Beside a steady compute load, 71 of 500 submissions of 4 draws lost some, in which each of
1024x1024 pixels adds to its element of a typed buffer and uses the result, up to 7996 of 4194304 adds in one. Without
the load none of 100 did. A higher limit of tries that see no turn does not help: with 32768 in place of 4096, 119 of
1000 lost some, and in most of those a thread had tried 32768 times while its lock did not pass on.

[`d3d12_atomic64_pixels`](../tests/d3d12/d3d12_atomic64_pixels.cpp) draws 256 rectangles over one another, whose pixels
each do a maximum on a texel. With the lock that Apple7 takes, on an M5 Max, none of 200 runs of 48 draws had a wrong
texel, and none of 200 beside the load, though in one of these a pixel gave up. Without the read before each try 3 of 40
runs had some, and 2 of 40 beside a lighter load. Those runs had 16 draws, only with the largest values at random. No
Apple7 GPU was measured.

The share lost in one draw in which each pixel does one atomic, on an M5 Max, macOS 27.3, without other work on the GPU.
The range is over a typed buffer, a structured buffer and a texture, 5 runs each, and of each run the worst of 4 draws:

| Elements | Pixels | Add, and, or, xor, minimum, maximum | Exchange, compare-exchange |
|---|---|---|---|
| one for each pixel | up to 1024x1024 | 0 | 0 |
| 64 | up to 128x128 | 0 | 0 |
| 64 | 256x256 | 0 | 0 to 7.4% |
| 64 | 512x512 | 0 to 4.9% | 0.1 to 9.2% |
| 64 | 1024x1024 | 0 to 0.9% | 0.1 to 2.2% |
| 1 | 64x64 | 0 | 0 to 0.1% |
| 1 | 128x128 | 0, see below | 36 to 50% |
| 1 | 256x256 | 0 to 2.1% | 60 to 66% |
| 1 | 512x512 | 0 to 1.8% | 76 to 83% |
| 1 | 1024x1024 | 1.9 to 4.3% | 76 to 83% |

Draws that overlap wait for each other. With 128x128 pixels that add to one element in 4 draws of one list, 7 of 60
submissions lost some, up to 5856 of 65536 adds.

The first of the two columns was measured with adds that take the lock. On a buffer, adds, ands, ors and xors whose
results the shader does not use take none and lose nothing at any size. The draws of 128x128 in which pixels gave up
took 11 ms at most, so no pixel waited longer there. The tests are
[`d3d12_atomic64_screen`](../tests/d3d12/d3d12_atomic64_screen.cpp) and, for what the threads of a group get,
[`d3d12_atomic64_order`](../tests/d3d12/d3d12_atomic64_order.cpp).

Metal drops every `texture.write()` of a fragment function with `[[early_fragment_tests]]` at more than one sample, to
textures and texture buffers alike. In plain Metal a triangle of 1714 pixels stored 1714 texels at 1 sample and none at
2, 4 and 8, on an M5 Max, macOS 27.3. Its stores to device memory and its texture atomics are there, and only where the
tests passed. For a pixel shader with `[earlydepthstencil]` that stores texels, at more than one sample

- the attribute is left out if the pipeline tests neither depth nor stencil and nothing can take a sample away after the
  tests, which an occlusion query would then miss: a discard, `SV_Coverage`, alpha to coverage, a sample mask, a clip or
  cull distance
- otherwise a store is `atomic_store()` in an `R32_UINT` or `R32_SINT` view, if the texture is made for atomics
  (`SM50_UAV_ATOMIC_STORE`). Like `write()`, it changes nothing outside of the texture

Still lost are such a shader's stores to texels of other formats, which Metal has no atomic store for. In `R32G32_UINT`
it has a 64-bit `atomic_min()` and `atomic_max()` alone. A store of 0 with one and of the value with the other is not one
write: another thread can see the 0 in between.

A shader with a loop that reads or changes an unordered access view keeps the attribute and loses its stores as before,
unless `EndsWithoutWrites` finds that its loops end without them: the loop may wait for the shader's own store, and one
that ends because the store is lost could then run for ever.

The tests are [`d3d12_early_stores`](../tests/d3d12/d3d12_early_stores.cpp) and, for the loops,
[`host_coherent_waits`](../tests/host/coherent_waits.cpp).

Not worked around: the same 16-bit view of a sign-extended bool also reaches `min` and `max` of two such values and a
third (`min(min(v1, v2), a)` is `0xffff`). Doing so would cost every integer `min` and `max` an operation, and the
values only come from comparisons a shader stores as integers; `tests/fuzz.py` still finds it in about one program in
a thousand.

The converter itself made DXBC's `udiv` with an LLVM division by a divisor that may be zero, which LLVM takes as a
promise it is not, and dropped the all-ones a division by zero gives where a `firstbithigh` read the remainder. That
was Mullion's fault, not Metal's: it divides by one where the divisor is zero, as its DXIL path did already.

## Faults other drivers report, not yet seen in Mullion

LunarG's KosmicKrisp (Vulkan on Metal 4) keeps a dated list of faults in
[its documentation](https://docs.mesa3d.org/drivers/kosmickrisp/workarounds.html). Mullion emits Metal IR (AIR)
rather than Metal Shading Language, so faults in the MSL front end do not reach it, but faults in the back-end
compiler and the hardware can. These have no Mullion workaround yet; each needs a test that shows whether it
reaches Mullion's output before one is added:

| KosmicKrisp | Fault | Where |
|---|---|---|
| KK_WORKAROUND_6 | Device memory written and read again by one thread is not coherent unless the pointer is marked coherent | macOS 26 (fixed in 27) |
| KK_WORKAROUND_13 | Metal 4's out-of-bounds guarantee for index buffers fails for 16-bit indices not 32-bit aligned (FB23291220) | macOS 26.5, 27 betas |
| KK_WORKAROUND_14 | `NaN * 0.0` folds to `0.0` under relaxed math | macOS 26.5, 27 betas |
| KK_WORKAROUND_16 | An out-of-range LOD clamps instead of reading zero | M5, macOS 27 |
| KK_WORKAROUND_18 | Stale reads after a barrier | macOS 26 (fixed in 27) |
| KK_WORKAROUND_19 | Spills to threadgroup memory read zero under `dispatchThreadsWithIndirectBuffer:` (FB25516856) | M1, M2 |

Apple's compiler aborting on a device-coherent texture access in Metal 4's AIR on the M5 Ultra
(`src/airconv/dxbc_converter.cpp`, the comment on globally coherent textures) and several `MTL4Compiler` objects used
at once corrupting the heap on macOS 26 (`device_compiler` in `src/winemetal/unix/winemetal_unix.c`,
`KK_WORKAROUND_11`, FB22683138) are faults of this kind that Mullion already avoids.
