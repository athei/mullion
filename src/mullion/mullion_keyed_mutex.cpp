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

#include "mullion_keyed_mutex.hpp"
#include "log/log.hpp"
#include <cstring>

namespace mullion {

void
KeyedMutex::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
KeyedMutex::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

#ifdef _WIN32

// "destroying the owner abandons its acquired mutex" (tests/d3d11/d3d11_shared_resource.cpp): D3DKMT abandons a mutex
// destroyed while owned, and an abandoned mutex reports WAIT_ABANDONED to every later acquire
KeyedMutex::~KeyedMutex() {
  if (local_) {
    D3DKMT_DESTROYKEYEDMUTEX destroy = {local_};
    Kmt()->destroy_mutex(&destroy);
  }
};

Rc<KeyedMutex>
KeyedMutex::create(WMT::Device device) {
  auto kmt = Kmt();
  if (!kmt)
    return {};
  auto event = device.newSharedEvent();
  if (!event) {
    ERR("KeyedMutex: Failed to create shared event.");
    return {};
  }
  mach_port_t mach_port = event.createMachPort();
  if (!mach_port) {
    ERR("KeyedMutex: Failed to create mach port.");
    return {};
  }
  char name[54] = {};
  bool published = WMTSharedPortPublish(name, sizeof(name), event.handle, mach_port);
  // the broker holds a send right of its own
  WMTMachPortDeallocate(mach_port);
  if (!published) {
    ERR("KeyedMutex: Failed to publish mach port.");
    return {};
  }
  D3DKMT_CREATEKEYEDMUTEX2 create = {};
  create.pPrivateRuntimeData = name;
  create.PrivateRuntimeDataSize = sizeof(name);
  if (NTSTATUS status = kmt->create_mutex(&create)) {
    ERR("KeyedMutex: Failed to create keyed mutex: ", status);
    return {};
  }
  auto ret = Rc(new KeyedMutex());
  ret->local_ = create.hKeyedMutex;
  ret->global_ = create.hSharedHandle;
  ret->event_ = std::move(event);
  return ret;
}

Rc<KeyedMutex>
KeyedMutex::import(WMT::Device device, D3DKMT_HANDLE global) {
  auto kmt = Kmt();
  if (!kmt || !global)
    return {};
  char name[54] = {};
  D3DKMT_OPENKEYEDMUTEX2 open = {};
  open.hSharedHandle = global;
  open.pPrivateRuntimeData = name;
  open.PrivateRuntimeDataSize = sizeof(name);
  if (NTSTATUS status = kmt->open_mutex(&open)) {
    ERR("KeyedMutex: Failed to open keyed mutex: ", status);
    return {};
  }
  name[sizeof(name) - 1] = 0;
  auto ret = Rc(new KeyedMutex());
  ret->local_ = open.hKeyedMutex;
  ret->global_ = global;
  mach_port_t mach_port = 0;
  if (WMTBootstrapLookUp(name, &mach_port)) {
    WMT::SharedNameHold hold(name);
    ret->event_ = device.newSharedEventWithMachPort(mach_port);
    hold.keep(ret->event_.handle);
  }
  if (!ret->event_) {
    // the creator's event is gone: this instance has no earlier work of the share's to order against, so it orders
    // on an event of its own. the key, its owner and its abandonment are still the share's
    WARN("KeyedMutex: no shared event to order against, this instance orders against its own");
    ret->event_ = device.newSharedEvent();
    ret->orders_shared_ = false;
  }
  if (!ret->event_) {
    ERR("KeyedMutex: Failed to create shared event.");
    return {};
  }
  return ret;
}

HRESULT
KeyedMutex::acquire(KeyedMutexAcquire &&func_acquire, uint64_t key, uint32_t milliseconds) {
  // "A keyed mutex does not support recursive calls to the AcquireSync method", which Wine's Windows test_keyed_mutex
  // observes as DXGI_ERROR_INVALID_CALL
  if (owned_.load(std::memory_order_acquire))
    return DXGI_ERROR_INVALID_CALL;
  // a relative time-out is negative, in 100 ns units; INFINITE waits without one
  LARGE_INTEGER timeout;
  timeout.QuadPart = -int64_t(milliseconds) * 10000;
  D3DKMT_ACQUIREKEYEDMUTEX acquire = {};
  acquire.hKeyedMutex = local_;
  acquire.Key = key;
  acquire.pTimeout = milliseconds == INFINITE ? nullptr : &timeout;
  NTSTATUS status = Kmt()->acquire_mutex(&acquire);
  // "If the mutex is not released within the time-out interval, the method returns WAIT_TIMEOUT"
  if (status == NTSTATUS(STATUS_TIMEOUT))
    return WAIT_TIMEOUT;
  if (status == NTSTATUS(STATUS_ABANDONED_WAIT_0))
    return WAIT_ABANDONED;
  if (status) {
    WARN("KeyedMutex: Failed to acquire keyed mutex: ", status);
    return E_FAIL;
  }
  fence_value_ = acquire.FenceValue;
  owned_.store(true, std::memory_order_release);
  // wait for every earlier release's queued work before this instance's queued work runs. an instance whose creator's
  // event is gone has no shared history to wait for, and its own event counts only its own releases
  func_acquire(orders_shared_ ? fence_value_ : local_fence_);
  return S_OK;
}

HRESULT
KeyedMutex::release(KeyedMutexRelease &&func_release, uint64_t key) {
  // an unowned release is DXGI_ERROR_INVALID_CALL, as Wine's Windows test_keyed_mutex observes
  if (!owned_.load(std::memory_order_acquire))
    return DXGI_ERROR_INVALID_CALL;
  uint64_t fence = fence_value_ + 1;
  func_release(orders_shared_ ? fence : local_fence_ + 1);
  if (!orders_shared_)
    local_fence_++;
  D3DKMT_RELEASEKEYEDMUTEX release = {};
  release.hKeyedMutex = local_;
  release.Key = key;
  release.FenceValue = fence;
  if (NTSTATUS status = Kmt()->release_mutex(&release)) {
    WARN("KeyedMutex: Failed to release keyed mutex: ", status);
    return E_FAIL;
  }
  owned_.store(false, std::memory_order_release);
  return S_OK;
}

#else

KeyedMutex::~KeyedMutex() {};

Rc<KeyedMutex>
KeyedMutex::create(WMT::Device device) {
  return {};
}

Rc<KeyedMutex>
KeyedMutex::import(WMT::Device device, D3DKMT_HANDLE global) {
  return {};
}

HRESULT
KeyedMutex::acquire(KeyedMutexAcquire &&func_acquire, uint64_t key, uint32_t milliseconds) {
  return DXGI_ERROR_INVALID_CALL;
}

HRESULT
KeyedMutex::release(KeyedMutexRelease &&func_release, uint64_t key) {
  return DXGI_ERROR_INVALID_CALL;
}

#endif

}; // namespace mullion
