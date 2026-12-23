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

#include "mullion_fence.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <vector>

namespace mullion {

void
Fence::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
Fence::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Fence::Fence(WMT::Device device) : device_(device) {
  reset();
}

void
Fence::reset() {
  this->event_ = device_.newSharedEvent();
}

EventListener::EventListener() :
    shared_event_listener_(SharedEventListener_create()),
    event_listener_thread_([this]() { SharedEventListener_start(this->shared_event_listener_); }) {};

EventListener::~EventListener() {
  SharedEventListener_destroy(shared_event_listener_);
  event_listener_thread_.join();
}

void
EventListener::setEventOnValue(Fence const *fence, HANDLE event, uint64_t value) {
  setEventOnValue(fence->sharedEvent(), event, value);
}

void
EventListener::setEventOnValue(WMT::SharedEvent shared, HANDLE event, uint64_t value) {
  MTLSharedEvent_setWin32EventAtValue(shared.handle, shared_event_listener_, event, value, false);
}

#ifdef _WIN32

// a program may unload the DLL while something of it still runs or is set by others: from the first such use on, the
// module stays
static bool
pinned() {
  static const bool pin = [] {
    HMODULE module;
    return GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&pinned),
        &module
    );
  }();
  return pin;
}

// a fence works without its state, but for being set back: said once, as a program may make many
static void
warnNoState(const char *what) {
  static std::atomic<bool> warned;
  DWORD error = GetLastError();
  if (!warned.exchange(true))
    WARN("a shared fence cannot be set back: ", what, " failed, error ", error);
}

SharedFenceState::SharedFenceState(HANDLE section, Data *data, const char *name) :
    section_(section),
    data_(data),
    name_(name) {}

SharedFenceState::~SharedFenceState() {
  UnmapViewOfFile(data_);
  CloseHandle(section_);
  if (mutex_)
    CloseHandle(mutex_);
}

std::shared_ptr<SharedFenceState>
SharedFenceState::Map(HANDLE section, const char *name) {
  auto data = section ? static_cast<Data *>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(Data))) : nullptr;
  if (data)
    return std::shared_ptr<SharedFenceState>(new SharedFenceState(section, data, name));
  warnNoState("its section");
  if (section)
    CloseHandle(section);
  return {};
}

std::shared_ptr<SharedFenceState>
SharedFenceState::Make(const char (&name)[54], uint64_t initial, bool &taken) {
  taken = false;
  if (!Watcher::Get().id) {
    warnNoState("its watcher's event");
    return {};
  }
  HANDLE section = CreateFileMappingA(
      INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Data), (std::string(name) + "_state").c_str()
  );
  if (section && GetLastError() == ERROR_ALREADY_EXISTS) {
    taken = true;
    CloseHandle(section);
    return {};
  }
  auto state = Map(section, name);
  if (state)
    state->data_->issued = initial;
  return state;
}

std::shared_ptr<SharedFenceState>
SharedFenceState::Open(const char (&name)[54]) {
  if (!Watcher::Get().id) {
    warnNoState("its watcher's event");
    return {};
  }
  return Map(OpenFileMappingA(FILE_MAP_WRITE, FALSE, (std::string(name) + "_state").c_str()), name);
}

// for what sets a fence back, and for a watcher that is new to it. a process that ended with it left the fence as it
// was before or after: a floor is written after the value it goes with
bool
SharedFenceState::Lock() {
  std::call_once(mutex_once_, [this] {
    mutex_ = CreateMutexExA(nullptr, (name_ + "_lock").c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
  });
  DWORD waited = mutex_ ? WaitForSingleObject(mutex_, INFINITE) : WAIT_FAILED;
  if (waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED)
    return true;
  warnNoState("its mutex");
  return false;
}

// the highest value given before
uint64_t
SharedFenceState::Raise(uint64_t value) {
  uint64_t issued = data_->issued.load();
  while (issued < value && !data_->issued.compare_exchange_weak(issued, value))
    ;
  return issued;
}

bool
SharedFenceState::SignalsOnGPU(uint64_t value) {
  if (value >= Raise(value) && !data_->lowered && !Floor())
    return true;
  data_->lowered++;
  return false;
}

bool
SharedFenceState::Signal(WMT::SharedEvent event, uint64_t value) {
  // a higher value may be on its way from the GPU, behind this one: only one the event has makes this a lower value
  if ((value >= Raise(value) || value >= event.signaledValue()) && !Floor())
    return false;
  if (!Lock())
    return false;
  uint64_t floor = Floor(), signaled = event.signaledValue();
  if (value >= signaled && (!floor || value > floor)) {
    event.signalValue(value);
  } else {
    data_->value.store(value, std::memory_order_release);
    if (signaled > floor)
      data_->floor.store(signaled, std::memory_order_release);
    for (auto &watcher : data_->watchers) {
      uint64_t id = watcher;
      if (!id)
        continue;
      if (HANDLE reached = OpenEventA(EVENT_MODIFY_STATE, FALSE, Watcher::Name(id).c_str())) {
        SetEvent(reached);
        CloseHandle(reached);
      } else if (GetLastError() == ERROR_FILE_NOT_FOUND) {
        watcher = 0; // its process has ended
      } else {
        warnNoState("a watcher's event");
      }
    }
  }
  ReleaseMutex(mutex_);
  return true;
}

void
SharedFenceState::Watch() {
  uint64_t id = Watcher::Get().id;
  auto is = [&](auto &watcher) { return watcher == id; };
  if (std::ranges::any_of(data_->watchers, is))
    return;
  pinned(); // others set the watcher's event for as long as the process lasts
  if (!Lock())
    return;
  auto free = std::ranges::find_if(data_->watchers, [](auto &watcher) { return !watcher; });
  if (free != std::end(data_->watchers))
    *free = id;
  else
    warnNoState("a place for its watcher");
  ReleaseMutex(mutex_);
}

void
Watcher::Look(PTP_WAIT wait) {
  // set again first: a notification that comes while the fences are looked at has them looked at again
  SetThreadpoolWait(wait, reached, nullptr);
  std::vector<std::shared_ptr<FenceCompletion>> live;
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    // a fence that is gone leaves the list
    for (auto it = watched_.begin(); it != watched_.end();) {
      if (auto completion = it->second.lock()) {
        live.push_back(std::move(completion));
        ++it;
      } else {
        it = watched_.erase(it);
      }
    }
  }
  for (auto &completion : live)
    completion->Look();
}

void makeUniqueName(char (&out)[54]);

// a shared fence travels as an ordinary handle on any Wine: a file mapping whose contents name its event's mach port,
// which winemetal's bootstrap resolves in any process of the session, so duplicated and inherited handles reopen it.
// its tag refuses every other handle, as OpenSharedFence "only operates on fences" (ID3D11Device5::OpenSharedFence)
struct SharedFenceData {
  char tag[16];
  char mach_port_name[54];
};

static constexpr char shared_fence_tag[16] = "MULLION_fence";

bool
shareEvent(WMT::SharedEvent event, uint64_t value, char (&name)[54], std::shared_ptr<SharedFenceState> &state) {
  mach_port_t mach_port = event.createMachPort();
  if (!mach_port) {
    ERR("shareEvent: Failed to create mach port for shared fence");
    return false;
  }
  // a state that others still have open under this name is of a fence that is gone, and would set this one back
  bool taken = true;
  for (int tries = 0; taken && tries < 4; tries++) {
    makeUniqueName(name);
    state = SharedFenceState::Make(name, value, taken);
  }
  if (!WMTBootstrapRegister(name, event.handle, mach_port)) {
    ERR("shareEvent: Failed to register mach port for shared fence");
    return false;
  }
  return true;
}

// `name` among the session's objects (BaseNamedObjects), which `buffer` holds
static void
sessionName(const WCHAR *name, std::wstring &buffer, UNICODE_STRING &string, OBJECT_ATTRIBUTES &attributes) {
  DWORD session;
  ProcessIdToSessionId(GetCurrentProcessId(), &session);
  buffer = L"\\Sessions\\" + std::to_wstring(session) + L"\\BaseNamedObjects\\" + name;
  string.MaximumLength = string.Length = buffer.size() * sizeof(WCHAR);
  string.MaximumLength += sizeof(WCHAR);
  string.Buffer = buffer.data();
  attributes.ObjectName = &string;
}

namespace {

// a shared fence stays openable while the handle shareHandle made is open, as on Windows, even once its objects are
// released: its event, and with it its launchd name, is kept until that handle is closed. nothing tells a process that
// a handle was closed, so a thread looks at each kept handle once a second; a handle closed and made again for other
// data no longer maps this fence. the leak d3d12_shared_names bounds is a name that outlives its handle and objects.
// Windows keeps the fence while any handle to it is open: here a duplicate of that handle, in this process or another,
// or one opened by name, keeps it only while the handle shareHandle made is open too. a handle of our own would keep a
// named share's name after the program closed its last one, so a new share of that name would fail
struct RetainedSharedFence {
  HANDLE handle;
  WMT::Reference<WMT::SharedEvent> event;
  std::shared_ptr<SharedFenceState> state;
  std::array<char, 54> name;
};

bool
sharedHandleAlive(const RetainedSharedFence &fence) {
  auto *data =
      static_cast<const SharedFenceData *>(MapViewOfFile(fence.handle, FILE_MAP_READ, 0, 0, sizeof(SharedFenceData)));
  if (!data)
    return false;
  bool alive = !memcmp(data->tag, shared_fence_tag, sizeof(shared_fence_tag)) &&
               !memcmp(data->mach_port_name, fence.name.data(), fence.name.size());
  UnmapViewOfFile(data);
  return alive;
}

struct Retained {
  std::mutex mutex;
  std::vector<RetainedSharedFence> fences;
  bool sweeping = false;
};

// never destroyed: the thread may still look at it while the process exits
Retained &
retained() {
  static auto *instance = new Retained;
  return *instance;
}

void
sweep() {
  env::setThreadName("mullion-shared-fences");
  auto &r = retained();
  for (bool sweeping = true; sweeping;) {
    Sleep(1000);
    std::lock_guard lock(r.mutex);
    std::erase_if(r.fences, [](const RetainedSharedFence &fence) { return !sharedHandleAlive(fence); });
    sweeping = r.sweeping = !r.fences.empty();
  }
}

void
retainSharedFence(
    HANDLE handle, WMT::SharedEvent event, const std::shared_ptr<SharedFenceState> &state, const char (&event_name)[54]
) {
  if (!pinned()) {
    WARN("shareHandle: the fence opens only while one of its objects lives: its module cannot be kept loaded");
    return;
  }
  auto &r = retained();
  std::lock_guard lock(r.mutex);
  RetainedSharedFence fence{handle, WMT::Reference<WMT::SharedEvent>(event), state, {}};
  memcpy(fence.name.data(), event_name, fence.name.size());
  r.fences.push_back(std::move(fence));
  if (r.sweeping)
    return;
  try {
    mullion::thread(sweep).detach();
    r.sweeping = true;
  } catch (const MTLD3DError &) {
    WARN("shareHandle: the fence opens only while one of its objects lives: no thread to look at its handle");
    r.fences.pop_back();
  }
}

} // namespace

HRESULT
shareHandle(
    WMT::SharedEvent event, const std::shared_ptr<SharedFenceState> &state, const char (&event_name)[54],
    const SECURITY_ATTRIBUTES *attributes, const WCHAR *name, HANDLE *handle
) {
  if (name && wcslen(name) > MAX_PATH)
    return DXGI_ERROR_INVALID_CALL;
  HANDLE mapping = CreateFileMappingW(
      INVALID_HANDLE_VALUE, const_cast<SECURITY_ATTRIBUTES *>(attributes), PAGE_READWRITE, 0, sizeof(SharedFenceData),
      name
  );
  if (!mapping) {
    ERR("shareHandle: Failed to create shared handle: ", GetLastError());
    return E_FAIL;
  }
  // "If Name matches the name of an existing resource, CreateSharedHandle fails with DXGI_ERROR_NAME_ALREADY_EXISTS"
  // (ID3D12Device::CreateSharedHandle)
  if (name && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(mapping);
    return DXGI_ERROR_NAME_ALREADY_EXISTS;
  }
  auto data = static_cast<SharedFenceData *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(SharedFenceData)));
  if (!data) {
    ERR("shareHandle: Failed to write shared handle: ", GetLastError());
    CloseHandle(mapping);
    return E_FAIL;
  }
  memcpy(data->tag, shared_fence_tag, sizeof(shared_fence_tag));
  memcpy(data->mach_port_name, event_name, sizeof(event_name));
  UnmapViewOfFile(data);
  *handle = mapping;
  retainSharedFence(mapping, event, state, event_name);
  return S_OK;
}

WMT::Reference<WMT::SharedEvent>
openSharedEvent(
    WMT::Device mtl, HANDLE handle, char (&event_name)[54], std::shared_ptr<SharedFenceState> &state
) {
  auto data = handle ? static_cast<const SharedFenceData *>(
                           MapViewOfFile(handle, FILE_MAP_READ, 0, 0, sizeof(SharedFenceData))
                       )
                     : nullptr;
  if (!data) {
    WARN("openSharedEvent: handle is not a shared fence");
    return {};
  }
  bool fence = !memcmp(data->tag, shared_fence_tag, sizeof(shared_fence_tag));
  memcpy(event_name, data->mach_port_name, sizeof(event_name));
  UnmapViewOfFile(data);
  if (!fence || event_name[sizeof(event_name) - 1]) {
    WARN("openSharedEvent: handle is not a shared fence");
    return {};
  }
  mach_port_t mach_port;
  if (!WMTBootstrapLookUp(event_name, &mach_port)) {
    ERR("openSharedEvent: Failed to look up mach port");
    return {};
  }
  WMT::SharedNameHold hold(event_name);
  auto event = mtl.newSharedEventWithMachPort(mach_port);
  hold.keep(event.handle);
  if (event)
    state = SharedFenceState::Open(event_name);
  return event;
}

HRESULT
openHandleByName(const WCHAR *name, DWORD access, HANDLE *handle) {
  // shared names are found in any case: Wine's win32u d3dkmt test, which runs on Windows, opens a resource by its
  // lower-case name. OpenFileMappingW would compare them as they are
  static auto open_section = reinterpret_cast<NTSTATUS(WINAPI *)(HANDLE *, ACCESS_MASK, const OBJECT_ATTRIBUTES *)>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenSection")
  );
  OBJECT_ATTRIBUTES attr = {};
  attr.Length = sizeof(attr);
  attr.Attributes = OBJ_CASE_INSENSITIVE;
  std::wstring buffer;
  UNICODE_STRING name_str;
  sessionName(name, buffer, name_str, attr);
  if (open_section(handle, access, &attr)) {
    WARN(str::format("openHandleByName: Failed to open shared handle: ", name));
    return E_INVALIDARG;
  }
  return S_OK;
}

#endif

}; // namespace mullion