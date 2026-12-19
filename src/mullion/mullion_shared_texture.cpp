#include "mullion_shared_texture.hpp"
#include "log/log.hpp"
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace mullion {

bool
ChromaPortName(const char (&name)[54], char (&out)[54]) {
  // DXMT_shared_v2_<16 hex digits broker>_<16 hex digits id>
  constexpr size_t prefix = sizeof("DXMT_shared_v2_") - 1, id = prefix + 17, length = id + 16;
  if (strnlen(name, sizeof(name)) != length || strncmp(name, "DXMT_shared_v2_", prefix))
    return false;
  memcpy(out, name, sizeof(out));
  char digit = out[id];
  int value = digit >= '0' && digit <= '9' ? digit - '0' : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
  if (value < 0 || value >= 8)
    return false;
  out[id] = "0123456789abcdef"[value | 8];
  return true;
}

#ifdef _WIN32

static std::mutex registry_mutex;
// the shares of this process, by their whole record: a record of another implementation may give a port this process
// holds a description of its own
static std::unordered_map<std::string, TextureShare *> registry;

static std::string
record_key(const SharedResourceData &data) {
  return std::string(reinterpret_cast<const char *>(&data), sizeof(data));
}

void
TextureShare::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
}

// open takes its reference under the same lock, so a count that reaches 0 under it is final
void
TextureShare::decRef() {
  std::lock_guard lock(registry_mutex);
  if (refcount_.fetch_sub(1u, std::memory_order_acq_rel) != 1u)
    return;
  if (auto found = registry.find(key_); found != registry.end() && found->second == this)
    registry.erase(found);
  if (local_) {
    D3DKMT_DESTROYALLOCATION destroy = {};
    destroy.hDevice = Kmt()->device;
    destroy.hResource = local_;
    Kmt()->destroy_allocation(&destroy);
  }
  delete this;
}

HRESULT
TextureShare::create(const SharedResourceData &data, bool nt, Rc<TextureShare> &share) {
  auto kmt = Kmt();
  if (!kmt)
    return E_FAIL;
  // D3DKMT keeps no memory of a texture's: the allocation is a standard one of an existing heap, as DXMT's is, whose
  // system memory is never read
  D3DKMT_CREATESTANDARDALLOCATION standard = {};
  standard.Type = D3DKMT_STANDARDALLOCATIONTYPE_EXISTINGHEAP;
  D3DDDI_ALLOCATIONINFO system_memory = {};
  D3DDDI_ALLOCATIONINFO allocation = {};
  allocation.pSystemMem = &system_memory;
  D3DKMT_CREATEALLOCATION create = {};
  create.hDevice = kmt->device;
  create.pPrivateRuntimeData = &data;
  create.PrivateRuntimeDataSize = sizeof(data);
  create.pStandardAllocation = &standard;
  create.NumAllocations = 1;
  create.pAllocationInfo = &allocation;
  create.Flags.StandardAllocation = 1;
  create.Flags.ExistingSysMem = 1;
  create.Flags.CreateResource = 1;
  create.Flags.CreateShared = 1;
  create.Flags.NtSecuritySharing = nt;
  if (NTSTATUS status = kmt->create_allocation(&create)) {
    ERR("TextureShare: failed to make the shared resource: ", status);
    return E_FAIL;
  }
  auto made = new TextureShare();
  made->data_ = data;
  made->local_ = create.hResource;
  made->global_ = create.hGlobalShare;
  std::lock_guard lock(registry_mutex);
  made->key_ = record_key(data);
  registry[made->key_] = made;
  share = made;
  return S_OK;
}

HRESULT
TextureShare::open(HANDLE handle, bool nt, Rc<TextureShare> &share) {
  auto kmt = Kmt();
  if (!kmt)
    return E_INVALIDARG;
  // "a handle of the wrong kind is refused" (tests/d3d11/d3d11_shared_resource.cpp): a legacy handle is a global one
  if (nt == IsKmtGlobalHandle(handle)) {
    WARN("TextureShare: the handle is of the other kind");
    return E_INVALIDARG;
  }
  D3DKMT_HANDLE global = nt ? 0 : D3DKMT_HANDLE(uintptr_t(handle));
  SharedResourceData data = {};
  NTSTATUS status;
  UINT size;
  // the query gives the size of the runtime data alone; opening the resource gives the data
  if (nt) {
    D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query = {};
    query.hDevice = kmt->device;
    query.hNtHandle = handle;
    status = kmt->query_resource_nt(&query);
    size = query.PrivateRuntimeDataSize;
  } else {
    D3DKMT_QUERYRESOURCEINFO query = {};
    query.hDevice = kmt->device;
    query.hGlobalShare = global;
    status = kmt->query_resource(&query);
    size = query.PrivateRuntimeDataSize;
  }
  // "released sharing chain retained its handle": no resource of the share is left anywhere
  if (status) {
    WARN("TextureShare: the handle names no shared resource: ", status);
    return E_INVALIDARG;
  }
  if (size != sizeof(data)) {
    WARN("TextureShare: the shared resource is no texture's: ", size, " bytes of runtime data");
    return E_INVALIDARG;
  }

  D3DDDI_OPENALLOCATIONINFO2 allocation = {};
  D3DKMT_HANDLE local = 0;
  if (nt) {
    char unused;
    D3DKMT_OPENRESOURCEFROMNTHANDLE open = {};
    open.hDevice = kmt->device;
    open.hNtHandle = handle;
    open.NumAllocations = 1;
    open.pOpenAllocationInfo2 = &allocation;
    open.pPrivateRuntimeData = &data;
    open.PrivateRuntimeDataSize = sizeof(data);
    open.pTotalPrivateDriverDataBuffer = &unused;
    status = kmt->open_resource_nt(&open);
    local = open.hResource;
    // the keyed mutex is the one the record names, as DXMT opens it: one a handle bundles is not the share's
    if (!status && open.hKeyedMutex) {
      D3DKMT_DESTROYKEYEDMUTEX destroy = {open.hKeyedMutex};
      kmt->destroy_mutex(&destroy);
    }
    if (!status && open.hSyncObject) {
      D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy = {open.hSyncObject};
      kmt->destroy_sync(&destroy);
    }
  } else {
    D3DKMT_OPENRESOURCE open = {};
    open.hDevice = kmt->device;
    open.hGlobalShare = global;
    open.NumAllocations = 1;
    open.pOpenAllocationInfo2 = &allocation;
    open.pPrivateRuntimeData = &data;
    open.PrivateRuntimeDataSize = sizeof(data);
    status = kmt->open_resource(&open);
    local = open.hResource;
  }
  if (status) {
    WARN("TextureShare: failed to open the shared resource: ", status);
    return E_INVALIDARG;
  }
  data.mach_port_name[sizeof(data.mach_port_name) - 1] = 0;

  std::lock_guard lock(registry_mutex);
  // a share this process already holds keeps its entry, and the resource just opened goes
  std::string key = record_key(data);
  if (auto found = registry.find(key); found != registry.end()) {
    D3DKMT_DESTROYALLOCATION destroy = {};
    destroy.hDevice = kmt->device;
    destroy.hResource = local;
    kmt->destroy_allocation(&destroy);
    share = found->second;
    return S_OK;
  }
  auto opened = new TextureShare();
  opened->data_ = data;
  opened->local_ = local;
  opened->global_ = global;
  opened->key_ = std::move(key);
  registry[opened->key_] = opened;
  share = opened;
  return S_OK;
}

// a security descriptor whose only entry lets everyone read: a share published without
// DXGI_SHARED_RESOURCE_WRITE is then opened by name for reading and refused for writing ("returns E_ACCESSDENIED if
// permissions to access the resource are invalid", IDXGIResource1::OpenSharedResourceByName)
struct ReadOnlyDescriptor {
  SECURITY_DESCRIPTOR descriptor;
  alignas(DWORD) BYTE acl[sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE];
  alignas(DWORD) BYTE everyone[SECURITY_MAX_SID_SIZE];

  bool
  make() {
    DWORD sid_size = sizeof(everyone);
    auto acl_ = reinterpret_cast<ACL *>(acl);
    return CreateWellKnownSid(WinWorldSid, nullptr, everyone, &sid_size) &&
           InitializeAcl(acl_, sizeof(acl), ACL_REVISION) &&
           AddAccessAllowedAce(acl_, ACL_REVISION, GENERIC_READ | SYNCHRONIZE, everyone) &&
           InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
           SetSecurityDescriptorDacl(&descriptor, TRUE, acl_, FALSE);
  }
};

HRESULT
TextureShare::createSharedHandle(
    const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle
) {
  auto kmt = Kmt();
  if (!kmt || !local_)
    return E_INVALIDARG;
  // "The name is limited to MAX_PATH characters." (Microsoft Learn, ID3D11Fence::CreateSharedHandle)
  if (name && wcslen(name) > MAX_PATH)
    return DXGI_ERROR_INVALID_CALL;
  OBJECT_ATTRIBUTES object = {};
  object.Length = sizeof(object);
  if (attributes) {
    object.SecurityDescriptor = attributes->lpSecurityDescriptor;
    if (attributes->bInheritHandle)
      object.Attributes |= OBJ_INHERIT;
  }
  ReadOnlyDescriptor read_only;
  if (name && !object.SecurityDescriptor && !(access & (DXGI_SHARED_RESOURCE_WRITE | GENERIC_WRITE | GENERIC_ALL)) &&
      read_only.make())
    object.SecurityDescriptor = &read_only.descriptor;
  WCHAR buffer[MAX_PATH + 64];
  UNICODE_STRING string;
  if (name) {
    KmtSessionName(name, buffer, string);
    object.ObjectName = &string;
    object.Attributes |= OBJ_CASE_INSENSITIVE;
  }
  NTSTATUS status = kmt->share(1, &local_, &object, access, handle);
  // "Creation fails if the name is already used" with DXGI_ERROR_NAME_ALREADY_EXISTS (Microsoft Learn,
  // IDXGIResource1::CreateSharedHandle)
  if (status == NTSTATUS(0xc0000035) /* STATUS_OBJECT_NAME_COLLISION */ ||
      status == NTSTATUS(0xc0000024) /* STATUS_OBJECT_TYPE_MISMATCH */) {
    *handle = nullptr;
    return DXGI_ERROR_NAME_ALREADY_EXISTS;
  }
  if (status) {
    ERR("TextureShare: failed to make a shared handle: ", status);
    *handle = nullptr;
    return E_FAIL;
  }
  return S_OK;
}

HRESULT
OpenSharedResourceHandleByName(const WCHAR *name, DWORD access, HANDLE *handle) {
  auto kmt = Kmt();
  if (!kmt || !name)
    return E_INVALIDARG;
  WCHAR buffer[MAX_PATH + 64];
  UNICODE_STRING string;
  KmtSessionName(name, buffer, string);
  OBJECT_ATTRIBUTES object = {};
  object.Length = sizeof(object);
  object.ObjectName = &string;
  object.Attributes = OBJ_CASE_INSENSITIVE;
  D3DKMT_OPENNTHANDLEFROMNAME open = {};
  open.dwDesiredAccess = access;
  open.pObjAttrib = &object;
  NTSTATUS status = kmt->open_name(&open);
  if (status == NTSTATUS(0xc0000022) /* STATUS_ACCESS_DENIED */)
    return E_ACCESSDENIED;
  if (status) {
    WARN("OpenSharedResourceHandleByName: no shared resource has the name: ", status);
    return E_INVALIDARG;
  }
  *handle = open.hNtHandle;
  return S_OK;
}

#else

void
TextureShare::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
}

void
TextureShare::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
    delete this;
}

HRESULT
TextureShare::create(const SharedResourceData &, bool, Rc<TextureShare> &) {
  return E_FAIL;
}

HRESULT
TextureShare::open(HANDLE, bool, Rc<TextureShare> &) {
  return E_INVALIDARG;
}

HRESULT
TextureShare::createSharedHandle(const SECURITY_ATTRIBUTES *, DWORD, const WCHAR *, HANDLE *) {
  return E_INVALIDARG;
}

HRESULT
OpenSharedResourceHandleByName(const WCHAR *, DWORD, HANDLE *) {
  return E_INVALIDARG;
}

#endif

} // namespace mullion
