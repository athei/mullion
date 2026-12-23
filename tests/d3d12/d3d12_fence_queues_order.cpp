// contract: a fence that several queues signal in turn, each after a Wait for the value before, ends at the last value.
// ID3D12CommandQueue::Wait: "Queues a GPU-side wait, and returns immediately. A GPU-side wait is where the GPU waits
// until the specified fence reaches or exceeds the specified value."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-wait
// the first queue waits for the CPU, so that every Signal follows work the GPU has yet to do. once each queue is done,
// which a fence of its own says, the last value is there: no Signal is below one it comes after.
// a second Wait right after the first, for what the CPU or a third queue signals, changes nothing about that.
// then what the queues' order must not hang: three queues in turn, two fences signaled crosswise, a queue that waits
// for its own Signal, a queue released while another follows it, and a device removed with work of both
#include "d3d12_test.hpp"
#include <functional>

static const DWORD completion_ms = 20000;

struct Queue {
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12Fence> done;
  UINT64 given = 0;

  bool
  make(ID3D12Device *device) {
    D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    return expect(SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))), "CreateCommandQueue") &&
           expect(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))), "CreateFence");
  }

  void
  end() {
    queue->Signal(done.Get(), ++given);
  }

  // the program ends with a queue that is stuck: what follows would wait for it again
  void
  wait(HANDLE event) {
    done->SetEventOnCompletion(given, event);
    if (!expect(WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0, "a queue did not get to its end"))
      exit(verdict());
  }
};

int
main(int argc, char **argv) {
  ComPtr<ID3D12Device5> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  Queue a, b, c;
  if (!a.make(device.Get()) || !b.make(device.Get()) || !c.make(device.Get()))
    return verdict();
  ComPtr<ID3D12Fence> go, fence, other;
  UINT64 started = 0, value = 0;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&go)));

  // `submit` gives the queues a round's work, the first of it behind `go`, up to `value`, and `fences` end there. `then`
  // follows `go`
  auto rounds = [&](const char *what, UINT count, UINT64 values, std::initializer_list<Queue *> queues,
                    std::initializer_list<ID3D12Fence *> fences, const std::function<void(UINT64)> &submit,
                    const std::function<void(UINT64)> &then = {}) {
    step("%s", what);
    UINT fell = 0;
    UINT64 at = 0, wanted = 0;
    for (UINT i = 0; i < count; i++) {
      UINT64 before = value;
      value += values;
      a.queue->Wait(go.Get(), ++started);
      submit(before);
      for (Queue *queue : queues)
        queue->end();
      go->Signal(started);
      if (then)
        then(before);
      for (Queue *queue : queues)
        queue->wait(event);
      for (ID3D12Fence *of : fences)
        if (UINT64 is = of->GetCompletedValue(); is != value)
          fell++, at = is, wanted = value;
    }
    printf("%s: below the last value in %u of %u rounds\n", what, fell, count);
    expect(!fell, "below the last value in %u of %u rounds, the last time at %llu, want %llu", fell, count, at, wanted);
  };
  auto fresh = [&](D3D12_FENCE_FLAGS flags) {
    value = 0;
    return expect(SUCCEEDED(device->CreateFence(0, flags, IID_PPV_ARGS(fence.ReleaseAndGetAddressOf()))) &&
                      SUCCEEDED(device->CreateFence(0, flags, IID_PPV_ARGS(other.ReleaseAndGetAddressOf()))),
                  "CreateFence");
  };

  for (auto flags : {D3D12_FENCE_FLAG_NONE, D3D12_FENCE_FLAG_SHARED}) {
    if (!fresh(flags))
      return verdict();
    rounds(flags ? "two queues in turn, a shared fence" : "two queues in turn", 20000, 2, {&a, &b}, {fence.Get()},
           [&](UINT64 from) {
             a.queue->Signal(fence.Get(), from + 1);
             b.queue->Wait(fence.Get(), from + 1);
             b.queue->Signal(fence.Get(), from + 2);
           });
    if (!fresh(flags))
      return verdict();
    rounds(flags ? "two Waits in a row, the second for the CPU, a shared fence"
                 : "two Waits in a row, the second for the CPU",
           10000, 2, {&a, &b}, {fence.Get()},
           [&](UINT64 from) {
             a.queue->Signal(fence.Get(), from + 1);
             b.queue->Wait(fence.Get(), from + 1);
             b.queue->Wait(other.Get(), from + 1);
             b.queue->Signal(fence.Get(), from + 2);
           },
           [&](UINT64 from) { other->Signal(from + 1); });
    if (!fresh(flags))
      return verdict();
    rounds(flags ? "two Waits in a row, the second for a third queue, a shared fence"
                 : "two Waits in a row, the second for a third queue",
           10000, 2, {&a, &b, &c}, {fence.Get()}, [&](UINT64 from) {
             c.queue->Wait(go.Get(), started);
             a.queue->Signal(fence.Get(), from + 1);
             c.queue->Signal(other.Get(), from + 1);
             b.queue->Wait(fence.Get(), from + 1);
             b.queue->Wait(other.Get(), from + 1);
             b.queue->Signal(fence.Get(), from + 2);
           });
  }
  if (!fresh(D3D12_FENCE_FLAG_NONE))
    return verdict();
  rounds("three queues in turn", 3000, 3, {&a, &b, &c}, {fence.Get()}, [&](UINT64 from) {
    a.queue->Signal(fence.Get(), from + 1);
    b.queue->Wait(fence.Get(), from + 1);
    b.queue->Signal(fence.Get(), from + 2);
    c.queue->Wait(fence.Get(), from + 2);
    c.queue->Signal(fence.Get(), from + 3);
  });
  if (!fresh(D3D12_FENCE_FLAG_NONE))
    return verdict();
  rounds("two fences signaled crosswise", 3000, 2, {&a, &b}, {fence.Get(), other.Get()}, [&](UINT64 from) {
    a.queue->Signal(fence.Get(), from + 1);
    b.queue->Wait(fence.Get(), from + 1);
    b.queue->Signal(other.Get(), from + 1);
    a.queue->Wait(other.Get(), from + 1);
    a.queue->Signal(other.Get(), from + 2);
    b.queue->Wait(other.Get(), from + 2);
    b.queue->Signal(fence.Get(), from + 2);
  });
  if (!fresh(D3D12_FENCE_FLAG_NONE))
    return verdict();
  rounds("a queue that waits for its own Signal", 3000, 2, {&a}, {fence.Get()}, [&](UINT64 from) {
    a.queue->Signal(fence.Get(), from + 1);
    a.queue->Wait(fence.Get(), from + 1);
    a.queue->Signal(fence.Get(), from + 2);
  });

  step("a queue released while another follows it");
  if (!fresh(D3D12_FENCE_FLAG_NONE))
    return verdict();
  UINT fell = 0;
  for (UINT i = 0; i < 300; i++) {
    Queue gone;
    if (!gone.make(device.Get()))
      return verdict();
    gone.queue->Wait(go.Get(), ++started);
    gone.queue->Signal(fence.Get(), value + 1);
    b.queue->Wait(fence.Get(), value + 1);
    b.queue->Signal(fence.Get(), value += 2);
    b.end();
    go->Signal(started);
    gone.queue.Reset();
    b.wait(event);
    fell += fence->GetCompletedValue() != value;
  }
  expect(!fell, "below the last value in %u rounds", fell);

  step("a device removed while a queue follows another");
  for (UINT i = 0; i < 50; i++) {
    a.queue->Wait(go.Get(), ++started);
    a.queue->Signal(fence.Get(), ++value);
    b.queue->Wait(fence.Get(), value);
    b.queue->Signal(fence.Get(), ++value);
    b.end();
    go->Signal(started);
  }
  device->RemoveDevice();
  b.wait(event);
  expect(fence->GetCompletedValue() == UINT64_MAX, "the fence is at %llu, want UINT64_MAX", fence->GetCompletedValue());
  a.queue.Reset();
  b.queue.Reset();
  c.queue.Reset();
  return verdict();
}
