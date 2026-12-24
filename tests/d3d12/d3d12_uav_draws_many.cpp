// contract: a command list may have any number of draws whose pixel shaders write one UAV. atomics need no barrier to
// leave the sum of all draws, and through a rasterizer ordered view each draw reads what the ones before it wrote at
// its pixel ("ROVs guarantee the order of UAV accesses for any pair of overlapping pixel shader invocations",
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/rasterizer-order-views).
// Metal ends the process in a render pass with too many tile dispatches, which Mullion's Direct3D 11 orders such draws
// with. Direct3D 12 orders them with none, and this has more draws than such a pass takes.
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
RWByteAddressBuffer sums : register(u0);
RasterizerOrderedByteAddressBuffer turns : register(u1);
cbuffer constants : register(b0) { uint number; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint at(float4 position) { return (uint(position.y) * SIDE + uint(position.x)) * 4; }
uint ps_add(float4 position : SV_Position) : SV_Target {
  sums.InterlockedAdd(at(position), 1);
  return number;
}
uint ps_turn(float4 position : SV_Position) : SV_Target {
  if (turns.Load(at(position)) == number - 1)
    turns.Store(at(position), number);
  return number;
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const UINT side = 64, counts[] = {3854, 3855, 3856, 10000};
  const DXGI_FORMAT format = DXGI_FORMAT_R32_UINT;
  const std::vector<std::string> defines{"SIDE=" + std::to_string(side)};
  const auto vs = compiler.compile(hlsl, "vs", "vs", defines);
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
  D3D12_ROOT_PARAMETER params[3]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants.Num32BitValues = 1;
  for (UINT i = 0; i < 2; i++) {
    params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1 + i].Descriptor.ShaderRegister = i;
  }
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  if (!expect(!vs.empty() && rs, "the vertex shader or the root signature could not be made"))
    return verdict();
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, format, {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  ComPtr<ID3D12DescriptorHeap> views;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  const auto rtv = views->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
  UINT64 target_bytes = 0;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &target_bytes);
  const UINT bytes = side * side * sizeof(UINT);
  auto values = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto values_read = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto target_read = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, target_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(values && zeros && values_read && target_read, "the buffers could not be made"))
    return verdict();
  void *data;
  CHECK(zeros->Map(0, nullptr, &data));
  memset(data, 0, bytes);
  zeros->Unmap(0, nullptr);
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  for (bool ordered : {false, true}) {
    if (ordered && !options.ROVsSupported) {
      printf("rasterizer ordered views are not supported, their draws are left out\n");
      break;
    }
    const auto ps = compiler.compile(hlsl, ordered ? "ps_turn" : "ps_add", "ps", defines);
    if (!expect(!ps.empty(), "the pixel shader did not compile"))
      return verdict();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc = {1, 0};
    ComPtr<ID3D12PipelineState> pso;
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
    for (UINT draws : counts) {
      step("%s: %u draws", ordered ? "a rasterizer ordered view, in turn" : "atomics", draws);
      CHECK(forget(values_read.Get()));
      CHECK(forget(target_read.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), pso.Get()));
      list->CopyBufferRegion(values.Get(), 0, zeros.Get(), 0, bytes);
      transition(list.Get(), values.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->SetGraphicsRootSignature(rs.Get());
      list->SetGraphicsRootUnorderedAccessView(1, values->GetGPUVirtualAddress());
      list->SetGraphicsRootUnorderedAccessView(2, values->GetGPUVirtualAddress());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
      const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      for (UINT i = 1; i <= draws; i++) {
        list->SetGraphicsRoot32BitConstant(0, i, 0);
        list->DrawInstanced(3, 1, 0, 0);
      }
      transition(list.Get(), values.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyResource(values_read.Get(), values.Get());
      const D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION into{target_read.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      into.PlacedFootprint = footprint;
      list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
      transition(list.Get(), values.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      for (bool drawn : {false, true}) {
        auto readback = drawn ? target_read.Get() : values_read.Get();
        const UINT pitch = drawn ? footprint.Footprint.RowPitch : side * sizeof(UINT);
        const char *mapped;
        CHECK(readback->Map(0, nullptr, (void **)&mapped));
        UINT wrong = 0, first = 0, got = 0;
        for (UINT i = 0; i < side * side; i++) {
          const UINT value = reinterpret_cast<const UINT *>(mapped + i / side * pitch)[i % side];
          if (value != draws && !wrong++)
            first = i, got = value;
        }
        readback->Unmap(0, nullptr);
        expect(!wrong, "%u of %u values of the %s are not %u, the first at %u,%u is %u", wrong, side * side,
               drawn ? "target" : "buffer", draws, first % side, first / side, got);
      }
    }
  }
  return verdict();
}
