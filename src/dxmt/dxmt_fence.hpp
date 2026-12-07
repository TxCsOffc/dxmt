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
#include <deque>
#include <mutex>

namespace dxmt {

class Fence {
public:
  void incRef();
  void decRef();

  /* D3D12 lets a fence value go down (games use a fence as a 0/1 flag). A Metal shared event only
   * counts up, so the game's values live in "epochs": metal = base + value. Going down starts a new
   * epoch above everything signaled so far; the event itself is never replaced, so GPU waits and
   * SetEventOnCompletion listeners registered earlier are not orphaned.
   *
   * What "down" means follows the order in which the game makes its calls. Queues encode on threads of
   * their own, in any order between them, so a queue operation is translated when the game calls
   * Signal or Wait (prepareSignal, toMetal) and only the resulting metal value is encoded later. */
  WMT::SharedEvent
  sharedEvent() const {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    return event_;
  }

  /* metal value that corresponds to the game's value in the current epoch */
  uint64_t
  toMetal(uint64_t value) const {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    return epochs_.back().base + value;
  }

  uint64_t
  completedValue() {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    uint64_t m = event_.signaledValue();
    /* epochs whose first signal has executed supersede the ones before them */
    while (epochs_.size() > 1 && epochs_[1].start <= m)
      epochs_.pop_front();
    return m - epochs_.front().base;
  }

  /* the event's current value, for traces */
  uint64_t
  metalValue() const {
    return sharedEvent().signaledValue();
  }

  /* the game signals this value now: the metal value to signal, or 0 if the fence already has it */
  uint64_t
  prepareSignal(uint64_t value) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    return prepareSignalLocked(value);
  }

  void
  signal(uint64_t value) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    if (uint64_t m = prepareSignalLocked(value))
      event_.signalValue(m);
  };

  /* from the CPU, for a queue: another queue may have signaled a higher value already, and the event must not go
   * back */
  void
  signalMetal(uint64_t m) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    if (event_.signaledValue() < m)
      event_.signalValue(m);
  }

  void
  signalMetal(WMT::CommandBuffer cmdbuf, uint64_t m) {
    cmdbuf.encodeSignalEvent(sharedEvent(), m);
  }

  void
  waitMetal(WMT::CommandBuffer cmdbuf, uint64_t m) {
    cmdbuf.encodeWaitForEvent(sharedEvent(), m);
  }

  void
  wait(uint64_t value, uint64_t timeout = ~0ULL) {
    WMT::Reference<WMT::SharedEvent> ev;
    uint64_t m;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_);
      ev = event_;
      m = epochs_.back().base + value;
    }
    ev.waitUntilSignaledValue(m, timeout);
  }

  void reset();

  Fence(WMT::Device device);

private:
  WMT::Device device_;
  WMT::Reference<WMT::SharedEvent> event_;
  struct Epoch {
    uint64_t start; /* metal value of its first signal */
    uint64_t base;  /* metal = base + value */
  };
  std::deque<Epoch> epochs_{{0, 0}};
  uint64_t last_signaled_ = 0;  /* game value of the last signal */
  uint64_t metal_signaled_ = 0; /* highest metal value requested so far */

  /* caller holds mutex_ */
  uint64_t
  prepareSignalLocked(uint64_t value) {
    if (value == last_signaled_)
      return 0;
    if (epochs_.back().base + value <= metal_signaled_) {
      static std::atomic<uint32_t> count = 0;
      if (uint32_t n = ++count; n <= 16 || !(n & (n - 1)))
        WARN("Fence ", this, " goes down from ", last_signaled_, " to ", value, " (", n, " so far)");
      epochs_.push_back({metal_signaled_ + 1, metal_signaled_ + 1 - value});
    }
    last_signaled_ = value;
    return metal_signaled_ = epochs_.back().base + value;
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
