#include "d3d11_fence.hpp"
#include "d3d11_device_child.hpp"
#include "d3d11_resource.hpp"
#include "util_win32_compat.h"
#include "mullion_fence.hpp"

namespace mullion {

// for the fences that have been set back, and made for the first wait on one: a device's queue has its own
static EventListener &
Listener() {
  static auto *listener = new EventListener;
  return *listener;
}

class MTLD3D11FenceImpl : public MTLD3D11DeviceChild<MTLD3D11Fence> {
public:
  MTLD3D11FenceImpl(MTLD3D11Device *pDevice, WMT::Reference<WMT::SharedEvent> event, bool shared,
                    const char (&name)[54], std::shared_ptr<SharedFenceState> &&state) :
      MTLD3D11DeviceChild<MTLD3D11Fence>(pDevice) {
    this->event = std::move(event);
    this->shared = shared;
    memcpy(this->mach_port_name, name, sizeof(this->mach_port_name));
    if (!state)
      return;
    completion = std::make_shared<FenceCompletion>();
    completion->event = this->event;
    completion->value = state->Value(this->event);
    completion->state = std::move(state);
    completion->listener = Listener;
  };

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    return QueryDeviceChild(this, nullptr, Interfaces<ID3D11Fence>{}, Interfaces<>{}, "D3D11Fence", riid, ppvObject);
  };

  HRESULT STDMETHODCALLTYPE
  CreateSharedHandle(const SECURITY_ATTRIBUTES *pAttributes, DWORD Access,
                     const WCHAR *Name, HANDLE *pHandle) final {
    InitReturnPtr(pHandle);
    // "CreateSharedHandle requires SHARED and GENERIC_ALL; invalid parameters return DXGI_ERROR_INVALID_CALL"
    // (tests/d3d11/d3d11_shared_fence.cpp)
    if (!pHandle || !shared || Access != GENERIC_ALL)
      return DXGI_ERROR_INVALID_CALL;
    return shareHandle(event, completion ? completion->state : nullptr, mach_port_name, pAttributes, Name, pHandle);
  };

  UINT64 STDMETHODCALLTYPE GetCompletedValue() final {
    return completion ? completion->Current() : event.signaledValue();
  };

  HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 Value,
                                                 HANDLE Event) final {
    if (SetBackFrom(Value)) {
      HANDLE own, process = GetCurrentProcess();
      if (!Event)
        completion->Expect(Value)->wait(false);
      else if (!DuplicateHandle(process, Event, process, &own, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return E_INVALIDARG;
      else // the fence is held until then, and the event, which the caller may close, as Metal's notification holds both
        completion->Expect(Value, [event = std::shared_ptr<void>(own, CloseHandle), held = completion] {
          SetEvent(event.get());
        });
      return S_OK;
    }
    // a null event blocks until the value, as ID3D12Fence's does
    if (!Event)
      return event.waitUntilSignaledValue(Value, ~0ull) ? S_OK : E_FAIL;
    // a value the event already has raises the event at once, as Windows does, not when a notification of it comes
    // back from Metal's listener. a value reached after this is notified, as Metal notifies at once of one it has
    if (Value <= event.signaledValue()) {
      SetEvent(Event);
      return S_OK;
    }
    auto shared_event_listener = this->m_parent->GetMullionDevice().queue().GetSharedEventListener();
    MTLSharedEvent_setWin32EventAtValue(event.handle, shared_event_listener, Event, Value, true);
    return S_OK;
  };
};

HRESULT
CreateFence(MTLD3D11Device *pDevice, UINT64 InitialValue, D3D11_FENCE_FLAG Flags, REFIID riid, void **ppFence) {
  InitReturnPtr(ppFence);
  bool shared = !!(Flags & (D3D11_FENCE_FLAG_SHARED | D3D11_FENCE_FLAG_SHARED_CROSS_ADAPTER));
  auto event = pDevice->GetMTLDevice().newSharedEvent();
  if (!event)
    return E_OUTOFMEMORY;
  event.signalValue(InitialValue);
  char mach_port_name[54] = {};
  std::shared_ptr<SharedFenceState> state;
  if (shared && !shareEvent(event, InitialValue, mach_port_name, state))
    return E_FAIL;
  auto fence = Com(new MTLD3D11FenceImpl(pDevice, std::move(event), shared, mach_port_name, std::move(state)));
  if (!ppFence)
    return S_FALSE;
  return fence->QueryInterface(riid, ppFence);
}

HRESULT
OpenSharedFence(MTLD3D11Device *pDevice, HANDLE hResource, REFIID riid, void **ppFence) {
  InitReturnPtr(ppFence);

  char mach_port_name[54];
  std::shared_ptr<SharedFenceState> state;
  auto event = openSharedEvent(pDevice->GetMTLDevice(), hResource, mach_port_name, state);
  if (!event)
    return E_INVALIDARG;
  auto fence = Com(new MTLD3D11FenceImpl(pDevice, std::move(event), true, mach_port_name, std::move(state)));
  if (!ppFence)
    return S_FALSE;
  return fence->QueryInterface(riid, ppFence);
}

} // namespace mullion
