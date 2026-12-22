// contract: a timestamp is the GPU clock "at the instant that the GPU is finished with all the preceding workload"
// (D3D11.3 functional specification, 20.4.3), wherever in a command list it is: two around work differ by that work,
// also where the work goes on in the pass of the work before it. each kind of work runs with 1 and with 16 units
// between two timestamps: 16 take at least twice as long as 1, and at least a quarter of what the same work takes with
// each timestamp in a list of its own, each the least of several runs, as other work on the GPU only adds to one.
// a timestamp may end the pass around it, and a render pass begun again has its targets' contents, its state and its
// occlusion and pipeline statistics queries as before: draws with a timestamp between any two of them, one of them
// indirect and one a bundle's, in a plain pass, in a D3D12 render pass that resolves as it ends, and in one suspended
// in a list and resumed in the next. a resolve after a pass is not in the clock the pass ends with.
// Mullion's own: timestamps with nothing but state, barriers and events between them are one sample, of one pass.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#20.4.3%20TIMESTAMP
#include "d3d12_test.hpp"
#include <algorithm>
#include <functional>

static const char hlsl[] = R"hlsl(
cbuffer Parameters : register(b0) { float4 color; float depth; uint loops; };
RWStructuredBuffer<float> output : register(u0);
float work(float x) {
  for (uint i = 0; i < loops; i++)
    x = frac(x * 1.37 + 0.11);
  return x;
}
[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) { output[id.x] = work(id.x * 0.0001); }
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, depth, 1); }
float4 ps(float4 p : SV_Position) : SV_Target { return color + (work(p.x * 0.001 + p.y * 0.0007) > 100000); }
)hlsl";

static constexpr UINT side = 512, unit = 1500, rounds = 7;
static constexpr auto TIMESTAMP = D3D12_QUERY_TYPE_TIMESTAMP;

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto cs = compiler.compile(hlsl, "cs", "cs"), vs = compiler.compile(hlsl, "vs", "vs"),
       ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!cs.empty() && !vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocators[3], bundle_allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle_allocator)));
  ComPtr<ID3D12GraphicsCommandList4> lists[3];
  for (UINT i = 0; i < 3; i++) {
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr, IID_PPV_ARGS(&lists[i])));
    CHECK(lists[i]->Close());
  }
  ComPtr<ID3D12Fence> fence;
  UINT64 fence_value = 0;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

  D3D12_ROOT_PARAMETER parameters[2] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  parameters[0].Constants.Num32BitValues = 6;
  auto roots = root_signature(device.Get(), {UINT(std::size(parameters)), parameters});
  if (!expect(roots, "no root signature"))
    return verdict();
  ComPtr<ID3D12PipelineState> compute, heavy, layered;
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{roots.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
  desc.SampleDesc.Count = 1;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&heavy)));
  // adds the color times the blend factor to the samples whose stencil is the reference and whose depth is not nearer
  auto &blend = desc.BlendState.RenderTarget[0];
  blend = {TRUE, FALSE, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_BLEND_FACTOR,
           D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  const D3D12_DEPTH_STENCILOP_DESC equal{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                         D3D12_COMPARISON_FUNC_EQUAL};
  desc.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_GREATER_EQUAL, TRUE, 0xff, 0xff,
                            equal, equal};
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  desc.SampleDesc.Count = 4;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&layered)));

  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2}, dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  CHECK(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsvs)));
  auto texture = [&](DXGI_FORMAT format, UINT samples, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, format,
                                           {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> res;
    device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture_desc, state, nullptr, IID_PPV_ARGS(&res));
    return res;
  };
  auto target = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  auto color = texture(DXGI_FORMAT_R8G8B8A8_UNORM, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  auto depth = texture(DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 4, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  auto resolved = texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
  auto output = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, side * side * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto copied = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_STATE_COPY_DEST);
  auto pixels = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, side * side * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  auto results = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 4096, D3D12_RESOURCE_STATE_COPY_DEST);
  auto arguments = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(target && color && depth && resolved && output && copied && pixels && results && arguments, "no resources"))
    return verdict();
  auto heavy_rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), layered_rtv = heavy_rtv;
  layered_rtv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, heavy_rtv);
  device->CreateRenderTargetView(color.Get(), nullptr, layered_rtv);
  device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
  // while a reserved buffer exists an aliasing barrier leaves a pass of its own in the list
  ComPtr<ID3D12Resource> reserved;
  const D3D12_RESOURCE_DESC reserved_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                          {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  CHECK(device->CreateReservedResource(&reserved_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&reserved)));
  D3D12_DRAW_ARGUMENTS *draw_arguments;
  CHECK(arguments->Map(0, nullptr, (void **)&draw_arguments));
  *draw_arguments = {3, 1, 0, 0};
  arguments->Unmap(0, nullptr);
  ComPtr<ID3D12CommandSignature> indirect;
  const D3D12_INDIRECT_ARGUMENT_DESC draw_argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  const D3D12_COMMAND_SIGNATURE_DESC indirect_desc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &draw_argument};
  CHECK(device->CreateCommandSignature(&indirect_desc, nullptr, IID_PPV_ARGS(&indirect)));

  ComPtr<ID3D12QueryHeap> clocks, occlusion, statistics;
  const D3D12_QUERY_HEAP_DESC clock_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 16}, occlusion_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2},
      statistics_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 2};
  CHECK(device->CreateQueryHeap(&clock_desc, IID_PPV_ARGS(&clocks)));
  CHECK(device->CreateQueryHeap(&occlusion_desc, IID_PPV_ARGS(&occlusion)));
  CHECK(device->CreateQueryHeap(&statistics_desc, IID_PPV_ARGS(&statistics)));

  struct Constants {
    float color[4];
    float depth;
    UINT loops;
  };
  auto constants = [](ID3D12GraphicsCommandList *list, const Constants &values) {
    list->SetGraphicsRoot32BitConstants(0, 6, &values, 0);
    list->SetComputeRoot32BitConstants(0, 6, &values, 0);
  };
  const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
  const D3D12_RECT whole{0, 0, LONG(side), LONG(side)}, left{0, 0, LONG(side / 2), LONG(side)};
  auto stamp = [&](ID3D12GraphicsCommandList *list, UINT i) { list->EndQuery(clocks.Get(), TIMESTAMP, i); };
  auto begin = [&](UINT i, bool dispatches) {
    ID3D12GraphicsCommandList *list = lists[i].Get();
    if (HRESULT hr = allocators[i]->Reset(); FAILED(hr))
      return hr;
    HRESULT hr = list->Reset(allocators[i].Get(), dispatches ? compute.Get() : heavy.Get());
    list->SetGraphicsRootSignature(roots.Get());
    list->SetComputeRootSignature(roots.Get());
    list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
    list->SetGraphicsRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &whole);
    list->OMSetRenderTargets(1, &heavy_rtv, FALSE, nullptr);
    return hr;
  };
  // runs the first `count` lists in one call. `t`: `stamps` timestamps the last one resolved, which are in order and
  // between the clocks around the call
  UINT64 t[16];
  auto run = [&](UINT count, UINT stamps) -> HRESULT {
    ID3D12CommandList *all[3];
    for (UINT i = 0; i < count; i++) {
      if (HRESULT hr = lists[i]->Close(); FAILED(hr))
        return hr;
      all[i] = lists[i].Get();
    }
    UINT64 before, after, cpu, *mapped;
    queue->GetClockCalibration(&before, &cpu);
    queue->ExecuteCommandLists(count, all);
    queue->Signal(fence.Get(), ++fence_value);
    fence->SetEventOnCompletion(fence_value, nullptr);
    queue->GetClockCalibration(&after, &cpu);
    if (HRESULT hr = results->Map(0, nullptr, (void **)&mapped); FAILED(hr))
      return hr;
    memcpy(t, mapped, sizeof(t));
    results->Unmap(0, nullptr);
    expect(t[0] >= before && t[stamps - 1] <= after, "timestamps %llu to %llu outside %llu to %llu", t[0], t[stamps - 1],
           before, after);
    for (UINT i = 1; i < stamps; i++)
      expect(t[i] >= t[i - 1], "timestamp %u is %llu, after %llu", i, t[i], t[i - 1]);
    return device->GetDeviceRemovedReason();
  };
  auto resolve_clocks = [&](ID3D12GraphicsCommandList *list, UINT stamps) {
    list->ResolveQueryData(clocks.Get(), TIMESTAMP, 0, stamps, results.Get(), 0);
  };

  // the least ticks between two timestamps around `loops` of work
  enum class Place { First, After, OwnLists };
  auto measure = [&](bool dispatches, Place place, UINT loops, UINT64 &least) -> HRESULT {
    auto work = [&](ID3D12GraphicsCommandList *list, UINT count, bool small) {
      constants(list, {{}, 0, count});
      if (dispatches)
        list->Dispatch(small ? 1 : side * side / 64, 1, 1);
      else
        list->DrawInstanced(3, 1, 0, 0);
    };
    least = ~0ull;
    for (UINT round = 0; round < rounds; round++) {
      UINT last = place == Place::OwnLists ? 2 : 0;
      for (UINT i = 0; i <= last; i++)
        CHECK(begin(i, dispatches));
      if (place == Place::After)
        work(lists[0].Get(), 1, true);
      stamp(lists[0].Get(), 0);
      work(lists[last / 2].Get(), loops, false);
      stamp(lists[last].Get(), 1);
      resolve_clocks(lists[last].Get(), 2);
      CHECK(run(last + 1, 2));
      least = std::min(least, t[1] - t[0]);
    }
    return S_OK;
  };
  for (bool dispatches : {true, false}) {
    auto kind = dispatches ? "dispatch" : "draw";
    UINT64 reference = 0;
    for (auto place : {Place::OwnLists, Place::First, Place::After}) {
      auto where = place == Place::OwnLists ? "timestamps in lists of their own"
                   : place == Place::First  ? "first of its pass"
                                            : "after a small one in the same pass";
      step("a %s, %s", kind, where);
      UINT64 small, large;
      CHECK(measure(dispatches, place, unit, small));
      CHECK(measure(dispatches, place, 16 * unit, large));
      if (place == Place::OwnLists)
        reference = large;
      expect(large && large >= 2 * small && large >= reference / 4,
             "16 units took %llu ticks, 1 took %llu; 16 between timestamps in lists of their own %llu", large, small,
             reference);
    }
  }

  for (UINT kind = 0; kind < 3; kind++) {
    step("timestamps with state, barriers and events between them, after a %s",
         kind == 0 ? "draw" : kind == 1 ? "dispatch" : "copy");
    auto list = lists[0].Get();
    CHECK(begin(0, kind == 1));
    constants(list, {{}, 0, unit});
    if (kind == 0)
      list->DrawInstanced(3, 1, 0, 0);
    else if (kind == 1)
      list->Dispatch(side * side / 64, 1, 1);
    else
      list->CopyBufferRegion(copied.Get(), 0, arguments.Get(), 0, 256);
    const std::function<void()> between[] = {
        [&] {},
        [&] {
          list->SetPipelineState(kind == 1 ? heavy.Get() : compute.Get());
          list->RSSetScissorRects(1, &left);
          list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
          list->OMSetRenderTargets(1, &layered_rtv, FALSE, &dsv);
          constants(list, {{1}, 1, 1});
        },
        [&] {
          transition(list, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
          transition(list, target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
          D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
          list->ResourceBarrier(1, &barrier);
        },
        [&] {
          D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
          list->ResourceBarrier(1, &barrier);
          list->ResourceBarrier(1, &barrier);
        },
        [&] {
          list->BeginEvent(1, "event", 6);
          list->SetMarker(1, "marker", 7);
          list->EndEvent();
        },
    };
    UINT stamps = 0;
    stamp(list, stamps++);
    for (auto &change : between) {
      change();
      stamp(list, stamps++);
    }
    resolve_clocks(list, stamps);
    CHECK(run(1, stamps));
    for (UINT i = 1; i < stamps; i++)
      expect(t[i] == t[0], "timestamp %u is %llu ticks after the first", i, t[i] - t[0]);
  }

  ComPtr<ID3D12GraphicsCommandList> bundle;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_allocator.Get(), layered.Get(), IID_PPV_ARGS(&bundle)));
  bundle->SetGraphicsRootSignature(roots.Get());
  bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  const Constants blue{{0, 0, 1, 1}, 0.4f, 0};
  bundle->SetGraphicsRoot32BitConstants(0, 6, &blue, 0);
  bundle->DrawInstanced(3, 1, 0, 0);
  CHECK(bundle->Close());
  enum class Kind { Plain, RenderPass, Suspended };
  for (auto kind : {Kind::Plain, Kind::RenderPass, Kind::Suspended}) {
    step("draws with a timestamp between any two, %s", kind == Kind::Plain        ? "in a plain pass"
                                                       : kind == Kind::RenderPass ? "in a render pass that resolves"
                                                                                  : "in a render pass suspended and resumed");
    const float black[4] = {}, factor[4] = {0.2f, 0.2f, 0.2f, 0.2f};
    const UINT count = kind == Kind::Suspended ? 2 : 1;
    CHECK(forget(pixels.Get()));
    UINT stamps = 0;
    for (UINT part = 0; part < count; part++) {
      auto list = lists[part].Get();
      CHECK(begin(part, false));
      list->SetPipelineState(layered.Get());
      list->RSSetScissorRects(1, &left);
      list->OMSetBlendFactor(factor);
      list->OMSetStencilRef(5);
      list->BeginQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, part);
      list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, part);
      if (kind == Kind::Plain) {
        list->OMSetRenderTargets(1, &layered_rtv, FALSE, &dsv);
        list->ClearRenderTargetView(layered_rtv, black, 0, nullptr);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0, 5, 0, nullptr);
      } else {
        const auto first = part ? D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE : D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
        const auto last = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        D3D12_RENDER_PASS_RENDER_TARGET_DESC rt{layered_rtv, {first}, {last}};
        rt.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        const D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS sub{0, 0, 0, 0, whole};
        if (kind == Kind::RenderPass) {
          rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE;
          rt.EndingAccess.Resolve = {color.Get(), resolved.Get(), 1, &sub, DXGI_FORMAT_R8G8B8A8_UNORM,
                                     D3D12_RESOLVE_MODE_AVERAGE, FALSE};
        }
        D3D12_RENDER_PASS_DEPTH_STENCIL_DESC ds{dsv, {first}, {first}, {last}, {last}};
        ds.DepthBeginningAccess.Clear.ClearValue.Format = ds.StencilBeginningAccess.Clear.ClearValue.Format =
            DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        ds.StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil = 5;
        list->BeginRenderPass(1, &rt, &ds, kind == Kind::RenderPass ? D3D12_RENDER_PASS_FLAG_NONE
                                           : part ? D3D12_RENDER_PASS_FLAG_RESUMING_PASS : D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS);
      }
      if (!part) {
        constants(list, {{1, 0, 0, 1}, 0.2f, 0});
        list->DrawInstanced(3, 1, 0, 0);
        stamp(list, stamps++);
        constants(list, {{0, 1, 0, 1}, 0.4f, 0});
        list->DrawInstanced(3, 1, 0, 0);
        stamp(list, stamps++);
      }
      if (part == count - 1) {
        // a pass resumed takes nothing of the list before but its targets' contents
        constants(list, {{0, 1, 0, 1}, 0.4f, 0});
        list->ExecuteIndirect(indirect.Get(), 1, arguments.Get(), 0, nullptr, 0);
        stamp(list, stamps++);
        list->ExecuteBundle(bundle.Get());
        stamp(list, stamps++);
        // nearer than none of what was drawn
        constants(list, {{1, 1, 1, 1}, 0.3f, 0});
        list->DrawInstanced(3, 1, 0, 0);
      }
      if (kind != Kind::Plain)
        list->EndRenderPass();
      list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, part);
      list->EndQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, part);
    }
    auto list = lists[count - 1].Get();
    if (kind != Kind::RenderPass) {
      stamp(list, stamps++);
      transition(list, color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
      list->ResolveSubresource(resolved.Get(), 0, color.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
      transition(list, color.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    stamp(list, stamps++);
    transition(list, resolved.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{resolved.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        dst{pixels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, side, side, 1, side * 4};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list, resolved.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    resolve_clocks(list, stamps);
    const UINT64 samples_at = 1024, statistics_at = 2048;
    list->ResolveQueryData(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, count, results.Get(), samples_at);
    list->ResolveQueryData(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, count, results.Get(), statistics_at);
    CHECK(run(count, stamps));
    expect(t[stamps - 1] > t[stamps - 2], "the last timestamp, after a resolve, is the one before it: %llu", t[stamps - 1]);
    BYTE *bytes;
    CHECK(results->Map(0, nullptr, (void **)&bytes));
    UINT64 samples = 0, vertices = 0;
    for (UINT part = 0; part < count; part++) {
      samples += reinterpret_cast<const UINT64 *>(bytes + samples_at)[part];
      vertices += reinterpret_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(bytes + statistics_at)[part].IAVertices;
    }
    results->Unmap(0, nullptr);
    // four draws pass, of 4 samples in each pixel of the left half; the fifth is behind them
    expect(samples == 4ull * 4 * side * side / 2, "%llu samples passed, not %u", samples, 4 * 4 * side * side / 2);
    expect(vertices == 5 * 3, "%llu vertices, not %u", vertices, 5 * 3);
    const uint32_t want = 51 | 102 << 8 | 51 << 16 | 204u << 24;
    uint32_t *texels;
    CHECK(pixels->Map(0, nullptr, (void **)&texels));
    for (UINT i = 0; i < side * side; i++)
      if (!expect(texels[i] == (i % side < side / 2 ? want : 0), "texel %u,%u is %08x, want %08x", i % side, i / side,
                  texels[i], i % side < side / 2 ? want : 0))
        break;
    pixels->Unmap(0, nullptr);
  }
  return verdict();
}
