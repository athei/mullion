// contract: a shared texture's handles are Wine's D3DKMT objects, whose private
// runtime data is the record DXMT and mtld3d write and read, so a texture any
// of them shares opens in the others. the record is DXMT's SharedResourceData:
// the name the texture's Metal port is published under
// (DXMT_shared_v2_<broker>_<id>), the D3D11 dimension and description, and the
// D3DKMT global handle of its keyed mutex. on Windows a legacy handle is a
// D3DKMT global handle, and an NT handle is a "DxgkSharedResource" object
// (Wine's d3d11 test_shared_resource, which runs on Windows, checks both with
// NtQueryObject and D3DKMTQueryResourceInfo).
// https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtqueryresourceinfo
// the checks use gdi32's D3DKMT calls directly, as another implementation does:
// what a share records, and that a texture opens from a record another
// implementation made, which names a published port and a description of its
// own.
#include "d3d11_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <d3d11_3.h>
#include <dxgi1_2.h>
#include <winternl.h>
#include <type_traits>

namespace {

typedef UINT Kmt;

struct SharedResourceData {
  char mach_port_name[54];
  D3D11_RESOURCE_DIMENSION dimension;
  union {
    D3D11_TEXTURE1D_DESC desc1d;
    D3D11_TEXTURE2D_DESC1 desc2d;
    D3D11_TEXTURE3D_DESC1 desc3d;
  } desc;
  Kmt mutex_handle;
};
static_assert(sizeof(SharedResourceData) == 112);

struct OpenAdapter {
  WCHAR DeviceName[32];
  Kmt hAdapter;
  LUID AdapterLuid;
  UINT VidPnSourceId;
};
struct CreateDevice {
  union {
    Kmt hAdapter;
    void *pAdapter;
  };
  UINT Flags;
  Kmt hDevice;
  void *pCommandBuffer;
  UINT CommandBufferSize;
  void *pAllocationList;
  UINT AllocationListSize;
  void *pPatchLocationList;
  UINT PatchLocationListSize;
};
struct QueryResource {
  Kmt hDevice;
  Kmt hGlobalShare;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  UINT TotalPrivateDriverDataSize;
  UINT ResourcePrivateDriverDataSize;
  UINT NumAllocations;
};
struct QueryResourceNt {
  Kmt hDevice;
  HANDLE hNtHandle;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  UINT TotalPrivateDriverDataSize;
  UINT ResourcePrivateDriverDataSize;
  UINT NumAllocations;
};
struct OpenAllocation {
  Kmt hAllocation;
  const void *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  UINT64 GpuVirtualAddress;
  ULONG_PTR Reserved[6];
};
struct OpenResource {
  Kmt hDevice;
  Kmt hGlobalShare;
  UINT NumAllocations;
  OpenAllocation *pOpenAllocationInfo2;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  void *pResourcePrivateDriverData;
  UINT ResourcePrivateDriverDataSize;
  void *pTotalPrivateDriverDataBuffer;
  UINT TotalPrivateDriverDataBufferSize;
  Kmt hResource;
};
struct OpenResourceNt {
  Kmt hDevice;
  HANDLE hNtHandle;
  UINT NumAllocations;
  OpenAllocation *pOpenAllocationInfo2;
  UINT PrivateRuntimeDataSize;
  void *pPrivateRuntimeData;
  UINT ResourcePrivateDriverDataSize;
  void *pResourcePrivateDriverData;
  UINT TotalPrivateDriverDataBufferSize;
  void *pTotalPrivateDriverDataBuffer;
  Kmt hResource;
  Kmt hKeyedMutex;
  void *pKeyedMutexPrivateRuntimeData;
  UINT KeyedMutexPrivateRuntimeDataSize;
  Kmt hSyncObject;
};
struct StandardAllocation {
  UINT Type;
  SIZE_T Size;
  UINT Flags;
};
struct AllocationInfo {
  Kmt hAllocation;
  const void *pSystemMem;
  void *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  UINT VidPnSourceId;
  UINT Flags;
};
struct CreateAllocation {
  Kmt hDevice;
  Kmt hResource;
  Kmt hGlobalShare;
  const void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  StandardAllocation *pStandardAllocation;
  UINT PrivateDriverDataSize;
  UINT NumAllocations;
  AllocationInfo *pAllocationInfo;
  UINT Flags;
  HANDLE hPrivateRuntimeResourceHandle;
};
struct DestroyAllocation {
  Kmt hDevice;
  Kmt hResource;
  const Kmt *phAllocationList;
  UINT AllocationCount;
};
struct OpenKeyedMutex {
  Kmt hSharedHandle;
  Kmt hKeyedMutex;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
};
// D3DKMT_CREATEALLOCATIONFLAGS
const UINT create_resource = 1 << 0, create_shared = 1 << 1,
           existing_sysmem = 1 << 5, standard_allocation = 1 << 16;

struct Calls {
  LONG(WINAPI *open_adapter)(OpenAdapter *);
  LONG(WINAPI *create_device)(CreateDevice *);
  LONG(WINAPI *query)(QueryResource *);
  LONG(WINAPI *query_nt)(QueryResourceNt *);
  LONG(WINAPI *open)(OpenResource *);
  LONG(WINAPI *open_nt)(OpenResourceNt *);
  LONG(WINAPI *destroy_sync)(const Kmt *);
  LONG(WINAPI *create_allocation)(CreateAllocation *);
  LONG(WINAPI *destroy_allocation)(const DestroyAllocation *);
  LONG(WINAPI *open_mutex)(OpenKeyedMutex *);
  LONG(WINAPI *destroy_mutex)(const Kmt *);
  LONG(WINAPI *query_object)(HANDLE, UINT, void *, ULONG, ULONG *);
  Kmt device = 0;

  bool load() {
    HMODULE gdi = LoadLibraryA("gdi32.dll"),
            ntdll = GetModuleHandleA("ntdll.dll");
    auto find = [](HMODULE module, auto &call, const char *name) {
      call = reinterpret_cast<std::remove_reference_t<decltype(call)>>(
          (void *)GetProcAddress(module, name));
      return call != nullptr;
    };
    if (!find(gdi, open_adapter, "D3DKMTOpenAdapterFromGdiDisplayName") ||
        !find(gdi, create_device, "D3DKMTCreateDevice") ||
        !find(gdi, query, "D3DKMTQueryResourceInfo") ||
        !find(gdi, query_nt, "D3DKMTQueryResourceInfoFromNtHandle") ||
        !find(gdi, open, "D3DKMTOpenResource2") ||
        !find(gdi, open_nt, "D3DKMTOpenResourceFromNtHandle") ||
        !find(gdi, destroy_sync, "D3DKMTDestroySynchronizationObject") ||
        !find(gdi, create_allocation, "D3DKMTCreateAllocation2") ||
        !find(gdi, destroy_allocation, "D3DKMTDestroyAllocation") ||
        !find(gdi, open_mutex, "D3DKMTOpenKeyedMutex2") ||
        !find(gdi, destroy_mutex, "D3DKMTDestroyKeyedMutex") ||
        !find(ntdll, query_object, "NtQueryObject"))
      return false;
    DISPLAY_DEVICEW display{sizeof(display)};
    OpenAdapter adapter{};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &display, 0); i++)
      if (display.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
        wcsncpy(adapter.DeviceName, display.DeviceName, 31);
        break;
      }
    CreateDevice created{};
    if (!adapter.DeviceName[0] || open_adapter(&adapter))
      return false;
    created.hAdapter = adapter.hAdapter;
    if (create_device(&created))
      return false;
    device = created.hDevice;
    return true;
  }

  // the size of the runtime data of the resource a legacy handle names, 0 for
  // a handle that names none, and the record when the size is a record's: the
  // query gives the size alone, opening the resource the data
  UINT record(HANDLE handle, SharedResourceData &data) {
    QueryResource query_info{device, Kmt(uintptr_t(handle))};
    if (query(&query_info))
      return 0;
    if (query_info.PrivateRuntimeDataSize == sizeof(data)) {
      OpenAllocation allocation{};
      OpenResource open_info{
          device, Kmt(uintptr_t(handle)), 1, &allocation, &data, sizeof(data)};
      if (!open(&open_info))
        unshare(open_info.hResource);
    }
    return query_info.PrivateRuntimeDataSize;
  }

  UINT record_nt(HANDLE handle, SharedResourceData &data) {
    QueryResourceNt query_info{device, handle};
    if (query_nt(&query_info))
      return 0;
    if (query_info.PrivateRuntimeDataSize == sizeof(data)) {
      char unused;
      OpenAllocation allocation{};
      OpenResourceNt open_info{device,      handle,       1,
                               &allocation, sizeof(data), &data};
      open_info.pTotalPrivateDriverDataBuffer = &unused;
      if (!open_nt(&open_info)) {
        unshare(open_info.hResource);
        if (open_info.hKeyedMutex)
          destroy_mutex(&open_info.hKeyedMutex);
        if (open_info.hSyncObject)
          destroy_sync(&open_info.hSyncObject);
      }
    }
    return query_info.PrivateRuntimeDataSize;
  }

  // the type name of an NT handle's object
  std::wstring type(HANDLE handle) {
    union {
      UNICODE_STRING name;
      BYTE bytes[1024];
    } info{};
    if (query_object(handle, 2 /* ObjectTypeInformation */, &info, sizeof(info),
                     nullptr))
      return {};
    return std::wstring(info.name.Buffer, info.name.Length / sizeof(WCHAR));
  }

  // a shared resource another implementation makes, with `bytes` of `runtime`
  // data; its global handle, or 0
  Kmt share(const void *runtime, UINT bytes, Kmt &resource) {
    StandardAllocation standard{1 /* EXISTINGHEAP */, 0x10000};
    AllocationInfo allocation{};
    allocation.pSystemMem = &standard;
    CreateAllocation create{device,
                            0,
                            0,
                            runtime,
                            bytes,
                            &standard,
                            0,
                            1,
                            &allocation,
                            create_resource | create_shared | existing_sysmem |
                                standard_allocation};
    if (create_allocation(&create))
      return 0;
    resource = create.hResource;
    return create.hGlobalShare;
  }

  void unshare(Kmt resource) {
    DestroyAllocation destroy{device, resource};
    destroy_allocation(&destroy);
  }

  // the name a keyed mutex's runtime data holds: the name its shared event is
  // published under
  std::string mutex_name(Kmt global) {
    char name[54] = {};
    OpenKeyedMutex open{global, 0, name, sizeof(name)};
    if (open_mutex(&open))
      return {};
    destroy_mutex(&open.hKeyedMutex);
    return std::string(name, strnlen(name, sizeof(name)));
  }
};

// whether this process publishes a port under `name`: the lookup Mullion opens
// a shared texture's port with
bool published(const std::string &name) {
  mach_port_t port = 0;
  if (!WMTBootstrapLookUp(name.c_str(), &port))
    return false;
  WMTBootstrapKeep(name.c_str(), 0);
  WMTMachPortDeallocate(port);
  return true;
}

// whether `name` stops being published within 5 seconds
bool gone(const std::string &name) {
  for (DWORD start = GetTickCount(); GetTickCount() - start < 5000; Sleep(50))
    if (!published(name))
      return true;
  return false;
}

const UINT side = 16;

UINT texel(UINT i) { return 0x10203040u + i; }

// whether every texel of the side x side texture is texel(its index)
bool holds(ID3D11Device *device, ID3D11DeviceContext *context,
           ID3D11Texture2D *texture) {
  D3D11_TEXTURE2D_DESC desc{side,
                            side,
                            1,
                            1,
                            DXGI_FORMAT_R8G8B8A8_UNORM,
                            {1, 0},
                            D3D11_USAGE_STAGING,
                            0,
                            D3D11_CPU_ACCESS_READ};
  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
    return false;
  context->CopyResource(staging.Get(), texture);
  D3D11_MAPPED_SUBRESOURCE map;
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
    return false;
  bool same = true;
  for (UINT y = 0; y < side; y++)
    for (UINT x = 0; x < side; x++)
      same &= ((UINT *)((char *)map.pData + y * map.RowPitch))[x] ==
              texel(y * side + x);
  context->Unmap(staging.Get(), 0);
  return same;
}

} // namespace

int main() {
  Calls kmt;
  if (!expect(kmt.load(), "gdi32 has no D3DKMT device for shared resources"))
    return verdict();
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                          nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                          &context));
  ComPtr<ID3D11Device1> device1;
  CHECK(device.As(&device1));
  std::vector<UINT> texels(side * side);
  for (UINT i = 0; i < side * side; i++)
    texels[i] = texel(i);
  D3D11_SUBRESOURCE_DATA initial{texels.data(), side * 4};

  step("a legacy handle is a D3DKMT global handle whose record is DXMT's");
  D3D11_TEXTURE2D_DESC desc{side,
                            side,
                            1,
                            1,
                            DXGI_FORMAT_R8G8B8A8_UNORM,
                            {1, 0},
                            D3D11_USAGE_DEFAULT,
                            D3D11_BIND_SHADER_RESOURCE,
                            0,
                            D3D11_RESOURCE_MISC_SHARED};
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<IDXGIResource> resource;
  HANDLE handle = nullptr;
  CHECK(device->CreateTexture2D(&desc, &initial, &texture));
  CHECK(texture.As(&resource));
  CHECK(resource->GetSharedHandle(&handle));
  expect((uintptr_t(handle) & 0xc0000000) != 0,
         "the legacy handle %p is no D3DKMT global handle", handle);
  SharedResourceData data{};
  UINT size = kmt.record(handle, data);
  expect(size == sizeof(data),
         "the legacy handle's resource has %u bytes of runtime data, want %zu",
         size, sizeof(data));
  expect(!strncmp(data.mach_port_name, "DXMT_shared_v2_", 15) &&
             strnlen(data.mach_port_name, 54) == 48,
         "the record names the port %.54s", data.mach_port_name);
  expect(data.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D &&
             data.desc.desc2d.Width == side &&
             data.desc.desc2d.Height == side &&
             data.desc.desc2d.Format == desc.Format &&
             data.desc.desc2d.MiscFlags == desc.MiscFlags,
         "the record describes dimension %u, %ux%u of format %u, flags %#x",
         data.dimension, data.desc.desc2d.Width, data.desc.desc2d.Height,
         data.desc.desc2d.Format, data.desc.desc2d.MiscFlags);
  expect(!data.mutex_handle,
         "the record of a texture without a keyed mutex names mutex %#x",
         data.mutex_handle);

  step("a keyed texture's record names its keyed mutex");
  {
    auto keyed = desc;
    keyed.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> keyed_texture;
    ComPtr<IDXGIResource> keyed_resource;
    HANDLE keyed_handle;
    SharedResourceData keyed_data{};
    CHECK(device->CreateTexture2D(&keyed, nullptr, &keyed_texture));
    CHECK(keyed_texture.As(&keyed_resource));
    CHECK(keyed_resource->GetSharedHandle(&keyed_handle));
    expect(kmt.record(keyed_handle, keyed_data) == sizeof(keyed_data) &&
               (keyed_data.mutex_handle & 0xc0000000),
           "the keyed texture's record names mutex %#x",
           keyed_data.mutex_handle);
  }

  step("an NT handle is a DxgkSharedResource whose record is DXMT's");
  {
    auto nt = desc;
    nt.MiscFlags =
        D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> nt_texture;
    ComPtr<IDXGIResource1> nt_resource;
    HANDLE nt_handle = nullptr;
    CHECK(device->CreateTexture2D(&nt, &initial, &nt_texture));
    CHECK(nt_texture.As(&nt_resource));
    CHECK(nt_resource->CreateSharedHandle(
        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr, &nt_handle));
    std::wstring type = kmt.type(nt_handle);
    expect(type == L"DxgkSharedResource", "the NT handle's object is a %ls",
           type.c_str());
    SharedResourceData nt_data{};
    size = kmt.record_nt(nt_handle, nt_data);
    expect(size == sizeof(nt_data) &&
               !strncmp(nt_data.mach_port_name, "DXMT_shared_v2_", 15),
           "the NT handle's resource has %u bytes of runtime data naming %.54s",
           size, nt_data.mach_port_name);
    CloseHandle(nt_handle);
  }

  step("a keyed texture opened in this process keeps its port and its mutex's "
       "event published after its creator goes");
  {
    ComPtr<ID3D11Device> other;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                            nullptr, 0, D3D11_SDK_VERSION, &other, nullptr,
                            nullptr));
    auto keyed = desc;
    keyed.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> keyed_texture, opened;
    ComPtr<IDXGIResource> keyed_resource;
    HANDLE keyed_handle;
    SharedResourceData keyed_data{};
    CHECK(device->CreateTexture2D(&keyed, &initial, &keyed_texture));
    CHECK(keyed_texture.As(&keyed_resource));
    CHECK(keyed_resource->GetSharedHandle(&keyed_handle));
    CHECK(other->OpenSharedResource(keyed_handle, IID_PPV_ARGS(&opened)));
    kmt.record(keyed_handle, keyed_data);
    std::string port(keyed_data.mach_port_name,
                     strnlen(keyed_data.mach_port_name, 54));
    std::string event = kmt.mutex_name(keyed_data.mutex_handle);
    expect(!strncmp(event.c_str(), "DXMT_shared_v2_", 15),
           "the keyed mutex's runtime data names %s", event.c_str());
    keyed_resource.Reset();
    keyed_texture.Reset();
    expect(published(port),
           "the opened texture's port %s went with its creator", port.c_str());
    expect(published(event),
           "the opened mutex's event %s went with its creator", event.c_str());
    opened.Reset();
    other.Reset();
    // the creator's texture goes at its context's next Flush
    // (ID3D11DeviceContext::Flush)
    context->Flush();
    // the last object made from them is gone, once the GPU work it was in is,
    // and the names with it
    expect(gone(port), "the port %s outlived every texture of the share",
           port.c_str());
    expect(gone(event), "the event %s outlived every mutex of the share",
           event.c_str());
  }

  step("a record another implementation made opens with its own description");
  // the port of the texture above, with bind flags of the record's own: the
  // description is what the record says
  SharedResourceData foreign = data;
  foreign.desc.desc2d.BindFlags =
      D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  Kmt foreign_resource = 0;
  Kmt global = kmt.share(&foreign, sizeof(foreign), foreign_resource);
  if (expect(global != 0, "D3DKMTCreateAllocation2 made no shared resource")) {
    ComPtr<ID3D11Texture2D> opened;
    HRESULT hr = device->OpenSharedResource(
        reinterpret_cast<HANDLE>(uintptr_t(global)), IID_PPV_ARGS(&opened));
    if (expect(hr == S_OK, "the foreign record did not open: %#lx", hr)) {
      D3D11_TEXTURE2D_DESC got;
      opened->GetDesc(&got);
      expect(got.BindFlags == foreign.desc.desc2d.BindFlags,
             "the opened texture has bind flags %#x, want %#x", got.BindFlags,
             foreign.desc.desc2d.BindFlags);
      expect(holds(device.Get(), context.Get(), opened.Get()),
             "the opened texture does not hold the port's texels");
    }
    kmt.unshare(foreign_resource);
  }

  step("a resource whose runtime data is no texture's record does not open");
  {
    char other[64] = "not a record";
    Kmt other_resource = 0;
    Kmt other_global = kmt.share(other, sizeof(other), other_resource);
    if (expect(other_global != 0,
               "D3DKMTCreateAllocation2 made no shared resource")) {
      ComPtr<ID3D11Texture2D> opened;
      HRESULT hr = device->OpenSharedResource(
          reinterpret_cast<HANDLE>(uintptr_t(other_global)),
          IID_PPV_ARGS(&opened));
      expect(hr == E_INVALIDARG && !opened, "a 64-byte record opened: %#lx",
             hr);
      kmt.unshare(other_resource);
    }
  }
  return verdict();
}
