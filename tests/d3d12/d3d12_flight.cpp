// the runs tests/flight.py reads the flight recorder's dumps of. argv: <removed|exception|unhoused|quiet|many|d3d11|busy|refused|host|emulator|cost>.
// each says what it did in 'fact' lines, which the dump must hold in the same order.
// removed: a list executes, the queue signals a fence and waits for it, and the device is removed
// (ID3D12Device5::RemoveDevice). exception: two continuable access violations (RaiseException), which a handler of
// the program's own, added last, continues. quiet: the work of removed with no removal. many: the queue signals the
// fence more times than the ring is said to hold, then the device is removed. d3d11: a cleared and flushed context,
// waited for with an event query. busy: dumps while other threads record without pause, each after a record of the
// dumping thread's own, whose ring is the oldest. refused: D3D12CreateDevice is asked twice for a feature level above
// every level, after the program read what the device reaches. host: a Metal object is released once too often, which
// traps in the host code of a unix call under NSZombieEnabled. emulator: a store to address 0 on the stack that an
// x86_64 process's emulator runs on, as in the emulator's own code, which a handler of the program's own steps over.
// cost: how long a record takes.
#include "d3d12_test.hpp"
#include <d3d11.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

static LONG CALLBACK
resume(EXCEPTION_POINTERS *pointers) {
  return pointers->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_CONTINUE_EXECUTION
                                                                                : EXCEPTION_CONTINUE_SEARCH;
}

// `unhoused` runs x86_64 code of its own and steps over it by that machine's registers
#if defined(__x86_64__)
// steps over the two bytes of `mov [rax], eax`, the one instruction of `unhoused` that faults
static LONG CALLBACK
step_over(EXCEPTION_POINTERS *pointers) {
  if (pointers->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
    return EXCEPTION_CONTINUE_SEARCH;
  pointers->ContextRecord->Rip += 2;
  return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

// `emulator` needs the emulator's stack, which a thread of an x86_64 process on ARM64 has
#if defined(__arm64ec__)
static LONG CALLBACK
step_over_store(EXCEPTION_POINTERS *pointers) {
  if (pointers->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
    return EXCEPTION_CONTINUE_SEARCH;
  pointers->ContextRecord->Rip += 4;
  return EXCEPTION_CONTINUE_EXECUTION;
}

static void
store_on_emulator_stack() {
  // TEB.ChpeV2CpuAreaInfo and its EmulatorStackBase (Wine's winternl.h), which mingw lacks. the emulator starts at the
  // base each time it is entered, so nothing is kept there while native code runs
  const ULONG64 area = *reinterpret_cast<ULONG64 *>(reinterpret_cast<char *>(NtCurrentTeb()) + 0x1788);
  const ULONG64 base = *reinterpret_cast<ULONG64 *>(area + 8);
  asm volatile("mov x19, sp\n mov sp, %0\n str wzr, [%1]\n mov sp, x19" ::"r"(base), "r"(0ull) : "x19", "memory");
}
#endif

static int
d3d11() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                          nullptr, &context));
  D3D11_TEXTURE2D_DESC desc{4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET};
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> view;
  CHECK(device->CreateTexture2D(&desc, nullptr, &texture));
  CHECK(device->CreateRenderTargetView(texture.Get(), nullptr, &view));
  const float color[4] = {1, 0, 0, 1};
  context->ClearRenderTargetView(view.Get(), color);
  D3D11_QUERY_DESC query_desc{D3D11_QUERY_EVENT};
  ComPtr<ID3D11Query> query;
  CHECK(device->CreateQuery(&query_desc, &query));
  context->End(query.Get());
  context->Flush();
  BOOL done = FALSE;
  while (context->GetData(query.Get(), &done, sizeof(done), 0) != S_OK || !done)
    Sleep(1);
  printf("fact flushed\n");
  return verdict();
}

int
main(int argc, char **argv) {
  if (!expect(argc == 2, "usage: d3d12_flight <removed|exception|unhoused|quiet|many|d3d11|busy|refused|host|emulator|"
                         "cost>"))
    return verdict();
  std::string mode = argv[1];
  if (mode == "exception") {
    AddVectoredExceptionHandler(0, resume);
    for (ULONG_PTR address : {0x1000, 0x2000}) {
      const ULONG_PTR information[2] = {1, address};
      RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 2, information);
      printf("fact exception %#llx\n", (unsigned long long)address);
    }
    return verdict();
  }
#if defined(__x86_64__)
  if (mode == "unhoused") {
    // code no module holds, as a JIT's: xor eax, eax; mov [rax], eax; ret
    const unsigned char code[] = {0x31, 0xc0, 0x89, 0x00, 0xc3};
    auto page =
        static_cast<unsigned char *>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!expect(page != nullptr, "a page for code"))
      return verdict();
    memcpy(page, code, sizeof(code));
    AddVectoredExceptionHandler(0, step_over);
    reinterpret_cast<void (*)()>(page)();
    printf("fact unhoused %#llx\n", (unsigned long long)(uintptr_t)page);
    return verdict();
  }
#endif
#if defined(__arm64ec__)
  if (mode == "emulator") {
    AddVectoredExceptionHandler(0, step_over_store);
    store_on_emulator_stack();
    printf("fact emulator\n");
    return verdict();
  }
#endif
  if (mode == "d3d11")
    return d3d11();
  auto metal = LoadLibraryA("mullionmetal.dll");
  auto site = (const void *(*)(const char *))GetProcAddress(metal, "WMTFlightSite");
  auto record = (void (*)(const void *, uint64_t, uint64_t, uint64_t, uint64_t))GetProcAddress(metal, "WMTFlightRecord");
  auto dump = (void (*)(const char *))GetProcAddress(metal, "WMTFlightDump");
  if (mode == "busy") {
    if (!expect(site && record && dump, "mullionmetal.dll has no flight recorder"))
      return verdict();
    auto mark = site("busy %llu"), noise = site("noise %llu");
    record(mark, 0, 0, 0, 0);
    // a dump counts each ring's records before it copies them, and a ring grows until it holds kFlightRecords
    // (winemetal_thunks.c): each dump has a writer of its own, on a new ring that grows while the dump runs, paced
    // by QueryPerformanceCounter (a system call in Wine) so that it stays below a ring's worth
    const uint64_t dumps = 8, most = 2048;
    std::atomic<uint64_t> written[dumps]{};
    std::atomic<bool> stop[dumps]{}, end = false;
    std::vector<std::thread> writers;
    for (uint64_t d = 0; d < dumps; d++) {
      writers.emplace_back([&, d] {
        for (uint64_t n = 0; n < most && !stop[d].load(); n++) {
          LARGE_INTEGER now;
          QueryPerformanceCounter(&now);
          record(noise, n, 0, 0, 0);
          written[d] = n + 1;
        }
        // the ring stays this thread's, so the next writer takes a new one
        while (!end.load())
          Sleep(1);
      });
      while (!written[d].load())
        YieldProcessor();
      record(mark, d + 1, 0, 0, 0);
      dump("busy");
      stop[d] = true;
    }
    end = true;
    for (auto &writer : writers)
      writer.join();
    printf("fact busy %llu\n", (unsigned long long)dumps);
    return verdict();
  }
  if (mode == "host") {
    auto devices = (uint64_t (*)())GetProcAddress(metal, "WMTCopyAllDevices");
    auto release = (void (*)(uint64_t))GetProcAddress(metal, "NSObject_release");
    if (!expect(devices && release, "mullionmetal.dll has no WMTCopyAllDevices or NSObject_release"))
      return verdict();
    const uint64_t array = devices();
    release(array);
    printf("fact host\n");
    fflush(stdout);
    release(array);
    expect(false, "the freed array took a release");
    return verdict();
  }
  if (mode == "cost") {
    // what a record costs its thread: records for a second of QueryPerformanceCounter time, in rounds of a ring's
    // worth said generously, and the time a record took on average
    if (!expect(site && record, "mullionmetal.dll has no flight recorder"))
      return verdict();
    auto at = site("cost %llu %llu %llu %llu");
    LARGE_INTEGER frequency, began, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&began);
    uint64_t records = 0;
    do {
      for (uint64_t i = 0; i < 65536; i++)
        record(at, records + i, 1, 2, 3);
      records += 65536;
      QueryPerformanceCounter(&now);
    } while (now.QuadPart - began.QuadPart < frequency.QuadPart);
    printf("fact cost %.1f\n", double(now.QuadPart - began.QuadPart) * 1e9 / frequency.QuadPart / records);
    return verdict();
  }

  ComPtr<ID3D12Device5> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  if (mode == "refused") {
    static const D3D_FEATURE_LEVEL all[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels{UINT(std::size(all)), all};
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)));
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
    device.Reset();
    // no device has a level above 12_2 ("D3D_FEATURE_LEVEL enumeration", d3dcommon.h)
    const auto above = D3D_FEATURE_LEVEL(0xd000);
    for (unsigned i = 0; i < 2; i++)
      expect(D3D12CreateDevice(nullptr, above, __uuidof(ID3D12Device), nullptr) == E_INVALIDARG,
             "a feature level above every level was not refused");
    printf("fact refused %#x %#x %u\n", unsigned(above), unsigned(levels.MaxSupportedFeatureLevel),
           unsigned(options.TiledResourcesTier));
    return verdict();
  }
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  CHECK(list->Close());
  ID3D12CommandList *lists[] = {list.Get()};
  queue->ExecuteCommandLists(1, lists);
  printf("fact execute %#llx\n", (unsigned long long)(uintptr_t)queue.Get());
  UINT64 signals = mode == "many" ? strtoull(getenv("FLIGHT_SIGNALS"), nullptr, 10) : 1;
  for (UINT64 value = 1; value <= signals; value++)
    CHECK(queue->Signal(fence.Get(), value));
  CHECK(queue->Wait(fence.Get(), signals));
  HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  CHECK(fence->SetEventOnCompletion(signals, event));
  WaitForSingleObject(event, INFINITE);
  CloseHandle(event);
  // pointers as the dump prints them
  printf("fact signal %#llx %#llx %llu\n", (unsigned long long)(uintptr_t)queue.Get(),
         (unsigned long long)(uintptr_t)fence.Get(), (unsigned long long)signals);
  if (mode != "quiet") {
    device->RemoveDevice();
    printf("fact removed\n");
  }
  return verdict();
}
