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
#include "util_svector.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <set>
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
    // a callback's captures may reenter the fence when released. destroy them after unlocking.
    small_vector<std::function<void()>, 1> done;
    std::lock_guard<mullion::mutex> lock(mutex_);
    uint64_t reached = reach(value);
    if (terminal_)
      return;
    terminal_ = terminal;
    value = reached;
    std::erase_if(waiting_, [&](auto &wait) {
      return wait.first <= reached && (wait.second(), done.push_back(std::move(wait.second)), true);
    });
  }

  void
  Expect(uint64_t expected, std::function<void()> &&reached) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (Ready(expected))
      reached();
    else
      waiting_.emplace_back(expected, std::move(reached));
  }

  void
  Wait(uint64_t expected) {
    std::unique_lock lock(mutex_);
    if (Ready(expected))
      return;
    // a rewind cannot undo the notification. the caller takes the lock back before either local dies.
    mullion::condition_variable changed;
    bool done = false;
    waiting_.emplace_back(expected, [&] {
      done = true;
      changed.notify_one();
    });
    changed.wait(lock, [&] { return done; });
  }

protected:
  // a shared event can have reached the value independently. arm its notification if it has not.
  virtual bool
  CheckOrWatch(uint64_t) {
    return false;
  }

private:
  bool
  Ready(uint64_t expected) {
    return expected <= value || CheckOrWatch(expected);
  }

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

  using Watches = std::list<std::weak_ptr<FenceCompletion>>;

  Watches::iterator
  Watch(std::weak_ptr<FenceCompletion> completion) {
    std::lock_guard lock(mutex_);
    return watched_.emplace(watched_.end(), std::move(completion));
  }

  void
  Unwatch(Watches::iterator position) {
    std::lock_guard lock(mutex_);
    watched_.erase(position);
  }

private:
  mullion::mutex mutex_;
  Watches watched_;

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
  // which CheckOrWatch runs under
  std::set<uint64_t> notified;
  std::optional<Watcher::Watches::iterator> watch;

  ~FenceCompletion() override {
    if (watch)
      Watcher::Get().Unwatch(*watch);
  }

  // the event's value, once it is past this object's
  void
  Look() {
    Reach([&](uint64_t from) { return std::max(from, event.signaledValue()); });
  }

  bool
  CheckOrWatch(uint64_t expected) override {
    auto signaled = event.signaledValue();
    if (expected <= signaled)
      return true;
    std::erase_if(notified, [&](uint64_t notifying) { return notifying <= signaled; });
    if (!notified.insert(expected).second)
      return false;
    auto &watcher = Watcher::Get();
    if (!watch)
      watch = watcher.Watch(weak_from_this());
    listener->setEventOnValue(event, watcher.reached, expected);
    return false;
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
