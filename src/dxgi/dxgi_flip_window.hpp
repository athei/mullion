#pragma once

#include "com/com_guid.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "dxgi_interfaces.h"
#include "thread.hpp"
#include <chrono>
#include <mutex>
#include <unordered_map>

namespace mullion {

// the HWND reservation must outlive the factory call and cover both frontends (CreateSwapChainForHwnd, Remarks).
class FlipWindow final : public ComObjectWithInitialRef<IMTLWindowReservation> {
  inline static mullion::mutex mutex_;
  inline static mullion::condition_variable freed_;
  inline static std::unordered_map<HWND, FlipWindow *> windows_;
  HWND window_;
  bool released_ = false;
  IMTLDXGISwapChain *swapchain_ = nullptr;

  // nextDrawable, which a held present may wait in, gives up after a second
  static constexpr std::chrono::seconds kReleasedWait{3};
  // a queue that waits this long for a fence may wait for the thread that asks for the window (as in PresentFrame). not
  // at once: the queues of ResizeBuffers1 wait for each other, and another thread may be about to signal
  static constexpr std::chrono::milliseconds kFenceWait{50};
  static constexpr std::chrono::milliseconds kPoll{4};

  FlipWindow(HWND window) : window_(window) {}

public:
  ~FlipWindow() override {
    std::lock_guard lock(mutex_);
    if (auto found = windows_.find(window_); found != windows_.end() && found->second == this) {
      windows_.erase(found);
      freed_.notify_all();
    }
  }

  void STDMETHODCALLTYPE
  Released(IMTLDXGISwapChain *swapchain) final {
    std::lock_guard lock(mutex_);
    // a swap chain that is being destroyed stays so: DXMT's Alt+Enter list may still take and drop a reference
    if (!released_ || swapchain_)
      swapchain_ = swapchain;
    released_ = true;
  }

  // the window for a new swap chain, null where another has it. a chain the application has released may still be kept
  // by a present its queue has not run yet (Wine's test_swapchain_present_count replaces a chain so, on Windows): the
  // window is free after that present, whatever else the queue has to do
  static Com<FlipWindow>
  Take(HWND window) {
    auto taken = Com<FlipWindow>::transfer(new FlipWindow(window));
    std::unique_lock<mullion::mutex> lock(mutex_);
    const auto began = std::chrono::steady_clock::now();
    auto runs = began;
    for (;;) {
      auto [owner, free] = windows_.try_emplace(window, taken.ptr());
      if (free)
        return taken;
      auto &reservation = *owner->second;
      const auto now = std::chrono::steady_clock::now();
      if (!reservation.released_ || now - began >= kReleasedWait)
        return nullptr;
      if (!reservation.swapchain_ || !reservation.swapchain_->HoldsWork())
        runs = now;
      else if (now - runs >= kFenceWait)
        return nullptr;
      freed_.wait_for(lock, kPoll);
    }
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **object) final {
    InitReturnPtr(object);
    if (!object)
      return E_POINTER;
    if (riid != __uuidof(IUnknown) && riid != __uuidof(IMTLWindowReservation))
      return E_NOINTERFACE;
    *object = ref(this);
    return S_OK;
  }
};

} // namespace mullion
