#pragma once
// A shared texture, as Direct3D 11 and Direct3D 12 make and open one: Wine's D3DKMT resource, whose private runtime
// data is DXMT's SharedResourceData, so a texture DXMT or mtld3d shares opens here and one shared here opens there.
// The texture travels as the mach port of its Metal allocation, published under a DXMT name (WMTSharedPortPublish); a
// planar texture publishes its chroma plane too (ChromaPortName). A legacy handle is the resource's D3DKMT global
// handle; an NT handle is D3DKMT's own (D3DKMTShareObjects).
#include "mullion_kmt.hpp"
#include "rc/util_rc_ptr.hpp"
#include "d3d11_3.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>

namespace mullion {

// DXMT's SharedResourceData (src/d3d11/d3d11_texture_device.cpp there), which every implementation reads and writes:
// the published port name, the description the texture was made with and the D3DKMT global handle of its keyed
// mutex, 0 when it has none
struct SharedResourceData {
  char mach_port_name[54];
  D3D11_RESOURCE_DIMENSION dimension;
  union {
    D3D11_TEXTURE1D_DESC desc1d;
    D3D11_TEXTURE2D_DESC1 desc2d;
    D3D11_TEXTURE3D_DESC1 desc3d;
  } desc;
  D3DKMT_HANDLE mutex_handle;
};
static_assert(sizeof(SharedResourceData) == 112, "DXMT and mtld3d refuse a record of another size");

// the name the chroma plane of a planar texture published as `name` is published under: the same broker's, with the
// top bit of the id set, which no id the broker counts up to has
bool ChromaPortName(const char (&name)[54], char (&out)[54]);

// one shared texture in this process: its D3DKMT resource, which this process holds while a texture of the share
// lives here, so a handle of the share opens in this process while one does. one share has one entry however its
// handles arrive
class TextureShare {
public:
  void incRef();
  void decRef();

  // the share of a texture this process made: D3DKMT's resource, made with `data`, with an NT handle's security when
  // `nt` (D3D11_RESOURCE_MISC_SHARED_NTHANDLE) and a legacy handle otherwise
  static HRESULT create(const SharedResourceData &data, bool nt, Rc<TextureShare> &share);
  // the share a legacy handle (`nt` false) or an NT handle names, which this process joins
  static HRESULT open(HANDLE handle, bool nt, Rc<TextureShare> &share);

  const SharedResourceData &
  data() const {
    return data_;
  }

  // the legacy handle, which GetSharedHandle gives on every texture of a share that has one
  HANDLE
  legacyHandle() const {
    return reinterpret_cast<HANDLE>(uintptr_t(global_));
  }

  // an NT handle to the share, published under `name` when one is given, inherited as `attributes` asks
  HRESULT createSharedHandle(const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle);

private:
  TextureShare() = default;

  SharedResourceData data_ = {};
  // the registry entry's key, as it was inserted
  std::string key_;
  D3DKMT_HANDLE local_ = 0;
  D3DKMT_HANDLE global_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};
};

// an NT handle to the shared resource published under `name`, opened for `access`
HRESULT OpenSharedResourceHandleByName(const WCHAR *name, DWORD access, HANDLE *handle);

// the file-mapping share Direct3D 12 makes and opens until it makes and opens D3DKMT's: its carrier holds this, and
// its texture's port is registered with launchd under a unique name
struct SharedTextureData {
  char tag[16];
  uint64_t share_id;
  char mapping_name[64];
  WCHAR published_name[MAX_PATH + 1];
  DWORD granted_access;
  char mach_port_name[54];
  char mutex_name[54];
  D3D11_RESOURCE_DIMENSION dimension;
  union {
    D3D11_TEXTURE1D_DESC desc1d;
    D3D11_TEXTURE2D_DESC1 desc2d;
    D3D11_TEXTURE3D_DESC1 desc3d;
  } desc;
};

struct SharedTextureCarrier {
  SharedTextureData data;
};

inline constexpr char shared_texture_tag[16] = "MULLION_texture";

inline void
ShareMappingName(uint64_t id, char (&out)[64]) {
  snprintf(out, 64, "MULLION_shared_texture_%016llx", (unsigned long long)id);
}

inline uint64_t
MakeShareId() {
  std::random_device rd;
  std::mt19937_64 gen(rd());
  std::uniform_int_distribution<uint64_t> dis;
  return dis(gen) & ((uint64_t(1) << 30) - 1);
}

inline void
MakeUniqueSharedName(char (&out)[54]) {
  std::random_device rd;
  std::mt19937_64 gen(rd());
  std::uniform_int_distribution<uint64_t> dis;
  uint64_t r1 = dis(gen);
  uint64_t r2 = dis(gen);
  std::snprintf(
      out, sizeof(out), "MULLION_shared_%016llx%016llx", static_cast<unsigned long long>(r1),
      static_cast<unsigned long long>(r2)
  );
}

} // namespace mullion
