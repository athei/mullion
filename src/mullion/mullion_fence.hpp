/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "Metal.hpp"
#include "thread.hpp"
#include "util_d3dkmt.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mullion {

class Fence {
public:
  void incRef();
  void decRef();

  WMT::SharedEvent
  sharedEvent() const {
    return event_;
  }

  void
  signal(uint64_t value) {
    if (value < last_signaled_)
      reset();
    else if (value == last_signaled_)
      return;
    event_.signalValue(value);
    last_signaled_ = value;
  };

  void
  signal(WMT::CommandBuffer cmdbuf, uint64_t value) {
    if (value < last_signaled_)
      reset();
    else if (value == last_signaled_)
      return;
    cmdbuf.encodeSignalEvent(event_, value);
    last_signaled_ = value;
  }

  void
  wait(uint64_t value, uint64_t timeout = ~0ULL) {
    event_.waitUntilSignaledValue(value, timeout);
  }

  void
  wait(WMT::CommandBuffer cmdbuf, uint64_t value) {
    cmdbuf.encodeWaitForEvent(event_, value);
  }

  void reset();

  Fence(WMT::Device device);

private:
  WMT::Device device_;
  WMT::Reference<WMT::SharedEvent> event_;
  uint64_t last_signaled_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};
};

class EventListener {
public:
  EventListener();
  ~EventListener();

  // `event` is one of Mullion's own, which stays open until the notification has come
  void setEventOnValue(Fence const *fence, HANDLE event, uint64_t value);
  void setEventOnValue(WMT::SharedEvent shared, HANDLE event, uint64_t value);

private:
  obj_handle_t shared_event_listener_;
  mullion::thread event_listener_thread_;
};

#ifdef _WIN32
struct Reached {
  std::atomic<uint64_t> value;

  virtual ~Reached() = default;

  // a signal runs those that wait for its value or less, each once and before it returns. what waited is not asked
  // again when the value is taken back: a queue's Wait is over once the fence has had its value (vkd3d-proton's
  // test_cpu_signal_fence and test_fence_signal_availability have both from Windows)
  void
  Reach(uint64_t reached, bool terminal = false) {
    Reach([=](uint64_t) { return reached; }, terminal);
  }

  // `reach` gives the value, from the one before. it runs under the lock: where others read the value they have it
  // before what waits goes on, and no other value of this object comes in between. a removed device's fence still gives
  // its values to the others
  void
  Reach(const std::function<uint64_t(uint64_t)> &reach, bool terminal = false) {
    decltype(waiting_) done; // ends after the lock: what a waiter kept alive may come back in here as it goes
    std::lock_guard<mullion::mutex> lock(mutex_);
    uint64_t reached = reach(value);
    if (terminal_)
      return;
    terminal_ = terminal;
    value = reached;
    std::erase_if(waiting_, [&](auto &wait) {
      return wait.first <= reached && (wait.second(), done.push_back(std::move(wait)), true);
    });
  }

  void
  Expect(uint64_t expected, std::function<void()> &&reached) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (expected <= value || Has(expected))
      return reached();
    waiting_.emplace_back(expected, std::move(reached));
    Waiting(expected);
  }

  // a flag for a thread to wait on
  std::shared_ptr<std::atomic<bool>>
  Expect(uint64_t expected) {
    auto reached = std::make_shared<std::atomic<bool>>();
    Expect(expected, [reached] {
      *reached = true;
      reached->notify_all();
    });
    return reached;
  }

protected:
  // whether others have already given the fence a value that this object has not had yet
  virtual bool
  Has(uint64_t expected) {
    return false;
  }

  // a value that others can reach too is watched for once something waits for it
  virtual void
  Waiting(uint64_t expected) {}

private:
  mullion::mutex mutex_;
  bool terminal_ = false;
  std::vector<std::pair<uint64_t, std::function<void()>>> waiting_;
};

struct FenceCompletion;

// the shared fences something has waited on. a notification of any of their events raises one event, which makes
// each fence that is still there take its event's value. the event and its wait last as long as the process: a
// notification Metal keeps for a value a fence never gets, or for a fence that is gone, costs no handle or wait, and
// sets nothing else
class Watcher {
public:
  HANDLE reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  static Watcher &
  Get() {
    static Watcher *watcher = new Watcher;
    return *watcher;
  }

  void
  Watch(const FenceCompletion *key, std::weak_ptr<FenceCompletion> completion) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    watched_.emplace(key, std::move(completion));
  }

  void
  Unwatch(const FenceCompletion *key) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    watched_.erase(key);
  }

private:
  mullion::mutex mutex_;
  std::unordered_map<const FenceCompletion *, std::weak_ptr<FenceCompletion>> watched_;

  Watcher() {
    SetThreadpoolWait(CreateThreadpoolWait(Notified, this, nullptr), reached, nullptr);
  }

  static void CALLBACK
  Notified(PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT wait, TP_WAIT_RESULT) {
    static_cast<Watcher *>(context)->Look(wait);
  }

  void Look(PTP_WAIT wait);
};

// a shared fence's value is its event's, which the devices it is shared with signal too. Metal's events only rise, so
// a shared fence is not set back
struct FenceCompletion : Reached, std::enable_shared_from_this<FenceCompletion> {
  WMT::Reference<WMT::SharedEvent> event;
  EventListener *listener;
  // the values Metal notifies the watcher of, of those the event did not have when last asked; under Reached's lock,
  // which Waiting runs under
  std::set<uint64_t> notified;
  bool watched = false;

  ~FenceCompletion() override {
    if (watched)
      Watcher::Get().Unwatch(this);
  }

  // the event's value, once it is past this object's
  void
  Look() {
    Reach([&](uint64_t from) { return std::max(from, event.signaledValue()); });
  }

  // the devices it is shared with, and a fence object it was opened as, raise the event without this completion: a
  // value the event has is reached at once, as Windows does, not when a notification of it comes back
  bool
  Has(uint64_t expected) override {
    return event && expected <= event.signaledValue();
  }

  // one notification for each value something waits for, which raises the watcher's event once the event has it
  void
  Waiting(uint64_t expected) override {
    if (!event)
      return;
    uint64_t signaled = event.signaledValue();
    std::erase_if(notified, [&](uint64_t notifying) { return notifying <= signaled; });
    if (!notified.insert(expected).second)
      return;
    auto &watcher = Watcher::Get();
    if (!std::exchange(watched, true))
      watcher.Watch(this, weak_from_this());
    listener->setEventOnValue(event, watcher.reached, expected);
  }
};

// sharing of fences (ID3D11Fence and ID3D12Fence, CreateSharedHandle): `name` is the registered name of the event's
// mach port, false if one cannot be made
bool shareEvent(WMT::SharedEvent event, char (&name)[54]);
// a new handle to the fence of `event_name`, named `name` among the session's objects when it has a name
HRESULT shareHandle(WMT::SharedEvent event, const char (&event_name)[54], const SECURITY_ATTRIBUTES *attributes,
                    const WCHAR *name, HANDLE *handle);
// the event of a handle shareHandle made, and its registered name; none if the handle shares something else
WMT::Reference<WMT::SharedEvent> openSharedEvent(WMT::Device mtl, HANDLE handle, char (&event_name)[54]);
// a new NT handle to what is shared under `name` among the session's objects
HRESULT openHandleByName(const WCHAR *name, DWORD access, HANDLE *handle);
#endif

}; // namespace mullion
