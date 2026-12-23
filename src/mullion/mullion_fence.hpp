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
#include <concepts>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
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
// what a shared fence's event cannot say: Metal's events only rise, and a fence can be set back. it is in a section
// named after the event's port, so every object of the fence has it, D3D11's and D3D12's, in any process. an event past
// `floor` has the fence's value; one at `floor`, where it was when the fence was last set back, leaves it to `value`.
// a fence never set back has floor 0, and costs no more than reading that
class SharedFenceState {
public:
  // null if the section or the watcher's event cannot be had: the fence then has its event's value, as if never set back.
  // Make starts a new one at `initial`; null with `taken` set: a section of this name is still open
  static std::shared_ptr<SharedFenceState> Make(const char (&name)[54], uint64_t initial, bool &taken);
  static std::shared_ptr<SharedFenceState> Open(const char (&name)[54]);
  ~SharedFenceState();

  uint64_t
  Floor() const {
    return data_->floor.load(std::memory_order_acquire);
  }

  uint64_t
  Value(WMT::SharedEvent event) const {
    uint64_t floor = Floor(), signaled = event.signaledValue();
    return !floor || signaled > floor ? signaled : data_->value.load(std::memory_order_acquire);
  }

  // whether this gave the fence the value; if not, no value has been above it and it goes to the event as it is
  bool Signal(WMT::SharedEvent event, uint64_t value);
  // whether the GPU can signal the value. if not, the CPU does, and says so with Landed: a value lower than one before,
  // what is given while such a one is on its way, so that it does not pass it, and all once the fence has been set back
  bool SignalsOnGPU(uint64_t value);

  void
  Landed() {
    data_->lowered--;
  }

  // has this module's watcher look at its fences each time a value is given that the event does not get
  void Watch();

private:
  struct Data {
    std::atomic<uint64_t> floor;
    std::atomic<uint64_t> value;
    std::atomic<uint64_t> issued;  // the highest value given, on its way to the event or there
    std::atomic<uint64_t> lowered; // the values on their way from D3D11 contexts that the CPU gives
    std::atomic<uint64_t> watchers[500];
  };
  static_assert(std::atomic<uint64_t>::is_always_lock_free && sizeof(Data) <= 4096);

  SharedFenceState(HANDLE section, Data *data, const char *name);
  static std::shared_ptr<SharedFenceState> Map(HANDLE section, const char *name);
  bool Lock();
  uint64_t Raise(uint64_t value);

  HANDLE section_;
  Data *data_;
  std::string name_;
  std::once_flag mutex_once_;
  HANDLE mutex_ = nullptr;
};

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
  template <std::invocable<uint64_t> F>
  void
  Reach(F &&reach, bool terminal = false) {
    // a callback's captures may reenter the fence when released. destroy them after unlocking.
    small_vector<std::function<void()>, 1> done;
    std::lock_guard<mullion::mutex> lock(mutex_);
    uint64_t reached = reach(value);
    if (terminal_)
      return;
    terminal_ = terminal;
    value = reached;
    // a floor that has moved since is a value the fence had meanwhile
    uint64_t floor = Floor();
    std::erase_if(waiting_, [&](auto &wait) {
      return (wait.expected <= reached || (floor != wait.floor && wait.expected <= floor)) &&
             (wait.reached(), done.push_back(std::move(wait.reached)), true);
    });
  }

  void
  Expect(uint64_t expected, std::function<void()> &&reached) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    uint64_t floor = Floor();
    if (Ready(expected))
      reached();
    else
      waiting_.push_back({expected, floor, std::move(reached)});
  }

  void
  Wait(uint64_t expected) {
    std::unique_lock lock(mutex_);
    uint64_t floor = Floor();
    if (Ready(expected))
      return;
    // a rewind cannot undo the notification. the caller takes the lock back before either local dies.
    mullion::condition_variable changed;
    bool done = false;
    waiting_.push_back({expected, floor, [&] {
      done = true;
      changed.notify_one();
    }});
    changed.wait(lock, [&] { return done; });
  }

  // the value this object has given or seen, or the fence's where others may have set it back since
  virtual uint64_t
  Known() {
    return value;
  }

  // the event's value when the fence was last set back (SharedFenceState)
  virtual uint64_t
  Floor() {
    return 0;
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
    return terminal_ || expected <= Known() || CheckOrWatch(expected);
  }

  mullion::mutex mutex_;
  bool terminal_ = false;
  struct Waiter {
    uint64_t expected;
    uint64_t floor; // when it began
    std::function<void()> reached;
  };
  std::vector<Waiter> waiting_;
};

struct FenceCompletion;

// the shared fences something has waited on. a notification of any of their events raises one event, which makes
// each fence that is still there take its event's value. the event and its wait last as long as the process: a
// notification Metal keeps for a value a fence never gets, or for a fence that is gone, costs no handle or wait, and
// sets nothing else
class Watcher {
public:
  HANDLE reached = nullptr;
  // names `reached` for the other processes a shared fence is set back in; 0 if it could not be named
  uint64_t id = 0;

  static Watcher &
  Get() {
    static Watcher *watcher = new Watcher;
    return *watcher;
  }

  static std::string
  Name(uint64_t id) {
    return "MULLION_watcher_" + std::to_string(id);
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
    id = uint64_t(GetCurrentProcessId()) << 32 | uint32_t(reinterpret_cast<uintptr_t>(this) >> 4);
    reached = CreateEventA(nullptr, FALSE, FALSE, Name(id).c_str());
    if (!reached || GetLastError() == ERROR_ALREADY_EXISTS) {
      if (reached)
        CloseHandle(reached);
      reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      id = 0;
    }
    SetThreadpoolWait(CreateThreadpoolWait(Notified, this, nullptr), reached, nullptr);
  }

  static void CALLBACK
  Notified(PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT wait, TP_WAIT_RESULT) {
    static_cast<Watcher *>(context)->Look(wait);
  }

  void Look(PTP_WAIT wait);
};

// a shared fence's value is its event's, which the devices it is shared with signal too, and its state's once it has
// been set back
struct FenceCompletion : Reached, std::enable_shared_from_this<FenceCompletion> {
  WMT::Reference<WMT::SharedEvent> event;
  std::shared_ptr<SharedFenceState> state;
  std::function<EventListener &()> listener;
  // the values Metal notifies the watcher of, of those the event did not have when last asked; under Reached's lock,
  // which CheckOrWatch runs under
  std::set<uint64_t> notified;
  std::optional<Watcher::Watches::iterator> watch;

  ~FenceCompletion() override {
    if (watch)
      Watcher::Get().Unwatch(*watch);
  }

  uint64_t
  Current() {
    return state ? state->Value(event) : event.signaledValue();
  }

  uint64_t
  Known() override {
    return Floor() ? Current() : value.load();
  }

  uint64_t
  Floor() override {
    return state ? state->Floor() : 0;
  }

  // `set_back` runs before the value falls, with the value it falls from
  void
  Signaled(uint64_t signaled, const std::function<void(uint64_t)> &set_back = {}) {
    Reach([&](uint64_t from) {
      if (!state || !state->Signal(event, signaled)) {
        event.signalValue(signaled);
        return std::max(from, signaled);
      }
      if (set_back && signaled < from)
        set_back(from);
      return signaled;
    });
  }

  // the fence's value, once it is past this object's or may have been set back
  void
  Look() {
    Reach([&](uint64_t from) { return Floor() ? Current() : std::max(from, event.signaledValue()); });
  }

  bool
  CheckOrWatch(uint64_t expected) override {
    if (expected <= Current())
      return true;
    auto &watcher = Watcher::Get();
    if (!watch)
      watch = watcher.Watch(weak_from_this());
    // the event tells of values past the floor, and the watcher is told of the others. it looks once more now: the
    // value may have come before it was told
    if (uint64_t floor = Floor(); floor && expected <= floor) {
      state->Watch();
      SetEvent(watcher.reached);
      if (floor == UINT64_MAX)
        return false;
      expected = floor + 1;
    }
    auto signaled = event.signaledValue();
    std::erase_if(notified, [&](uint64_t notifying) { return notifying <= signaled; });
    if (!notified.insert(expected).second)
      return false;
    listener().setEventOnValue(event, watcher.reached, expected);
    return false;
  }
};

// sharing of fences (ID3D11Fence and ID3D12Fence, CreateSharedHandle): `name` is the registered name of the event's
// mach port, false if one cannot be made, and `state` what its objects know of it beyond the event, which has `value`
bool shareEvent(WMT::SharedEvent event, uint64_t value, char (&name)[54], std::shared_ptr<SharedFenceState> &state);
// a new handle to the fence of `event_name`, named `name` among the session's objects when it has a name
HRESULT shareHandle(WMT::SharedEvent event, const std::shared_ptr<SharedFenceState> &state,
                    const char (&event_name)[54], const SECURITY_ATTRIBUTES *attributes, const WCHAR *name,
                    HANDLE *handle);
// the event of a handle shareHandle made, its registered name and state; none if the handle shares something else
WMT::Reference<WMT::SharedEvent> openSharedEvent(WMT::Device mtl, HANDLE handle, char (&event_name)[54],
                                                 std::shared_ptr<SharedFenceState> &state);
// a new NT handle to what is shared under `name` among the session's objects
HRESULT openHandleByName(const WCHAR *name, DWORD access, HANDLE *handle);
#endif

}; // namespace mullion
