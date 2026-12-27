// contract: Present runs no window procedure of the program (it is no message function), and one press of
// MULLION_CAPTURE_KEY captures the next frame once, however long the key is held. Wine's GetAsyncKeyState handles the
// calling thread's waiting events first, and so runs its window procedures (NtUserGetAsyncKeyState). so Mullion must not
// call it on the thread that presents. d3d12core.dll's import of it leads to this file, which counts such calls and says
// whether the key is down. the bridge's call counts see each start of a capture
#include "d3d12_test.hpp"
#include "d3d12_capture.hpp"
#include "../../src/winemetal/winemetal.h"
#include <atomic>
#include <dxgi1_4.h>
#include <thread>

static std::atomic<bool> down;
static std::atomic<unsigned> asked, inside;
static std::atomic<DWORD> presenting;

static SHORT WINAPI
key_state(int key) {
  asked++;
  inside += presenting == GetCurrentThreadId();
  return down && key == VK_F9 ? SHORT(0x8000) : 0;
}

// puts key_state where the module's import of GetAsyncKeyState is
static bool
take_import(HMODULE module) {
  auto base = reinterpret_cast<char *>(module);
  auto headers = reinterpret_cast<IMAGE_NT_HEADERS *>(base + reinterpret_cast<IMAGE_DOS_HEADER *>(base)->e_lfanew);
  auto &directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!directory.VirtualAddress)
    return false;
  for (auto dll = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress); dll->Name; dll++) {
    auto name = reinterpret_cast<IMAGE_THUNK_DATA *>(base + dll->OriginalFirstThunk);
    auto entry = reinterpret_cast<IMAGE_THUNK_DATA *>(base + dll->FirstThunk);
    for (; name->u1.AddressOfData; name++, entry++) {
      if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal) ||
          strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + name->u1.AddressOfData)->Name, "GetAsyncKeyState"))
        continue;
      DWORD was;
      if (!VirtualProtect(entry, sizeof(*entry), PAGE_READWRITE, &was))
        return false;
      entry->u1.Function = reinterpret_cast<ULONG_PTR>(key_state);
      return VirtualProtect(entry, sizeof(*entry), was, &was);
    }
  }
  return false;
}

int
main() {
  char temporary[MAX_PATH], directory[MAX_PATH];
  CHECK(GetTempPathA(sizeof(temporary), temporary) ? S_OK : E_FAIL);
  CHECK(temporary_directory(temporary, "cap", directory) ? S_OK : E_FAIL);
  SetEnvironmentVariableA("MULLION_CAPTURE_EXECUTABLE", "d3d12_capture_keys");
  SetEnvironmentVariableA("MULLION_CAPTURE_KEY", "f9");
  SetEnvironmentVariableA("MULLION_LOG_PATH", directory);
  std::thread([] {
    Sleep(120000);
    printf("wrong: the frames did not end within 120 s (while: %s)\nfailed: 1 wrong results\n", trace::doing);
    ExitProcess(1);
  }).detach();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  if (!expect(take_import(GetModuleHandleA("d3d12core.dll")), "d3d12core.dll does not import GetAsyncKeyState"))
    return verdict();
  ComPtr<IDXGIFactory4> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  WNDCLASSA wc{0, DefWindowProcA, 0, 0, GetModuleHandleA(nullptr), nullptr, nullptr, nullptr, nullptr, "capture"};
  RegisterClassA(&wc);
  auto window = CreateWindowA(wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 160, 160,
                              nullptr, nullptr, wc.hInstance, nullptr);
  CHECK(window ? S_OK : E_FAIL);
  auto winemetal = GetModuleHandleA("mullionmetal.dll");
  auto totals = (decltype(&WMTDiagTakeCalls))GetProcAddress(winemetal, "WMTDiagTakeCalls");
  ((decltype(&WMTDiagTimeCalls))GetProcAddress(winemetal, "WMTDiagTimeCalls"))();
  static WMTDiagCall calls[WMTUnixCallCount];
  totals(calls, std::size(calls));

  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  HANDLE gone = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  CHECK(gone && on_destruction(queue.Get(), gone) ? S_OK : E_FAIL);
  DXGI_SWAP_CHAIN_DESC1 desc{64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT,
                             2, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD};
  ComPtr<IDXGISwapChain1> swapchain;
  CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &swapchain));

  // presents until `starts` captures have started or the time is over, and gives how many have
  uint64_t starts = 0;
  auto present_until = [&](uint64_t wanted, DWORD time) {
    for (DWORD start = GetTickCount(); starts < wanted && GetTickCount() - start < time; Sleep(5)) {
      presenting = GetCurrentThreadId();
      const HRESULT hr = swapchain->Present(0, 0);
      presenting = 0;
      if (!expect(hr == S_OK, "Present: %08lx", hr))
        break;
      totals(calls, std::size(calls));
      for (auto &[count, ticks, name] : calls)
        if (name && !strcmp(name, "MTLCaptureManager_startCapture"))
          starts += count;
    }
    return (unsigned long long)starts;
  };
  constexpr DWORD started = 20000, quiet = 500;
  step("the key is up");
  expect(present_until(1, quiet) == 0, "a capture started");
  for (unsigned press = 1; press <= 2; press++) {
    step("press %u", press);
    down = true;
    expect(present_until(press, started) == press, "%llu captures started, want %u", (unsigned long long)starts, press);
    expect(present_until(press + 1, quiet) == press, "%llu captures started while the key was held, want %u",
           (unsigned long long)starts, press);
    down = false;
    present_until(press + 1, quiet);
  }
  expect(asked, "nothing read the key");
  expect(!inside, "Present read the key %u times on the program's thread", inside.load());
  swapchain.Reset();
  queue.Reset();
  expect(WaitForSingleObject(gone, 60000) == WAIT_OBJECT_0, "the queue was not destroyed");
  expect(remove_tree(directory), "%s was not removed", directory);
  return verdict();
}
