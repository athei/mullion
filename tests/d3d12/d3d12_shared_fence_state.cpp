// contract: what a shared fence keeps to be set back (SharedFenceState) costs a fence nothing until then, and cannot
// make a fence worse than one without it.
// ID3D12Fence::Signal: "Sets the fence to the specified value."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-signal
// CreateMutex: "If the mutex is abandoned", the wait of the next thread "returns WAIT_ABANDONED".
// https://learn.microsoft.com/en-us/windows/win32/sync/using-mutex-objects
// the driver's imports are replaced, so the test counts its calls and makes them fail:
// - a fence that only rises: each call's reads and signals of the Metal event, and no named object opened or mutex taken.
//   so too where a D3D11 context has been given a higher value that waits for this one
// - its section, the mutex or an event cannot be had, as in a process with a restricted token: the fence goes up as
//   ever, and the log says so once for three fences
// - a section of the name a new fence takes is still open, with an old fence's values: the new one does not have them
// - a process ends in the mutex, once after it set the fence back and once between the two values it writes. the
//   second is written here, by the names and the layout the driver has: a value without its floor is not taken
// - a D3D11 device released while its context waits for a value the fence never gets, the Wait submitted or not: the
//   release returns, and nothing of the fence stays. if the value comes shortly after, the work behind the Wait is done
#include "d3d12_test.hpp"
#include <atomic>
#include <d3d11_4.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <utility>

static const DWORD completion_ms = 20000, process_ms = 60000;

// made before the driver can call: its threads only look counters up
static std::map<std::string, std::atomic<UINT>> calls;
// the Metal event whose calls are counted, 0 for the next one signaled
static std::atomic<UINT64> counted;
static const char *failing = "", *ending = "";
static bool taken;
static std::vector<std::string> sections;

// `module`'s import `name`, null if it has none
static ULONG_PTR *
imported(const char *module, const char *name) {
  auto image = (char *)GetModuleHandleA(module);
  if (!image)
    return nullptr;
  auto headers = (IMAGE_NT_HEADERS *)(image + ((IMAGE_DOS_HEADER *)image)->e_lfanew);
  auto entry = (IMAGE_IMPORT_DESCRIPTOR *)(
      image + headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
  for (; entry->Name; entry++) {
    auto names = (IMAGE_THUNK_DATA *)(image + entry->OriginalFirstThunk);
    auto functions = (IMAGE_THUNK_DATA *)(image + entry->FirstThunk);
    for (; names->u1.AddressOfData; names++, functions++)
      if (!IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) &&
          !strcmp(((IMAGE_IMPORT_BY_NAME *)(image + names->u1.AddressOfData))->Name, name))
        return (ULONG_PTR *)&functions->u1.Function;
  }
  return nullptr;
}

// gives the driver `replacement` for its import, and returns what it had
template <typename F>
static F
replace(const char *name, F replacement) {
  F original = nullptr;
  for (const char *module : {"d3d11.dll", "d3d12core.dll"}) {
    ULONG_PTR *at = imported(module, name);
    if (!at)
      continue;
    DWORD protection;
    VirtualProtect(at, sizeof(*at), PAGE_READWRITE, &protection);
    original = (F)*at;
    *at = (ULONG_PTR)replacement;
    VirtualProtect(at, sizeof(*at), protection, &protection);
  }
  return original;
}

static bool
ours(const char *name) {
  return name && !strncmp(name, "MULLION_", 8);
}

static decltype(&CreateFileMappingA) create_section;
static HANDLE WINAPI
CreateSection(HANDLE file, SECURITY_ATTRIBUTES *attributes, DWORD protection, DWORD high, DWORD low, const char *name) {
  if (ours(name)) {
    calls.at("CreateFileMappingA")++;
    sections.push_back(name);
    if (!strcmp(failing, "section"))
      return SetLastError(ERROR_ACCESS_DENIED), nullptr;
    if (std::exchange(taken, false)) {
      HANDLE old = create_section(file, attributes, protection, high, low, name);
      auto values = (UINT64 *)MapViewOfFile(old, FILE_MAP_WRITE, 0, 0, 0);
      values[0] = 100; // its floor
      values[1] = 1;   // its value
      UnmapViewOfFile(values);
    }
  }
  return create_section(file, attributes, protection, high, low, name);
}

static decltype(&OpenFileMappingA) open_section;
static HANDLE WINAPI
OpenSection(DWORD access, BOOL inherit, const char *name) {
  calls.at("OpenFileMappingA")++;
  if (!strcmp(failing, "opened section"))
    return SetLastError(ERROR_ACCESS_DENIED), nullptr;
  return open_section(access, inherit, name);
}

static decltype(&CreateMutexExA) create_mutex;
static HANDLE WINAPI
CreateLock(SECURITY_ATTRIBUTES *attributes, const char *name, DWORD flags, DWORD access) {
  calls.at("CreateMutexExA")++;
  if (!strcmp(failing, "mutex"))
    return SetLastError(ERROR_ACCESS_DENIED), nullptr;
  return create_mutex(attributes, name, flags, access);
}

static decltype(&CreateEventA) create_event;
static HANDLE WINAPI
CreateNamedEvent(SECURITY_ATTRIBUTES *attributes, BOOL manual, BOOL set, const char *name) {
  if (ours(name) && !strcmp(failing, "event"))
    return SetLastError(ERROR_ACCESS_DENIED), nullptr;
  return create_event(attributes, manual, set, name);
}

static decltype(&OpenEventA) open_event;
static HANDLE WINAPI
OpenNamedEvent(DWORD access, BOOL inherit, const char *name) {
  calls.at("OpenEventA")++;
  return open_event(access, inherit, name);
}

static decltype(&ReleaseMutex) release_mutex;
static BOOL WINAPI
ReleaseLock(HANDLE mutex) {
  calls.at("ReleaseMutex")++;
  if (!strcmp(ending, "in the mutex"))
    TerminateProcess(GetCurrentProcess(), 7);
  return release_mutex(mutex);
}

using Read = UINT64 (*)(UINT64);
static Read read_event;
static UINT64
ReadEvent(UINT64 event) {
  if (event == counted)
    calls.at("reads")++;
  return read_event(event);
}

using Give = void (*)(UINT64, UINT64);
static Give signal_event;
static void
SignalEvent(UINT64 event, UINT64 value) {
  UINT64 none = 0;
  counted.compare_exchange_strong(none, event);
  if (event == counted)
    calls.at("signals")++;
  signal_event(event, value);
}

using Notify = void (*)(UINT64, UINT64, void *, UINT64, bool);
static Notify notify_event;
static void
NotifyEvent(UINT64 event, UINT64 listener, void *handle, UINT64 value, bool reference) {
  if (event == counted)
    calls.at("notifications")++;
  notify_event(event, listener, handle, value, reference);
}

static void
replace_imports() {
  for (const char *name : {"CreateFileMappingA", "OpenFileMappingA", "CreateMutexExA", "OpenEventA", "ReleaseMutex",
                           "reads", "signals", "notifications"})
    calls[name] = 0;
  create_section = replace("CreateFileMappingA", &CreateSection);
  open_section = replace("OpenFileMappingA", &OpenSection);
  create_mutex = replace("CreateMutexExA", &CreateLock);
  create_event = replace("CreateEventA", &CreateNamedEvent);
  open_event = replace("OpenEventA", &OpenNamedEvent);
  release_mutex = replace("ReleaseMutex", &ReleaseLock);
  read_event = replace("MTLSharedEvent_signaledValue", &ReadEvent);
  signal_event = replace("MTLSharedEvent_signalValue", &SignalEvent);
  notify_event = replace("MTLSharedEvent_setWin32EventAtValue", &NotifyEvent);
}

static HRESULT
make_device11(ComPtr<ID3D11Device5> &device, ComPtr<ID3D11DeviceContext4> &context) {
  ComPtr<ID3D11Device> made;
  ComPtr<ID3D11DeviceContext> immediate;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &made,
                                 nullptr, &immediate);
  return FAILED(hr) ? hr : FAILED(hr = made.As(&device)) ? hr : immediate.As(&context);
}

// this program again, as `mode`, with `handle` for it; its exit status
static DWORD
run(const std::string &mode, HANDLE handle = nullptr, const std::string &name = "none") {
  char executable[MAX_PATH];
  GetModuleFileNameA(nullptr, executable, sizeof(executable));
  std::string command = std::string("\"") + executable + "\" dxil \"" + mode + "\" " +
                        std::to_string(uintptr_t(handle)) + " " + name;
  STARTUPINFOA startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  DWORD code = ~0u;
  if (!expect(CreateProcessA(executable, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup,
                             &process), "CreateProcess: %lu", GetLastError()))
    return code;
  if (expect(WaitForSingleObject(process.hProcess, process_ms) == WAIT_OBJECT_0, "%s did not end", mode.c_str()))
    GetExitCodeProcess(process.hProcess, &code);
  else
    TerminateProcess(process.hProcess, 1);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return code;
}

// a fence without its state goes up as ever, seen by the queue, an event and a fence opened from it
static int
without(ID3D12Device *device, ID3D12CommandQueue *queue) {
  HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  for (UINT i = 0; i < 3; i++) {
    step("shared fence %u, whose %s cannot be had", i, failing);
    ComPtr<ID3D12Fence> fence, opened;
    HANDLE shared;
    CHECK(device->CreateFence(1, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));
    CHECK(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &shared));
    CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&opened)));
    CloseHandle(shared);
    CHECK(opened->SetEventOnCompletion(5, event));
    CHECK(fence->Signal(5));
    expect(WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0, "no event for the Signal to 5");
    expect(opened->GetCompletedValue() == 5, "the opened fence is at %llu, want 5", opened->GetCompletedValue());
    // what it does when it is set back is not looked at: it must only go on
    CHECK(fence->Signal(2));
    CHECK(queue->Wait(opened.Get(), 6));
    CHECK(queue->Signal(fence.Get(), 7));
    CHECK(opened->SetEventOnCompletion(7, event));
    CHECK(opened->Signal(6));
    expect(WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0, "no event for the queue's Signal to 7");
    expect(opened->GetCompletedValue() == 7, "the opened fence is at %llu, want 7", opened->GetCompletedValue());
  }
  return verdict();
}

int
main(int argc, char **argv) {
  std::string mode = argc > 2 ? argv[2] : "";
  if (mode == "between the values") {
    // ends with the mutex held and the value written, which no floor goes with yet
    std::string name = argv[4];
    HANDLE mutex = CreateMutexA(nullptr, FALSE, (name + "_lock").c_str());
    HANDLE section = OpenFileMappingA(FILE_MAP_WRITE, FALSE, (name + "_state").c_str());
    auto values = section ? (volatile UINT64 *)MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0) : nullptr;
    if (!values || WaitForSingleObject(mutex, completion_ms) != WAIT_OBJECT_0)
      return 1;
    values[1] = 1;
    TerminateProcess(GetCurrentProcess(), 7);
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
  if (mode.starts_with("no "))
    failing = argv[2] + 3;
  else if (mode == "in the mutex")
    ending = argv[2];
  ComPtr<ID3D11Device5> device11, other11;
  ComPtr<ID3D11DeviceContext4> context, lower;
  CHECK(make_device11(device11, context));
  CHECK(make_device11(other11, lower));
  replace_imports();
  if (!expect(read_event && signal_event && notify_event, "the driver does not import the Metal event's calls"))
    return verdict();
  if (*failing)
    return without(device.Get(), queue.Get());
  if (*ending) {
    ComPtr<ID3D12Fence> fence;
    CHECK(device->OpenSharedHandle(HANDLE(uintptr_t(strtoull(argv[3], nullptr, 10))), IID_PPV_ARGS(&fence)));
    CHECK(fence->Signal(1));
    return verdict();
  }

  HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  ComPtr<ID3D12Fence> fence, opened;
  HANDLE shared;
  SECURITY_ATTRIBUTES inherited{sizeof(inherited), nullptr, TRUE};
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));
  CHECK(device->CreateSharedHandle(fence.Get(), &inherited, GENERIC_ALL, nullptr, &shared));
  CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&opened)));

  const UINT rounds = 100;
  UINT64 value = 0;
  auto count = [&](const char *what, UINT reads, UINT signals, UINT notifications, auto &&call) {
    step("the calls of %s, of a fence that only rises", what);
    for (auto &[name, made] : calls)
      made = 0;
    for (UINT i = 0; i < rounds; i++)
      call();
    Sleep(100);
    printf("%s: %u reads, %u signals, %u notifications of the Metal event in %u rounds\n", what, calls.at("reads").load(),
           calls.at("signals").load(), calls.at("notifications").load(), rounds);
    expect(calls.at("reads") == reads * rounds && calls.at("signals") == signals * rounds &&
               calls.at("notifications") == notifications * rounds,
           "want %u reads, %u signals and %u notifications", reads * rounds, signals * rounds, notifications * rounds);
    for (const char *name : {"CreateFileMappingA", "OpenFileMappingA", "CreateMutexExA", "OpenEventA", "ReleaseMutex"})
      expect(!calls.at(name), "%u calls of %s", calls.at(name).load(), name);
  };
  ComPtr<ID3D12Fence> done;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
  counted = 0;
  CHECK(fence->Signal(++value));
  count("Signal", 0, 1, 0, [&] { fence->Signal(++value); });
  count("GetCompletedValue", 1, 0, 0, [&] { fence->GetCompletedValue(); });
  count("SetEventOnCompletion for a value it has", 0, 0, 0, [&] { fence->SetEventOnCompletion(value, event); });
  count("a queue's Wait for a value it has", 0, 0, 0, [&] { queue->Wait(fence.Get(), value); });
  count("a queue's Signal", 0, 1, 0, [&] {
    queue->Signal(fence.Get(), ++value);
    queue->Signal(done.Get(), value);
    done->SetEventOnCompletion(value, nullptr);
  });

  ComPtr<ID3D12Fence> go;
  ComPtr<ID3D11Fence> fence11, done11;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&go)));
  CHECK(device11->OpenSharedFence(shared, IID_PPV_ARGS(&fence11)));
  CHECK(device11->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&done11)));
  UINT64 started = 0;
  // the queue's value lands while the context's, which waits for it, has been given
  count("a queue's Signal that a D3D11 context's waits for", 1, 1, 0, [&] {
    queue->Wait(go.Get(), ++started);
    queue->Signal(fence.Get(), ++value);
    context->Wait(fence11.Get(), value);
    context->Signal(fence11.Get(), ++value);
    context->Signal(done11.Get(), value);
    context->Flush();
    go->Signal(started);
    done11->SetEventOnCompletion(value, nullptr);
  });
  expect(fence->GetCompletedValue() == value, "the fence is at %llu, want %llu", fence->GetCompletedValue(), value);

  step("two D3D11 contexts' Signals, given in the other order than they land in");
  // the higher value waits in `context`; the lower, of `other11`, goes through the CPU
  CHECK(context->Wait(fence11.Get(), value + 1));
  CHECK(context->Signal(fence11.Get(), value + 2));
  CHECK(context->Signal(done11.Get(), value + 2));
  context->Flush();
  ComPtr<ID3D11Fence> lower11;
  ComPtr<ID3D11Buffer> from, read;
  CHECK(other11->OpenSharedFence(shared, IID_PPV_ARGS(&lower11)));
  D3D11_BUFFER_DESC buffer{16, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER};
  CHECK(other11->CreateBuffer(&buffer, nullptr, &from));
  buffer = {16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
  CHECK(other11->CreateBuffer(&buffer, nullptr, &read));
  CHECK(lower->Signal(lower11.Get(), value + 1));
  value += 2;
  CHECK(done11->SetEventOnCompletion(value, nullptr));
  expect(fence->GetCompletedValue() == value, "the fence is at %llu, want %llu", fence->GetCompletedValue(), value);
  // a later command buffer of its context has completed: so has all that the lower Signal does
  D3D11_MAPPED_SUBRESOURCE mapped;
  lower->CopyResource(read.Get(), from.Get());
  CHECK(lower->Map(read.Get(), 0, D3D11_MAP_READ, 0, &mapped));
  lower->Unmap(read.Get(), 0);
  // the CPU signals no event from here on. if it does, that is of the D3D11 fence, and counted
  counted = 0;
  count("a D3D11 context's Signal after that", 0, 0, 0, [&] {
    context->Signal(fence11.Get(), ++value);
    context->Signal(done11.Get(), value);
    done11->SetEventOnCompletion(value, nullptr);
  });

  if (create_section) {
    step("a fence whose section's name an old fence's still has");
    ComPtr<ID3D12Fence> named, again;
    sections.clear();
    taken = true;
    CHECK(device->CreateFence(3, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&named)));
    expect(sections.size() == 2 && sections[0] != sections[1], "%zu sections were asked for, want 2 of other names",
           sections.size());
    HANDLE handle;
    CHECK(device->CreateSharedHandle(named.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
    CHECK(device->OpenSharedHandle(handle, IID_PPV_ARGS(&again)));
    CloseHandle(handle);
    expect(named->GetCompletedValue() == 3 && again->GetCompletedValue() == 3, "it is at %llu and %llu, want 3",
           named->GetCompletedValue(), again->GetCompletedValue());
    CHECK(named->Signal(5));
    CHECK(named->Signal(2));
    expect(again->GetCompletedValue() == 2, "set back it is at %llu, want 2", again->GetCompletedValue());
  }

  // the counted calls left it set
  ResetEvent(event);
  for (std::string wait : {"recorded", "submitted", "submitted and met late"}) {
    if (!create_section)
      break;
    const bool met = wait.ends_with("late");
    step("a D3D11 device released behind a Wait of its context, %s", wait.c_str());
    ComPtr<ID3D12Fence> never;
    ComPtr<ID3D11Fence> waited;
    ComPtr<ID3D11Device5> released;
    ComPtr<ID3D11DeviceContext4> waiting;
    HANDLE handle;
    sections.clear();
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&never)));
    CHECK(device->CreateSharedHandle(never.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
    CHECK(make_device11(released, waiting));
    CHECK(released->OpenSharedFence(handle, IID_PPV_ARGS(&waited)));
    CHECK(never->Signal(5));
    CHECK(never->Signal(2));
    CHECK(waiting->Wait(waited.Get(), 4));
    if (met)
      CHECK(waiting->Signal(waited.Get(), 6));
    if (wait != "recorded")
      waiting->Flush();
    if (!met)
      never.Reset();
    CloseHandle(handle);
    HANDLE returned = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    std::thread release([&] {
      waited.Reset();
      waiting.Reset();
      released.Reset();
      SetEvent(returned);
    });
    if (met) {
      Sleep(500);
      CHECK(never->SetEventOnCompletion(6, event));
      expect(WaitForSingleObject(event, 0) == WAIT_TIMEOUT, "the event for 6 was raised before the Signal to 4");
      CHECK(never->Signal(4));
      expect(WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0, "the Signal to 6 behind the Wait is lost");
      expect(never->GetCompletedValue() == 6, "the fence is at %llu, want 6", never->GetCompletedValue());
      never.Reset();
    }
    if (!expect(WaitForSingleObject(returned, completion_ms) == WAIT_OBJECT_0, "the device's release does not return"))
      ExitProcess(verdict());
    release.join();
    CloseHandle(returned);
    HANDLE section = nullptr;
    ULONGLONG until = GetTickCount64() + completion_ms;
    if (expect(sections.size() == 1, "%zu sections were made, want 1", sections.size()))
      while ((section = OpenFileMappingA(FILE_MAP_READ, FALSE, sections[0].c_str())) && GetTickCount64() < until) {
        CloseHandle(section);
        Sleep(50);
      }
    expect(!section, "the fence's section is still there");
  }

  // a process that ended in the mutex leaves the fence at `left`, and its next Signals and waits go on. this process
  // has the mutex open before, or it would end with the other's handle and never be abandoned
  auto ended = [&](const char *how, UINT64 left, const std::string &name) {
    step("a process that ends %s", how);
    CHECK(fence->Signal(value += 10));
    DWORD code = run(how, shared, name);
    expect(code == 7, "the process exited %lu, want 7", code);
    left = left ? left : value;
    expect(fence->GetCompletedValue() == left && opened->GetCompletedValue() == left,
           "the fence is at %llu and %llu, want %llu", fence->GetCompletedValue(), opened->GetCompletedValue(), left);
    CHECK(fence->Signal(2));
    expect(fence->GetCompletedValue() == 2 && opened->GetCompletedValue() == 2,
           "set back after it the fence is at %llu and %llu, want 2", fence->GetCompletedValue(),
           opened->GetCompletedValue());
    CHECK(opened->SetEventOnCompletion(4, event));
    expect(WaitForSingleObject(event, 100) == WAIT_TIMEOUT, "the event for 4 was raised at 2");
    CHECK(fence->Signal(4));
    expect(WaitForSingleObject(event, completion_ms) == WAIT_OBJECT_0, "no event for the Signal to 4");
    return 0;
  };
  CHECK(fence->Signal(1));
  if (ended("in the mutex", 1, "none"))
    return 1;
  if (create_section) {
    sections.clear();
    fence.Reset();
    opened.Reset();
    CloseHandle(shared);
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));
    CHECK(device->CreateSharedHandle(fence.Get(), &inherited, GENERIC_ALL, nullptr, &shared));
    CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&opened)));
    if (expect(sections.size() == 1, "%zu sections were made, want 1", sections.size())) {
      std::string name = sections[0].substr(0, sections[0].rfind("_state"));
      HANDLE mutex = CreateMutexA(nullptr, FALSE, (name + "_lock").c_str());
      if (ended("between the values", 0, name))
        return 1;
      CloseHandle(mutex);
    }
  }

  for (const char *what : {"no section", "no opened section", "no mutex", "no event"}) {
    step("a process with %s", what);
    char temporary[MAX_PATH], directory[MAX_PATH];
    GetTempPathA(sizeof(temporary), temporary);
    if (!expect(temporary_directory(temporary, "fnc", directory), "no log directory"))
      return verdict();
    SetEnvironmentVariableA("MULLION_LOG_PATH", directory);
    SetEnvironmentVariableA("MULLION_LOG_LEVEL", "info");
    DWORD code = run(what);
    expect(code == 0, "it exited %lu", code);
    UINT said = 0;
    for (auto &file : std::filesystem::directory_iterator(directory)) {
      std::ifstream log(file.path());
      for (std::string line; std::getline(log, line);)
        said += line.find("a shared fence cannot be set back") != std::string::npos;
    }
    expect(said == 1, "its log says %u times that a fence cannot be set back, want 1", said);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }
  return verdict();
}
