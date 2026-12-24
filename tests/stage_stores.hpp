// the shaders of d3d12_stage_stores: one shader stage stores to a texture UAV, and every texel
// it stores to ends as 2
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// a vertex shader alone, before a geometry shader and before a hull shader, which Metal runs as different functions, a
// hull shader's patch constant function, a domain, a geometry, a pixel and a compute shader, a domain shader before a
// geometry shader, which one Metal function runs, and a vertex shader before one that takes a line strip, which has
// each of its stores and atomics in a branch of its own if it is DXBC
static const char *const store_stages[] = {"vs", "vs-gs", "vs-hs", "hs", "ds",
                                           "gs", "ps",    "cs",    "ds-gs", "vs-gs-strip"};
enum StoreStage { StoreVS, StoreVSBeforeGS, StoreVSBeforeHS, StoreHS, StoreDS, StoreGS, StorePS, StoreCS,
                  StoreDSBeforeGS, StoreVSBeforeGSStrip, StoreStages };
// each invocation stores to a row of its own:
// - twice: two loops over the row
// - once: one loop over it
// - masked: one loop, whose texels the converter cannot tell apart
// - alone: one store, in no loop
// - read: a loop that stores, then one that reads what it stored and stores again
// - again: one loop that stores to each texel twice
// - atomic: one loop that stores to each texel and adds to it
// - pair: stores to each of eight texels twice, in no loop
// 256 invocations each store to the same 128x128 texels, or as many as an argument says, which a GPU can take too
// long for:
// - long: once each
// - long-masked: as masked
// - long-read: each is read after it is stored to, and stored to again
// 65536 invocations each store to eight texels of their own, 256 rows apart:
// - few: two loops over them
// - branch: the same, the first in a branch
// as pair or twice again:
// - chain: pair in a branch, and more blocks behind it than LLVM looks through
// - indexed: twice, through an array of UAVs at an index from before the loops, which D3D11 has not
// - unwritten: twice, but no store runs and no UAV is there
// and as atomic:
// - added: one loop that adds to each texel and stores to it
static const char *const store_forms[] = {"twice", "once", "masked", "alone", "read", "again", "atomic", "pair",
                                          "long", "long-masked", "long-read", "few", "branch", "chain", "indexed",
                                          "unwritten", "added"};
enum StoreForm { StoreTwice, StoreOnce, StoreMasked, StoreAlone, StoreRead, StoreAgain, StoreAtomic, StorePair,
                 StoreLong, StoreLongMasked, StoreLongRead, StoreFew, StoreBranch, StoreChain, StoreIndexed,
                 StoreUnwritten, StoreAdded, StoreForms };

static const char store_hlsl[] = R"hlsl(
#if FORM == 14
RWTexture2D<uint> images[2] : register(u1);
#define image images[one]
#else
RWTexture2D<uint> image : register(u1);
#endif
cbuffer Constants : register(b0) { uint one; }
static uint nothing = 0;
void stores(uint row) {
  uint i;
#if FORM == 0 || FORM == 14
  for (i = 0; i < 256; i++) image[uint2((i * one) & 255, row)] = 1;
  for (i = 0; i < 256; i++) image[uint2((i * one) & 255, row)] = 2;
#elif FORM == 1
  for (i = 0; i < 256; i++) image[uint2(i, row)] = 2;
#elif FORM == 2
  for (i = 0; i < 256; i++) image[uint2((i * one) & 255, row)] = 2;
#elif FORM == 3
  image[uint2(0, row)] = 2;
#elif FORM == 4
  for (i = 0; i < 256; i++) image[uint2(i, row)] = 1;
  for (i = 0; i < 256; i++) image[uint2(i, row)] = image[uint2(i, row)] + 1;
#elif FORM == 5
  for (i = 0; i < 256; i++) {
    image[uint2(i, row)] = 1;
    image[uint2(i * one, row)] = 2;
  }
#elif FORM == 6
  for (i = 0; i < 256; i++) {
    image[uint2(i, row)] = 1;
    InterlockedAdd(image[uint2(i * one, row)], 1);
  }
#elif FORM == 7
  [unroll] for (i = 0; i < 8; i++) {
    image[uint2(i, row)] = 1;
    image[uint2(i * one, row)] = 2;
  }
#elif FORM == 11 || FORM == 12
#if FORM == 12
  [branch] if (one == 1)
#endif
    [loop] for (i = 0; i < 8; i++) image[uint2(row & 255, (row >> 8) + i * 256)] = 1;
  [loop] for (i = 0; i < 8; i++) image[uint2(row & 255, (row >> 8) + i * one * 256)] = 2;
#elif FORM == 13
  [branch] if (one != 0)
    [unroll] for (i = 0; i < 8; i++) {
      image[uint2(i, row)] = 1;
      image[uint2(i * one, row)] = 2;
    }
  [unroll] for (i = 0; i < 40; i++)
    [branch] if (row * (one - 1) == i + 1) nothing += uint(abs(sin(float(row + i))) * 9);
#elif FORM == 15
  [loop] for (i = 0; i < 256; i++)
    [branch] if (one == 0) image[uint2(i, row)] = 1;
  [loop] for (i = 0; i < 256; i++)
    [branch] if (one == 0) image[uint2(i * one, row)] = 2;
#elif FORM == 16
  for (i = 0; i < 256; i++) {
    InterlockedAdd(image[uint2(i, row)], 1);
    image[uint2(i * one, row)] = 2;
  }
#else
  for (uint y = 0; y < SIDE; y++)
    for (i = 0; i < SIDE; i++) {
#if FORM == 8
      image[uint2(i, y)] = 2;
#elif FORM == 9
      image[uint2((i * one) & (SIDE - 1), y)] = 2;
#else
      image[uint2(i, y)] = 2;
      image[uint2(i, y)] = image[uint2(i, y)];
#endif
    }
#endif
}
[numthreads(1, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) { stores(id.x); }
struct V { float4 position : SV_Position; nointerpolation uint row : ROW; };
V vs(uint id : SV_VertexID) {
  V v;
#if STAGE <= 2 || STAGE == 9
  stores(id);
#endif
  v.position = float4(2, 2, 0, 1);
#if STAGE == 6
  v.position = float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
#endif
  v.row = id + nothing;
  return v;
}
struct F { float edge[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
F factors(InputPatch<V, 1> p, uint id : SV_PrimitiveID) {
  F f;
#if STAGE == 3
  stores(id);
#endif
  f.edge[0] = f.edge[1] = f.edge[2] = f.inside = 1 + nothing;
  return f;
}
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(1)]
[patchconstantfunc("factors")] V hs(InputPatch<V, 1> p, uint i : SV_OutputControlPointID) { return p[i]; }
[domain("tri")] V ds(F f, float3 at : SV_DomainLocation, const OutputPatch<V, 1> p) {
#if STAGE == 4 || STAGE == 8
  uint corner = at.y > .5 ? 1 : at.z > .5 ? 2 : 0;
  stores(p[0].row * 3 + corner);
#endif
  V v = p[0];
  v.row += nothing;
  return v;
}
#if STAGE == 8
[maxvertexcount(1)] void gs(triangle V v[3], inout PointStream<V> stream) {
#elif STAGE == 9
[maxvertexcount(1)] void gs(line V v[2], inout PointStream<V> stream) {
#else
[maxvertexcount(1)] void gs(point V v[1], inout PointStream<V> stream) {
#endif
#if STAGE == 5
  stores(v[0].row);
#endif
  v[0].position.x += v[0].row + nothing; // not a pass-through
  stream.Append(v[0]);
}
float4 ps(V v) : SV_Target {
#if STAGE == 6
  stores(uint(v.position.y));
#endif
  return 1 + nothing;
}
)hlsl";

static constexpr UINT store_size = 256, store_rounds = 8;

struct StoreCase {
  int stage, form, side = 128;

  std::string name() const { return std::string(store_stages[stage]) + " " + store_forms[form]; }
  std::vector<std::string> defines() const {
    return {"STAGE=" + std::to_string(stage), "FORM=" + std::to_string(form), "SIDE=" + std::to_string(side)};
  }
  bool domain() const { return stage == StoreDS || stage == StoreDSBeforeGS; }
  bool patches() const { return stage == StoreVSBeforeHS || stage == StoreHS || domain(); }
  bool geometry() const { return stage == StoreVSBeforeGS || stage == StoreGS || stage == StoreDSBeforeGS || strip(); }
  bool strip() const { return stage == StoreVSBeforeGSStrip; }
  bool is_wide() const { return form == StoreFew || form == StoreBranch; }
  bool is_long() const { return form >= StoreLong && form <= StoreLongRead; }
  // vertices or patches: a patch's three corners each store
  UINT count() const {
    const UINT invocations = is_wide() ? store_size * store_size : store_size;
    return stage == StorePS ? 3 : domain() ? invocations / 3 : invocations;
  }
  UINT height() const { return is_wide() ? 8 * store_size : store_size; }
  UINT rows() const { return is_long() ? side : is_wide() ? height() : domain() ? store_size / 3 * 3 : store_size; }
  UINT columns() const {
    return is_long() ? side : form == StoreAlone ? 1 : form == StorePair || form == StoreChain ? 8 : store_size;
  }
  // whether an invocation has the texel, of those rows and columns
  bool has(UINT x, UINT y) const {
    return !is_wide() || y % store_size * store_size + x < count() * (domain() ? 3 : 1);
  }
  UINT value() const { return form == StoreUnwritten ? 0 : 2; }
  // the stages that become a vertex, object or mesh function
  bool vertex_type() const { return stage != StorePS && stage != StoreCS; }
  // whether Mullion keeps the order of the stores. of two in one loop of these stages it does not
  // (UnorderedAccessViewInfo::stores_again)
  bool ordered() const { return !vertex_type() || form != StoreAgain; }
  // without arguments. a pixel and a compute shader have no need of the wide forms: they lose stores of the others. of
  // a strip only the form that ends as 2 however often an invocation runs
  bool runs() const {
    return ordered() && !is_long() && (vertex_type() || !is_wide()) && (!strip() || form == StoreAdded);
  }

  // what the draws took on the GPU, in ms
  void report(std::vector<double> times) const {
    std::sort(times.begin(), times.end());
    if (!times.empty())
      printf("time: %s: %.3f ms, %.3f to %.3f in %zu draws\n", name().c_str(), times[times.size() / 2], times.front(),
             times.back(), times.size());
  }
};

// the case two arguments name, a third is the long forms' width and height, a power of two up to store_size. without
// arguments all whose stores Mullion orders but the long ones, which can hang a slower GPU
inline std::vector<StoreCase>
store_cases(int argc, char **argv) {
  const bool all = argc < 2;
  std::vector<StoreCase> cases;
  for (int s = 0; s < StoreStages; s++)
    for (int f = 0; f < StoreForms; f++)
      if (all ? StoreCase{s, f}.runs()
              : !strcmp(argv[0], store_stages[s]) && !strcmp(argv[1], store_forms[f]))
        cases.push_back({s, f, argc > 2 ? atoi(argv[2]) : 128});
  return cases;
}
