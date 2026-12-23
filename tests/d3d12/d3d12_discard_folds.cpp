// contract: DiscardResource "indicates that the contents of a resource don't need to be preserved", which is so for
// those before it and not for what is written after it. what writes a discarded target here can become part of a pass
// that began before the discard: a clear of it, which joins the clear of another target of its size (each target
// discarded, then cleared), and a resolve to it, which the pass that drew the source does as it stores it. a pass then
// draws every other column of the target, and the others are the clear's or the resolve's.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-discardresource
#include "d3d12_test.hpp"

static constexpr UINT size = 64;

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
// every other column: each tile has some of the draw, as Metal may leave the memory of one without any alone
float4 ps(float4 at : SV_Position) : SV_Target {
  if (uint(at.x) & 1)
    discard;
  return float4(0, 1, 0, 1);
}
// a color for each pixel, which what another pass left in the tile's memory is not
float4 ps_places(float4 at : SV_Position) : SV_Target { return float4(floor(at.xy) * 4 / 255, 1, 1); }
)hlsl";

enum Case { Color, Depth, Resolve };
static const char *names[] = {"a color clear", "a depth clear", "a resolve"};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       ps_places = compiler.compile(hlsl, "ps_places", "ps");
  if (!expect(!vs.empty() && !ps.empty() && !ps_places.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  constexpr auto color_format = DXGI_FORMAT_R8G8B8A8_UNORM, depth_format = DXGI_FORMAT_D32_FLOAT;
  auto roots = root_signature(device.Get(), {});
  if (!expect(roots, "no root signature"))
    return verdict();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = color_format;
  desc.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> to_color, to_samples, to_depth;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&to_color)));
  desc.PS = bytecode(ps_places);
  desc.SampleDesc.Count = 4;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&to_samples)));
  desc.PS = bytecode(ps);
  desc.SampleDesc.Count = 1;
  desc.NumRenderTargets = 0;
  desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
  desc.DSVFormat = depth_format;
  desc.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_ALWAYS};
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&to_depth)));

  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2}, dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  const auto other_rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  const D3D12_CPU_DESCRIPTOR_HANDLE target_rtv{other_rtv.ptr + device->GetDescriptorHandleIncrementSize(rtv_desc.Type)};
  auto texels = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, size * size * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(texels, "no buffer"))
    return verdict();
  auto texture = [&](DXGI_FORMAT format, UINT samples, D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, format, {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        format == depth_format ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    };
    ComPtr<ID3D12Resource> res;
    device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&res));
    return res;
  };

  constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET, resolved = D3D12_RESOURCE_STATE_RESOLVE_DEST;
  const float white[4] = {1, 1, 1, 1}, blue[4] = {0, 0, 1, 1};
  for (auto by : {Color, Depth, Resolve}) {
    step("%s after the discard", names[by]);
    const auto written = by == Depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : rt;
    auto other = texture(color_format, by == Resolve ? 4 : 1, rt),
         target = texture(by == Depth ? depth_format : color_format, 1, written);
    if (!expect(other && target, "no textures"))
      return verdict();
    device->CreateRenderTargetView(other.Get(), nullptr, other_rtv);
    if (by == Depth)
      device->CreateDepthStencilView(target.Get(), nullptr, dsv);
    else
      device->CreateRenderTargetView(target.Get(), nullptr, target_rtv);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
    CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    list->SetGraphicsRootSignature(roots.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    const D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    if (by == Resolve) {
      list->OMSetRenderTargets(1, &other_rtv, FALSE, nullptr);
      list->SetPipelineState(to_samples.Get());
      list->DrawInstanced(3, 1, 0, 0);
      transition(list.Get(), other.Get(), rt, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
      list->DiscardResource(target.Get(), nullptr);
      transition(list.Get(), target.Get(), rt, resolved);
      list->ResolveSubresource(target.Get(), 0, other.Get(), 0, color_format);
      transition(list.Get(), target.Get(), resolved, rt);
    } else {
      list->DiscardResource(other.Get(), nullptr);
      list->ClearRenderTargetView(other_rtv, white, 0, nullptr);
      list->DiscardResource(target.Get(), nullptr);
      if (by == Depth)
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
      else
        list->ClearRenderTargetView(target_rtv, blue, 0, nullptr);
    }
    if (by == Depth)
      list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    else
      list->OMSetRenderTargets(1, &target_rtv, FALSE, nullptr);
    list->SetPipelineState(by == Depth ? to_depth.Get() : to_color.Get());
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), written, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        to{texels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint.Footprint = {by == Depth ? DXGI_FORMAT_R32_FLOAT : color_format, size, size, 1, size * 4};
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    CHECK(forget(texels.Get()));
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    uint32_t *got;
    CHECK(texels->Map(0, nullptr, (void **)&got));
    UINT wrong = 0, first = 0;
    for (UINT i = 0; i < size * size; i++) {
      const UINT x = i % size, y = i / size;
      // green or 0.5 where the draw is, and between blue, 0.25 or the source's color
      const uint32_t want = !(x & 1)        ? by == Depth ? 0x3f000000 : 0xff00ff00
                            : by == Depth   ? 0x3e800000
                            : by == Resolve ? 0xffff0000 | y * 4 << 8 | x * 4
                                            : 0xffff0000;
      if (got[i] != want && !wrong++)
        first = i;
    }
    expect(!wrong, "%u texels are wrong, the first at %u,%u is %08x", wrong, first % size, first / size, got[first]);
    texels->Unmap(0, nullptr);
  }
  return verdict();
}
