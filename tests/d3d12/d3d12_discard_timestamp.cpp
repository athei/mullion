// contract: DiscardResource "indicates that the contents of a resource don't need to be preserved", which is so for
// those before it and not for what is written after it, and a timestamp changes no contents. a target is discarded while
// a pass that draws to another one is open, a draw of that pass writes all of it through an unordered access view, and a
// pass draws every other column of it: the others are what the view wrote, with a timestamp between the two draws and
// without. each case has a list of its own: one that recorded a draw with such a view before may end the open pass at
// the barrier.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-discardresource
#include "d3d12_test.hpp"

static constexpr UINT size = 64;
static constexpr uint32_t blue = 0xffff0000, green = 0xff00ff00;

static const char hlsl[] = R"hlsl(
RWTexture2D<unorm float4> view : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
// every other column: each tile has some of the draw, as Metal may leave the memory of one without any alone
float4 ps(float4 at : SV_Position) : SV_Target {
  if (uint(at.x) & 1)
    discard;
  return float4(0, 1, 0, 1);
}
float4 ps_view(float4 at : SV_Position) : SV_Target {
  view[uint2(at.xy)] = float4(0, 0, 1, 1);
  return float4(1, 0, 0, 1);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       ps_view = compiler.compile(hlsl, "ps_view", "ps");
  if (!expect(!vs.empty() && !ps.empty() && !ps_view.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
  parameter.DescriptorTable = {1, &range};
  auto roots = root_signature(device.Get(), {1, &parameter});
  if (!expect(roots, "no root signature"))
    return verdict();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> plain, through_view;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&plain)));
  desc.PS = bytecode(ps_view);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&through_view)));

  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2},
      uav_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> rtvs, uavs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&uav_desc, IID_PPV_ARGS(&uavs)));
  const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, desc.RTVFormats[0], {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET, uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 source = D3D12_RESOURCE_STATE_COPY_SOURCE;
  ComPtr<ID3D12Resource> other, target;
  D3D12_CPU_DESCRIPTOR_HANDLE other_rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), target_rtv = other_rtv;
  target_rtv.ptr += device->GetDescriptorHandleIncrementSize(rtv_desc.Type);
  CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture, rt, nullptr, IID_PPV_ARGS(&other)));
  CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture, rt, nullptr, IID_PPV_ARGS(&target)));
  device->CreateRenderTargetView(other.Get(), nullptr, other_rtv);
  device->CreateRenderTargetView(target.Get(), nullptr, target_rtv);
  device->CreateUnorderedAccessView(target.Get(), nullptr, nullptr, uavs->GetCPUDescriptorHandleForHeapStart());
  auto texels = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, size * size * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(texels, "no buffer"))
    return verdict();
  ComPtr<ID3D12QueryHeap> queries;
  const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 1};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));

  for (bool stamped : {false, true}) {
    step("%s timestamp", stamped ? "a" : "no");
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
    CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    auto heap = uavs.Get();
    list->SetDescriptorHeaps(1, &heap);
    list->SetGraphicsRootSignature(roots.Get());
    list->SetGraphicsRootDescriptorTable(0, uavs->GetGPUDescriptorHandleForHeapStart());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    const D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &other_rtv, FALSE, nullptr);
    list->SetPipelineState(plain.Get());
    list->DrawInstanced(3, 1, 0, 0);
    list->DiscardResource(target.Get(), nullptr);
    transition(list.Get(), target.Get(), rt, uav);
    list->SetPipelineState(through_view.Get());
    list->DrawInstanced(3, 1, 0, 0);
    if (stamped)
      list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    transition(list.Get(), target.Get(), uav, rt);
    list->OMSetRenderTargets(1, &target_rtv, FALSE, nullptr);
    list->SetPipelineState(plain.Get());
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), rt, source);
    D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        to{texels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint.Footprint = {desc.RTVFormats[0], size, size, 1, size * 4};
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    transition(list.Get(), target.Get(), source, rt);
    CHECK(forget(texels.Get()));
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    uint32_t *got;
    CHECK(texels->Map(0, nullptr, (void **)&got));
    UINT wrong = 0, first = 0;
    for (UINT i = 0; i < size * size; i++)
      if (got[i] != (i % 2 ? blue : green) && !wrong++)
        first = i;
    expect(!wrong, "%u texels are wrong, the first at %u,%u is %08x", wrong, first % size, first / size, got[first]);
    texels->Unmap(0, nullptr);
  }
  return verdict();
}
