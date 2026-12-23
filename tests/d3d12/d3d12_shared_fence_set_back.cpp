// contract: a shared fence that is set back has the lower value for every object opened from it, of Direct3D 12 and 11
// and in another process, and what waits for a value it no longer has waits until the fence is given it again.
// ID3D12Fence::Signal: "Sets the fence to the specified value." ID3D12CommandQueue::Signal: "Updates a fence to a
// specified value." ID3D11DeviceContext4::Signal: "Updates a fence to a specified value after all previous work has
// completed." none of them has a bound on the value.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-signal
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal
// https://learn.microsoft.com/en-us/windows/win32/api/d3d11_3/nf-d3d11_3-id3d11devicecontext4-signal
// ID3D12Fence::SetEventOnCompletion: "Specifies an event that's raised when the fence reaches a certain value."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-seteventoncompletion
// vkd3d-proton's test_fence_pending_signal_cpu_rewind_shared (tests/d3d12_sync.c) has two of these cases from Windows.
// each setter in turn takes a fence through the same values, and after each all objects must read it. the waits are
// for a value the fence had before: events, blocking calls, and a queue's and a context's Wait. the last rounds set
// it back from the value it had before that, and from the highest there is. the last setter is a queue that signals one
// object and another object that sets it back: the first has seen the higher value, and must not go by it.
// a value the fence had only for a moment ends the waits for it, as on a fence that is not shared
// (d3d12_fence_set_back)
#include "d3d12_test.hpp"
#include <d3d11_4.h>
#include <functional>
#include <thread>

static const DWORD held_ms = 100, completion_ms = 20000, process_ms = 60000;

struct Object {
  const char *name;
  std::function<UINT64()> value;
  std::function<HRESULT(UINT64, HANDLE)> notify;
};

struct Device11 {
  ComPtr<ID3D11Device5> device;
  ComPtr<ID3D11DeviceContext4> context;

  HRESULT
  create() {
    ComPtr<ID3D11Device> made;
    ComPtr<ID3D11DeviceContext> immediate;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &made,
                                   nullptr, &immediate);
    return FAILED(hr) ? hr : FAILED(hr = made.As(&device)) ? hr : immediate.As(&context);
  }
};

static Object
object(const char *name, auto fence) {
  return {name, [=] { return fence->GetCompletedValue(); },
          [=](UINT64 value, HANDLE event) { return fence->SetEventOnCompletion(value, event); }};
}

// ID3D11Fence::SetEventOnCompletion keeps the event itself: the handle it was given can be closed right after
// (d3d11_fence_event_handles)
static Object
object11(const char *name, ComPtr<ID3D11Fence> fence) {
  Object made = object(name, fence);
  made.notify = [=](UINT64 value, HANDLE event) {
    HANDLE given = nullptr;
    if (event)
      DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &given, 0, FALSE, DUPLICATE_SAME_ACCESS);
    HRESULT hr = fence->SetEventOnCompletion(value, given);
    if (given)
      CloseHandle(given);
    return hr;
  };
  return made;
}

// all of them at `value` in time, or a wrong result and the test's end: what follows would wait for nothing
static void
settle(const std::vector<Object> &objects, UINT64 value) {
  for (auto &o : objects) {
    ULONGLONG until = GetTickCount64() + completion_ms;
    while (o.value() != value && GetTickCount64() < until)
      Sleep(1);
    if (!expect(o.value() == value, "%s is at %llu, want %llu", o.name, o.value(), value))
      ExitProcess(verdict());
  }
}

static HANDLE
event(bool inherited = false) {
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, inherited};
  HANDLE made = CreateEventA(&attributes, TRUE, FALSE, nullptr);
  if (!expect(made != nullptr, "CreateEvent: %lu", GetLastError()))
    ExitProcess(verdict());
  return made;
}

static void
wait(HANDLE handle, const char *what, DWORD ms = completion_ms) {
  if (!expect(WaitForSingleObject(handle, ms) == WAIT_OBJECT_0, "%s did not come", what))
    ExitProcess(verdict());
}

// the other process: it opens the fence as it was set back, waits for a value it had, and then sets it back itself
static int
child(ID3D12Device *device, Device11 &device11, char **argv) {
  HANDLE handles[4];
  for (int i = 0; i < 4; i++)
    handles[i] = HANDLE(uintptr_t(strtoull(argv[i], nullptr, 10)));
  auto [shared, ready, back, go] = handles;
  step("another process opens a fence that was set back");
  ComPtr<ID3D12Fence> fence;
  ComPtr<ID3D11Fence> fence11;
  CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&fence)));
  CHECK(device11.device->OpenSharedFence(shared, IID_PPV_ARGS(&fence11)));
  std::vector<Object> objects{object("its D3D12 fence", fence), object11("its D3D11 fence", fence11)};
  settle(objects, 2);
  HANDLE reached = event(), reached11 = event();
  CHECK(fence->SetEventOnCompletion(4, reached));
  CHECK(fence11->SetEventOnCompletion(4, reached11));
  expect(WaitForSingleObject(reached, held_ms) == WAIT_TIMEOUT, "its D3D12 event was raised at 2, want 4");
  expect(WaitForSingleObject(reached11, 0) == WAIT_TIMEOUT, "its D3D11 event was raised at 2, want 4");
  SetEvent(ready);
  wait(reached, "its D3D12 event for the other process's Signal");
  wait(reached11, "its D3D11 event for the other process's Signal");
  CHECK(fence->Signal(1));
  settle(objects, 1);
  SetEvent(back);
  wait(go, "the other process", process_ms);
  CHECK(fence->Signal(3));
  settle(objects, 3);
  return verdict();
}

int
main(int argc, char **argv) {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  Device11 device11, waiting11;
  CHECK(device11.create());
  if (argc == 6)
    return child(device.Get(), device11, argv + 2);
  CHECK(waiting11.create());
  ComPtr<ID3D12CommandQueue> queue, waiting;
  D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
  desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&waiting)));

  for (UINT setter = 0; setter < 6; setter++) {
    static const char *const setters[] = {"its creator", "a fence opened from it", "a queue", "a D3D11 context",
                                          "a queue and its creator in turn",
                                          "a queue and a fence opened from it in turn"};
    const bool other = setter == 5;
    step("a shared fence set back by %s", setters[setter]);
    ComPtr<ID3D12Fence> creator, opened, late, done;
    ComPtr<ID3D11Fence> fence11, done11;
    HANDLE shared;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&creator)));
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
    CHECK(device->CreateSharedHandle(creator.Get(), nullptr, GENERIC_ALL, nullptr, &shared));
    CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&opened)));
    CHECK(device11.device->OpenSharedFence(shared, IID_PPV_ARGS(&fence11)));
    CHECK(waiting11.device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&done11)));
    ComPtr<ID3D11Fence> waited11;
    CHECK(waiting11.device->OpenSharedFence(shared, IID_PPV_ARGS(&waited11)));
    std::vector<Object> objects{object("the creator", creator), object("the opened fence", opened),
                                object11("the D3D11 fence", fence11), object11("the second D3D11 fence", waited11)};
    UINT given = 0;
    auto signal = [&](UINT64 value) {
      HRESULT hr = setter == 0   ? creator->Signal(value)
                   : setter == 1 ? opened->Signal(value)
                   : setter == 3 ? device11.context->Signal(fence11.Get(), value)
                   : setter == 2 || given++ % 2 != other ? queue->Signal(creator.Get(), value)
                   : other                               ? opened->Signal(value)
                                                         : creator->Signal(value);
      if (setter == 3)
        device11.context->Flush();
      if (!expect(SUCCEEDED(hr), "Signal to %llu: %#lx", value, hr))
        ExitProcess(verdict());
      settle(objects, value);
    };

    // from `high` to `low`, and up again to `wanted`, which is no more than the fence had before
    UINT64 waits = 0;
    auto round = [&](UINT64 high, UINT64 low, UINT64 between, UINT64 wanted) {
      signal(high);
      signal(low);
      // before the other waits, which have the objects look at the fence again
      waits++;
      HANDLE queued = event();
      CHECK(waiting->Wait(other ? creator.Get() : opened.Get(), wanted));
      CHECK(waiting->Signal(done.Get(), waits));
      CHECK(done->SetEventOnCompletion(waits, queued));
      std::vector<HANDLE> events;
      std::vector<std::thread> blocked;
      for (auto &o : objects) {
        events.push_back(event());
        CHECK(o.notify(wanted, events.back()));
        events.push_back(event());
        blocked.emplace_back([&o, wanted, returned = events.back()] {
          if (SUCCEEDED(o.notify(wanted, nullptr)))
            SetEvent(returned);
        });
      }
      events.push_back(queued);
      events.push_back(event());
      CHECK(waiting11.context->Wait(waited11.Get(), wanted));
      CHECK(waiting11.context->Signal(done11.Get(), waits));
      waiting11.context->Flush();
      CHECK(done11->SetEventOnCompletion(waits, events.back()));
      auto held = [&](UINT64 at) {
        Sleep(held_ms);
        for (size_t i = 0; i < events.size(); i++)
          expect(WaitForSingleObject(events[i], 0) == WAIT_TIMEOUT, "wait %zu for %llu ended with the fence at %llu", i,
                 wanted, at);
      };
      held(low);
      signal(between);
      held(between);
      signal(wanted);
      for (size_t i = 0; i < events.size(); i++)
        wait(events[i], i == events.size() - 1 ? "the D3D11 context's Wait"
                        : i == events.size() - 2 ? "the queue's Wait"
                        : i % 2                  ? "a blocking wait"
                                                 : "an event");
      for (auto &thread : blocked)
        thread.join();
      for (HANDLE e : events)
        CloseHandle(e);
      return 0;
    };
    if (round(5, 2, 3, 4) || round(9, 0, 8, 9))
      return 1;
    CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&late)));
    settle({object("a fence opened after it was set back", late)}, 9);
    signal(12);
    if (round(UINT64_MAX, 1, 5, UINT64_MAX))
      return 1;
    CloseHandle(shared);
  }

  step("a value the fence is set back from at once");
  {
    ComPtr<ID3D12Fence> creator, opened;
    ComPtr<ID3D11Fence> opened11;
    HANDLE shared, reached = event(), reached11 = event();
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&creator)));
    CHECK(device->CreateSharedHandle(creator.Get(), nullptr, GENERIC_ALL, nullptr, &shared));
    CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&opened)));
    CHECK(device11.device->OpenSharedFence(shared, IID_PPV_ARGS(&opened11)));
    for (UINT64 value = 1; value <= 50; value++) {
      ResetEvent(reached);
      ResetEvent(reached11);
      CHECK(opened->SetEventOnCompletion(value, reached));
      CHECK(opened11->SetEventOnCompletion(value, reached11));
      CHECK(creator->Signal(value));
      CHECK(creator->Signal(0));
      wait(reached, "the opened fence's event for a value it had");
      wait(reached11, "the D3D11 fence's event for a value it had");
    }
    for (HANDLE handle : {shared, reached, reached11})
      CloseHandle(handle);
  }

  step("a fence set back in this process and in another");
  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));
  SECURITY_ATTRIBUTES inherited{sizeof(inherited), nullptr, TRUE};
  HANDLE shared, ready = event(true), back = event(true), go = event(true), reached = event();
  CHECK(device->CreateSharedHandle(fence.Get(), &inherited, GENERIC_ALL, nullptr, &shared));
  CHECK(fence->Signal(5));
  CHECK(fence->Signal(2));
  char executable[MAX_PATH];
  GetModuleFileNameA(nullptr, executable, sizeof(executable));
  std::string command = std::string("\"") + executable + "\" dxil";
  for (HANDLE handle : {shared, ready, back, go})
    command += " " + std::to_string(uintptr_t(handle));
  STARTUPINFOA startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  if (!expect(CreateProcessA(executable, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process),
              "CreateProcess: %lu", GetLastError()))
    return verdict();
  wait(ready, "the other process", process_ms);
  CHECK(fence->Signal(4));
  wait(back, "the other process's Signal to 1", process_ms);
  std::vector<Object> objects{object("the creator", fence)};
  settle(objects, 1);
  CHECK(fence->SetEventOnCompletion(3, reached));
  expect(WaitForSingleObject(reached, held_ms) == WAIT_TIMEOUT, "the event was raised at 1, want 3");
  SetEvent(go);
  wait(reached, "the event for the other process's Signal to 3");
  wait(process.hProcess, "the other process's end", process_ms);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  expect(code == 0, "the other process exited %lu", code);
  return verdict();
}
