#include "mullion_kmt.hpp"
#include "log/log.hpp"
#include "wsi_monitor.hpp"
#include <algorithm>
#include <cwchar>
#include <type_traits>

namespace mullion {

#ifdef _WIN32

// gdi32's calls are looked up as dxgi_output.cpp looks up its own, so a gdi32 without one of them shares nothing and
// the DLLs still load
static bool
FindCalls(KmtCalls &calls) {
  HMODULE gdi = GetModuleHandleA("gdi32.dll");
  if (!gdi)
    gdi = LoadLibraryA("gdi32.dll");
  if (!gdi)
    return false;
  auto find = [gdi](auto &call, const char *name) {
    call =
        reinterpret_cast<std::remove_reference_t<decltype(call)>>(reinterpret_cast<void *>(GetProcAddress(gdi, name)));
    return call != nullptr;
  };
  NTSTATUS(WINAPI * open_adapter)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *);
  NTSTATUS(WINAPI * close_adapter)(const D3DKMT_CLOSEADAPTER *);
  NTSTATUS(WINAPI * create_device)(D3DKMT_CREATEDEVICE *);
  if (!(find(calls.create_allocation, "D3DKMTCreateAllocation2") &&
        find(calls.destroy_allocation, "D3DKMTDestroyAllocation") &&
        find(calls.query_resource, "D3DKMTQueryResourceInfo") &&
        find(calls.query_resource_nt, "D3DKMTQueryResourceInfoFromNtHandle") &&
        find(calls.open_resource, "D3DKMTOpenResource2") &&
        find(calls.open_resource_nt, "D3DKMTOpenResourceFromNtHandle") &&
        find(calls.open_name, "D3DKMTOpenNtHandleFromName") && find(calls.share, "D3DKMTShareObjects") &&
        find(calls.destroy_sync, "D3DKMTDestroySynchronizationObject") &&
        find(calls.create_mutex, "D3DKMTCreateKeyedMutex2") && find(calls.open_mutex, "D3DKMTOpenKeyedMutex2") &&
        find(calls.destroy_mutex, "D3DKMTDestroyKeyedMutex") && find(calls.acquire_mutex, "D3DKMTAcquireKeyedMutex") &&
        find(calls.release_mutex, "D3DKMTReleaseKeyedMutex") &&
        find(open_adapter, "D3DKMTOpenAdapterFromGdiDisplayName") && find(close_adapter, "D3DKMTCloseAdapter") &&
        find(create_device, "D3DKMTCreateDevice"))) {
    WARN("D3DKMT: gdi32 lacks a call shared resources need");
    return false;
  }
  // any adapter's device makes and opens the session's shared objects; the primary display's is the one Wine has.
  // the device and its adapter stay open for the life of the process, as the objects made on it may
  D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
  if (!wsi::getDisplayName(wsi::getDefaultMonitor(), open.DeviceName) || open_adapter(&open)) {
    WARN("D3DKMT: no adapter to make shared resources on");
    return false;
  }
  D3DKMT_CREATEDEVICE create = {};
  create.hAdapter = open.hAdapter;
  if (create_device(&create)) {
    WARN("D3DKMT: no device to make shared resources on");
    D3DKMT_CLOSEADAPTER close = {open.hAdapter};
    close_adapter(&close);
    return false;
  }
  calls.device = create.hDevice;
  return true;
}

const KmtCalls *
Kmt() {
  static const KmtCalls *calls = [] {
    static KmtCalls found = {};
    return FindCalls(found) ? &found : nullptr;
  }();
  return calls;
}

void
KmtSessionName(const WCHAR *name, WCHAR (&buffer)[MAX_PATH + 64], UNICODE_STRING &string) {
  DWORD session = 0;
  ProcessIdToSessionId(GetCurrentProcessId(), &session);
  int length = swprintf(buffer, MAX_PATH + 64, L"\\Sessions\\%u\\BaseNamedObjects\\%ls", unsigned(session), name);
  string.Length = USHORT(std::max(length, 0) * sizeof(WCHAR));
  string.MaximumLength = string.Length + sizeof(WCHAR);
  string.Buffer = buffer;
}

#else

const KmtCalls *
Kmt() {
  return nullptr;
}

void
KmtSessionName(const WCHAR *, WCHAR (&buffer)[MAX_PATH + 64], UNICODE_STRING &string) {
  buffer[0] = 0;
  string = {0, sizeof(WCHAR), buffer};
}

#endif

} // namespace mullion
