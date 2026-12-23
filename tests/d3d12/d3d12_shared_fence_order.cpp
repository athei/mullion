// contract: once a wait for a value of a shared fence is over, the fence has the value, read from the object that was
// signaled and from one opened from it.
// ID3D12Fence::SetEventOnCompletion: "Specifies an event that's raised when the fence reaches a certain value." "If
// hEvent is a null handle, then this API will not return until the specified fence value(s) have been reached."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-seteventoncompletion
// ID3D12Fence::GetCompletedValue: "Gets the current value of the fence."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-getcompletedvalue
// another thread or a queue signals, and the value is read right after the wait. then two objects of a fence are
// signaled at the same time, the one to the value after the other's: the event of each value is raised, and once
#include "d3d12_test.hpp"
#include <atomic>
#include <thread>

static const DWORD completion_ms = 20000;

int
main(int argc, char **argv) {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12Fence> fence, opened;
  HANDLE shared;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));
  CHECK(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &shared));
  CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&opened)));
  CloseHandle(shared);

  // signals `of` to each value it is given
  struct Signaler {
    ID3D12Fence *of;
    std::atomic<UINT64> give = 0;
    std::thread thread{[this] {
      for (UINT64 given = 0;;) {
        give.wait(given);
        given = give;
        if (given == UINT64_MAX)
          return;
        of->Signal(given);
      }
    }};

    void
    operator()(UINT64 value) {
      give = value;
      give.notify_one();
    }

    ~Signaler() {
      (*this)(UINT64_MAX);
      thread.join();
    }
  };
  Signaler signal{fence.Get()}, signal_opened{opened.Get()};

  HANDLE events[4];
  for (HANDLE &event : events)
    if (!expect((event = CreateEventA(nullptr, FALSE, FALSE, nullptr)) != nullptr, "CreateEvent: %lu", GetLastError()))
      return verdict();
  UINT64 value = 0;
  for (bool queued : {false, true}) {
    const char *by = queued ? "a queue's Signal" : "a Signal";
    step("the value right after a wait for %s", by);
    UINT low = 0, low_opened = 0;
    const UINT rounds = 2000;
    for (UINT i = 0; i < rounds; i++) {
      value++;
      const bool blocks = i % 2, opened_first = i / 2 % 2;
      if (!blocks)
        CHECK(fence->SetEventOnCompletion(value, events[0]));
      if (queued) {
        CHECK(queue->Signal(fence.Get(), value));
      } else {
        signal(value);
      }
      if (blocks) {
        CHECK(fence->SetEventOnCompletion(value, nullptr));
      } else if (!expect(WaitForSingleObject(events[0], completion_ms) == WAIT_OBJECT_0, "no event for %llu", value)) {
        return verdict();
      }
      UINT64 first = (opened_first ? opened : fence)->GetCompletedValue();
      UINT64 second = (opened_first ? fence : opened)->GetCompletedValue();
      low += (opened_first ? second : first) < value;
      low_opened += (opened_first ? first : second) < value;
    }
    expect(!low, "after %s the fence was below the value waited for %u times in %u", by, low, rounds);
    expect(!low_opened, "after %s the opened fence was below the value waited for %u times in %u", by, low_opened, rounds);
  }

  step("two objects of a fence signaled at the same time");
  for (UINT i = 0; i < 1000; i++, value += 2) {
    ID3D12Fence *objects[] = {fence.Get(), opened.Get()};
    for (UINT e = 0; e < 4; e++)
      CHECK(objects[e / 2]->SetEventOnCompletion(value + 1 + e % 2, events[e]));
    signal(value + 1);
    signal_opened(value + 2);
    for (UINT e = 0; e < 4; e++)
      if (!expect(WaitForSingleObject(events[e], completion_ms) == WAIT_OBJECT_0, "no event for %llu of object %u",
                  value + 1 + e % 2, e / 2))
        return verdict();
    for (UINT e = 0; e < 4; e++)
      expect(WaitForSingleObject(events[e], 0) == WAIT_TIMEOUT, "the event for %llu of object %u was raised twice",
             value + 1 + e % 2, e / 2);
  }
  return verdict();
}
