// contract: a queue's Wait lasts until the fence has its value again when a queue's Signal has set the fence back.
// ID3D12CommandQueue::Wait: "Queues a GPU-side wait, and returns immediately. A GPU-side wait is where the GPU waits
// until the specified fence reaches or exceeds the specified value."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-wait
// ID3D12CommandQueue::Signal: "Updates a fence to a specified value", with no bound on the value.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal
// d3d12_queues sets a fence back from the CPU; here queues do. each round gives one queue, or two one after the other,
// a Signal to a value and a Signal below it, both while a Wait holds them, so neither is there when the next is given.
// once both are there the fence has the lower value, and another queue's Wait for the higher one must hold its Signal
// until the fence is set to that value once more. every wait is bounded: one that outlives its time is a wrong result
#include "d3d12_test.hpp"

int
main(int argc, char **argv) {
  const DWORD held_ms = 500, completion_ms = 20000;
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> first, second, waiting;
  D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&first)));
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&second)));
  desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&waiting)));
  HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  if (!expect(event != nullptr, "CreateEvent: %lu", GetLastError()))
    return verdict();
  // the fence at the value, or a wrong result and the test's end
  auto reached = [&](ID3D12Fence *fence, UINT64 value, const char *what) {
    if (!expect(SUCCEEDED(fence->SetEventOnCompletion(value, event)) &&
                    WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0,
                "%s: the fence is at %llu, waiting for %llu", what, fence->GetCompletedValue(), value))
      ExitProcess(verdict());
  };

  const UINT64 high = 5;
  for (UINT64 low : {UINT64(0), high - 1})
    for (bool other : {false, true}) {
      step("a fence signaled to %llu by a queue and set back to %llu by %s", high, low, other ? "another" : "the same");
      ComPtr<ID3D12Fence> fence, gate, done;
      CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
      CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
      CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
      // the second queue's Signal follows the first's on the fence `done`, which has 1 once the first is there
      CHECK(first->Wait(gate.Get(), 1));
      CHECK(first->Signal(fence.Get(), high));
      if (other) {
        CHECK(first->Signal(done.Get(), 1));
        CHECK(second->Wait(done.Get(), 1));
      }
      auto lowering = other ? second.Get() : first.Get();
      CHECK(lowering->Signal(fence.Get(), low));
      CHECK(lowering->Signal(done.Get(), 2));
      // time for the queues to take up what they hold
      Sleep(100);
      CHECK(gate->Signal(1));
      reached(done.Get(), 2, "the Signals");
      expect(fence->GetCompletedValue() == low, "the fence is at %llu, want %llu", fence->GetCompletedValue(), low);

      CHECK(waiting->Wait(fence.Get(), high));
      CHECK(waiting->Signal(done.Get(), 3));
      CHECK(done->SetEventOnCompletion(3, event));
      DWORD early = WaitForSingleObject(event, held_ms);
      expect(early == WAIT_TIMEOUT, "the Wait for %llu ended with the fence at %llu", high, low);
      CHECK(first->Signal(fence.Get(), high));
      if (early == WAIT_TIMEOUT)
        expect(WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0, "the Wait for %llu did not end at %llu", high,
               fence->GetCompletedValue());
      reached(fence.Get(), high, "the last Signal");
    }
  CloseHandle(event);
  return verdict();
}
