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
#include "log/log.hpp"
#include "thread.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>

namespace dxmt {

class Fence {
public:
  void incRef();
  void decRef();

  /* D3D12 lets a fence value go down (games use a fence as a 0/1 flag). A Metal shared event only
   * counts up, so the game's values live in "epochs": metal = base_ + value. Going down starts a new
   * epoch above everything signaled so far; the event itself is never replaced, so GPU waits and
   * SetEventOnCompletion listeners registered earlier are not orphaned. */
  WMT::SharedEvent
  sharedEvent() const {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    return event_;
  }

  /* metal value that corresponds to the game's value in the current epoch */
  uint64_t
  toMetal(uint64_t value) const {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    return base_ + value;
  }

  uint64_t
  completedValue() {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    uint64_t m = event_.signaledValue();
    if (m >= base_)
      return m - base_;
    /* the signal that opened this epoch has not executed yet: report the previous epoch */
    return m >= prev_base_ ? m - prev_base_ : 0;
  }

  void
  signal(uint64_t value) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    if (value == last_signaled_ && metal_signaled_)
      return;
    uint64_t m = advance(value);
    event_.signalValue(m);
  };

  void
  signal(WMT::CommandBuffer cmdbuf, uint64_t value) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    if (value == last_signaled_ && metal_signaled_)
      return;
    uint64_t m = advance(value);
    cmdbuf.encodeSignalEvent(event_, m);
  }

  void
  wait(uint64_t value, uint64_t timeout = ~0ULL) {
    WMT::Reference<WMT::SharedEvent> ev;
    uint64_t m;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_);
      ev = event_;
      m = base_ + value;
    }
    ev.waitUntilSignaledValue(m, timeout);
  }

  void
  wait(WMT::CommandBuffer cmdbuf, uint64_t value) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    cmdbuf.encodeWaitForEvent(event_, base_ + value);
  }

  void reset();

  Fence(WMT::Device device);

private:
  WMT::Device device_;
  WMT::Reference<WMT::SharedEvent> event_;
  uint64_t last_signaled_ = 0;  /* game value of the last signal */
  uint64_t metal_signaled_ = 0; /* highest metal value requested so far */
  uint64_t base_ = 0;
  uint64_t prev_base_ = 0;

  /* caller holds mutex_ */
  uint64_t
  advance(uint64_t value) {
    if (base_ + value <= metal_signaled_ && metal_signaled_) {
      prev_base_ = base_;
      base_ = metal_signaled_ + 1 - value;
    }
    last_signaled_ = value;
    metal_signaled_ = base_ + value;
    return metal_signaled_;
  }
  mutable dxmt::mutex mutex_;
  std::atomic<uint32_t> refcount_ = {0u};
};

class EventListener {
public:
  EventListener();
  ~EventListener();

  void setEventOnValue(Fence const *fence, HANDLE event, uint64_t value);

private:
  obj_handle_t shared_event_listener_;
  dxmt::thread event_listener_thread_;
};

}; // namespace dxmt
