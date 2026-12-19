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
#include "mullion_kmt.hpp"
#include "rc/util_rc_ptr.hpp"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>

namespace mullion {

using KeyedMutexAcquire = std::function<void(uint64_t)>;
using KeyedMutexRelease = std::function<void(uint64_t)>;

// a shared texture's keyed mutex: Wine's D3DKMT keyed mutex, as DXMT's is, so the key, its owner and its abandonment
// are the session's and a mutex DXMT made orders against this one. its private runtime data is the name its shared
// event's mach port is published under, the event every instance orders its GPU work on: an acquire waits for the
// fence value the last release signaled, and a release signals the next. the contract is IDXGIKeyedMutex's: "the
// initial key is zero and subsequent keys are those released" (Microsoft Learn, IDXGIKeyedMutex::AcquireSync), and "a
// keyed mutex does not support recursive calls to the AcquireSync method". D3DKMT's owner is the thread that acquired,
// so the thread that acquires releases, and one that exits owning the mutex abandons it
class KeyedMutex {
public:
  void incRef();
  void decRef();

  ~KeyedMutex();

  static Rc<KeyedMutex> create(WMT::Device device);
  // the mutex whose D3DKMT global handle is `global`
  static Rc<KeyedMutex> import(WMT::Device device, D3DKMT_HANDLE global);

  HRESULT acquire(KeyedMutexAcquire &&func_acquire, uint64_t key, uint32_t milliseconds);
  HRESULT release(KeyedMutexRelease &&func_release, uint64_t key);

  // the handle a shared texture's record names the mutex by (SharedResourceData::mutex_handle)
  D3DKMT_HANDLE
  globalHandle() const {
    return global_;
  }

  WMT::Reference<WMT::SharedEvent>
  sharedEvent() const {
    return event_;
  }

private:
  KeyedMutex() = default;

  D3DKMT_HANDLE local_ = 0;
  D3DKMT_HANDLE global_ = 0;
  // whether this instance owns the mutex: D3DKMT's owner is a thread, which another instance on it would pass for
  std::atomic<bool> owned_ = false;
  uint64_t fence_value_ = 0;
  // whether the event this mutex orders on is the share's own. an instance whose creator's event is gone makes an
  // event of its own, which counts only its own releases: it waits for what that event has, never for a value
  // nothing would signal
  bool orders_shared_ = true;
  uint64_t local_fence_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};
  WMT::Reference<WMT::SharedEvent> event_;
};

} // namespace mullion
