// of d3d12_depth_bias_unclipped: the shaders whose triangles cover the target at
// z / w = 0.25, by the stage that is last before the rasterizer, and the depth a D24 target has to hold.
// D3D11.3 15.10: a UNORM target's bias is DepthBias * r, r the format's least value above 0, whatever the primitive's
// depth, and 15.6 clamps the sum to the viewport's depth range with depth clip off too. a float target's unit at 0.25
// is half of D24's.
#pragma once
#include <cmath>
#include <cstdint>

namespace depth_bias_unclipped {
constexpr char hlsl[] = R"hlsl(
#ifndef W
#define W 1
#endif
float4 position(uint id) {
  return float4(float2((id << 1) & 2, id & 2) * 2 - 1, 0.25, 1) * W;
}
float4 vs(uint id : SV_VertexID) : SV_Position { return position(id); }
// a cull distance no vertex fails: a mesh stage passes the triangle on
void vs_cull(uint id : SV_VertexID, out float4 p : SV_Position, out float c : SV_CullDistance) {
  p = position(id);
  c = 1;
}
struct Point { float4 p : POSITION; };
Point vs_patch(uint id : SV_VertexID) {
  Point o = { position(id) };
  return o;
}
struct Factors { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
Factors factors() {
  Factors f = { { 1, 1, 1 }, 1 };
  return f;
}
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("factors")]
Point hs(InputPatch<Point, 3> patch, uint i : SV_OutputControlPointID) { return patch[i]; }
[domain("tri")]
float4 ds(Factors f, float3 at : SV_DomainLocation, const OutputPatch<Point, 3> patch) : SV_Position {
  return patch[0].p * at.x + patch[1].p * at.y + patch[2].p * at.z;
}
#ifdef MESH
struct Vertex { float4 p : SV_Position; };
[outputtopology("triangle")] [numthreads(3, 1, 1)]
void ms(uint i : SV_GroupIndex, out indices uint3 triangles[1], out vertices Vertex vertices_[3]) {
  SetMeshOutputCounts(3, 1);
  if (!i)
    triangles[0] = uint3(0, 1, 2);
  vertices_[i].p = position(i);
}
#endif
)hlsl";

constexpr int bias = 1000;
// a position's w, a power of two: scaling by it rounds nothing
constexpr const char *far_w = "W=1024";

enum class Stage { Vertex, FarVertex, Culled, Domain, Mesh, Count };

struct Range {
  float low, high;
};
struct Draw {
  const char *what;
  Stage stage;
  bool clip;
  Range ranges[2]; // of viewports 0 and 1; primitives take viewport 0
  unsigned viewports;
  bool checked = true, strip = false;
};
// each draw keeps what the one before it left set, so a change of the viewports or of depth clip alone has to reach the
// bias. through viewports of different ranges Mullion counts a float target's unit: that draw only has to leave the next
// one right
constexpr Draw draws[] = {
    {"a vertex shader's triangle", Stage::Vertex, false, {{0, 1}}, 1},
    {"a vertex shader's triangle, half the depth range", Stage::Vertex, false, {{0.25f, 0.75f}}, 1},
    {"a reversed depth range", Stage::Vertex, false, {{0.5f, 0}}, 1},
    {"an empty depth range", Stage::Vertex, false, {{0.5f, 0.5f}}, 1},
    {"viewports of different depth ranges", Stage::Vertex, false, {{0, 1}, {0, 0.5f}}, 2, false},
    {"two viewports of one depth range", Stage::Vertex, false, {{0, 1}, {0, 1}}, 2},
    {"depth clip on", Stage::Vertex, true, {{0, 1}}, 1},
    {"depth clip off again", Stage::Vertex, false, {{0, 1}}, 1},
    {"w far from 1", Stage::FarVertex, false, {{0, 1}}, 1},
    {"a mesh stage that passes the triangle on", Stage::Culled, false, {{0, 1}}, 1},
    {"a mesh stage that passes a strip's triangle on", Stage::Culled, false, {{0, 1}}, 1, true, true},
    {"a domain shader's triangle", Stage::Domain, false, {{0, 1}}, 1},
    {"a mesh shader's triangle", Stage::Mesh, false, {{0, 1}}, 1},
};

inline double
expected(const Draw &draw) {
  constexpr double max = (1 << 24) - 1;
  auto [low, high] = draw.ranges[0];
  const double biased = (low + 0.25 * (high - low)) * max + bias;
  return std::fmin(std::fmax(biased, std::fmin(low, high) * max), std::fmax(low, high) * max);
}
// D3D11.3 3.2.3.6, integer-side ULP tolerance
inline bool
matches(uint32_t got, double want) {
  return std::abs(got - want) <= 0.6;
}
} // namespace depth_bias_unclipped
