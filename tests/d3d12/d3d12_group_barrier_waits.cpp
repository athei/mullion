// contract: a loop with a GroupMemoryBarrier() in each turn sees what another thread of the group stores to groupshared
// memory while it runs. the barrier orders the group's accesses to groupshared memory (sync_g, D3D11.3 22.17.7), so the
// load behind it is not one from before the loop. two threads far apart in a group take steps in turn: each waits for the
// other's number and stores the next. alone in its SIMD group's loop, neither keeps the other from its store. one gives
// up after 4096 turns, which is a wrong result: Direct3D does not say how soon a store is seen
#include "d3d12_test.hpp"

static constexpr UINT groups = 64, steps = 8, turns = 4096;
// steps taken, waits that were given up, the most turns one took
enum { Taken, GaveUp, Most, Results };

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint> result : register(u0);
groupshared uint at;
[numthreads(64, 1, 1)] void main(uint lane : SV_GroupIndex) {
  if (lane == 0)
    at = 0;
  GroupMemoryBarrierWithGroupSync();
  uint taken = 0, most = 0;
  bool lost = false;
  if (lane % 63 == 0) {
    for (uint own = lane / 63; own < STEPS && !lost; own += 2) {
      uint turn;
      lost = true;
      for (turn = 0; turn < TURNS && lost; turn++) {
        GroupMemoryBarrier();
        lost = at != own;
      }
      most = max(most, turn);
      if (!lost) {
        at = own + 1;
        taken++;
      }
    }
  }
  GroupMemoryBarrierWithGroupSync();
  InterlockedAdd(result[0], taken + (at > STEPS ? 1 : 0));
  InterlockedAdd(result[1], lost ? 1 : 0);
  InterlockedMax(result[2], most);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto rs = root_signature(device.Get(), {1, &param});
  const std::vector<std::string> defines{"STEPS=" + std::to_string(steps), "TURNS=" + std::to_string(turns)};
  const auto cs = compiler.compile(hlsl, "main", "cs", defines);
  if (!expect(!cs.empty(), "the shader did not compile"))
    return verdict();
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> pipeline;
  CHECK(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
  // committed resources start with zeros
  constexpr UINT bytes = Results * sizeof(UINT);
  auto result = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
       readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(result && readback, "buffers could not be made"))
    return verdict();
  CHECK(forget(readback.Get()));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pipeline.Get(),
                                  IID_PPV_ARGS(&list)));
  list->SetComputeRootSignature(rs.Get());
  list->SetComputeRootUnorderedAccessView(0, result->GetGPUVirtualAddress());
  list->Dispatch(groups, 1, 1);
  transition(list.Get(), result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(readback.Get(), result.Get());
  const HRESULT ran = submit(device.Get(), queue.Get(), list.Get());
  const UINT *got;
  if (!expect(ran == S_OK, "the device after the dispatch: %08lx", ran) ||
      FAILED(readback->Map(0, nullptr, (void **)&got)))
    return verdict();
  expect(
      got[Taken] == groups * steps && !got[GaveUp], "%u of %u steps taken, %u waits given up, the most turns %u",
      got[Taken], groups * steps, got[GaveUp], got[Most]
  );
  printf("fact: most turns %u of %u\n", got[Most], turns);
  readback->Unmap(0, nullptr);
  return verdict();
}
