// a loop that reads globallycoherent memory sees what another threadgroup of the dispatch stores there, with no barrier
// in the loop: "RWTexture2D objects can be prefixed with the storage class globallycoherent. This storage class causes
// memory barriers and syncs to flush data across the entire GPU such that other groups can see writes"
// (https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/sm5-object-rwtexture2d, and the pages of RWBuffer,
// RWStructuredBuffer and RWByteAddressBuffer).
// each thread of a group waits for the group before it, whose number is lower, so it was started first, and then
// stores its own group's flag. a wait ends after `turns` turns without the flag, which is a wrong result: none takes
// more than some hundred where the store is seen
// - shape 0: the loop only reads, always the same texel. fxc moves this read in front of the loop in shader model 5.0,
//   where no driver can help, so D3D11 starts with shape 1
// - shape 1: the same, but the address depends on the turn as far as the compiler knows
// - shape 2: each turn stores to a texel of the thread's own before the read
// - shape 3: and does an atomic on that texel before the store. fxc drops it in shader model 5.0
// - shape 4: shape 1, but what was read gets to the loop's condition through groupshared memory, whose index the
//   compiler cannot tell is the one just written
// - shapes 5 and 6: shape 1 on RWBuffer<uint64_t>, where an add raises the flag, in 6 one whose result is used. only
//   from shader model 6.6 on
#pragma once

namespace coherent_waits {
constexpr UINT groups = 64, threads = 64, turns = 65536, shapes = 5, wide_shapes = 2;
// the flags, and a texel for each thread, 64 to a row
constexpr UINT width = 64, height = 65, elements = width * height;
static const char *const kinds[] = {"texture", "typed buffer", "structured buffer", "raw buffer"};
// threads that saw the flag, threads that gave up, and the most turns one took
enum { Saw, GaveUp, Most, Results };

static const char hlsl[] = R"hlsl(
#if KIND == 0
globallycoherent RWTexture2D<uint> memory : register(u0);
#define AT(i) memory[uint2((i) & 63, (i) >> 6)]
#elif KIND == 1
#if SHAPE < 5
globallycoherent RWBuffer<uint> memory : register(u0);
#else
globallycoherent RWBuffer<uint64_t> memory : register(u0);
#endif
#define AT(i) memory[i]
#elif KIND == 2
globallycoherent RWStructuredBuffer<uint> memory : register(u0);
#define AT(i) memory[i]
#else
globallycoherent RWByteAddressBuffer memory : register(u0);
#endif
#if KIND < 3
uint load(uint i) { return uint(AT(i)); }
void store(uint i, uint value) { AT(i) = value; }
void add(uint i) { InterlockedAdd(AT(i), 1); }
#else
uint load(uint i) { return memory.Load(i * 4); }
void store(uint i, uint value) { memory.Store(i * 4, value); }
void add(uint i) { memory.InterlockedAdd(i * 4, 1); }
#endif
RWStructuredBuffer<uint> result : register(u1);
groupshared uint shared_seen[THREADS];
[numthreads(THREADS, 1, 1)] void main(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
  uint turn = 0, seen = group.x == 0, own = (group.x + 1) * THREADS + lane;
  [loop] while (!seen && turn < TURNS) {
#if SHAPE == 3
    add(own);
#endif
#if SHAPE == 2 || SHAPE == 3
    store(own, turn);
#endif
#if SHAPE == 1 || SHAPE >= 5
    seen = load(group.x - 1 + turn / TURNS);
#elif SHAPE == 4
    shared_seen[lane] = load(group.x - 1 + turn / TURNS);
    seen = shared_seen[lane ^ (turn / TURNS)];
#else
    seen = load(group.x - 1);
#endif
    turn++;
  }
#if SHAPE == 5
  InterlockedAdd(AT(group.x), 1);
#elif SHAPE == 6
  uint64_t before;
  InterlockedAdd(AT(group.x), 1, before);
  if (before >= THREADS) seen = 0;
#else
  store(group.x, 1);
#endif
  InterlockedAdd(result[seen ? 0 : 1], 1);
  InterlockedMax(result[2], turn);
}
)hlsl";

inline std::vector<std::string>
defines(UINT kind, UINT shape) {
  return {"KIND=" + std::to_string(kind), "SHAPE=" + std::to_string(shape), "THREADS=" + std::to_string(threads),
          "TURNS=" + std::to_string(turns)};
}

inline void
check(const UINT *got, UINT kind, UINT shape) {
  expect(got[Saw] == groups * threads && !got[GaveUp],
         "%s, shape %u: %u of %u threads saw the flag of the group before, %u gave up, most turns %u", kinds[kind],
         shape, got[Saw], groups * threads, got[GaveUp], got[Most]);
}
} // namespace coherent_waits
