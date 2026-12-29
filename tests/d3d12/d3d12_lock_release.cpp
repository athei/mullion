// contract: a lock that a thread takes in a loop, releases there and leaves with a break is free for the threads still
// in the loop. DXBC has the release inside the loop. a GPU that runs the block of the break only once every thread of
// the SIMD group has left the loop never gets there. Direct3D does not say that such a loop ends, so this is what
// shaders expect and not a rule of it.
// - store, exchange: how the lock is released
// - nested: a store, and the loop is in another one, which takes the lock four times
// - tickets: a ticket lock. the loop waits with a load for the thread's number, and the release is a store of the next
// - ticket atomics: one that waits with an atomic that changes nothing
// - only way out: a loop that is left with the lock alone, as shaders have it, so that all behind it is behind the
//   release: a barrier of the group and another write to the lock's resource. DXBC has only one of the two, as fxc
//   drops the other. a thread at the limit of turns leaves the same way, and stores to a word that nothing reads instead
// - discard: a store, in pixels of which every other one is discarded before the loop. those take no lock
// a lock is for the 64 threads of a group, for 32 pixels, or for 8 pixels of 4 samples in a shader that runs per
// sample, so that the threads of one SIMD group wait for each other. one gives up after a number of turns, which is a
// wrong result: 4096, and 1024 where the shader runs per sample. the loops on a texture in pixels are a run of their
// own (`texture`), with 16384. a thread that gives up writes down what it read of the lock last and how often that
// changed. if it read a lock as taken that is free after the run, and the value had stopped changing, the release was
// lost or the read is an old one. if the value changed until the end, others were only faster
#include "d3d12_test.hpp"

enum Stage { Compute, Pixels, Samples, Stages };
enum Kind { Texture, Typed, Structured, Raw, Groupshared, Kinds };
enum Shape { Store, Exchange, Nested, Tickets, TicketAtomics, OnlyWayOut, Discard, Shapes };
static constexpr UINT locks = 64, width = locks, height = 3;
static constexpr UINT turns[] = {4096, 4096, 1024}, texture_turns = 16384;
static constexpr UINT threads[] = {64, 32, 32}, samples[] = {1, 1, 4}, columns[] = {1, 64, 32}, rows[] = {1, 32, 16};
static const char *const stages[] = {"compute", "pixels", "samples"};
static const char *const kinds[] = {"texture", "typed buffer", "structured buffer", "raw buffer", "groupshared"};
static const char *const shapes[] = {"store", "exchange", "nested", "tickets", "ticket atomics", "only way out",
                                      "discard"};
// times the lock was taken, threads that gave up, the most turns one took, the sum of what they counted with it, and
// how often it was tried, once in each run of the shader or four times: a pixel shader that does not run per sample
// tries less often. then a record of each of the first threads that gave up
enum { Taken, GaveUp, Most, Sum, Tried, Records };
// the lock, what the thread read of it last, how often that changed and in which turn it did last
enum { Lock, Last, Changes, Changed, Record };
static constexpr UINT records = 8, results = Records + records * Record;

static const char hlsl[] = R"hlsl(
#if KIND == 0
globallycoherent RWTexture2D<uint> memory : register(u1);
#define AT(i) memory[uint2((i) & 63, (i) >> 6)]
#elif KIND == 1
globallycoherent RWBuffer<uint> memory : register(u1);
#define AT(i) memory[i]
#elif KIND == 2
globallycoherent RWStructuredBuffer<uint> memory : register(u1);
#define AT(i) memory[i]
#elif KIND == 3
globallycoherent RWByteAddressBuffer memory : register(u1);
#else
// one lock a group: the lock, what it protects and the next ticket
groupshared uint shared_memory[3];
#define AT(i) shared_memory[(i) >> 6]
#endif
#if KIND == 3
uint load(uint i) { return memory.Load(i * 4); }
void store(uint i, uint value) { memory.Store(i * 4, value); }
void exchange(uint i, uint value) { uint old; memory.InterlockedExchange(i * 4, value, old); }
uint take(uint i, uint value) { uint old; memory.InterlockedCompareExchange(i * 4, 0, value, old); return old; }
uint draw(uint i) { uint old; memory.InterlockedAdd(i * 4, 1, old); return old; }
uint look(uint i) { uint old; memory.InterlockedOr(i * 4, 0, old); return old; }
#else
uint load(uint i) { return AT(i); }
void store(uint i, uint value) { AT(i) = value; }
void exchange(uint i, uint value) { uint old; InterlockedExchange(AT(i), value, old); }
uint take(uint i, uint value) { uint old; InterlockedCompareExchange(AT(i), 0, value, old); return old; }
uint draw(uint i) { uint old; InterlockedAdd(AT(i), 1, old); return old; }
uint look(uint i) { uint old; InterlockedOr(AT(i), 0, old); return old; }
#endif
#if KIND == 4
#define BARRIER GroupMemoryBarrier
#else
#define BARRIER DeviceMemoryBarrier
#endif
RWStructuredBuffer<uint> result : register(u2);
void run(uint at, uint lane) {
  uint most = 0, taken = 0, sum = 0, tried = 0, last = 0, changes = 0, changed = 0;
  bool lost = false;
#if SHAPE == 5
  for (;;) {
    last = take(at, lane + 1);
    most++;
    if (last == 0 || most >= TURNS) {
      lost = last != 0;
      BARRIER();
      const uint count = load(64 + at) + 1;
      store((lost ? 128 : 64) + at, count);
      BARRIER();
      store((lost ? 128 : 0) + at, 0);
      sum = lost ? 0 : count;
      break;
    }
  }
  GroupMemoryBarrierWithGroupSync();
  if (lane == 0)
    store(128 + at, 1);
  taken = lost ? 0 : 1;
  tried = 1;
#else
#if SHAPE == 2
  for (uint n = 0; n < 4 && !lost; n++)
#endif
  {
    uint turn;
    lost = true;
    tried++;
    changes = changed = 0;
#if SHAPE == 3 || SHAPE == 4
    const uint ticket = draw(128 + at);
#endif
    for (turn = 0; turn < TURNS; turn++) {
#if SHAPE == 3
#if KIND == 4
      BARRIER();
#endif
      const uint seen = load(at), wanted = ticket;
#elif SHAPE == 4
      const uint seen = look(at), wanted = ticket;
#else
      const uint seen = take(at, lane + 1), wanted = 0;
#endif
      if (turn > 0 && seen != last) {
        changes++;
        changed = turn;
      }
      last = seen;
      if (seen == wanted) {
        BARRIER();
        uint count = load(64 + at) + 1;
        store(64 + at, count);
        BARRIER();
#if SHAPE == 1
        exchange(at, 0);
#elif SHAPE == 3 || SHAPE == 4
        store(at, ticket + 1);
#else
        store(at, 0);
#endif
        sum += count;
        taken++;
        lost = false;
        break;
      }
    }
    most = max(most, turn);
  }
#endif
  InterlockedAdd(result[0], taken);
  InterlockedAdd(result[4], tried);
  if (lost) {
    uint record;
    InterlockedAdd(result[1], 1, record);
    if (record < RECORDS) {
      record = 5 + record * 4;
      result[record] = at;
      result[record + 1] = last;
      result[record + 2] = changes;
      result[record + 3] = changed;
    }
  }
  InterlockedMax(result[2], most);
  InterlockedAdd(result[3], sum);
}
#if STAGE == 0
[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
#if KIND == 4
  if (lane < 3)
    shared_memory[lane] = 0;
  GroupMemoryBarrierWithGroupSync();
  run(0, lane);
  GroupMemoryBarrierWithGroupSync();
  // d3dcompiler_47 drops the last store to the counter and the release of the lock if nothing reads them
  if (lane == 0)
    InterlockedMax(result[2], (shared_memory[0] | shared_memory[1]) > TURNS);
#else
  run(group.x, lane);
#endif
}
#else
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
#if STAGE == 1
float4 main(float4 position : SV_Position) : SV_Target {
  uint2 at = uint2(position.xy);
#if SHAPE == 6
  if (at.x & 1)
    discard;
#endif
  run(at.y / 4 * 8 + at.x / 8, at.y % 4 * 8 + at.x % 8);
  return 1;
}
#else
float4 main(float4 position : SV_Position, uint index : SV_SampleIndex) : SV_Target {
  uint2 at = uint2(position.xy);
#if SHAPE == 6
  if (at.x & 1)
    discard;
#endif
  run(at.y / 2 * 8 + at.x / 4, (at.y % 2 * 4 + at.x % 4) * 4 + index);
  // the ticket locks do not use the lane, and a shader that does not read the index runs once for the pixel
  return index;
}
#endif
#endif
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const bool texture = argc > 2 && !strcmp(argv[2], "texture");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1};
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &range};
  params[1].Descriptor.ShaderRegister = 2;
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      rtvs_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtvs_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  for (int stage = 0; stage < Stages; stage++)
    for (int kind = 0; kind < Kinds; kind++)
      for (int shape = 0; shape < Shapes; shape++) {
        if (((kind == Groupshared || shape == OnlyWayOut) && stage != Compute) ||
            (shape == Discard && stage == Compute) ||
            texture != (stage == Pixels && kind == Texture && (shape == Nested || shape == Store || shape == Discard)))
          continue;
        const UINT limit = texture ? texture_turns : turns[stage];
        step("%s, %s, %s", stages[stage], kinds[kind], shapes[shape]);
        const std::vector<std::string> defines{
            "STAGE=" + std::to_string(stage), "KIND=" + std::to_string(kind), "SHAPE=" + std::to_string(shape),
            "TURNS=" + std::to_string(limit), "RECORDS=" + std::to_string(records)};
        const auto code = compiler.compile(hlsl, "main", stage == Compute ? "cs" : "ps", defines),
                   vs = stage == Compute ? std::string() : compiler.compile(hlsl, "vs", "vs", defines);
        if (!expect(!code.empty() && (stage == Compute || !vs.empty()), "shaders did not compile"))
          return verdict();
        // committed resources start with zeros
        const D3D12_RESOURCE_DESC
            target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, columns[stage], rows[stage], 1, 1,
                        DXGI_FORMAT_R8G8B8A8_UNORM, {samples[stage], 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET},
            texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                         D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> target, memory;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
        view.Buffer.NumElements = width * height;
        if (kind == Structured)
          view.Format = DXGI_FORMAT_UNKNOWN, view.Buffer.StructureByteStride = sizeof(UINT);
        if (kind == Raw)
          view.Format = DXGI_FORMAT_R32_TYPELESS, view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        if (kind == Texture) {
          CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &texture_desc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&memory)));
        } else {
          memory = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, width * height * sizeof(UINT),
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        }
        constexpr UINT bytes = results * sizeof(UINT), memory_bytes = width * height * sizeof(UINT);
        auto result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
             readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST),
             end = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, memory_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!expect(memory && result && readback && end, "buffers could not be made"))
          return verdict();
        CHECK(forget(readback.Get()));
        device->CreateUnorderedAccessView(memory.Get(), nullptr, kind == Texture ? nullptr : &view,
                                          views->GetCPUDescriptorHandleForHeapStart());
        ComPtr<ID3D12PipelineState> pipeline;
        if (stage == Compute) {
          D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(code)};
          CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
        } else {
          CHECK(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &target_desc,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
          device->CreateRenderTargetView(target.Get(), nullptr, rtv);
          D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(code)};
          desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
          desc.SampleMask = ~0u;
          desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
          desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
          desc.NumRenderTargets = 1, desc.RTVFormats[0] = target_desc.Format, desc.SampleDesc = {samples[stage], 0};
          CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
        }
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pipeline.Get(),
                                        IID_PPV_ARGS(&list)));
        list->SetDescriptorHeaps(1, views.GetAddressOf());
        const auto table = views->GetGPUDescriptorHandleForHeapStart();
        if (stage == Compute) {
          list->SetComputeRootSignature(rs.Get());
          list->SetComputeRootDescriptorTable(0, table);
          list->SetComputeRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
          list->Dispatch(locks, 1, 1);
        } else {
          const D3D12_VIEWPORT viewport{0, 0, float(columns[stage]), float(rows[stage]), 0, 1};
          const D3D12_RECT scissor{0, 0, LONG(columns[stage]), LONG(rows[stage])};
          list->SetGraphicsRootSignature(rs.Get());
          list->SetGraphicsRootDescriptorTable(0, table);
          list->SetGraphicsRootUnorderedAccessView(1, result->GetGPUVirtualAddress());
          list->RSSetViewports(1, &viewport);
          list->RSSetScissorRects(1, &scissor);
          list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          list->DrawInstanced(3, 1, 0, 0);
        }
        transition(list.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyResource(readback.Get(), result.Get());
        transition(list.Get(), memory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (kind == Texture) {
          // a row of the texture is as long as a row's pitch has to be, so both kinds have a lock at the same place
          static_assert(width * sizeof(UINT) == D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
          D3D12_TEXTURE_COPY_LOCATION to{end.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
              from{memory.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
          to.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, width, height, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
          list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        } else {
          list->CopyResource(end.Get(), memory.Get());
        }
        const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
        const UINT *got, *left;
        if (!expect(ran == S_OK, "the device after the run: %08lx", ran) ||
            FAILED(readback->Map(0, nullptr, (void **)&got)) || FAILED(end->Map(0, nullptr, (void **)&left)))
          return verdict();
        const UINT each = shape == Nested ? threads[stage] * 4 : shape == Discard ? threads[stage] / 2 : threads[stage];
        expect(
            got[Taken] == locks * each && !got[GaveUp] && got[Sum] == locks * each * (each + 1) / 2,
            "lock taken %u of %u times, %u threads gave up, most turns %u, sum %u of %u", got[Taken], locks * each,
            got[GaveUp], got[Most], got[Sum], locks * each * (each + 1) / 2
        );
        expect(got[Tried] == locks * each, "the lock was tried %u times, want %u", got[Tried], locks * each);
        printf("fact: %s, %s, %s: most turns %u of %u\n", stages[stage], kinds[kind], shapes[shape], got[Most], limit);
        for (UINT i = 0; i < std::min(got[GaveUp], records); i++) {
          const UINT *one = got + Records + i * Record;
          printf("fact: a thread that gave up on lock %u read %u last, changed %u times, last in turn %u", one[Lock], one[Last],
                 one[Changes], one[Changed]);
          if (kind == Groupshared)
            printf("\n");
          else
            printf(", and the lock holds %u after the run\n", left[one[Lock]]);
        }
        end->Unmap(0, nullptr);
        readback->Unmap(0, nullptr);
      }
  return verdict();
}
