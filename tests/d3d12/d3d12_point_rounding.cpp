// contract: a point sample takes the texel its address falls in. D3D11.3 3.2.4.1 converts a scaled texture coordinate
// to fixed point with 8 fractional bits and allows 0.6 ULP of error in that rounding, so an address a fraction of a
// subtexel below a texel's edge may round up to that texel; a device that reports
// D3D12_FEATURE_DATA_D3D12_OPTIONS19::PointSamplingAddressesNeverRoundUp never does so for point sampling
// (DirectX-Specs, VulkanOn12, "Changing the spec for point sampling address computations"). a texture of two texels, 0
// and 1, is point sampled at addresses from 4 subtexels below their shared edge to 4 above, in steps of 1/128 subtexel,
// and each result is the texel that rule allows. a device none of whose samples round up reports that they never do.
#include "d3d12_test.hpp"
#include <cmath>

// SDK declarations absent from the toolchain (DirectX-Headers/include/directx/d3d12.idl)
namespace reference {
constexpr UINT D3D12_FEATURE_D3D12_OPTIONS19 = 48;
struct D3D12_FEATURE_DATA_D3D12_OPTIONS19 {
  BOOL MismatchingOutputDimensionsSupported;
  UINT SupportedSampleCountsWithNoOutputs;
  BOOL PointSamplingAddressesNeverRoundUp;
  BOOL RasterizerDesc2Supported;
  BOOL NarrowQuadrilateralLinesSupported;
  BOOL AnisoFilterWithPointMipSupported;
  UINT MaxSamplerDescriptorHeapSize;
  UINT MaxSamplerDescriptorHeapSizeWithStaticSamplers;
  UINT MaxViewDescriptorHeapSize;
  BOOL ComputeOnlyCustomHeapSupported;
};
} // namespace reference

static const char hlsl[] = R"hlsl(
Texture2D<float> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float> o : register(u0);
cbuffer C : register(b0) { float start; float stride; };
[numthreads(64, 1, 1)] void cs(uint i : SV_DispatchThreadID) { o[i] = t.SampleLevel(s, float2(start + i * stride, 0.5), 0); }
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
  reference::D3D12_FEATURE_DATA_D3D12_OPTIONS19 options19{};
  CHECK(device->CheckFeatureSupport(
      D3D12_FEATURE(reference::D3D12_FEATURE_D3D12_OPTIONS19), &options19, sizeof(options19)
  ));

  // the texels' shared edge is at u = 0.5; a subtexel is 1/256 of a texel, 1/512 in u. every address is exact in float
  const UINT width = 2, subtexels = 256, samples = 1024;
  const float start = 0.5f - 4.0f / (width * subtexels), stride = 8.0f / (width * subtexels) / samples;
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1};
  D3D12_ROOT_PARAMETER params[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}
  };
  params[0].Constants.Num32BitValues = 2;
  params[2].DescriptorTable = {1, &range};
  D3D12_STATIC_SAMPLER_DESC point{
      D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP
  };
  point.MaxLOD = D3D12_FLOAT32_MAX;
  auto rs = root_signature(device.Get(), {3, params, 1, &point});
  if (!expect(!!rs, "the root signature is made"))
    return verdict();
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

  D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}
  };
  ComPtr<ID3D12Resource> texture;
  CHECK(device->CreateCommittedResource(
      &gpu, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)
  ));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 texture_bytes;
  device->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, nullptr, nullptr, &texture_bytes);
  auto texels = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, texture_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto out = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, samples * sizeof(float), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto readback =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, samples * sizeof(float), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(texels && out && readback, "the buffers are made"))
    return verdict();
  float *mapped;
  CHECK(texels->Map(0, nullptr, (void **)&mapped));
  mapped[0] = 0, mapped[1] = 1;
  texels->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  device->CreateShaderResourceView(texture.Get(), nullptr, heap->GetCPUDescriptorHandleForHeapStart());

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  D3D12_TEXTURE_COPY_LOCATION to{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION from{texels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  from.PlacedFootprint = footprint;
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  list->SetDescriptorHeaps(1, heap.GetAddressOf());
  list->SetComputeRootSignature(rs.Get());
  const float constants[] = {start, stride};
  list->SetComputeRoot32BitConstants(0, 2, constants, 0);
  list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
  list->SetComputeRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
  list->Dispatch(samples / 64, 1, 1);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), out.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const float *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  unsigned wrong = 0, rounded_up = 0;
  for (UINT i = 0; i < samples; i++) {
    // the address in subtexels, and the texels each rule allows: the one it falls in, or one whose fixed point
    // rounding within 0.6 ULP gives
    const float address = (start + i * stride) * width * subtexels;
    float low, high;
    if (!options19.PointSamplingAddressesNeverRoundUp) {
      low = std::ceil(address - 0.6f) < subtexels ? 0 : 1;
      high = std::floor(address + 0.6f) < subtexels ? 0 : 1;
    } else {
      low = high = address < subtexels ? 0 : 1;
    }
    rounded_up += address < subtexels && got[i] == 1;
    if ((got[i] < low || got[i] > high) && wrong++ < 8)
      expect(
          false, "address %.4f subtexels (never rounds up: %u): got texel %g, want %g to %g", address,
          UINT(options19.PointSamplingAddressesNeverRoundUp), got[i], low, high
      );
  }
  if (wrong > 8)
    expect(false, "%u more wrong samples", wrong - 8);
  // a device whose point samples never round up says so: titles and layers above choose their offsets by it
  expect(
      options19.PointSamplingAddressesNeverRoundUp || rounded_up,
      "no address rounds up to the next texel, which PointSamplingAddressesNeverRoundUp does not report"
  );
  return verdict();
}
