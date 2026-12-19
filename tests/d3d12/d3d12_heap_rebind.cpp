// contract: a descriptor table set before SetDescriptorHeaps replaces its heap reads the descriptor at the same offset
// in the heap that replaces it, until it is set again. Direct3D leaves such a table undefined; NVIDIA's drivers and
// vkd3d-proton keep the offset (vkd3d-proton's test_descriptor_heap_rebind_invalidation), and titles that set only
// some tables after a heap change read the others so. a compute shader samples a texture of two texels through a table
// of views and a table of samplers; the resource heap, then the sampler heap, is replaced without setting either table
// again, and each dispatch reads the texture and sampler at offset 1 of the heaps bound at the time.
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
Texture2D<float> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float> o : register(u0);
[numthreads(1, 1, 1)] void cs() { o[0] = t.SampleLevel(s, float2(1.25, 0.5), 0); }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs = compiler.compile(hlsl, "cs", "cs");
  if (!expect(!cs.empty(), "HLSL compiles"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1}};
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}
  };
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].DescriptorTable = {1, &ranges[1]};
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(!!rs, "the root signature is made"))
    return verdict();
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

  // texture i holds 2i + 1 and 2i + 2; at u = 1.25 a wrapping sampler reads the first, a clamping one the second
  const UINT textures = 4, dispatches = 3;
  D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}};
  ComPtr<ID3D12Resource> texture[textures];
  for (auto &t : texture)
    CHECK(device->CreateCommittedResource(
        &gpu, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t)
    ));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  device->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, nullptr, nullptr, nullptr);
  const UINT64 stride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
  auto texels = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, stride * textures, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto out = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, dispatches * sizeof(float), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto readback =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, dispatches * sizeof(float), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(texels && out && readback, "the buffers are made"))
    return verdict();
  char *mapped;
  CHECK(texels->Map(0, nullptr, (void **)&mapped));
  for (UINT i = 0; i < textures; i++) {
    float *row = (float *)(mapped + i * stride);
    row[0] = float(2 * i + 1), row[1] = float(2 * i + 2);
  }
  texels->Unmap(0, nullptr);

  // views heaps a and b, sampler heaps a and b, two descriptors each: offset 1 of a holds texture 0 and a wrapping
  // sampler, offset 1 of b texture 1 and a clamping one, offset 0 the others
  ComPtr<ID3D12DescriptorHeap> views[2], samplers[2];
  D3D12_DESCRIPTOR_HEAP_DESC view_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  D3D12_DESCRIPTOR_HEAP_DESC sampler_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  const UINT view_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const UINT sampler_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  D3D12_SAMPLER_DESC wrap{
      D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
      D3D12_TEXTURE_ADDRESS_MODE_WRAP
  };
  wrap.MaxLOD = D3D12_FLOAT32_MAX;
  D3D12_SAMPLER_DESC clamp = wrap;
  clamp.AddressU = clamp.AddressV = clamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  for (UINT h = 0; h < 2; h++) {
    CHECK(device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&views[h])));
    CHECK(device->CreateDescriptorHeap(&sampler_desc, IID_PPV_ARGS(&samplers[h])));
    auto view = views[h]->GetCPUDescriptorHandleForHeapStart();
    auto sampler = samplers[h]->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(texture[2 + h].Get(), nullptr, view);
    device->CreateSampler(h ? &wrap : &clamp, sampler);
    view.ptr += view_step, sampler.ptr += sampler_step;
    device->CreateShaderResourceView(texture[h].Get(), nullptr, view);
    device->CreateSampler(h ? &clamp : &wrap, sampler);
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  for (UINT i = 0; i < textures; i++) {
    D3D12_TEXTURE_COPY_LOCATION to{texture[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION from{texels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    from.PlacedFootprint = footprint;
    from.PlacedFootprint.Offset = i * stride;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    transition(
        list.Get(), texture[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    );
  }
  list->SetComputeRootSignature(rs.Get());
  // which heaps each dispatch binds; only the first sets the tables
  const UINT bound[dispatches][2] = {{0, 0}, {1, 0}, {1, 1}};
  for (UINT d = 0; d < dispatches; d++) {
    ID3D12DescriptorHeap *heaps[2] = {views[bound[d][0]].Get(), samplers[bound[d][1]].Get()};
    list->SetDescriptorHeaps(2, heaps);
    if (!d) {
      auto view = views[0]->GetGPUDescriptorHandleForHeapStart();
      auto sampler = samplers[0]->GetGPUDescriptorHandleForHeapStart();
      view.ptr += view_step, sampler.ptr += sampler_step;
      list->SetComputeRootDescriptorTable(0, view);
      list->SetComputeRootDescriptorTable(1, sampler);
    }
    list->SetComputeRootUnorderedAccessView(2, out->GetGPUVirtualAddress() + d * sizeof(float));
    list->Dispatch(1, 1, 1);
  }
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), out.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const float *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  const char *what[dispatches] = {"the tables as set", "the views heap replaced", "the sampler heap replaced too"};
  // texture 0 wrapped, texture 1 wrapped, texture 1 clamped
  const float want[dispatches] = {1, 3, 4};
  for (UINT d = 0; d < dispatches; d++)
    expect(got[d] == want[d], "%s: got %g, want %g", what[d], got[d], want[d]);
  return verdict();
}
