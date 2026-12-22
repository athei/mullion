// contract: a nearest mip filter takes the mip nearest to the LOD, and the upper one of two equally near (D3D11.3
// 7.18.10: the LOD plus 0.5, rounded down), where the LOD has the sampler's bias (7.18.11: "biasedLOD = output.LOD +
// MipLODBias") at 8 fractional bits, then its clamps, MinLOD and MaxLOD. a compute shader samples a texture whose mip m
// holds m at LODs on both sides of each halfway point, through samplers of a heap and static ones, point and linear
// within a mip, with a bias of 0 and of 0.5, and with clamps on a mip and halfway between two. a pixel shader asks for
// the LOD of a footprint of 32 texels, 5. 22.5.6 does not define lod for a sampler with point mip filtering, which all
// of these have: the test wants the LOD without the step the driver adds to such a sampler's bias.
#include "d3d12_test.hpp"
#include <algorithm>
#include <cmath>
#include <vector>

static const char hlsl[] = R"hlsl(
Texture2D<float> image : register(t0);
SamplerState heap_samplers[6] : register(s0);
SamplerState static_point : register(s6);
SamplerState static_linear : register(s7);
RWStructuredBuffer<float> o : register(u0);
cbuffer C : register(b0) { float first; float stride; };
[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) {
  float lod = first + i * stride;
  o[8 * i + 0] = image.SampleLevel(heap_samplers[0], 0.5, lod);
  o[8 * i + 1] = image.SampleLevel(heap_samplers[1], 0.5, lod);
  o[8 * i + 2] = image.SampleLevel(heap_samplers[2], 0.5, lod);
  o[8 * i + 3] = image.SampleLevel(heap_samplers[3], 0.5, lod);
  o[8 * i + 4] = image.SampleLevel(heap_samplers[4], 0.5, lod);
  o[8 * i + 5] = image.SampleLevel(heap_samplers[5], 0.5, lod);
  o[8 * i + 6] = image.SampleLevel(static_point, 0.5, lod);
  o[8 * i + 7] = image.SampleLevel(static_linear, 0.5, lod);
}
struct Out { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Out vs(uint id : SV_VertexID) {
  Out v;
  v.uv = float2((id << 1) & 2, id & 2);
  v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return v;
}
float4 ps(Out i) : SV_Target {
  return float4(image.CalculateLevelOfDetail(heap_samplers[0], i.uv),
                image.CalculateLevelOfDetailUnclamped(heap_samplers[0], i.uv),
                image.CalculateLevelOfDetailUnclamped(heap_samplers[2], i.uv),
                image.CalculateLevelOfDetailUnclamped(static_linear, i.uv));
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs = compiler.compile(hlsl, "cs", "cs"), vs = compiler.compile(hlsl, "vs", "vs"),
       ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!cs.empty() && !vs.empty() && !ps.empty(), "HLSL compiles"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  // the samplers in the order of the results: filter within a mip, bias, clamps
  struct {
    const char *name;
    D3D12_FILTER filter;
    float bias, min_lod, max_lod;
  } const samplers[8] = {
      {"a heap's point sampler", D3D12_FILTER_MIN_MAG_MIP_POINT, 0, 0, D3D12_FLOAT32_MAX},
      {"a heap's linear sampler", D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0, 0, D3D12_FLOAT32_MAX},
      {"a heap's point sampler", D3D12_FILTER_MIN_MAG_MIP_POINT, 0.5f, 0, D3D12_FLOAT32_MAX},
      {"a heap's linear sampler", D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0.5f, 0, D3D12_FLOAT32_MAX},
      {"a point sampler clamped between mips", D3D12_FILTER_MIN_MAG_MIP_POINT, 0, 0.5f, 2.5f},
      {"a point sampler clamped to mips", D3D12_FILTER_MIN_MAG_MIP_POINT, 0, 1, 3},
      {"a static point sampler", D3D12_FILTER_MIN_MAG_MIP_POINT, 0, 0, D3D12_FLOAT32_MAX},
      {"a static linear sampler", D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0.5f, 1.5f, 6.5f},
  };
  const auto clamp = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  D3D12_DESCRIPTOR_RANGE ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 6}
  };
  D3D12_ROOT_PARAMETER params[4] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}
  };
  params[0].Constants.Num32BitValues = 2;
  params[2].DescriptorTable = {1, &ranges[0]};
  params[3].DescriptorTable = {1, &ranges[1]};
  D3D12_STATIC_SAMPLER_DESC statics[2]{};
  for (UINT i = 0; i < 2; i++) {
    auto &sampler = samplers[6 + i];
    statics[i] = {sampler.filter, clamp, clamp, clamp, sampler.bias};
    statics[i].MinLOD = sampler.min_lod;
    statics[i].MaxLOD = sampler.max_lod;
    statics[i].ShaderRegister = 6 + i;
  }
  auto rs = root_signature(device.Get(), {4, params, 2, statics});
  if (!expect(!!rs, "the root signature is made"))
    return verdict();
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{rs.Get(), bytecode(cs)};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC draw_desc{rs.Get(), bytecode(vs), bytecode(ps)};
  draw_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  draw_desc.SampleMask = ~0u;
  draw_desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  draw_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  draw_desc.NumRenderTargets = 1;
  draw_desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
  draw_desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> compute, draw;
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));
  CHECK(device->CreateGraphicsPipelineState(&draw_desc, IID_PPV_ARGS(&draw)));

  const UINT side = 256, mips = 9, target_side = 8;
  D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC image_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, mips, DXGI_FORMAT_R32_FLOAT, {1, 0}
  };
  D3D12_RESOURCE_DESC target_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, target_side, target_side, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  ComPtr<ID3D12Resource> image, target;
  CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &image_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&image)));
  CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[mips], target_footprint;
  UINT64 upload_bytes, target_bytes;
  device->GetCopyableFootprints(&image_desc, 0, mips, 0, footprints, nullptr, nullptr, &upload_bytes);
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &target_footprint, nullptr, nullptr, &target_bytes);

  // LODs from 0 to past the last mip in steps of 1/64, the GPU's, each halfway point among them
  const float first = 0, stride = 1.0f / 64;
  const UINT lods = 576;
  const UINT64 out_bytes = lods * std::size(samplers) * sizeof(float);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, upload_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, out_bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, out_bytes, D3D12_RESOURCE_STATE_COPY_DEST),
       pixels = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, target_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && out && readback && pixels, "the buffers are made"))
    return verdict();
  CHECK(forget(readback.Get()));
  CHECK(forget(pixels.Get()));
  char *bytes;
  CHECK(upload->Map(0, nullptr, (void **)&bytes));
  for (UINT m = 0; m < mips; m++) {
    auto &size = footprints[m].Footprint;
    for (UINT y = 0; y < size.Height; y++)
      std::fill_n((float *)(bytes + footprints[m].Offset + y * size.RowPitch), size.Width, float(m));
  }
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> views, sampler_heap, rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  },
      samplers_desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&samplers_desc, IID_PPV_ARGS(&sampler_heap)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateShaderResourceView(image.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  for (UINT i = 0; i < 6; i++) {
    D3D12_SAMPLER_DESC desc{samplers[i].filter, clamp, clamp, clamp, samplers[i].bias};
    desc.MinLOD = samplers[i].min_lod;
    desc.MaxLOD = samplers[i].max_lod;
    auto at = sampler_heap->GetCPUDescriptorHandleForHeapStart();
    at.ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    device->CreateSampler(&desc, at);
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), compute.Get(),
                                  IID_PPV_ARGS(&list)));
  for (UINT m = 0; m < mips; m++) {
    D3D12_TEXTURE_COPY_LOCATION to{image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.SubresourceIndex = m;
    from.PlacedFootprint = footprints[m];
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  transition(list.Get(), image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  ID3D12DescriptorHeap *heaps[] = {views.Get(), sampler_heap.Get()};
  const float constants[] = {first, stride};
  list->SetDescriptorHeaps(2, heaps);
  list->SetComputeRootSignature(rs.Get());
  list->SetComputeRoot32BitConstants(0, 2, constants, 0);
  list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
  list->SetComputeRootDescriptorTable(2, views->GetGPUDescriptorHandleForHeapStart());
  list->SetComputeRootDescriptorTable(3, sampler_heap->GetGPUDescriptorHandleForHeapStart());
  list->Dispatch(lods / 64, 1, 1);
  const D3D12_VIEWPORT viewport{0, 0, float(target_side), float(target_side), 0, 1};
  const D3D12_RECT scissor{0, 0, LONG(target_side), LONG(target_side)};
  list->SetPipelineState(draw.Get());
  list->SetGraphicsRootSignature(rs.Get());
  list->SetGraphicsRootDescriptorTable(2, views->GetGPUDescriptorHandleForHeapStart());
  list->SetGraphicsRootDescriptorTable(3, sampler_heap->GetGPUDescriptorHandleForHeapStart());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->DrawInstanced(3, 1, 0, 0);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), out.Get());
  D3D12_TEXTURE_COPY_LOCATION to{pixels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
      from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  to.PlacedFootprint = target_footprint;
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const float *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  for (UINT s = 0; s < std::size(samplers); s++) {
    unsigned wrong = 0;
    for (UINT i = 0; i < lods; i++) {
      const float lod = first + i * stride, mip = got[i * std::size(samplers) + s];
      const float clamped = std::clamp(lod + samplers[s].bias, samplers[s].min_lod, samplers[s].max_lod);
      const float want = std::min(std::floor(clamped + 0.5f), float(mips - 1));
      if (mip != want && wrong++ < 4)
        expect(false, "%s of bias %g at LOD %g reads mip %g, expected %g", samplers[s].name, samplers[s].bias, lod, mip,
               want);
    }
    if (wrong > 4)
      expect(false, "%s of bias %g: %u more wrong mips", samplers[s].name, samplers[s].bias, wrong - 4);
  }
  readback->Unmap(0, nullptr);
  const char *drawn;
  CHECK(pixels->Map(0, nullptr, (void **)&drawn));
  // a footprint of 32 texels, 5, and the sampler's bias, exact to D3D's 8 fractional bits
  const float lod = std::log2(float(side) / target_side), wants[4] = {lod, lod, lod + 0.5f, lod + 0.5f};
  const char *names[4] = {"CalculateLevelOfDetail", "CalculateLevelOfDetailUnclamped",
                          "CalculateLevelOfDetailUnclamped with a bias", "CalculateLevelOfDetailUnclamped, static"};
  auto center = (const float *)(drawn + target_side / 2 * target_footprint.Footprint.RowPitch) + 4 * (target_side / 2);
  for (UINT i = 0; i < 4; i++)
    expect(std::fabs(center[i] - wants[i]) <= 1.0f / 256, "%s: %g, expected %g", names[i], center[i], wants[i]);
  pixels->Unmap(0, nullptr);
  return verdict();
}
