// contract: a timestamp orders nothing and waits for all before it. "observable rendering results must match results
// produced by serial processing of tasks" (D3D11.3 functional specification, 4.2 Fixed Order of Pipeline Results),
// and a timestamp is the GPU clock "at the instant that the GPU is finished with all the preceding workload" (20.4.3).
// short work, a slow draw or dispatch and a quick draw have a timestamp between any two. the short work is a draw, an
// indirect one, or a clear or a resolve, whose pass has no draw. the quick draw adds to what the slow work wrote: by
// blending over its target, or by reading its texture or buffer behind a barrier. each case of each round writes
// another value, so what an earlier one left there is wrong, too.
// the slow work is the same in each round, so no interval around it is under a quarter of their median: one is where
// the first timestamp was read when the slow work already ran. nor is a timestamp earlier than the one before it.
// another process draws in many short lists meanwhile, as Mullion's fault of that kind (a Metal 4 command buffer's
// timestamp behind a render pass) was rare without one.
// argv[2]: for how many seconds it goes on; by default each case runs twelve times for each kind of short work.
// "busy": the other process, which ends with the one argv[3] names.
#include "d3d12_test.hpp"
#include <algorithm>

static constexpr UINT size = 512, group = 64;
// so many iterations a pixel that a quick draw which did not wait for the slow work would run first
static constexpr UINT work = 1u << 14;
static const char hlsl[] = R"hlsl(
cbuffer Parameters : register(b0) { float value; uint work; uint mask; };
RWStructuredBuffer<float> written : register(u1);
StructuredBuffer<float> stored : register(t0);
Texture2D<float> drawn : register(t1);
float slow(uint v) {
  [loop] for (uint i = 0; i < work; i++)
    v = v * 1664525u + 1013904223u;
  return value + (v & mask);
}
uint at(float4 p) { return uint(p.y) * SIZE + uint(p.x); }
float4 corner(uint id) { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
float4 vs(uint id : SV_VertexID) : SV_Position { return corner(id); }
float ps(float4 p : SV_Position) : SV_Target { return slow(at(p)); }
float ps_store(float4 p : SV_Position) : SV_Target { written[at(p)] = slow(at(p)); return 0; }
[numthreads(GROUP, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) { written[id.x] = slow(id.x); }
float ps_texture(float4 p : SV_Position) : SV_Target { return drawn.Load(int3(p.xy, 0)) + value; }
float ps_buffer(float4 p : SV_Position) : SV_Target { return stored[at(p)] + value; }
void vs_fetch(uint id : SV_VertexID, out float4 p : SV_Position, out nointerpolation float first : FIRST) {
  p = corner(id);
  first = stored[SIZE * SIZE - 1];
}
float ps_fetched(float4 p : SV_Position, nointerpolation float first : FIRST) : SV_Target { return first + value; }
)hlsl";

// what is before the first timestamp
enum First { Draw, Indirect, Counted, Clear, Resolve, Firsts };
static const char *firsts[] = {"a draw", "an indirect draw", "an indirect draw with a count", "a clear", "a resolve"};
enum Case { Blended, Sampled, Stored, Fetched, Dispatched, Cases };
// a process that keeps the GPU busy with many short lists beside this one, whose passes then begin and end amid others
class Other {
  HANDLE done_ = nullptr, process_ = nullptr;

public:
  static std::string
  Name(const char *event, DWORD pid) {
    return std::string("d3d12_timestamp_order.") + event + "." + std::to_string(pid);
  }

  bool
  begin(const char *front) {
    const auto pid = GetCurrentProcessId();
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof(self));
    auto line = std::string("\"") + self + "\" " + front + " busy " + std::to_string(pid);
    done_ = CreateEventA(nullptr, TRUE, FALSE, Name("done", pid).c_str());
    auto ready = CreateEventA(nullptr, TRUE, FALSE, Name("ready", pid).c_str());
    STARTUPINFOA startup{sizeof(startup)};
    PROCESS_INFORMATION info;
    if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info))
      return false;
    CloseHandle(info.hThread);
    process_ = info.hProcess;
    HANDLE either[] = {ready, process_};
    return WaitForMultipleObjects(2, either, FALSE, 30000) == WAIT_OBJECT_0;
  }

  bool
  end() {
    DWORD code = 1;
    SetEvent(done_);
    return WaitForSingleObject(process_, 30000) == WAIT_OBJECT_0 && GetExitCodeProcess(process_, &code) && !code;
  }
};

static const char *names[] = {
    "a draw blended over the target", "a draw that reads the target", "a draw that reads what pixels stored",
    "vertices that read what pixels stored", "a draw that reads what a dispatch stored"
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  const bool busy = argc > 3 && !strcmp(argv[2], "busy");
  const UINT seconds = argc > 2 ? atoi(argv[2]) : 0;
  const std::vector<std::string> defines = {"SIZE=" + std::to_string(size), "GROUP=" + std::to_string(group)};
  auto shader = [&](const char *entry, const char *stage) { return compiler.compile(hlsl, entry, stage, defines); };
  auto vs = shader("vs", "vs"), vs_fetch = shader("vs_fetch", "vs"), ps = shader("ps", "ps"),
       ps_store = shader("ps_store", "ps"), ps_texture = shader("ps_texture", "ps"), ps_buffer = shader("ps_buffer", "ps"),
       ps_fetched = shader("ps_fetched", "ps"), cs = shader("cs", "cs");
  for (auto code : {&vs, &vs_fetch, &ps, &ps_store, &ps_texture, &ps_buffer, &ps_fetched, &cs})
    if (!expect(!code->empty(), "HLSL did not compile"))
      return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
  D3D12_ROOT_PARAMETER parameters[4] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
                                        {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                        {D3D12_ROOT_PARAMETER_TYPE_SRV},
                                        {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}};
  parameters[0].Constants.Num32BitValues = 3;
  parameters[1].Descriptor.ShaderRegister = 1;
  parameters[3].DescriptorTable = {1, &range};
  auto roots = root_signature(device.Get(), {UINT(std::size(parameters)), parameters});
  CHECK(roots ? S_OK : E_FAIL);
  ComPtr<ID3D12PipelineState> draws, stores, compute, quick[Cases];
  auto pipeline = [&](const std::string &vertex, const std::string &pixel, bool blend, ComPtr<ID3D12PipelineState> &pso) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{roots.Get(), bytecode(vertex), bytecode(pixel)};
    desc.BlendState.RenderTarget[0] = {blend, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE,
                                       D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
    desc.SampleDesc = {1, 0};
    return device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
  };
  CHECK(pipeline(vs, ps, false, draws));
  CHECK(pipeline(vs, ps_store, false, stores));
  CHECK(pipeline(vs, ps, true, quick[Blended]));
  CHECK(pipeline(vs, ps_texture, false, quick[Sampled]));
  CHECK(pipeline(vs, ps_buffer, false, quick[Stored]));
  CHECK(pipeline(vs_fetch, ps_fetched, false, quick[Fetched]));
  quick[Dispatched] = quick[Stored];
  const D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{roots.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // the slow draw's target, which the blended one shares, and the reading draws'
  const D3D12_RESOURCE_DESC color_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  const D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> colors[2];
  ComPtr<ID3D12DescriptorHeap> rtv_heap, srv_heap;
  const D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2},
      srv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap)));
  CHECK(device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&srv_heap)));
  D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2];
  for (UINT i = 0; i < 2; i++) {
    CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &color_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&colors[i])));
    rtvs[i] = {rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr +
               i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
    device->CreateRenderTargetView(colors[i].Get(), nullptr, rtvs[i]);
  }
  device->CreateShaderResourceView(colors[0].Get(), nullptr, srv_heap->GetCPUDescriptorHandleForHeapStart());
  auto written = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, size * size * sizeof(float), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 image_bytes;
  device->GetCopyableFootprints(&color_desc, 0, 1, 0, &footprint, nullptr, nullptr, &image_bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, image_bytes, D3D12_RESOURCE_STATE_COPY_DEST),
       clock = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(written && readback && clock ? S_OK : E_FAIL);
  ComPtr<ID3D12QueryHeap> clocks;
  const D3D12_QUERY_HEAP_DESC clock_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 3};
  CHECK(device->CreateQueryHeap(&clock_desc, IID_PPV_ARGS(&clocks)));

  auto set = [&](float value, UINT loops) {
    UINT constants[3] = {0, loops, 0};
    memcpy(constants, &value, sizeof(value));
    list->SetGraphicsRoot32BitConstants(0, 3, constants, 0);
    list->SetComputeRoot32BitConstants(0, 3, constants, 0);
  };
  auto draw = [&](ID3D12PipelineState *pso, UINT target, float value, UINT loops) {
    list->SetPipelineState(pso);
    list->OMSetRenderTargets(1, &rtvs[target], FALSE, nullptr);
    set(value, loops);
    list->DrawInstanced(3, 1, 0, 0);
  };
  auto stamp = [&](UINT i) { list->EndQuery(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i); };
  constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  D3D12_RESOURCE_DESC samples_desc = color_desc, resolved_desc = color_desc;
  samples_desc.Format = resolved_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  samples_desc.SampleDesc.Count = 4;
  resolved_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  ComPtr<ID3D12Resource> samples, resolved;
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &samples_desc, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                                        nullptr, IID_PPV_ARGS(&samples)));
  CHECK(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &resolved_desc, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                                        nullptr, IID_PPV_ARGS(&resolved)));
  // one draw's arguments, and behind them how many there are
  auto arguments = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  CHECK(arguments ? S_OK : E_FAIL);
  UINT *argument;
  CHECK(arguments->Map(0, nullptr, (void **)&argument));
  const UINT draw_arguments[] = {3, 1, 0, 0, 1};
  memcpy(argument, draw_arguments, sizeof(draw_arguments));
  arguments->Unmap(0, nullptr);
  const D3D12_INDIRECT_ARGUMENT_DESC argument_desc{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  const D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument_desc};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)));

  const D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  const D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
  if (busy) {
    const DWORD pid = atoi(argv[3]);
    HANDLE until[] = {OpenEventA(SYNCHRONIZE, FALSE, Other::Name("done", pid).c_str()), OpenProcess(SYNCHRONIZE, FALSE, pid)};
    auto ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, Other::Name("ready", pid).c_str());
    ComPtr<ID3D12Fence> fence;
    CHECK(until[0] && until[1] && ready ? device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)) : E_FAIL);
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->SetGraphicsRootSignature(roots.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    draw(draws.Get(), 0, 0, 64);
    CHECK(list->Close());
    ID3D12CommandList *const lists[] = {list.Get()};
    UINT64 runs = 0;
    while (WaitForMultipleObjects(2, until, FALSE, 0) == WAIT_TIMEOUT) {
      queue->ExecuteCommandLists(1, lists);
      CHECK(queue->Signal(fence.Get(), ++runs));
      if (runs > 2)
        CHECK(fence->SetEventOnCompletion(runs - 2, nullptr));
      SetEvent(ready);
    }
    CHECK(fence->SetEventOnCompletion(runs, nullptr));
    return 0;
  }
  Other other;
  if (!expect(other.begin(argv[1]), "no other process"))
    return verdict();

  std::vector<UINT64> took[Cases][Firsts];
  auto start = [&] {
    HRESULT hr;
    if (FAILED(hr = allocator->Reset()) || FAILED(hr = list->Reset(allocator.Get(), nullptr)))
      return hr;
    list->SetDescriptorHeaps(1, srv_heap.GetAddressOf());
    list->SetGraphicsRootSignature(roots.Get());
    list->SetComputeRootSignature(roots.Get());
    list->SetComputeRootUnorderedAccessView(1, written->GetGPUVirtualAddress());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    return S_OK;
  };
  auto begin_with = [&](First first) {
    const float black[4] = {};
    if (first == Clear)
      list->ClearRenderTargetView(rtvs[1], black, 0, nullptr);
    else if (first == Resolve)
      list->ResolveSubresource(resolved.Get(), 0, samples.Get(), 0, samples_desc.Format);
    else if (first == Draw)
      draw(draws.Get(), 0, 1, 1);
    else {
      list->SetPipelineState(draws.Get());
      list->OMSetRenderTargets(1, &rtvs[0], FALSE, nullptr);
      set(1, 1);
      list->ExecuteIndirect(signature.Get(), 1, arguments.Get(), 0, first == Counted ? arguments.Get() : nullptr,
                            first == Counted ? sizeof(D3D12_DRAW_ARGUMENTS) : 0);
    }
  };
  // `ticks` are of the same work
  auto steady = [&](std::vector<UINT64> &ticks) {
    if (ticks.empty())
      return;
    std::sort(ticks.begin(), ticks.end());
    const auto median = ticks[ticks.size() / 2];
    const auto under = UINT(std::lower_bound(ticks.begin(), ticks.end(), median / 4) - ticks.begin());
    printf("%u intervals, %u under a quarter, least %llu, median %llu ticks\n", UINT(ticks.size()), under, ticks[0], median);
    expect(!under, "%u of %u intervals around the slow work are under a quarter of their median %llu, the least %llu", under,
           UINT(ticks.size()), median, ticks[0]);
  };

  const auto began = GetTickCount64();
  UINT rounds = 0;
  for (; seconds ? GetTickCount64() - began < seconds * 1000ull : rounds < 12 * Firsts; rounds++)
    for (UINT c = 0; c < Cases; c++) {
      step("%s", names[c]);
      CHECK(start());
      const auto before = First(rounds % Firsts);
      const float slow = float(2 + (rounds * Cases + c) % 1000), added = 4096;
      begin_with(before);
      stamp(0);
      if (c == Dispatched) {
        list->SetPipelineState(compute.Get());
        set(slow, work);
        list->Dispatch(size * size / group, 1, 1);
      } else if (c == Stored || c == Fetched) {
        list->SetGraphicsRootUnorderedAccessView(1, written->GetGPUVirtualAddress());
        draw(stores.Get(), 0, slow, work);
      } else {
        draw(draws.Get(), 0, slow, work);
      }
      if (c == Sampled) {
        transition(list.Get(), colors[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->SetGraphicsRootDescriptorTable(3, srv_heap->GetGPUDescriptorHandleForHeapStart());
      } else if (c != Blended) {
        transition(list.Get(), written.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readable);
        list->SetGraphicsRootShaderResourceView(2, written->GetGPUVirtualAddress());
      }
      stamp(1);
      const UINT target = c == Blended ? 0 : 1;
      draw(quick[c].Get(), target, added, 0);
      stamp(2);
      if (c == Sampled)
        transition(list.Get(), colors[0].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      else if (c != Blended)
        transition(list.Get(), written.Get(), readable, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      transition(list.Get(), colors[target].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      const D3D12_TEXTURE_COPY_LOCATION src{colors[target].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dst.PlacedFootprint = footprint;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      transition(list.Get(), colors[target].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      list->ResolveQueryData(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 3, clock.Get(), 0);
      CHECK(forget(readback.Get()));
      CHECK(submit(device.Get(), queue.Get(), list.Get()));

      BYTE *mapped;
      CHECK(readback->Map(0, nullptr, (void **)&mapped));
      UINT wrong = 0, at = 0;
      float first = 0;
      for (UINT y = 0; y < size; y++) {
        auto row = reinterpret_cast<const float *>(mapped + y * footprint.Footprint.RowPitch);
        for (UINT x = 0; x < size; x++)
          if (row[x] != slow + added && !wrong++)
            first = row[x], at = y * size + x;
      }
      readback->Unmap(0, nullptr);
      expect(!wrong, "round %u: %u of %u pixels wrong, the first %g at %u, %u, want %g", rounds, wrong, size * size, first,
             at % size, at / size, slow + added);
      const UINT64 *t;
      CHECK(clock->Map(0, nullptr, (void **)&t));
      expect(t[0] <= t[1] && t[1] <= t[2], "round %u: timestamps %llu, %llu, %llu are out of order", rounds, t[0], t[1], t[2]);
      took[c][before].push_back(t[1] > t[0] ? t[1] - t[0] : 0);
      clock->Unmap(0, nullptr);
    }
  expect(other.end(), "the other process failed");
  for (UINT c = 0; c < Cases; c++)
    for (UINT before = 0; before < Firsts; before++) {
      step("%s, the first timestamp after %s", names[c], firsts[before]);
      steady(took[c][before]);
    }
  return verdict();
}
