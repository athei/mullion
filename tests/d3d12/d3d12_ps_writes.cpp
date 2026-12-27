// contract: D3D11.3 16.2: "the Pixel Shader is invoked once for each pixel covered by the primitive (pixel-frequency),
// or once per sample (sample-frequency)", which SV_SampleIndex asks for and an input at the sample alone does too.
// 16.13: "After the discard is issued, further operations on UAVs do not
// change the UAV memory". 3.5.6.4: UAV-only rendering rasterizes at ForcedSampleCount. source:
// D3D11_3_FunctionalSpec.htm, which D3D12 keeps for these rules. each run counts its pixel before a discard of every
// third pixel and after it, and adds to one total past it. a pixel or sample that the pipeline's SampleMask leaves
// out has no run (observed on Windows 26100.34034 with WARP 26100.33648). a pixel is covered when any sample of the
// standard pattern (../raster_samples.hpp) is, by ../raster.hpp's coverage. the triangle lies inside the viewport, so
// no clipping splits it.
// where the tests come first, a pixel runs once if any of its samples passes them, whichever that is: 16.12.1, "If the
// tests do not pass, the Pixel Shader is not invoked". 16.3.2: "The InputCoverage bitfield is not affected by
// depth/stencil tests". 3.5.5: a centroid is taken from the samples covered, not from those that pass. a slope in the
// depth buffer lets some samples of the pixels along it pass.
// a typed store is held to the same: a RWBuffer<uint> whose descriptor is a structured view, which Mullion stores to
// without a Metal texture, has a 1 for each pixel that ran, and for each past its discard
#include "d3d12_test.hpp"
#include "../raster_samples.hpp"
#include <bit>

static const char writes[] = R"hlsl(
StructuredBuffer<float4> positions : register(t0);
RWStructuredBuffer<uint> counts : register(u1);
RWBuffer<uint> typed : register(u2);
struct Vertex { float4 position : SV_Position; float2 at : TEXCOORD0; };
Vertex vs(uint id : SV_VertexID) {
  Vertex o = {positions[id], positions[id].xy};
  return o;
}
uint run(float4 p) {
  uint pixel = uint(p.y) * WIDTH + uint(p.x);
  InterlockedAdd(counts[pixel], 1);
  if (pixel % 3 == 0)
    discard;
  InterlockedAdd(counts[WIDTH * HEIGHT + pixel], 1);
  InterlockedAdd(counts[2 * WIDTH * HEIGHT], 1);
  return pixel;
}
float4 ps_pixel(float4 p : SV_Position) : SV_Target { return run(p); }
float4 ps_sample(float4 p : SV_Position, uint sample : SV_SampleIndex) : SV_Target { return run(p) + sample; }
float4 ps_input(float4 p : SV_Position, sample float2 at : TEXCOORD0) : SV_Target { return run(p) + at.x; }
float4 ps_window(float4 p : SV_Position, noperspective sample float2 at : TEXCOORD0) : SV_Target {
  return run(p) + at.x;
}
float4 ps_typed(float4 p : SV_Position) : SV_Target {
  uint pixel = uint(p.y) * WIDTH + uint(p.x);
  typed[pixel] = 1;
  if (pixel % 3 == 0)
    discard;
  typed[WIDTH * HEIGHT + pixel] = 1;
  return 0;
}
)hlsl";
// a slope, partly in front of a full-screen triangle at 0.5, and a clip distance across that. neither changes sides at
// a sample: their constants are half of what the rest is a multiple of there
static const char tested[] = R"hlsl(
RWStructuredBuffer<uint> counts : register(u1);
struct Placed { float4 position : SV_Position; float2 at : TEXCOORD0; };
struct Clipped { float4 position : SV_Position; float2 at : TEXCOORD0; float clip : SV_ClipDistance0; };
float2 corner(uint id) { return float2((id << 1) & 2, id & 2) * 2 - 1; }
#ifndef SLOPE
#define SLOPE 4
#endif
float4 vs_slope(uint id : SV_VertexID) : SV_Position {
  float2 p = corner(id);
  return float4(p, 0.5 + (SLOPE * p.x + 3 * p.y) / 32 + 1 / 32768.0, 1);
}
float2 place(uint id) { return (corner(id) * float2(1, -1) + 1) * SIDE / 2; }
Placed vs_flat(uint id : SV_VertexID) {
  Placed o = {float4(corner(id), 0.5, 1), place(id)};
  return o;
}
Clipped vs_clipped(uint id : SV_VertexID) {
  Clipped o = {float4(corner(id), 0.5, 1), place(id), 3 * corner(id).x - 4 * corner(id).y + 1 / 1024.0};
  return o;
}
#ifdef EARLY
[earlydepthstencil]
#endif
float4 ps_tested(float4 p : SV_Position) : SV_Target {
  InterlockedAdd(counts[uint(p.y) * SIDE + uint(p.x)], 1);
  return 0;
}
#ifdef EARLY
[earlydepthstencil]
#endif
float4 ps_coverage(float4 p : SV_Position, uint coverage : SV_Coverage) : SV_Target {
  uint pixel = uint(p.y) * SIDE + uint(p.x);
  InterlockedAdd(counts[pixel], 1);
  InterlockedOr(counts[PIXELS + pixel], coverage);
  return 0;
}
// the centroid's place in the pixel, in sixteenths
void count_at(float2 position, float2 at) {
  uint pixel = uint(position.y) * SIDE + uint(position.x);
  uint2 sixteenths = uint2(round(frac(at) * 16));
  InterlockedAdd(counts[pixel], 1);
  InterlockedOr(counts[PIXELS + pixel], sixteenths.x | sixteenths.y << 8);
}
// AT and AT_POSITION are the inputs' modifiers. EVALUATED takes the centroid in the shader, or as 2 the first sample's
// place
#ifndef AT
#define AT linear
#endif
#ifndef OF_POSITION
#define OF_POSITION 0
#endif
#ifndef AT_POSITION
#define AT_POSITION linear noperspective
#endif
#ifdef EARLY
[earlydepthstencil]
#endif
float4 ps_centroid(AT_POSITION float4 p : SV_Position, AT float2 at : TEXCOORD0) : SV_Target {
#if EVALUATED == 1
  at = EvaluateAttributeCentroid(at);
#elif EVALUATED
  at = EvaluateAttributeAtSample(at, 0);
#endif
  count_at(p.xy, OF_POSITION ? p.xy : at);
  return 0;
}
#ifdef BARYCENTRICS
#ifdef EARLY
[earlydepthstencil]
#endif
float4 ps_barycentrics(float4 p : SV_Position, AT float3 b : SV_Barycentrics) : SV_Target {
#if EVALUATED
  b = EvaluateAttributeCentroid(b);
#endif
  count_at(p.xy, b.x * place(0) + b.y * place(1) + b.z * place(2));
  return 0;
}
#endif
)hlsl";
static constexpr UINT side = 64, side_pixels = side * side;

// a pixel's count and the coverage or the centroid its run was given, with the depth and stencil tests before and after
// the shader. with some samples masked out a centroid is the first covered one of the others
static int
run_tested(const Compiler &compiler, ID3D12Device *device, ID3D12RootSignature *rs, ID3D12CommandQueue *queue,
           ID3D12CommandAllocator *allocator, ID3D12GraphicsCommandList *list) {
  std::vector<std::string> defines{"SIDE=" + std::to_string(side), "PIXELS=" + std::to_string(side_pixels)};
  // the depth rises from one of 2 samples to the other, and the first one fails. the other slope takes both or none
  auto mirrored = defines;
  mirrored.push_back("SLOPE=-4");
  const std::string slope[2] = {compiler.compile(tested, "vs_slope", "vs", defines),
                                compiler.compile(tested, "vs_slope", "vs", mirrored)};
  const std::string vs[2] = {compiler.compile(tested, "vs_flat", "vs", defines),
                             compiler.compile(tested, "vs_clipped", "vs", defines)};
  // what a shader reads
  enum { Counts, Coverage, Centroid, FirstSample = 5, Position, Barycentrics };
  static const struct {
    const char *name, *entry;
    std::vector<std::string> defines;
  } kinds[] = {{"nothing", "ps_tested", {}},
               {"SV_Coverage", "ps_coverage", {}},
               {"a centroid", "ps_centroid", {"AT=centroid"}},
               {"a centroid without perspective", "ps_centroid", {"AT=noperspective centroid"}},
               {"an evaluated centroid", "ps_centroid", {"EVALUATED=1"}},
               {"the first sample's place", "ps_centroid", {"EVALUATED=2"}},
               {"the position's centroid", "ps_centroid", {"AT_POSITION=noperspective centroid", "OF_POSITION=1"}},
               {"barycentrics at the centroid", "ps_barycentrics", {"BARYCENTRICS=1", "AT=centroid"}},
               {"barycentrics evaluated there", "ps_barycentrics", {"BARYCENTRICS=1", "EVALUATED=1"}}};
  D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options3, sizeof(options3)));
  const bool barycentrics = compiler.dxc && options3.BarycentricsSupported;
  const int count = barycentrics ? int(std::size(kinds)) : int(Barycentrics);
  std::string ps[2][std::size(kinds)];
  bool compiled = !slope[0].empty() && !slope[1].empty() && !vs[0].empty() && !vs[1].empty();
  for (auto &shaders : ps) {
    for (int kind = 0; kind < count; kind++) {
      auto more = kinds[kind].defines;
      more.insert(more.end(), defines.begin(), defines.end());
      shaders[kind] = compiler.compile(tested, kinds[kind].entry, kind < Barycentrics ? "ps" : "ps_6_1", more);
      compiled &= !shaders[kind].empty();
    }
    defines.push_back("EARLY=1");
  }
  if (!expect(compiled, "shaders did not compile"))
    return verdict();
  const UINT bytes = 2 * side_pixels * 4;
  auto counts = buffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto zeros = buffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(counts && zeros && readback, "buffers could not be made"))
    return verdict();
  void *zero;
  CHECK(zeros->Map(0, nullptr, &zero));
  memset(zero, 0, bytes);
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  const D3D12_DESCRIPTOR_HEAP_DESC rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1},
      dsvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsvs_desc, IID_PPV_ARGS(&dsvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  for (UINT samples : {1u, 2u, 4u, 8u}) {
    // Metal rasterizes 8 samples on Apple10 alone (Metal feature set tables)
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{DXGI_FORMAT_D32_FLOAT, samples};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)));
    if (!levels.NumQualityLevels && samples > 4)
      continue;
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                           {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> target, depth;
    CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&target)));
    td.Format = DXGI_FORMAT_D32_FLOAT, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                          IID_PPV_ARGS(&depth)));
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
    auto pipeline = [&](const std::string &vs, const std::string *ps, UINT mask) {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = rs;
      desc.VS = bytecode(vs);
      if (ps)
        desc.PS = bytecode(*ps);
      desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      desc.SampleMask = mask;
      desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
      desc.RasterizerState.DepthClipEnable = TRUE;
      desc.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL,
                                ps ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_ALWAYS};
      desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc = {samples, 0};
      ComPtr<ID3D12PipelineState> made;
      device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made));
      return made;
    };
    const UINT all = (1u << samples) - 1;
    const auto hide = pipeline(slope[samples == 2], nullptr, ~0u);
    for (int variant = 0; variant < 8 * count; variant++) {
      const bool clipped = variant & 1, early = variant & 2, masked = variant & 4;
      const int kind = variant / 8;
      if (masked && (samples == 1 || kind < Centroid || kind == FirstSample))
        continue;
      // of the two, the slope lets the first fail in some pixels where the other passes
      const UINT mask = !masked ? all : samples == 2 ? 0x2 : samples == 4 ? 0xc : 0x82;
      step("tests %s the shader, %s, reads %s, %s of %u samples", early ? "before" : "after",
           clipped ? "clipped" : "not clipped", kinds[kind].name, !masked ? "all" : samples == 2 ? "one" : "two",
           samples);
      const auto draw = pipeline(vs[clipped], &ps[early][kind], masked ? mask : ~0u);
      if (!expect(hide && draw, "pipelines were not made"))
        return verdict();
      CHECK(forget(readback.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator, hide.Get()));
      list->CopyResource(counts.Get(), zeros.Get());
      transition(list, counts.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
      const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
      list->SetGraphicsRootSignature(rs);
      list->SetGraphicsRootUnorderedAccessView(1, counts->GetGPUVirtualAddress());
      list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(3, 1, 0, 0);
      list->SetPipelineState(draw.Get());
      list->DrawInstanced(3, 1, 0, 0);
      transition(list, counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyResource(readback.Get(), counts.Get());
      transition(list, counts.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      const HRESULT ran = submit(device, queue, list);
      const UINT *got;
      if (!expect(ran == S_OK, "the device after the draw: %08lx", ran) ||
          FAILED(readback->Map(0, nullptr, (void **)&got)))
        return verdict();
      UINT lost = 0, more = 0, misgiven = 0, later = 0, other = 0;
      const auto pattern = raster_samples::pattern(samples);
      auto centroid = [&](UINT of) {
        of = of & mask ? of & mask : mask;
        const auto at = of == all ? std::array<int, 2>{} : pattern[std::countr_zero(of)];
        return UINT(8 + at[0]) | UINT(8 + at[1]) << 8;
      };
      for (UINT p = 0; p < side_pixels; p++) {
        UINT covered = 0, passed = 0, bit = 1;
        for (auto at : pattern) {
          // in clip space, times 512
          const int x = int(p % side * 16) + 8 + at[0] - 512, y = 512 - int(p / side * 16) - 8 - at[1];
          if (!clipped || (3 * x - 4 * y) * 2 + 1 > 0)
            covered |= bit;
          if (covered & bit && ((samples == 2 ? -4 : 4) * x + 3 * y) * 2 + 1 > 0)
            passed |= bit;
          bit <<= 1;
        }
        const UINT live = early ? passed : covered;
        const UINT kept = covered & mask;
        const bool first_fails = early && passed & kept && !(passed & kept & -kept);
        later += first_fails;
        // Metal gives a function the coverage before the tests or after them: a shader that needs the first loses these
        lost += !got[p] && live & mask && !(first_fails && kind != Counts && kind != FirstSample);
        more += got[p] > (live != 0);
        if (!got[p] || kind == Counts)
          continue;
        if (kind == FirstSample) {
          misgiven += got[side_pixels + p] != (UINT(8 + pattern[0][0]) | UINT(8 + pattern[0][1]) << 8);
          continue;
        }
        // where a distance clips some samples of a pixel, Metal's own centroid is of all of them
        if (masked ? !(covered & mask) : kind != Coverage && covered != all)
          continue;
        misgiven += got[side_pixels + p] != (kind == Coverage ? covered : centroid(covered));
        other += kind != Coverage && centroid(passed) != centroid(covered);
      }
      readback->Unmap(0, nullptr);
      expect(!lost && !more, "%u pixels wrote nothing and %u too much", lost, more);
      expect(!misgiven, "%u pixels were given another %s", misgiven, kind == Coverage ? "coverage" : "place");
      // with samples masked out, and with 2, they are the pixels whose first sample fails, which write nothing
      expect(!early || samples <= 2 || masked || kind < Centroid || kind == FirstSample || other,
             "no centroid would move with the samples that pass");
      expect(!early || std::popcount(mask) == 1 || later, "no pixel's first covered sample fails where another passes");
    }
  }
  return 0;
}

int
main(int argc, char **argv) {
  using namespace raster;
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const std::vector<std::string> defines{"WIDTH=" + std::to_string(width), "HEIGHT=" + std::to_string(height)};
  auto vs = compiler.compile(writes, "vs", "vs", defines);
  // what makes a shader run per sample, if it does
  enum Frequency { Pixel, Index, Input, Window };
  constexpr int Typed = Window + 1;
  static const char *const frequencies[] = {"pixel frequency", "sample frequency by SV_SampleIndex",
                                            "sample frequency by an input",
                                            "sample frequency by an input without perspective"};
  std::string ps[] = {compiler.compile(writes, "ps_pixel", "ps", defines),
                      compiler.compile(writes, "ps_sample", "ps", defines),
                      compiler.compile(writes, "ps_input", "ps", defines),
                      compiler.compile(writes, "ps_window", "ps", defines),
                      compiler.compile(writes, "ps_typed", "ps", defines)};
  bool compiled = !vs.empty();
  for (auto &code : ps)
    compiled &= !code.empty();
  if (!expect(compiled, "shaders did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_SRV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}
  };
  params[1].Descriptor.ShaderRegister = 1;
  const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2};
  params[2].DescriptorTable = {1, &range};
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  auto c = base("inner triangle with partly covered edge pixels");
  c.vertices = {vertex(1.3f, 1.1f), vertex(width - 1.3f, 2.2f), vertex(2.1f, height - 1.4f)};
  auto positions = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, c.vertices.size() * sizeof(Color),
                          D3D12_RESOURCE_STATE_GENERIC_READ);
  Color *mapped;
  CHECK(positions->Map(0, nullptr, (void **)&mapped));
  for (size_t i = 0; i < c.vertices.size(); i++)
    mapped[i] = c.vertices[i].position;
  const UINT pixels = width * height, words = 2 * pixels + 1;
  auto counts = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, words * 4, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, words * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, words * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  void *zero;
  CHECK(zeros->Map(0, nullptr, &zero));
  memset(zero, 0, words * 4);
  ComPtr<ID3D12DescriptorHeap> views;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  D3D12_UNORDERED_ACCESS_VIEW_DESC structured{DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
  structured.Buffer = {0, words, 4};
  device->CreateUnorderedAccessView(counts.Get(), nullptr, &structured, views->GetCPUDescriptorHandleForHeapStart());
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap)));
  const auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  const DXGI_FORMAT colour = DXGI_FORMAT_R8G8B8A8_UNORM;
  struct Mode {
    UINT samples;
    bool uav_only;
    Frequency frequency;
    UINT mask = ~0u;
    bool typed = false;
  };
  std::vector<Mode> modes;
  for (UINT samples : {1u, 2u, 4u, 8u})
    for (auto frequency : {Pixel, Index, Input, Window})
      modes.push_back({samples, false, frequency});
  // some have no sample of a target of 2 or 4
  for (UINT samples : {2u, 4u, 8u})
    for (auto frequency : {Pixel, Index, Input})
      for (UINT mask : {0x6u, 0x8u, 0xcu, 0x1u, 0x10u})
        modes.push_back({samples, false, frequency, mask});
  modes.push_back({1, false, Pixel, 0x2});
  // sample-frequency runs are invalid without render targets (3.5.6.4)
  for (UINT samples : {0u, 4u, 8u})
    modes.push_back({samples, true, Pixel});
  // 0x2 has no sample of a target of 1, 0x10 none of one of 4, and 0x8 none of some pixels at the edges
  for (auto [samples, mask] : std::initializer_list<std::pair<UINT, UINT>>{
           {1, ~0u}, {1, 0x2}, {4, ~0u}, {4, 0x8}, {4, 0x10}})
    modes.push_back({samples, false, Pixel, mask, true});
  for (auto mode : modes) {
    step("%u samples, %s, %s, sample mask %#x%s", mode.samples, mode.uav_only ? "UAVs alone" : "render target",
         frequencies[mode.frequency], mode.mask, mode.typed ? ", typed stores through a structured view" : "");
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{colour, std::max(mode.samples, 1u)};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)));
    // 4x is required of every render target format, 8x is optional (format support for feature level 11_0
    // hardware): Metal rasterizes 8 samples on Apple10 alone (Metal feature set tables)
    if (!levels.NumQualityLevels && mode.samples > 4)
      continue;
    if (!expect(levels.NumQualityLevels, "%ux is not supported", mode.samples))
      continue;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.Get();
    desc.VS = bytecode(vs), desc.PS = bytecode(ps[mode.typed ? Typed : mode.frequency]);
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = mode.mask;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.ForcedSampleCount = mode.uav_only ? mode.samples : 0;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = !mode.uav_only, desc.RTVFormats[0] = mode.uav_only ? DXGI_FORMAT_UNKNOWN : colour;
    desc.SampleDesc = {mode.uav_only ? 1 : mode.samples, 0};
    ComPtr<ID3D12PipelineState> pipeline;
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
    ComPtr<ID3D12Resource> target;
    if (!mode.uav_only) {
      const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, colour, {mode.samples, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&target)));
      device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    }
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pipeline.Get()));
    list->CopyResource(counts.Get(), zeros.Get());
    transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    const D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
    ID3D12DescriptorHeap *heaps[] = {views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetGraphicsRootDescriptorTable(2, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootShaderResourceView(0, positions->GetGPUVirtualAddress());
    list->SetGraphicsRootUnorderedAccessView(1, counts->GetGPUVirtualAddress());
    list->OMSetRenderTargets(!mode.uav_only, mode.uav_only ? nullptr : &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(UINT(c.vertices.size()), 1, 0, 0);
    transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(readback.Get(), counts.Get());
    transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
    const UINT *got;
    if (!expect(ran == S_OK, "the device after the draw: %08lx", ran) ||
        FAILED(readback->Map(0, nullptr, (void **)&got)))
      return verdict();

    std::vector<std::vector<Color>> coverage;
    for (auto p : raster_samples::pattern(std::max(mode.samples, 1u)))
      coverage.push_back(expected(c, double(p[0]) / sample_grid, double(p[1]) / sample_grid));
    unsigned wrong = 0, kept = 0, partial = 0, left_out = 0;
    for (UINT p = 0; p < pixels; p++) {
      unsigned all = 0, covered = 0;
      for (size_t sample = 0; sample < coverage.size(); sample++) {
        const bool in = coverage[sample][p][0] != 0;
        all += in;
        covered += in && mode.mask >> sample & 1;
      }
      partial += all && all < coverage.size();
      left_out += all && !covered;
      unsigned runs = mode.frequency ? covered : covered != 0, after = p % 3 ? runs : 0;
      kept += after;
      if ((got[p] != runs || got[pixels + p] != after) && wrong++ < 4)
        expect(false, "pixel %u,%u: %u runs and %u after the discard, want %u and %u", p % width, p / width, got[p],
               got[pixels + p], runs, after);
    }
    expect(!wrong, "%u pixels ran or wrote a wrong number of times", wrong);
    expect(mode.typed || got[2 * pixels] == kept, "%u added past the discard, want %u", got[2 * pixels], kept);
    expect(mode.samples < 2 || partial, "no pixel is partly covered at %u samples", mode.samples);
    expect(mode.mask == ~0u || left_out, "the sample mask %#x leaves out no covered pixel", mode.mask);
    readback->Unmap(0, nullptr);
  }
  if (int failed = run_tested(compiler, device.Get(), rs.Get(), queue.Get(), allocator.Get(), list.Get()))
    return failed;
  return verdict();
}
