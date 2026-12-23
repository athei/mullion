#pragma once
#include "d3d11_device.hpp"
#include "mullion_fence.hpp"

namespace mullion {

struct MTLD3D11Fence : public ID3D11Fence {
  WMT::Reference<WMT::SharedEvent> event;
  // a fence made with D3D11_FENCE_FLAG_SHARED carries the bootstrap name of its mach port, so every shared handle
  // made from it can reopen the same fence on another device or in another process
  bool shared = false;
  char mach_port_name[54] = {};
  // a shared fence's, which others may set back; none for a fence that is not shared
  std::shared_ptr<FenceCompletion> completion;

  // whether what waits for `value` must wait for the fence, as its event was past the value before it was set back
  bool
  SetBackFrom(UINT64 value) {
    uint64_t floor = completion ? completion->Floor() : 0;
    return floor && value <= floor;
  }
};

HRESULT
CreateFence(MTLD3D11Device *pDevice, UINT64 InitialValue,
            D3D11_FENCE_FLAG Flags, REFIID riid, void **ppFence);

HRESULT
OpenSharedFence(MTLD3D11Device *pDevice, HANDLE hResource,
                REFIID riid, void **ppFence);

} // namespace mullion
