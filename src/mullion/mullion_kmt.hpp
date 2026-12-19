#pragma once
// Wine's D3DKMT objects, which carry shared textures and keyed mutexes between devices, processes and the Direct3D
// implementations of one Wine (DXMT and mtld3d share theirs the same way): gdi32's calls, and the D3DKMT device this
// process makes and opens them on.
#include "util_d3dkmt.h"
#include <cstdint>

namespace mullion {

struct KmtCalls {
  NTSTATUS(WINAPI *create_allocation)(D3DKMT_CREATEALLOCATION *);
  NTSTATUS(WINAPI *destroy_allocation)(const D3DKMT_DESTROYALLOCATION *);
  NTSTATUS(WINAPI *query_resource)(D3DKMT_QUERYRESOURCEINFO *);
  NTSTATUS(WINAPI *query_resource_nt)(D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE *);
  NTSTATUS(WINAPI *open_resource)(D3DKMT_OPENRESOURCE *);
  NTSTATUS(WINAPI *open_resource_nt)(D3DKMT_OPENRESOURCEFROMNTHANDLE *);
  NTSTATUS(WINAPI *open_name)(D3DKMT_OPENNTHANDLEFROMNAME *);
  NTSTATUS(WINAPI *share)(UINT, const D3DKMT_HANDLE *, OBJECT_ATTRIBUTES *, UINT, HANDLE *);
  NTSTATUS(WINAPI *destroy_sync)(const D3DKMT_DESTROYSYNCHRONIZATIONOBJECT *);
  NTSTATUS(WINAPI *create_mutex)(D3DKMT_CREATEKEYEDMUTEX2 *);
  NTSTATUS(WINAPI *open_mutex)(D3DKMT_OPENKEYEDMUTEX2 *);
  NTSTATUS(WINAPI *destroy_mutex)(const D3DKMT_DESTROYKEYEDMUTEX *);
  NTSTATUS(WINAPI *acquire_mutex)(D3DKMT_ACQUIREKEYEDMUTEX *);
  NTSTATUS(WINAPI *release_mutex)(D3DKMT_RELEASEKEYEDMUTEX *);
  // the device every shared resource of this process is made and opened on, made once for the life of the process
  D3DKMT_HANDLE device;
};

// the calls and the device, or nullptr where gdi32 lacks a call or no device could be made: nothing is shared then
const KmtCalls *Kmt();

// a D3DKMT global handle, which a legacy shared handle is; an NT handle never has these bits. a 64-bit handle truncated
// to 32 bits is the same handle
inline bool
IsKmtGlobalHandle(HANDLE handle) {
  return (uint32_t(uintptr_t(handle)) & 0xc0000000u) != 0;
}

// `name` in the session's namespace (BaseNamedObjects), where Windows keeps a shared resource's name, which `buffer`
// holds; MAX_PATH characters at most
void KmtSessionName(const WCHAR *name, WCHAR (&buffer)[MAX_PATH + 64], UNICODE_STRING &string);

} // namespace mullion
