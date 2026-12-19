// contract: a draw with no render target and no depth stencil view bound rasterizes the sample count of its
// pipeline's SampleDesc, for each count D3D12_FEATURE_DATA_D3D12_OPTIONS19::SupportedSampleCountsWithNoOutputs gives
// (DirectX-Specs, VulkanOn12), as native drivers do (vkd3d-proton's test_rasterizer_ordered_views draws at 4 samples
// with no outputs). a pixel shader that runs at each sample (SV_SampleIndex) runs once for every sample of a covered
// pixel, and one that runs at the pixel sees each of them in SV_Coverage. pipelines of every count draw one after
// another in one list, so a pass of one count is not used for a pipeline of another. the counts given hold 4 and 8
// when an R8G8B8A8_UNORM render target takes them.
#include "d3d12_test.hpp"
#include <vector>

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
RWStructuredBuffer<uint> masks : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
void per_sample(float4 pos : SV_Position, uint index : SV_SampleIndex) {
  InterlockedOr(masks[uint(pos.y) * WIDTH + uint(pos.x)], 1u << index);
}
void per_pixel(float4 pos : SV_Position, uint coverage : SV_Coverage) {
  InterlockedOr(masks[uint(pos.y) * WIDTH + uint(pos.x)], coverage);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const UINT width = 8, height = 8, pixels = width * height;
  std::vector<std::string> defines = {"WIDTH=" + std::to_string(width)};
  auto vs = compiler.compile(hlsl, "vs", "vs", defines);
  std::string ps[2] = {
      compiler.compile(hlsl, "per_sample", "ps", defines), compiler.compile(hlsl, "per_pixel", "ps", defines)
  };
  if (!expect(!vs.empty() && !ps[0].empty() && !ps[1].empty(), "HLSL compiles"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  reference::D3D12_FEATURE_DATA_D3D12_OPTIONS19 options19{};
  CHECK(device->CheckFeatureSupport(
      D3D12_FEATURE(reference::D3D12_FEATURE_D3D12_OPTIONS19), &options19, sizeof(options19)
  ));
  std::vector<UINT> counts;
  for (UINT count = 1; count <= 16; count <<= 1)
    if (options19.SupportedSampleCountsWithNoOutputs & count)
      counts.push_back(count);
  if (!expect(
          !counts.empty() && counts[0] == 1, "sample counts %#x without outputs lack 1",
          options19.SupportedSampleCountsWithNoOutputs
      ))
    return verdict();
  // 4 and 8 samples, which an R8G8B8A8_UNORM render target of the device takes, it draws without outputs too, as the
  // drivers vkd3d-proton's test_rasterizer_ordered_views draws at 4 samples on do
  for (UINT count : {4u, 8u}) {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{DXGI_FORMAT_R8G8B8A8_UNORM, count};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)));
    expect(
        !levels.NumQualityLevels || (options19.SupportedSampleCountsWithNoOutputs & count),
        "sample counts %#x without outputs lack %u, which a render target takes",
        options19.SupportedSampleCountsWithNoOutputs, count
    );
  }

  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto rs = root_signature(device.Get(), {1, &param});
  if (!expect(!!rs, "the root signature is made"))
    return verdict();
  // one pipeline of each count and shader, in the order they draw
  struct Draw {
    UINT count, shader;
    ComPtr<ID3D12PipelineState> pipeline;
  };
  std::vector<Draw> draws;
  for (UINT count : counts)
    for (UINT shader = 0; shader < 2; shader++) {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = rs.Get();
      desc.VS = bytecode(vs);
      desc.PS = bytecode(ps[shader]);
      desc.SampleMask = ~0u;
      desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.SampleDesc = {count, 0};
      Draw draw{count, shader};
      HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&draw.pipeline));
      if (!expect(SUCCEEDED(hr), "a pipeline of %u samples without outputs: %08lx", count, hr))
        return verdict();
      draws.push_back(std::move(draw));
    }

  const UINT64 bytes = draws.size() * pixels * sizeof(UINT);
  auto masks = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(masks && zeros && readback, "the buffers are made"))
    return verdict();
  void *mapped;
  CHECK(zeros->Map(0, nullptr, &mapped));
  memset(mapped, 0, bytes);
  zeros->Unmap(0, nullptr);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  list->CopyResource(masks.Get(), zeros.Get());
  transition(list.Get(), masks.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetGraphicsRootSignature(rs.Get());
  const D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
  const D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  for (UINT i = 0; i < draws.size(); i++) {
    list->SetPipelineState(draws[i].pipeline.Get());
    list->SetGraphicsRootUnorderedAccessView(0, masks->GetGPUVirtualAddress() + UINT64(i) * pixels * sizeof(UINT));
    list->DrawInstanced(3, 1, 0, 0);
  }
  transition(list.Get(), masks.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), masks.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  const UINT *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  for (UINT i = 0; i < draws.size(); i++) {
    step("%u samples, a pixel shader at each %s", draws[i].count, draws[i].shader ? "pixel" : "sample");
    const UINT want = (1u << draws[i].count) - 1;
    UINT wrong = 0, first = 0;
    for (UINT at = 0; at < pixels; at++)
      if (got[i * pixels + at] != want && !wrong++)
        first = at;
    expect(
        !wrong, "%u of %u pixels; pixel %u,%u has samples %#x, want %#x", wrong, pixels, first % width, first / width,
        got[i * pixels + first], want
    );
  }
  return verdict();
}
