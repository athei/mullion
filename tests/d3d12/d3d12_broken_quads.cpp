// contract: a pixel shader that samples at an input after some lanes of its quad have returned reads the LOD of the
// whole quad. derivatives of shader inputs "are defined in [non-uniform] flow control" (D3D11.3 16.8.2), and an
// implicit LOD is made of them (7.18.11). one quad covers a 2x2 target with a footprint of 4x4 texels, or of 16x1 under
// MaxAnisotropy 4, so the LOD is 2 in each lane, and 3 with a bias of 1 or twice the footprint. samples in a row are of
// one sampler at two addresses, then of another sampler. mip m of each texture holds m and the filters are linear
// between mips (7.18.10), so a sample reads its LOD; a comparison passes where the reference is below the texel (LESS),
// so references half a mip on either side of the expected LOD tell it apart. every set of lanes that returns first,
// short of all four, is drawn, and the lanes that returned write nothing.
//
// the rest of the picture is not to change: in a quad that no lane left, the shader reads the same bits as one without
// the return, from noise with a perspective that has many LODs, through a sampler of each filter.
#include "d3d12_test.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

static const char hlsl[] = R"hlsl(
Texture2D<float> flat : register(t0);
Texture2D<float> noise : register(t1);
Texture2D<float> depth : register(t2);
TextureCube<float> cube : register(t3);
SamplerState s[4] : register(s0);
SamplerComparisonState c : register(s4);
cbuffer Draw : register(b0) { uint leaving; float bias; float below; float above; float size; };
RWStructuredBuffer<float4> output : register(u0);
struct V { float2 even : EVEN; float2 twice : TWICE; float2 slim : SLIM; float3 to : TO; float4 pos : SV_Position; };
V vs(uint id : SV_VertexID) {
  V v;
  float2 at = float2(id == 1 ? 3 : -1, id == 2 ? 3 : -1);
  v.pos = float4(at, 0, 1);
  v.even = at * 4 / size;
  v.twice = at * 8 / size;
  v.slim = at * float2(16, 1) / size;
  v.to = float3(at * 8 / size, 1);
  return v;
}
uint lane_of(V v) { return (uint(v.pos.x) & 1) + (uint(v.pos.y) & 1) * 2; }
void ps(V v) {
  uint lane = lane_of(v);
  if (leaving >> lane & 1)
    return;
  uint at = (leaving * 4 + lane) * 3;
  output[at] = float4(flat.Sample(s[1], v.even), flat.Sample(s[1], v.twice), flat.Sample(s[3], v.slim),
                      flat.SampleBias(s[3], v.slim, bias));
  output[at + 1] = float4(flat.SampleBias(s[1], v.even, bias), depth.SampleCmp(c, v.even, below),
                          depth.SampleCmp(c, v.even, above), cube.Sample(s[1], v.to));
  // its bits are chosen by a movc in DXBC. the shader computes this address, so only the whole quad's LOD is defined
  float2 chosen = leaving > 99 ? 0 : v.even;
  output[at + 2] = float4(cube.SampleBias(s[1], v.to, bias), flat.Sample(s[1], chosen), 0, 0);
}
V vs_picture(uint id : SV_VertexID) {
  V v;
  float2 at = float2(id == 1 ? 3 : -1, id == 2 ? 3 : -1);
  float w = id == 0 ? 1 : id == 1 ? 9 : 25;
  v.pos = float4(at * w, 0, w);
  v.even = at * w * 0.4;
  v.twice = at * w * float2(0.2, 0.7);
  v.slim = at.yx * w * float2(0.9, 0.1);
  v.to = float3(at * w * 0.3, 1);
  return v;
}
void ps_picture(V v) {
  uint2 at = uint2(v.pos.xy);
  uint quad = at.y / 2 * (PIXELS / 2) + at.x / 2;
  if (LEAVES && quad % 3 == 0 && ((quad / 3) % 16 >> lane_of(v) & 1))
    return;
  uint to = (at.y * PIXELS + at.x) * 6;
  [unroll] for (uint i = 0; i < 4; i++)
    output[to + i] = float4(noise.Sample(s[i], v.even), noise.SampleBias(s[i], v.slim, bias),
                            noise.Sample(s[i], v.slim, int2(0, 0), above),
                            noise.Sample(s[i], v.twice));
  output[to + 4] = float4(depth.SampleCmp(c, v.even, 0.1), depth.SampleCmp(c, v.slim, 0.2), cube.Sample(s[1], v.to),
                          cube.SampleBias(s[3], v.to, bias));
  output[to + 5] = float4(flat.Sample(s[1], v.twice), flat.Sample(s[1], v.even), flat.Sample(s[3], v.slim), 1);
}
)hlsl";

using Record = std::array<float, 4>;

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  constexpr UINT pixels = 128, sets = 15, records = 3, picture_records = 6;
  auto compile = [&](const char *entry, const char *stage, const char *leaves) {
    return compiler.compile(hlsl, entry, stage, {"PIXELS=" + std::to_string(pixels), std::string("LEAVES=") + leaves});
  };
  const std::string shaders[][2] = {
      {compile("vs", "vs", "1"), compile("ps", "ps", "1")},
      {compile("vs_picture", "vs", "1"), compile("ps_picture", "ps", "0")},
      {compile("vs_picture", "vs", "1"), compile("ps_picture", "ps", "1")},
  };
  for (auto &pair : shaders)
    if (!expect(!pair[0].empty() && !pair[1].empty(), "HLSL did not compile"))
      return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  constexpr UINT size = 256, mips = std::bit_width(size), faces = 6;
  constexpr float depth_scale = 16;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  auto texture = [&](DXGI_FORMAT format, UINT16 layers, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, layers, mips, format, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> res;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&res));
    return res;
  };
  // the faces of the cube, the first of which is the 2D texture, and the noise behind them
  auto color = texture(DXGI_FORMAT_R32_FLOAT, faces + 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  auto depth = texture(DXGI_FORMAT_R32_TYPELESS, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                       D3D12_RESOURCE_STATE_DEPTH_WRITE);
  if (!expect(color && depth, "textures were not created"))
    return verdict();
  constexpr UINT layers = faces + 1, subresources = layers * mips;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[subresources];
  UINT64 color_bytes;
  auto color_desc = color->GetDesc();
  device->GetCopyableFootprints(&color_desc, 0, subresources, 0, footprints, nullptr, nullptr, &color_bytes);

  // the quad's records, then the picture without and with the return
  constexpr UINT quad_records = sets * 4 * records, picture = pixels * pixels * picture_records,
                 bytes = (quad_records + 2 * picture) * sizeof(Record);
  constexpr UINT first_records[] = {0, quad_records, quad_records + picture};
  const float before = -99; // which no lane writes
  const UINT64 upload_bytes = std::max<UINT64>(color_bytes, bytes);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, upload_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto cleared = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto output = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && cleared && output && readback, "buffers were not created"))
    return verdict();
  CHECK(forget(readback.Get()));
  float *before_all;
  CHECK(cleared->Map(0, nullptr, (void **)&before_all));
  std::fill_n(before_all, bytes / sizeof(float), before);
  cleared->Unmap(0, nullptr);
  char *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  uint32_t random = 1;
  for (UINT i = 0; i < subresources; i++)
    for (UINT y = 0; y < footprints[i].Footprint.Height; y++) {
      auto row = (float *)(mapped + footprints[i].Offset + y * footprints[i].Footprint.RowPitch);
      for (UINT x = 0; x < footprints[i].Footprint.Width; x++) {
        random = random * 1664525 + 1013904223;
        row[x] = i / mips < faces ? float(i % mips) : float(random >> 8) / float(1 << 24);
      }
    }
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> views, samplers, dsvs;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&samplers)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, mips};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&dsvs)));
  auto at = [&](ID3D12DescriptorHeap *h, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{h->GetCPUDescriptorHandleForHeapStart().ptr +
                                       i * device->GetDescriptorHandleIncrementSize(type)};
  };
  D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D,
                                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
  srv.Texture2D.MipLevels = mips;
  device->CreateShaderResourceView(color.Get(), &srv, at(views.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0));
  device->CreateShaderResourceView(depth.Get(), &srv, at(views.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2));
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
  srv.TextureCube = {0, mips, 0};
  device->CreateShaderResourceView(color.Get(), &srv, at(views.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3));
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  srv.Texture2DArray = {0, mips, faces, 1, 0, 0};
  device->CreateShaderResourceView(color.Get(), &srv, at(views.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1));
  const D3D12_FILTER filters[] = {D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
                                  D3D12_FILTER_ANISOTROPIC, D3D12_FILTER_ANISOTROPIC,
                                  D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR};
  const UINT anisotropy[] = {1, 1, 16, 4, 1};
  for (UINT i = 0; i < std::size(filters); i++) {
    D3D12_SAMPLER_DESC desc{filters[i], D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                            D3D12_TEXTURE_ADDRESS_MODE_WRAP, 0, anisotropy[i], D3D12_COMPARISON_FUNC_LESS};
    desc.MaxLOD = D3D12_FLOAT32_MAX;
    device->CreateSampler(&desc, at(samplers.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, i));
  }

  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 5}};
  D3D12_ROOT_PARAMETER params[4] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}};
  params[0].Constants = {0, 0, 5};
  params[2].DescriptorTable = {1, &ranges[0]};
  params[3].DescriptorTable = {1, &ranges[1]};
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  if (!expect(bool(rs), "root signature"))
    return verdict();
  ComPtr<ID3D12PipelineState> pipelines[std::size(shaders)];
  for (UINT i = 0; i < std::size(shaders); i++) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(shaders[i][0]), bytecode(shaders[i][1])};
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleDesc = {1, 0};
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[i])));
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  for (UINT i = 0; i < subresources; i++) {
    D3D12_TEXTURE_COPY_LOCATION dst{color.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = i}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprints[i]}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  for (UINT m = 0; m < mips; m++) {
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
    dsv.Texture2D.MipSlice = m;
    device->CreateDepthStencilView(depth.Get(), &dsv, at(dsvs.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, m));
    list->ClearDepthStencilView(at(dsvs.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, m), D3D12_CLEAR_FLAG_DEPTH,
                                m / depth_scale, 0, 0, nullptr);
  }
  list->CopyBufferRegion(output.Get(), 0, cleared.Get(), 0, bytes);
  transition(list.Get(), color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12DescriptorHeap *heaps[] = {views.Get(), samplers.Get()};
  list->SetDescriptorHeaps(2, heaps);
  list->SetGraphicsRootSignature(rs.Get());
  list->SetGraphicsRootDescriptorTable(2, views->GetGPUDescriptorHandleForHeapStart());
  list->SetGraphicsRootDescriptorTable(3, samplers->GetGPUDescriptorHandleForHeapStart());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  constexpr float want = 2, bias = 1;
  const float constants[] = {bias, (want - 0.5f) / depth_scale, (want + 0.5f) / depth_scale, size};
  list->SetGraphicsRoot32BitConstants(0, std::size(constants), constants, 1);
  for (UINT i = 0; i < std::size(shaders); i++) {
    const UINT extent = i ? pixels : 2;
    D3D12_VIEWPORT viewport{0, 0, float(extent), float(extent), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(extent), LONG(extent)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetPipelineState(pipelines[i].Get());
    list->SetGraphicsRootUnorderedAccessView(1, output->GetGPUVirtualAddress() + first_records[i] * sizeof(Record));
    for (UINT leaving = 0; leaving < (i ? 1 : sets); leaving++) {
      list->SetGraphicsRoot32BitConstant(0, leaving, 0);
      list->DrawInstanced(3, 1, 0, 0);
    }
  }
  transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), output.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const Record *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  step("samples after each set of lanes but all four returned");
  // D3D12_MIP_LOD_FRACTIONAL_BIT_COUNT: the LOD's precision, and so a mip blend's
  const float tolerance = std::ldexp(1.0f, -D3D12_MIP_LOD_FRACTIONAL_BIT_COUNT);
  const Record stayed[records] = {{want, want + 1, want, want + bias}, {want + bias, 1, 0, want}, {want + bias, want}};
  const char *names[records][4] = {
      {"Sample", "Sample of twice the footprint", "anisotropic Sample", "anisotropic SampleBias"},
      {"SampleBias", "SampleCmp below", "SampleCmp above", "cube Sample"},
      {"cube SampleBias", "Sample of a chosen address", "nothing", "nothing"}};
  for (UINT leaving = 0; leaving < sets; leaving++)
    for (UINT lane = 0; lane < 4; lane++)
      for (UINT i = 0; i < records; i++)
        for (UINT k = 0; k < 4; k++) {
          float value = got[(leaving * 4 + lane) * records + i][k];
          float expected = leaving >> lane & 1 ? before : stayed[i][k];
          if (i == 2 && k == 1 && expected != before && leaving)
            continue;
          expect(std::fabs(value - expected) <= tolerance, "lanes leaving %#x, lane %u, %s: %g, want %g", leaving, lane,
                 names[i][k], value, expected);
        }

  step("whole quads of a picture with the return and without");
  const Record *without = got + first_records[1], *with = got + first_records[2];
  UINT whole = 0, differ = 0, drawn = 0;
  for (UINT y = 0; y < pixels; y++)
    for (UINT x = 0; x < pixels; x++) {
      UINT quad = y / 2 * (pixels / 2) + x / 2, first = (y * pixels + x) * picture_records;
      drawn += without[first + picture_records - 1][3] == 1;
      if (quad % 3 == 0 && quad / 3 % 16)
        continue;
      whole++;
      if (memcmp(without + first, with + first, picture_records * sizeof(Record)) && !differ++)
        for (UINT i = 0; i < picture_records * 4; i++)
          if (auto a = without[first + i / 4][i % 4], b = with[first + i / 4][i % 4]; a != b)
            printf("pixel %u,%u, value %u: %.9g without the return, %.9g with it\n", x, y, i, a, b);
    }
  expect(drawn == pixels * pixels, "%u of %u pixels were drawn without the return", drawn, pixels * pixels);
  expect(!differ, "%u of %u pixels in whole quads differ", differ, whole);
  readback->Unmap(0, nullptr);
  return verdict();
}
