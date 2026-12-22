// contract: draws to one target keep their submission order whatever passes and lists are between them: "observable
// rendering results must match results produced by serial processing of tasks" (D3D11.3 functional specification,
// 4.2 Fixed Order of Pipeline Results), and the lists of one ExecuteCommandLists are one stream of work, where "the
// second command list (D) may begin executing work before all work from the first (C) has finished"
// (ID3D12CommandQueue::ExecuteCommandLists). a slow draw begins the first list. draws to other textures or a
// dispatch follow, each a pass of its own, then a quick draw to the slow one's color target, or one that passes only
// where the depth the slow one wrote is there. no barrier is between them. Mullion runs eight passes that nothing
// orders at once, so the quick draw is also the eighth and the ninth. where a draw as slow comes first and shares its
// color, the slow one waits, and a quick draw that does not wait for it runs before it.
#include "d3d12_test.hpp"

static constexpr UINT size = 512, others = 7, repeats = 8;
// so many iterations a pixel that work after the slow draw which did not wait for it would run first
static constexpr UINT work = 1u << 15;
static const char hlsl[] = R"hlsl(
cbuffer Parameters : register(b0) { uint value; uint work; uint mask; float depth; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, depth, 1);
}
uint ps(float4 position : SV_Position) : SV_Target {
  uint v = uint(position.x) ^ uint(position.y);
  [loop] for (uint i = 0; i < work; i++)
    v = v * 1664525u + 1013904223u;
  return value + (v & mask);
}
RWStructuredBuffer<uint> results : register(u0);
[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
  uint v = id.x;
  [loop] for (uint i = 0; i < work; i++)
    v = v * 1664525u + 1013904223u;
  results[id.x] = value + (v & mask);
}
)hlsl";

// the work in order: p a draw as slow to the slow one's color, s the slow draw, b a draw between, c a short dispatch, C
// a long one, q the quick draw; | begins the next list and / the next call
static const struct {
  const char *name, *work;
} shapes[] = {
    {"one list, a pass between", "sbq"},
    {"one list, a long dispatch between", "sCq"},
    {"the next list, a pass between", "s|bq"},
    {"the next list, a short dispatch between", "s|cq"},
    {"the next list, a long dispatch between", "s|Cq"},
    {"the next list, a pass and a long dispatch between", "s|bCq"},
    {"one list, the slow draw waits", "psq"},
    {"the next list, the slow draw waits, a pass between", "ps|bq"},
    {"the next list, the slow draw waits, a short dispatch between", "ps|cq"},
    {"the next list, the eighth pass", "s|bbbbbbq"},
    {"the next list, the ninth pass", "s|bbbbbbbq"},
    {"the list after the next, a list between", "s|b|q"},
    {"the next call, a pass between", "s/bq"},
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       cs = compiler.compile(hlsl, "cs", "cs");
  if (!expect(!vs.empty() && !ps.empty() && !cs.empty(), "HLSL did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER parameters[] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  parameters[0].Constants.Num32BitValues = 4;
  auto roots = root_signature(device.Get(), {UINT(std::size(parameters)), parameters});
  CHECK(roots ? S_OK : E_FAIL);
  // a draw without depth, one that writes it, and one that passes where it is equal
  enum { Plain, Writes, Equal };
  const D3D12_COMPARISON_FUNC funcs[] = {
      D3D12_COMPARISON_FUNC(0), D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL
  };
  ComPtr<ID3D12PipelineState> pipelines[std::size(funcs)];
  for (UINT p = 0; p < std::size(funcs); p++) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc = {1, 0};
    if (p != Plain) {
      desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
      desc.DepthStencilState.DepthEnable = TRUE;
      desc.DepthStencilState.DepthFunc = funcs[p];
      desc.DepthStencilState.DepthWriteMask = p == Writes ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    }
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[p])));
  }

  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{roots.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> compute;
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));
  constexpr UINT groups = 1024;
  auto results = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, groups * 64 * sizeof(UINT), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  CHECK(results ? S_OK : E_FAIL);

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  // the lists of a shape, and the one that clears before them and reads back after
  constexpr UINT drawn = 3;
  ComPtr<ID3D12CommandAllocator> allocators[drawn + 1];
  ComPtr<ID3D12GraphicsCommandList> lists[drawn + 1];
  for (UINT i = 0; i <= drawn; i++) {
    CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocators[i])));
    CHECK(device->CreateCommandList(0, queue_desc.Type, allocators[i].Get(), nullptr, IID_PPV_ARGS(&lists[i])));
    CHECK(lists[i]->Close());
  }
  auto begin = [&](UINT i) {
    HRESULT hr;
    if (FAILED(hr = allocators[i]->Reset()) || FAILED(hr = lists[i]->Reset(allocators[i].Get(), nullptr)))
      return hr;
    lists[i]->SetGraphicsRootSignature(roots.Get());
    lists[i]->SetComputeRootSignature(roots.Get());
    lists[i]->SetComputeRootUnorderedAccessView(1, results->GetGPUVirtualAddress());
    lists[i]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
    lists[i]->RSSetViewports(1, &viewport);
    lists[i]->RSSetScissorRects(1, &scissor);
    return S_OK;
  };

  // the slow draw's target, the quick one's where they share depth alone, and those drawn between
  enum { Slow, Quick, Between };
  D3D12_RESOURCE_DESC color_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 size,
                                 size,
                                 1,
                                 1,
                                 DXGI_FORMAT_R32_UINT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  auto depth_desc = color_desc;
  depth_desc.Format = DXGI_FORMAT_D32_FLOAT;
  depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  const D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> colors[Between + others], depth;
  for (auto &color : colors)
    CHECK(device->CreateCommittedResource(
        &properties, D3D12_HEAP_FLAG_NONE, &color_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
        IID_PPV_ARGS(&color)
    ));
  CHECK(device->CreateCommittedResource(
      &properties, D3D12_HEAP_FLAG_NONE, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depth)
  ));
  ComPtr<ID3D12DescriptorHeap> rtv_heap, dsv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, Between + others},
      dsv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap)));
  CHECK(device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&dsv_heap)));
  const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE rtvs[Between + others], dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
  for (UINT i = 0; i < std::size(rtvs); i++) {
    rtvs[i] = {rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr + i * rtv_step};
    device->CreateRenderTargetView(colors[i].Get(), nullptr, rtvs[i]);
  }
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 image_bytes;
  device->GetCopyableFootprints(&color_desc, 0, 1, 0, &footprint, nullptr, nullptr, &image_bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, image_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(readback ? S_OK : E_FAIL);

  auto draw = [&](UINT list, UINT pipeline, UINT target, UINT value, UINT iterations) {
    lists[list]->SetPipelineState(pipelines[pipeline].Get());
    lists[list]->OMSetRenderTargets(1, &rtvs[target], FALSE, pipeline == Plain ? nullptr : &dsv);
    const UINT constants[] = {value, iterations, 0};
    lists[list]->SetGraphicsRoot32BitConstants(0, UINT(std::size(constants)), constants, 0);
    const float z = 0.5f;
    lists[list]->SetGraphicsRoot32BitConstants(0, 1, &z, UINT(std::size(constants)));
    lists[list]->DrawInstanced(3, 1, 0, 0);
  };
  auto dispatch = [&](UINT list, UINT iterations) {
    lists[list]->SetPipelineState(compute.Get());
    const UINT constants[] = {1, iterations, 0};
    lists[list]->SetComputeRoot32BitConstants(0, UINT(std::size(constants)), constants, 0);
    lists[list]->Dispatch(groups, 1, 1);
  };
  const UINT slow = 1, quick = 2, between = 9;
  const FLOAT cleared[4] = {7};
  for (auto &shape : shapes)
    for (bool with_depth : {false, true}) {
      step("%s, %s", shape.name, with_depth ? "depth" : "color");
      for (UINT r = 0; r < repeats; r++) {
        // in a call of its own, so that no pass below has a clear to begin with
        CHECK(begin(drawn));
        for (UINT i = 0; i < Between; i++)
          lists[drawn]->ClearRenderTargetView(rtvs[i], cleared, 0, nullptr);
        lists[drawn]->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
        CHECK(submit(device.Get(), queue.Get(), lists[drawn].Get()));

        const UINT target = with_depth ? Quick : Slow;
        UINT list_at = 0, first_of_call = 0, other = 0;
        ID3D12CommandList *ran[drawn];
        // ends the list, and with it the call, whose lists run together
        auto end = [&](bool call) {
          HRESULT hr = lists[list_at]->Close();
          ran[list_at] = lists[list_at].Get();
          list_at++;
          if (call && SUCCEEDED(hr)) {
            queue->ExecuteCommandLists(list_at - first_of_call, ran + first_of_call);
            first_of_call = list_at;
          }
          return hr;
        };
        CHECK(begin(0));
        for (const char *next = shape.work; *next; next++)
          switch (*next) {
          case 'p':
            draw(list_at, Plain, Slow, between, work);
            break;
          case 's':
            draw(list_at, with_depth ? Writes : Plain, Slow, slow, work);
            break;
          case 'b':
            draw(list_at, Plain, Between + other++, between, 0);
            break;
          case 'c':
          case 'C':
            dispatch(list_at, *next == 'C' ? 2 * work : 1);
            break;
          case 'q':
            draw(list_at, with_depth ? Equal : Plain, target, quick, 0);
            break;
          default:
            CHECK(end(*next == '/'));
            CHECK(begin(list_at));
          }
        CHECK(end(true));

        CHECK(forget(readback.Get()));
        CHECK(begin(drawn));
        auto list = lists[drawn].Get();
        transition(list, colors[target].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{colors[target].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list, colors[target].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        CHECK(submit(device.Get(), queue.Get(), list));
        BYTE *mapped;
        CHECK(readback->Map(0, nullptr, (void **)&mapped));
        UINT wrong = 0, first = 0, at = 0;
        for (UINT p = 0; p < size * size; p++) {
          UINT got;
          memcpy(&got, mapped + p / size * footprint.Footprint.RowPitch + p % size * sizeof(UINT), sizeof(UINT));
          if (got != quick && !wrong++)
            first = got, at = p;
        }
        readback->Unmap(0, nullptr);
        expect(
            !wrong, "repeat %u: %u of %u pixels wrong, the first %u at %u, %u, want %u", r, wrong, size * size, first,
            at % size, at / size, quick
        );
      }
    }
  return verdict();
}
