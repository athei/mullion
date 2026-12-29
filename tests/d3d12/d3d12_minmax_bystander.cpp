// contract: a sampler without a reduction filters as its description says (D3D11.3 7.18.9 to 7.18.11), whatever other
// samplers its device has made. once a device has made a sampler with a minimum or maximum filter that Metal lacks,
// Mullion's shaders reduce the texels themselves where a sampler asks for it. the averaging sampler read through such
// a shader keeps its filter and its mips: the shared edge of a 2x1 {0, 1} mip averages to 0.5, where a nearest read
// gives 0 or 1, and the second mip is 4. the device makes no custom border color, whose emulation reads a sampler of
// its own, and the sampler table is static (version 1.1), so the pipelines leave that emulation out. a draw and a
// dispatch take one sample each. the minimum filter read through the same pipelines gives 0 at the shared edge
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
Texture2D<float> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float> o : register(u0);
cbuffer Args : register(b0) { float lod; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
float ps() : SV_Target { return t.SampleLevel(s, float2(0.5, 0.5), lod); }
[numthreads(1, 1, 1)] void cs() { o[0] = t.SampleLevel(s, float2(0.5, 0.5), lod); }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       cs = compiler.compile(hlsl, "cs", "cs");
  if (vs.empty() || ps.empty() || cs.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  D3D12_DESCRIPTOR_HEAP_DESC sampler_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  },
      view_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12DescriptorHeap> samplers, views, rtvs;
  CHECK(device->CreateDescriptorHeap(&sampler_desc, IID_PPV_ARGS(&samplers)));
  CHECK(device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  // the samplers first: the pipelines hold what these need and nothing else
  const D3D12_FILTER filters[] = {D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_FILTER_MINIMUM_MIN_MAG_LINEAR_MIP_POINT};
  const UINT step_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  for (UINT i = 0; i < 2; i++) {
    D3D12_SAMPLER_DESC sampler{
        filters[i], D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP
    };
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    auto handle = samplers->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += i * step_size;
    device->CreateSampler(&sampler, handle);
  }

  D3D12_DESCRIPTOR_RANGE1 ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1}};
  D3D12_ROOT_PARAMETER1 params[4] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}
  };
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].DescriptorTable = {1, &ranges[1]};
  params[3].Constants = {0, 0, 1};
  auto rs = root_signature1(device.Get(), {4, params});
  if (!rs) {
    printf("failed: root signature\n");
    return 1;
  }
  const DXGI_FORMAT format = DXGI_FORMAT_R32_FLOAT;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs.Get();
  desc.VS = bytecode(vs);
  desc.PS = bytecode(ps);
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = format;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> graphics, compute;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&graphics)));
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{rs.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      2,
      1,
      1,
      2,
      format,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_NONE
  };
  D3D12_RESOURCE_DESC target_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,     0, 1, 1, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  ComPtr<ID3D12Resource> texture, target;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)
  ));
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  device->CreateShaderResourceView(texture.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  // a mip each at its own placement
  constexpr UINT placement = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 2 * placement, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto out = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, sizeof(float), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 2 * placement, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!upload || !out || !readback) {
    printf("failed: buffers not created\n");
    return 1;
  }
  const float mips[2][2] = {{0, 1}, {4}};
  char *mapped;
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  for (UINT mip = 0; mip < 2; mip++)
    memcpy(mapped + mip * placement, mips[mip], sizeof(mips[mip]));
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  for (UINT mip = 0; mip < 2; mip++) {
    D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
        to{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    from.PlacedFootprint = {mip * placement, {format, 2u >> mip, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
    to.SubresourceIndex = mip;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  // the target is cleared first, so a draw left out reads the clear
  const float seed[4] = {-1, -1, -1, -1};
  const float want[2][2] = {{0.5f, 4}, {0, 4}};
  unsigned failures = 0;
  for (UINT i = 0; i < 2; i++)
    for (UINT mip = 0; mip < 2; mip++) {
      const float lod = float(mip);
      auto table = samplers->GetGPUDescriptorHandleForHeapStart();
      table.ptr += i * step_size;
      CHECK(forget(readback.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), graphics.Get()));
      list->ClearRenderTargetView(rtv, seed, 0, nullptr);
      ID3D12DescriptorHeap *heaps[] = {views.Get(), samplers.Get()};
      list->SetDescriptorHeaps(2, heaps);
      list->SetGraphicsRootSignature(rs.Get());
      list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetGraphicsRootDescriptorTable(1, table);
      list->SetGraphicsRoot32BitConstants(3, 1, &lod, 0);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
      D3D12_RECT scissor{0, 0, 1, 1};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      list->DrawInstanced(3, 1, 0, 0);
      list->SetPipelineState(compute.Get());
      list->SetComputeRootSignature(rs.Get());
      list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootDescriptorTable(1, table);
      list->SetComputeRootUnorderedAccessView(2, out->GetGPUVirtualAddress());
      list->SetComputeRoot32BitConstants(3, 1, &lod, 0);
      list->Dispatch(1, 1, 1);
      transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
          from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      to.PlacedFootprint = {0, {format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      list->CopyBufferRegion(readback.Get(), placement, out.Get(), 0, sizeof(float));
      transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      const char *got;
      CHECK(readback->Map(0, nullptr, (void **)&got));
      const char *stages[] = {"draw", "dispatch"}, *kinds[] = {"averaging", "minimum"};
      for (UINT stage = 0; stage < 2; stage++) {
        float value;
        memcpy(&value, got + stage * placement, sizeof(value));
        if (value != want[i][mip] && ++failures)
          printf("%s, %s sampler, mip %u: %g, want %g\n", stages[stage], kinds[i], mip, value, want[i][mip]);
      }
      readback->Unmap(0, nullptr);
    }
  printf("%s: %u of 8 reads are wrong\n", failures ? "failed" : "passed", failures);
  return failures != 0;
}
