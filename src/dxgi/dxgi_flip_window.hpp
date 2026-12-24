#pragma once

#include "com/com_guid.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "dxgi_interfaces.h"
#include "thread.hpp"
#include <mutex>
#include <unordered_set>

namespace mullion {

// the HWND reservation must outlive the factory call and cover both frontends (CreateSwapChainForHwnd, Remarks).
class FlipWindow final : public ComObjectWithInitialRef<IUnknown> {
  inline static mullion::mutex mutex_;
  inline static std::unordered_set<HWND> windows_;
  HWND window_;
  bool acquired_;

public:
  FlipWindow(HWND window) : window_(window) {
    std::lock_guard lock(mutex_);
    acquired_ = windows_.insert(window).second;
  }

  ~FlipWindow() override {
    if (acquired_) {
      std::lock_guard lock(mutex_);
      windows_.erase(window_);
    }
  }

  bool acquired() const { return acquired_; }

  // the window for a swap chain that `maker` makes, null where another has it. a chain the application has released
  // may still be kept by a present its queue has not run yet (Wine's test_swapchain_present_count replaces a chain
  // so, on Windows): the window is asked for again after those
  static Com<FlipWindow>
  Take(HWND window, IMTLSwapChainFactory *maker) {
    auto taken = Com<FlipWindow>::transfer(new FlipWindow(window));
    if (!taken->acquired()) {
      maker->ReleasedSwapChains();
      taken = Com<FlipWindow>::transfer(new FlipWindow(window));
    }
    return taken->acquired() ? taken : nullptr;
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **object) final {
    InitReturnPtr(object);
    if (!object)
      return E_POINTER;
    if (riid != __uuidof(IUnknown))
      return E_NOINTERFACE;
    *object = ref(this);
    return S_OK;
  }
};

} // namespace mullion
