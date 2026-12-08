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

#include "d3d12_debug_stats.hpp"
#include "d3d12_debug_pso.hpp"
#include "d3d12_pix.hpp"
#include "d3d12_live.hpp"
#include "d3d12_synctrace.hpp"
#include <cstring>
#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "dxgi_interfaces.h"
#include "log/log.hpp"
#include "util_env.hpp"
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <vector>
#include <mutex>
#include <functional>
#include <deque>
#include "d3d10_1.h"
#include "d3d11_4.h"

namespace dxmt {

static const bool serial_compute = env::getEnvVar("DXMT_SERIAL_COMPUTE") == "1";


constexpr auto kCommandQueueSize = 256u; /* early commits: a frame takes a dozen command buffers or more */

const GUID kD3D12CommandQueueDownlevelUUID = {
    0x38a8c5ef, 0x7ccb, 0x4e81, {0x91, 0x4f, 0xa6, 0xe9, 0xd0, 0x72, 0xc4, 0x94}
};

class MTLD3D12CommandQueueImpl : public MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory> {

  D3D12_COMMAND_QUEUE_DESC desc_;

  WMT::Reference<WMT::CommandQueue> queue_;
  WMT::Reference<WMT::Fence> fence_;
  WMT::Reference<WMT::MTL4CommandQueue> sparse_queue_;
  WMT::Reference<WMT::SharedEvent> sparse_sync_event_;
  uint64_t sparse_sync_value_ = 0;
  uint64_t pending_sparse_wait_value_ = 0;
  bool needs_m3_to_m4_sync_ = false;
  bool sparse_texture_mapped_ = false;
  bool sparse_buffer_after_texture_ = false;

  std::atomic_uint64_t inflight_cmdbuf_seq_ = 1;
  std::atomic_uint64_t inflight_cmdbuf_count_ = 0;
  std::atomic_uint64_t inflight_cmdbuf_stop_ = 0;

  struct CpuTimestampResolve {
    WMT::CounterSampleBuffer samples;
    uint32_t start, count;
    uint64_t *dst;
    uint32_t dst_stride; /* in uint64_t */
  };
  struct CpuFenceSignal {
    Rc<Fence> fence;
    uint64_t metal_value;
  };
  struct InflightCommandBuffer {
    WMT::Reference<WMT::CommandBuffer> cmdbuf{};
    uint64_t device_seq = 0; /* its number among the command buffers of all queues */
    HANDLE semaphore{};
    uint64_t cpu_signal_value = 0; // signal timestamp_event_ from the CPU once completed
    PresentStatistics *present_stats = nullptr;
    /* timestamp resolves into readback memory, done on the CPU once this command buffer has completed, and fence
     * signals that must not be seen before them (signalled from the CPU right after) */
    std::vector<CpuTimestampResolve> cpu_resolves;
    std::vector<CpuFenceSignal> cpu_fence_signals;
  };
  /* sequence number of the latest command buffer with CPU timestamp resolves */
  std::atomic<uint64_t> cpu_resolve_seq_{0};

  /* Timestamp queries: Metal only guarantees counter samples are resolvable once the sampling command buffer has
     completed, so a resolve of samples taken in a still running command buffer waits on this event, which the
     waiting thread signals after completion. */
  WMT::Reference<WMT::SharedEvent> timestamp_event_;
  uint64_t timestamp_event_value_ = 0;
  WMT::Reference<WMT::SharedEvent> hold_event_, strict_event_;
  uint64_t hold_value_ = 0, strict_value_ = 0;
  std::atomic_uint64_t completed_cmdbuf_seq_ = 0;
  WMT::Reference<WMT::Buffer> timestamp_dummy_buffer_;

  std::array<InflightCommandBuffer, kCommandQueueSize> inflight_cmdbuf_pool_;
  dxmt::thread inflight_cmdbuf_wait_thread_;

  dxmt::mutex mutex_commit_;

  /* Turning command lists into Metal commands takes the better part of a frame in a draw-heavy game. Done inside
     ExecuteCommandLists and Present it runs on the game's own thread while the GPU waits for the next frame, so the
     queue's operations are handed, in order, to a thread of their own and the game goes on. Everything that has to
     see the earlier ones done calls DrainSubmissions first; Present lets the game run one frame ahead and no more.
     DXMT_ASYNC_SUBMIT=0 or live.txt async_submit 0 runs everything on the caller as before. */
  dxmt::mutex submit_mutex_;
  dxmt::condition_variable submit_posted_, submit_done_;
  std::deque<std::function<void()>> submit_jobs_;
  uint64_t submit_posted_count_ = 0, submit_done_count_ = 0;
  uint32_t presents_pending_ = 0;
  bool submit_stop_ = false;
  std::atomic<uint32_t> submit_thread_id_{0};
  dxmt::thread submit_thread_;

  void
  SubmissionThread() {
    env::setThreadName("dxmt-d3d12-submit");
    /* not TIME_CRITICAL like the completion thread: this one computes for much of a frame */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    submit_thread_id_.store(GetCurrentThreadId(), std::memory_order_release);
    for (;;) {
      std::function<void()> job;
      {
        std::unique_lock<dxmt::mutex> lock(submit_mutex_);
        submit_posted_.wait(lock, [this] { return submit_stop_ || !submit_jobs_.empty(); });
        if (submit_jobs_.empty())
          return;
        job = std::move(submit_jobs_.front());
        submit_jobs_.pop_front();
      }
      {
        auto pool = WMT::MakeAutoreleasePool();
        job();
        job = nullptr; /* releases what the job held, outside the lock */
      }
      {
        std::lock_guard<dxmt::mutex> lock(submit_mutex_);
        submit_done_count_++;
      }
      submit_done_.notify_all();
    }
  }

  static bool
  AsyncSubmitEnabled() {
    static bool env_off = env::getEnvVar("DXMT_ASYNC_SUBMIT") == "0";
    return !env_off && LiveConfig::get().value("async_submit", 1.0f) != 0.0f;
  }

  /* runs the operation after all earlier ones: on the submission thread, or here when that is switched off */
  template <typename F>
  void
  Submit(F &&operation) {
    if (!AsyncSubmitEnabled()) {
      DrainSubmissions();
      operation();
      return;
    }
    {
      std::lock_guard<dxmt::mutex> lock(submit_mutex_);
      submit_jobs_.emplace_back(std::forward<F>(operation));
      submit_posted_count_++;
    }
    submit_posted_.notify_one();
  }

  void
  CommandBufferWaitingThread() {
    env::setThreadName("dxmt-cmdbuf-waiting-thread");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    uint64_t internal_seq = 1;
    for (;;) {
      inflight_cmdbuf_seq_.wait(internal_seq, std::memory_order_acquire);
      if (inflight_cmdbuf_stop_.load() == internal_seq)
        break;
      auto &inflight = inflight_cmdbuf_pool_[internal_seq % kCommandQueueSize];

      if (inflight.cmdbuf.status() <= WMTCommandBufferStatusScheduled)
        inflight.cmdbuf.waitUntilCompleted();
      if (inflight.cmdbuf.status() == WMTCommandBufferStatusError)
      {
        std::string what = inflight.cmdbuf.error().description().getUTF8String();
        ERR("Device error: ", what);
        /* like a TDR on Windows: the device is removed and the application is told why */
        device_->SetDeviceRemoved(what.find("Timeout") != std::string::npos      ? DXGI_ERROR_DEVICE_HUNG
                                  : what.find("Fault") != std::string::npos      ? DXGI_ERROR_DEVICE_RESET
                                                                                 : DXGI_ERROR_DRIVER_INTERNAL_ERROR);
      }

      completed_cmdbuf_seq_.store(internal_seq, std::memory_order_release);
      completed_cmdbuf_seq_.notify_all();
      if (inflight.device_seq)
        device_->EndCmdBufSeq(inflight.device_seq);
      if (device_->GetRTRegistry().HasAnyAS())
        device_->GetRTRegistry().DrainRetired(device_->GetCompletedCmdBufSeq());
      for (auto &r : inflight.cpu_resolves) {
        /* one sample per resolve: ranged resolves drop samples on M-series */
        for (uint32_t i = 0; i < r.count; i++)
          r.samples.resolveCounterRange(r.start + i, 1, r.dst + uint64_t(i) * r.dst_stride, sizeof(uint64_t));
      }
      for (auto &f : inflight.cpu_fence_signals)
        f.fence->signalMetal(f.metal_value);
      if (inflight.cpu_signal_value)
        timestamp_event_.signalValue(inflight.cpu_signal_value);

      if (inflight.present_stats) {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        inflight.present_stats->last_qpc.store(qpc.QuadPart, std::memory_order_relaxed);
        inflight.present_stats->completed.fetch_add(1, std::memory_order_release);
      }

      if (inflight.semaphore)
        ReleaseSemaphore(inflight.semaphore, 1, nullptr);

      inflight = {};

      inflight_cmdbuf_count_.fetch_sub(1, std::memory_order_release);
      inflight_cmdbuf_count_.notify_one();

      internal_seq++;
    }
  };

  struct CommittingScope {
    MTLD3D12CommandQueueImpl *queue;
    std::lock_guard<dxmt::mutex> lock;
    uint64_t seq;
    InflightCommandBuffer *inflight;
    WMT::Reference<WMT::Object> pool;

    CommittingScope(MTLD3D12CommandQueueImpl *queue) :
        queue(queue),
        lock(queue->mutex_commit_),
        seq(0),
        inflight(nullptr),
        pool(WMT::MakeAutoreleasePool()) {
      Begin();
      if (queue->pending_sparse_wait_value_ != 0) {
        inflight->cmdbuf.encodeWaitForEvent(queue->sparse_sync_event_, queue->pending_sparse_wait_value_);
        queue->pending_sparse_wait_value_ = 0;
      }
    };

    void
    Begin() {
      while (queue->inflight_cmdbuf_count_.load(std::memory_order_acquire) >= kCommandQueueSize)
        queue->inflight_cmdbuf_count_.wait(kCommandQueueSize, std::memory_order_acquire);
      seq = queue->inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
      inflight = &queue->inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      inflight->cmdbuf = queue->queue_.commandBuffer();
      /* the innermost queue PIX event (or the latest marker) names the command buffer */
      const std::string &qlabel = !queue->queue_events_.empty() ? queue->queue_events_.back() : queue->queue_marker_;
      if (!qlabel.empty())
        MTLCommandEncoder_setLabel(inflight->cmdbuf.handle,
                                   WMT::String::string(qlabel.c_str(), WMTUTF8StringEncoding).handle);
    }

    void
    Commit() {
      queue->device_->CommitResidencyIfDirty(false);
      inflight->device_seq = queue->device_->BeginCmdBufSeq();
      inflight->cmdbuf.commit();
      queue->inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
      queue->inflight_cmdbuf_seq_.notify_one();
      queue->inflight_cmdbuf_count_.fetch_add(1, std::memory_order_relaxed);
    }

    void
    CommitAndContinue() {
      Commit();
      Begin();
    }

    /* Commit what has been encoded so far and continue in a new command buffer that starts only after the previous
       one has completed (signalled from the CPU by the waiting thread). */
    void
    SplitAfterCompletion() {
      uint64_t value = ++queue->timestamp_event_value_;
      inflight->cpu_signal_value = value;
      Commit();
      Begin();
      inflight->cmdbuf.encodeWaitForEvent(queue->timestamp_event_, value);
    }

    ~CommittingScope() {
      Commit();
      queue->needs_m3_to_m4_sync_ = true;
    }
  };

  CommittingScope
  StartCommitting() {
    return CommittingScope(this);
  }

  void
  BeginSparseQueueOpsLocked() {
    device_->CommitResidencyIfDirty();
    if (needs_m3_to_m4_sync_) {
      uint64_t seq = inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
      auto &inflight = inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      auto pool = WMT::MakeAutoreleasePool();
      inflight.cmdbuf = queue_.commandBuffer();
      inflight.cmdbuf.encodeSignalEvent(sparse_sync_event_, ++sparse_sync_value_);
      inflight.cmdbuf.commit();
      inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
      inflight_cmdbuf_seq_.notify_one();
      inflight_cmdbuf_count_.fetch_add(1, std::memory_order_relaxed);
      sparse_queue_.waitForEvent(sparse_sync_event_, sparse_sync_value_);
      needs_m3_to_m4_sync_ = false;
    }
  }

  void
  EndSparseQueueOpsLocked() {
    sparse_queue_.signalEvent(sparse_sync_event_, ++sparse_sync_value_);
    pending_sparse_wait_value_ = sparse_sync_value_;
  }

public:
  MTLD3D12CommandQueueImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory>(pDevice),
      inflight_cmdbuf_wait_thread_([this]() { this->CommandBufferWaitingThread(); }),
      submit_thread_([this]() { this->SubmissionThread(); }) {}

  ~MTLD3D12CommandQueueImpl() {
    {
      std::lock_guard<dxmt::mutex> submit_lock(submit_mutex_);
      submit_stop_ = true; /* the thread finishes what is queued, then ends */
    }
    submit_posted_.notify_all();
    submit_thread_.join();
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);
    inflight_cmdbuf_stop_.store(inflight_cmdbuf_seq_.fetch_add(1));
    inflight_cmdbuf_seq_.notify_one();
    inflight_cmdbuf_wait_thread_.join();
  }

  HRESULT
  Initialize(const D3D12_COMMAND_QUEUE_DESC *pDesc) {
    // TODO: validate and normalize
    desc_ = *pDesc;
    desc_.NodeMask = 1; // typically 1 GPU only

    auto metal_device = device_->GetMTLDevice();
    queue_ = metal_device.newCommandQueue(kCommandQueueSize);
    if (!queue_)
      return E_FAIL;
    queue_.addResidencySet(device_->GetGlobalResidencySet());

    fence_ = metal_device.newFence();
    sparse_sync_event_ = metal_device.newSharedEvent();
    timestamp_event_ = metal_device.newSharedEvent();
    hold_event_ = metal_device.newSharedEvent();
    strict_event_ = metal_device.newSharedEvent();
    {
      WMTBufferInfo info{};
      info.length = 256;
      info.options = WMTResourceStorageModePrivate;
      timestamp_dummy_buffer_ = metal_device.newBuffer(info);
    }
    if (metal_device.supportsPlacementSparse()) {
      sparse_queue_ = metal_device.newMTL4CommandQueue();
      if (sparse_queue_)
        sparse_queue_.addResidencySet(device_->GetGlobalResidencySet());
    }

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12CommandQueue)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLSwapChainFactory)) {
      *ppvObject = ref_and_cast<IMTLSwapChainFactory>(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) || riid == __uuidof(ID3D11Device2) ||
        riid == __uuidof(ID3D11Device3) || riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5))
      return E_NOINTERFACE;

    if (riid == kD3D12CommandQueueDownlevelUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(ID3D12CommandQueue), riid)) {
      WARN("D3D12CommandQueue: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  void STDMETHODCALLTYPE UpdateTileMappings(
      ID3D12Resource *resource, UINT region_count, const D3D12_TILED_RESOURCE_COORDINATE *region_start_coordinates,
      const D3D12_TILE_REGION_SIZE *region_sizes, ID3D12Heap *heap, UINT range_count,
      const D3D12_TILE_RANGE_FLAGS *range_flags, const UINT *heap_range_offsets, const UINT *range_tile_counts,
      D3D12_TILE_MAPPING_FLAGS flags
  ) {
    if (!resource || !region_count || !range_count)
      return;

    auto *res = static_cast<MTLD3D12Resource *>(resource);
    if (!res->is_reserved || !res->sparse_info || res->is_sparse_fallback || !sparse_queue_)
      return;

    const SparseTilingInfo *sparse = res->sparse_info.get();
    if (!sparse->total_tile_count)
      return;

    auto *memory_heap = static_cast<MTLD3D12Heap *>(heap);
    UINT64 heap_tile_limit = memory_heap ? (memory_heap->GetDesc().SizeInBytes / kD3D12TileSize) : 0;

    D3D12_TILED_RESOURCE_COORDINATE region_coord{};
    if (region_start_coordinates)
      region_coord = region_start_coordinates[0];

    D3D12_TILE_REGION_SIZE region_size{};
    if (region_sizes) {
      region_size = region_sizes[0];
    } else {
      region_size.NumTiles = region_start_coordinates ? 1u : sparse->total_tile_count;
      region_size.UseBox = FALSE;
    }

    D3D12_TILE_RANGE_FLAGS range_flag = D3D12_TILE_RANGE_FLAG_NONE;
    UINT range_size = ~0u;
    UINT range_offset = 0;

    struct PendingBind {
      UINT tile_index;
      bool is_unmap;
      UINT heap_tile_offset;
    };

    std::vector<UINT> bound_tiles(sparse->total_tile_count, kInvalidTileIndex);
    std::vector<PendingBind> binds;
    binds.reserve(std::min<UINT>(sparse->total_tile_count, 1024u));

    UINT region_tile = 0, region_idx = 0, range_tile = 0, range_idx = 0;
    while (region_idx < region_count && range_idx < range_count) {
      if (range_tile == 0) {
        if (range_flags)
          range_flag = range_flags[range_idx];
        if (range_tile_counts)
          range_size = range_tile_counts[range_idx];
        if (heap_range_offsets)
          range_offset = heap_range_offsets[range_idx];
      }

      if (region_tile == 0) {
        if (region_start_coordinates)
          region_coord = region_start_coordinates[region_idx];
        if (region_sizes)
          region_size = region_sizes[region_idx];
      }

      if (range_size == 0) {
        range_idx++;
        range_tile = 0;
        continue;
      }
      if (region_size.NumTiles == 0) {
        region_idx++;
        region_tile = 0;
        continue;
      }

      if (!(range_flag & D3D12_TILE_RANGE_FLAG_SKIP)) {
        UINT tile_index = sparse->getTileIndexFromRegion(region_coord, region_size, region_tile);
        if (tile_index != kInvalidTileIndex) {
          bool is_unmap = (range_flag & D3D12_TILE_RANGE_FLAG_NULL) != 0 || !memory_heap;
          UINT heap_tile = 0;
          if (!is_unmap) {
            heap_tile = (range_flag & D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE) ? range_offset
                                                                                : (range_offset + range_tile);
            if (heap_tile >= heap_tile_limit) {
              ERR("UpdateTileMappings: heap tile offset ", heap_tile, " out of bounds (limit ", heap_tile_limit, ")");
              return;
            }
          }

          if (bound_tiles[tile_index] == kInvalidTileIndex) {
            bound_tiles[tile_index] = static_cast<UINT>(binds.size());
            binds.push_back({tile_index, is_unmap, heap_tile});
          } else {
            binds[bound_tiles[tile_index]] = {tile_index, is_unmap, heap_tile};
          }
        } else {
          WARN("UpdateTileMappings: tile out of bounds subresource=", region_coord.Subresource,
               " (", region_coord.X, ",", region_coord.Y, ",", region_coord.Z, ") tile=", region_tile);
        }
      }

      if (++range_tile == range_size) {
        range_idx++;
        range_tile = 0;
      }
      if (++region_tile == region_size.NumTiles) {
        region_idx++;
        region_tile = 0;
      }
    }

    if (binds.empty())
      return;

    WARN_ONCE("UpdateTileMappings: called is_buffer=", sparse->is_buffer);
    DrainSubmissions();
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);
    while (inflight_cmdbuf_count_.load(std::memory_order_acquire) >= kCommandQueueSize)
      inflight_cmdbuf_count_.wait(kCommandQueueSize, std::memory_order_acquire);
    BeginSparseQueueOpsLocked();

    if (sparse->is_buffer) {
      sparse_buffer_after_texture_ |= sparse_texture_mapped_;
      auto mtl_buf = res->buffer->current()->buffer();
      std::vector<WMTUpdateSparseBufferMappingOp> ops;
      ops.reserve(binds.size());
      bool batch_unmap = binds[0].is_unmap;

      auto flush = [&](bool unmap_batch) {
        if (ops.empty())
          return;
        sparse_queue_.updateBufferMappings(
            mtl_buf, unmap_batch ? WMT::Heap{} : memory_heap->heap, ops.data(), static_cast<uint32_t>(ops.size())
        );
        ops.clear();
      };

      for (const auto &b : binds) {
        if (b.is_unmap != batch_unmap) {
          flush(batch_unmap);
          batch_unmap = b.is_unmap;
        }
        uint64_t buf_tile = sparse->tiles[b.tile_index].buffer_tile_index;
        if (!ops.empty()) {
          auto &prev = ops.back();
          if (prev.buffer_tile_offset + prev.tile_count == buf_tile &&
              (b.is_unmap || prev.heap_offset + prev.tile_count == b.heap_tile_offset)) {
            prev.tile_count++;
            continue;
          }
        }
        WMTUpdateSparseBufferMappingOp op{};
        op.mode = b.is_unmap ? WMTSparseTextureMappingModeUnmap : WMTSparseTextureMappingModeMap;
        op.buffer_tile_offset = buf_tile;
        op.tile_count = 1;
        op.heap_offset = b.is_unmap ? 0 : b.heap_tile_offset;
        ops.push_back(op);
      }
      flush(batch_unmap);
    } else {
      if (sparse_buffer_after_texture_) {
        sparse_queue_.signalEvent(sparse_sync_event_, ++sparse_sync_value_);
        sparse_queue_.waitForEvent(sparse_sync_event_, sparse_sync_value_);
        sparse_buffer_after_texture_ = false;
      }
      sparse_texture_mapped_ = true;

      auto mtl_tex = res->texture->current()->texture();
      std::vector<WMTUpdateSparseTextureMappingOp> ops;
      ops.reserve(binds.size());
      bool batch_unmap = binds[0].is_unmap;

      auto flush = [&](bool unmap_batch) {
        if (ops.empty())
          return;
        sparse_queue_.updateTextureMappings(
            mtl_tex, unmap_batch ? WMT::Heap{} : memory_heap->heap, ops.data(), static_cast<uint32_t>(ops.size())
        );
        ops.clear();
      };

      for (const auto &b : binds) {
        if (b.is_unmap != batch_unmap) {
          flush(batch_unmap);
          batch_unmap = b.is_unmap;
        }
        const auto &td = sparse->tiles[b.tile_index];
        uint64_t ox = td.tile_x;
        uint64_t oy = td.is_mtl_tail ? 0 : td.tile_y;
        uint64_t oz = td.is_mtl_tail ? 0 : td.tile_z;
        if (!ops.empty()) {
          auto &prev = ops.back();
          if (prev.level == td.mtl_level && prev.slice == td.array_slice && prev.origin.y == oy &&
              prev.origin.z == oz && prev.origin.x + prev.size.width == ox &&
              (b.is_unmap || prev.heap_offset + prev.size.width == b.heap_tile_offset)) {
            prev.size.width++;
            continue;
          }
        }
        WMTUpdateSparseTextureMappingOp op{};
        op.mode = b.is_unmap ? WMTSparseTextureMappingModeUnmap : WMTSparseTextureMappingModeMap;
        op.level = td.mtl_level;
        op.slice = td.array_slice;
        op.origin = {ox, oy, oz};
        op.size = {1, 1, 1};
        op.heap_offset = b.is_unmap ? 0 : b.heap_tile_offset;
        ops.push_back(op);
      }
      flush(batch_unmap);
    }

    EndSparseQueueOpsLocked();
  };

  void STDMETHODCALLTYPE CopyTileMappings(
      ID3D12Resource *dst_resource, const D3D12_TILED_RESOURCE_COORDINATE *dst_region_start_coordinate,
      ID3D12Resource *src_resource, const D3D12_TILED_RESOURCE_COORDINATE *src_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *region_size, D3D12_TILE_MAPPING_FLAGS flags
  ) {
    if (!dst_resource || !src_resource || !dst_region_start_coordinate || !src_region_start_coordinate ||
        !region_size || !region_size->NumTiles)
      return;

    auto *dst_res = static_cast<MTLD3D12Resource *>(dst_resource);
    auto *src_res = static_cast<MTLD3D12Resource *>(src_resource);
    if (!dst_res->is_reserved || !src_res->is_reserved || !dst_res->sparse_info || !src_res->sparse_info ||
        dst_res->is_sparse_fallback || src_res->is_sparse_fallback || !sparse_queue_)
      return;

    const SparseTilingInfo *dst_sparse = dst_res->sparse_info.get();
    const SparseTilingInfo *src_sparse = src_res->sparse_info.get();
    if (dst_sparse->is_buffer != src_sparse->is_buffer)
      return;

    WARN_ONCE("CopyTileMappings: called");
    DrainSubmissions();
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);
    while (inflight_cmdbuf_count_.load(std::memory_order_acquire) >= kCommandQueueSize)
      inflight_cmdbuf_count_.wait(kCommandQueueSize, std::memory_order_acquire);
    BeginSparseQueueOpsLocked();

    if (dst_sparse->is_buffer) {
      sparse_buffer_after_texture_ |= sparse_texture_mapped_;
      std::vector<WMTCopySparseBufferMappingOp> ops;
      ops.reserve(region_size->NumTiles);
      for (UINT i = 0; i < region_size->NumTiles; i++) {
        UINT src_idx = src_sparse->getTileIndexFromRegion(*src_region_start_coordinate, *region_size, i);
        UINT dst_idx = dst_sparse->getTileIndexFromRegion(*dst_region_start_coordinate, *region_size, i);
        if (src_idx == kInvalidTileIndex || dst_idx == kInvalidTileIndex)
          continue;
        uint64_t src_tile = src_sparse->tiles[src_idx].buffer_tile_index;
        uint64_t dst_tile = dst_sparse->tiles[dst_idx].buffer_tile_index;
        if (!ops.empty()) {
          auto &prev = ops.back();
          if (prev.src_tile_offset + prev.tile_count == src_tile &&
              prev.dst_tile_offset + prev.tile_count == dst_tile) {
            prev.tile_count++;
            continue;
          }
        }
        ops.push_back({src_tile, 1, dst_tile});
      }
      if (!ops.empty()) {
        sparse_queue_.copyBufferMappings(
            src_res->buffer->current()->buffer(), dst_res->buffer->current()->buffer(), ops.data(),
            static_cast<uint32_t>(ops.size())
        );
      }
    } else {
      if (sparse_buffer_after_texture_) {
        sparse_queue_.signalEvent(sparse_sync_event_, ++sparse_sync_value_);
        sparse_queue_.waitForEvent(sparse_sync_event_, sparse_sync_value_);
        sparse_buffer_after_texture_ = false;
      }
      sparse_texture_mapped_ = true;

      std::vector<WMTCopySparseTextureMappingOp> ops;
      ops.reserve(region_size->NumTiles);
      for (UINT i = 0; i < region_size->NumTiles; i++) {
        UINT src_idx = src_sparse->getTileIndexFromRegion(*src_region_start_coordinate, *region_size, i);
        UINT dst_idx = dst_sparse->getTileIndexFromRegion(*dst_region_start_coordinate, *region_size, i);
        if (src_idx == kInvalidTileIndex || dst_idx == kInvalidTileIndex)
          continue;
        const auto &s_td = src_sparse->tiles[src_idx];
        const auto &d_td = dst_sparse->tiles[dst_idx];
        if (s_td.is_mtl_tail != d_td.is_mtl_tail) {
          WARN("CopyTileMappings: mismatched tail/non-tail tile copy skipped");
          continue;
        }
        WMTCopySparseTextureMappingOp op{};
        op.src_origin = {s_td.tile_x, s_td.is_mtl_tail ? 0u : s_td.tile_y, s_td.is_mtl_tail ? 0u : s_td.tile_z};
        op.src_size = {1, 1, 1};
        op.src_level = s_td.mtl_level;
        op.src_slice = s_td.array_slice;
        op.dst_level = d_td.mtl_level;
        op.dst_slice = d_td.array_slice;
        op.dst_origin = {d_td.tile_x, d_td.is_mtl_tail ? 0u : d_td.tile_y, d_td.is_mtl_tail ? 0u : d_td.tile_z};
        ops.push_back(op);
      }
      if (!ops.empty()) {
        sparse_queue_.copyTextureMappings(
            src_res->texture->current()->texture(), dst_res->texture->current()->texture(), ops.data(),
            static_cast<uint32_t>(ops.size())
        );
      }
    }

    EndSparseQueueOpsLocked();
  };

  void STDMETHODCALLTYPE
  ExecuteCommandLists(UINT Count, ID3D12CommandList *const *ppCommandLists) {
    /* what was recorded is fixed here: the application may reset a command list as soon as this returns (its
       allocator, which holds the recorded data, only after the GPU has finished) */
    std::vector<EncoderData *> entries;
    entries.reserve(Count);
    for (unsigned i = 0; i < Count; i++)
      entries.push_back(static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i])->entry);
    if (SyncTrace::get().active())
      for (unsigned i = 0; i < Count; i++)
        SyncTrace::get().line(str::format("queue ", (void *)this, " type ", uint32_t(desc_.Type), " Execute ", i, "/", Count,
                                          ": ", DescribeEncoders(entries[i])));
    Submit([this, entries = std::move(entries)]() { EncodeCommandLists(entries); });
  }

  static std::string
  DescribeEncoders(EncoderData *e) {
    static const char names[] = "-cRBCrUFDtTA";
    std::string out;
    for (; e; e = e->next) {
      out += names[uint32_t(e->type)];
      if (e->label && e->type != EncoderType::Render)
        out += str::format("(", e->label, ")");
    }
    return out;
  }

  void
  EncodeCommandLists(const std::vector<EncoderData *> &entries) {
    auto scope = StartCommitting();
    WMT::CommandBuffer cmdbuf = scope.inflight->cmdbuf; // re-read after SplitAfterCompletion()
    /* Encoder labels (the application's PIX events, DXMT pass names) cost a string and a call per pass: only while
       live.txt has label_passes 1 (perf-capture.sh sets it) or with DXMT_PASS_LABELS=1 */
    static bool labels_env = env::getEnvVar("DXMT_PASS_LABELS") == "1";
    bool pass_labels = labels_env || LiveConfig::get().value("label_passes", 0.0f) != 0.0f;
    /* DXMT_MERGE_CLEARS=0: every clear in a pass of its own */
    static bool merge_clears = env::getEnvVar("DXMT_MERGE_CLEARS") != "0";
    std::vector<ClearEncoderData *> pending_clears;
    auto encode_clear = [&](ClearEncoderData *data) {
          {
            WMTRenderPassInfo info;
            WMT::InitializeRenderPassInfo(info);
            if (data->clear_dsv) {
              if (data->clear_dsv & 1) {
                info.depth.clear_depth = data->depth_stencil.first;
                info.depth.texture = data->attachment.texture();
                info.depth.load_action = WMTLoadActionClear;
                info.depth.store_action = WMTStoreActionStore;
                info.depth.depth_plane = data->depth_plane;
              }
              if (data->clear_dsv & 2) {
                info.stencil.clear_stencil = data->depth_stencil.second;
                info.stencil.texture = data->attachment.texture();
                info.stencil.load_action = WMTLoadActionClear;
                info.stencil.store_action = WMTStoreActionStore;
                info.stencil.depth_plane = data->depth_plane;
              }
              info.render_target_width = data->width;
              info.render_target_height = data->height;
            } else {
              info.colors[0].clear_color = data->color;
              info.colors[0].texture = data->attachment.texture();
              info.colors[0].load_action = WMTLoadActionClear;
              info.colors[0].store_action = WMTStoreActionStore;
              info.colors[0].depth_plane = data->depth_plane;
            }
            info.render_target_array_length = data->array_length;
            auto encoder = cmdbuf.renderCommandEncoder(info);
            if (pass_labels)
              encoder.setLabel(WMT::String::string("ClearPass", WMTUTF8StringEncoding));
            encoder.waitForFence(fence_, WMTRenderStageFragment);
            encoder.updateFence(fence_, WMTRenderStageFragment);
            encoder.endEncoding();
          }
    };
    auto flush_pending_clears = [&]() {
      for (auto *c : pending_clears)
        encode_clear(c);
      pending_clears.clear();
    };
    /* A command buffer reaches the GPU only when it is committed, and encoding a whole frame takes about as long as
       the GPU needs for it: committed at the end, the GPU waits all that time. So what has been encoded is committed
       every commit_ms milliseconds (live.txt, 0 = only at the end) and the GPU starts on it while the rest is
       encoded. The encoders are ordered by fences, which hold across the command buffers of a queue. */
    const double commit_ms = LiveConfig::get().value("commit_ms", 0.05f);
    LARGE_INTEGER qpc_frequency, committed_at;
    QueryPerformanceFrequency(&qpc_frequency);
    QueryPerformanceCounter(&committed_at);
    const int64_t commit_ticks = int64_t(commit_ms * 1e-3 * qpc_frequency.QuadPart);
    uint32_t encoders_in_buffer = 0;
    /* looking for an ordering problem, live.txt: commit_queue (1 direct, 2 compute, 4 copy), commit_after and
       commit_before (bit n: encoder type n) limit where buffers are split, commit_hold 1 splits but lets the GPU start
       only when all is encoded, commit_strict 1 orders the pieces with an event as well */
    const uint32_t commit_queue = uint32_t(LiveConfig::get().value("commit_queue", 7.0f));
    const uint32_t commit_after = uint32_t(LiveConfig::get().value("commit_after", 65535.0f));
    const uint32_t commit_before = uint32_t(LiveConfig::get().value("commit_before", 65535.0f));
    const bool commit_strict = LiveConfig::get().value("commit_strict", 0.0f) != 0.0f;
    const bool commit_hold = LiveConfig::get().value("commit_hold", 0.0f) != 0.0f;
    const uint32_t queue_bit = desc_.Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? 1 : desc_.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 2 : 4;
    bool held = false;
    if (commit_hold) {
      held = true;
      cmdbuf.encodeWaitForEvent(hold_event_, ++hold_value_);
    }
    for (EncoderData *entry : entries) {
      EncoderData *current = entry;
      dbgstats::exec_lists++;
      while (current) {
        dbgstats::encoders++;
        if (!pending_clears.empty() && current->type != EncoderType::Clear && current->type != EncoderType::Render &&
            current->type != EncoderType::Null)
          flush_pending_clears();
        switch (current->type) {
        case EncoderType::Null:
          break;
        case EncoderType::Clear: {
          auto data = static_cast<ClearEncoderData *>(current);
          /* a clear right before a render pass (other clears and empty passes between) becomes that pass's load
             action when it clears one of its attachments: no pass of its own, no store and reload of the texture */
          EncoderData *next = current->next;
          while (next && next->type == EncoderType::Null)
            next = next->next;
          if (merge_clears && next && (next->type == EncoderType::Clear || next->type == EncoderType::Render)) {
            pending_clears.push_back(data);
            break;
          }
          flush_pending_clears();
          encode_clear(data);
          break;
        }
        case EncoderType::Render: {
          auto data = static_cast<RenderEncoderData *>(current);
          WMTRenderPassInfo render_pass_info;
          WMT::InitializeRenderPassInfo(render_pass_info);
          {
            for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
              auto &color_data = data->colors[i];
              if (!color_data.attachment)
                continue;
              auto &color_info = render_pass_info.colors[i];
              color_info.texture = color_data.attachment.texture();
              color_info.load_action = color_data.load_action;
              color_info.store_action = color_data.store_action;
              color_info.level = color_data.level;
              color_info.slice = color_data.slice;
              color_info.depth_plane = color_data.depth_plane;
              color_info.clear_color = color_data.clear_color;
              color_info.resolve_texture = color_data.resolve_attachment.texture();
              color_info.resolve_level = color_data.resolve_level;
              color_info.resolve_slice = color_data.resolve_slice;
              color_info.resolve_depth_plane = color_data.resolve_depth_plane;
            }
            if (data->depth.attachment) {
              auto &depth_info = render_pass_info.depth;
              auto &depth_data = data->depth;
              depth_info.texture = depth_data.attachment.texture();
              depth_info.load_action = depth_data.load_action;
              depth_info.store_action = depth_data.store_action;
              depth_info.level = depth_data.level;
              depth_info.slice = depth_data.slice;
              depth_info.depth_plane = depth_data.depth_plane;
              depth_info.clear_depth = depth_data.clear_depth;
            }
            if (data->stencil.attachment) {
              auto &stencil_info = render_pass_info.stencil;
              auto &stencil_data = data->stencil;
              stencil_info.texture = stencil_data.attachment.texture();
              stencil_info.load_action = stencil_data.load_action;
              stencil_info.store_action = stencil_data.store_action;
              stencil_info.level = stencil_data.level;
              stencil_info.slice = stencil_data.slice;
              stencil_info.depth_plane = stencil_data.depth_plane;
              stencil_info.clear_stencil = stencil_data.clear_stencil;
            }
            render_pass_info.default_raster_sample_count = data->default_raster_sample_count;
            render_pass_info.render_target_array_length = data->render_target_array_length;
            render_pass_info.render_target_width = data->render_target_width;
            render_pass_info.render_target_height = data->render_target_height;
            if (data->visibility_buffer) {
              render_pass_info.visibility_buffer = data->visibility_buffer;
            }
          }
          if (!pending_clears.empty()) {
            for (auto *c : pending_clears) {
              bool merged = false;
              bool same_size = c->width == data->render_target_width && c->height == data->render_target_height &&
                               c->array_length == data->render_target_array_length;
              auto tex = c->attachment.texture().handle;
              if (same_size && !c->clear_dsv) {
                for (auto &color_info : render_pass_info.colors) {
                  if (color_info.texture == tex && color_info.level == 0 && color_info.slice == 0 &&
                      color_info.depth_plane == c->depth_plane) {
                    color_info.load_action = WMTLoadActionClear;
                    color_info.clear_color = c->color;
                    merged = true;
                    break;
                  }
                }
              } else if (same_size) {
                bool depth_ok = !(c->clear_dsv & 1) ||
                                (render_pass_info.depth.texture == tex && render_pass_info.depth.level == 0 &&
                                 render_pass_info.depth.slice == 0);
                bool stencil_ok = !(c->clear_dsv & 2) ||
                                  (render_pass_info.stencil.texture == tex && render_pass_info.stencil.level == 0 &&
                                   render_pass_info.stencil.slice == 0);
                if (depth_ok && stencil_ok) {
                  if (c->clear_dsv & 1) {
                    render_pass_info.depth.load_action = WMTLoadActionClear;
                    render_pass_info.depth.clear_depth = c->depth_stencil.first;
                  }
                  if (c->clear_dsv & 2) {
                    render_pass_info.stencil.load_action = WMTLoadActionClear;
                    render_pass_info.stencil.clear_stencil = c->depth_stencil.second;
                  }
                  merged = true;
                }
              }
              if (!merged)
                encode_clear(c); /* before this pass, which may read it */
              else
                dbgstats::merged_clears++;
            }
            pending_clears.clear();
          }
          if (data->cmd_prepass_tail != (wmtcmd_base *)&data->cmd_prepass_head) {
            auto prepass = cmdbuf.computeCommandEncoder(false);
            if (pass_labels)
              prepass.setLabel(WMT::String::string("ExecuteIndirect prepass", WMTUTF8StringEncoding));
            prepass.waitForFence(fence_);
            prepass.encodeCommands(&data->cmd_prepass_head);
            prepass.updateFence(fence_);
            prepass.endEncoding();
          }
          WMT::RenderCommandEncoder encoder;
          static const bool serial_compute = env::getEnvVar("DXMT_SERIAL_COMPUTE") == "1";
          if (data->end_timestamp_heap) {
            WMTSampleBufferAttachmentInfo attachment{};
            attachment.sample_buffer = data->end_timestamp_heap->TimestampSamples;
            attachment.start_of_encoder_sample_index = ~0ull;
            attachment.end_of_encoder_sample_index = data->end_timestamp_index;
            encoder = cmdbuf.renderCommandEncoderWithSampleBuffers(
                render_pass_info, data->sample_positions, data->num_sample_positions, &attachment, 1
            );
            data->end_timestamp_heap->LastSampleSeq.store(scope.seq, std::memory_order_relaxed);
            dbgstats::timestamp_samples++;
          } else {
            encoder =
                cmdbuf.renderCommandEncoder(render_pass_info, data->sample_positions, data->num_sample_positions);
          }
          if (data->label)
            if (pass_labels)
              encoder.setLabel(WMT::String::string(data->label, WMTUTF8StringEncoding));
          encoder.waitForFence(
              fence_, WMTRenderStages(WMTRenderStageVertex | WMTRenderStageObject | WMTRenderStageMesh)
          );
          encoder.encodeCommands(&data->cmd_head);
          encoder.updateFence(fence_, WMTRenderStageFragment);
          encoder.endEncoding();
          break;
        }
        case EncoderType::Blit: {
          auto data = static_cast<BlitEncoderData *>(current);
          WMT::BlitCommandEncoder encoder;
          if (data->end_timestamp_heap) {
            WMTSampleBufferAttachmentInfo attachment{};
            attachment.sample_buffer = data->end_timestamp_heap->TimestampSamples;
            attachment.start_of_encoder_sample_index = ~0ull;
            attachment.end_of_encoder_sample_index = data->end_timestamp_index;
            encoder = cmdbuf.blitCommandEncoderWithSampleBuffers(&attachment, 1);
            data->end_timestamp_heap->LastSampleSeq.store(scope.seq, std::memory_order_relaxed);
            dbgstats::timestamp_samples++;
          } else {
            encoder = cmdbuf.blitCommandEncoder();
          }
          if (data->label)
            if (pass_labels)
              encoder.setLabel(WMT::String::string(data->label, WMTUTF8StringEncoding));
          encoder.waitForFence(fence_);
          encoder.encodeCommands(&data->cmd_head);
          encoder.updateFence(fence_);
          encoder.endEncoding();
          break;
        }
        case EncoderType::Compute: {
          auto data = static_cast<ComputeEncoderData *>(current);
          WMT::ComputeCommandEncoder encoder;
          if (data->end_timestamp_heap) {
            WMTSampleBufferAttachmentInfo attachment{};
            attachment.sample_buffer = data->end_timestamp_heap->TimestampSamples;
            attachment.start_of_encoder_sample_index = ~0ull;
            attachment.end_of_encoder_sample_index = data->end_timestamp_index;
            encoder = cmdbuf.computeCommandEncoderWithSampleBuffers(&attachment, 1, !serial_compute);
            data->end_timestamp_heap->LastSampleSeq.store(scope.seq, std::memory_order_relaxed);
            dbgstats::timestamp_samples++;
          } else {
            /* concurrent: dispatches are ordered by the memory barriers that D3D12 barriers become */
            encoder = cmdbuf.computeCommandEncoder(!serial_compute);
          }
          if (data->label)
            if (pass_labels)
              encoder.setLabel(WMT::String::string(data->label, WMTUTF8StringEncoding));
          encoder.waitForFence(fence_);
          encoder.encodeCommands(&data->cmd_head);
          encoder.updateFence(fence_);
          encoder.endEncoding();
          break;
        }
        case EncoderType::Resolve: {
          auto data = static_cast<ResolveEncoderData *>(current);

          WMTRenderPassInfo info;
          WMT::InitializeRenderPassInfo(info);
          if (data->depth) {
            info.depth.texture = data->src.texture();
            info.depth.load_action = WMTLoadActionLoad;
            info.depth.store_action = WMTStoreActionStoreAndMultisampleResolve;
            info.colors[0].resolve_texture = data->dst.texture(); // depth resolve target, see winemetal
          } else {
            info.colors[0].texture = data->src.texture();
            info.colors[0].load_action = WMTLoadActionLoad;
            info.colors[0].store_action = WMTStoreActionStoreAndMultisampleResolve;
            info.colors[0].resolve_texture = data->dst.texture();
          }

          auto encoder = cmdbuf.renderCommandEncoder(info);
          encoder.waitForFence(fence_, WMTRenderStageFragment);
          if (pass_labels)
            encoder.setLabel(WMT::String::string("ResolvePass", WMTUTF8StringEncoding));
          encoder.updateFence(fence_, WMTRenderStageFragment);
          encoder.endEncoding();

          break;
        }
        case EncoderType::AccelerationStructure: {
          auto data = static_cast<AccelerationStructureEncoderData *>(current);
          auto encoder = cmdbuf.accelerationStructureCommandEncoder();
          if (data->label)
            if (pass_labels)
              encoder.setLabel(WMT::String::string(data->label, WMTUTF8StringEncoding));
          encoder.waitForFence(fence_);
          encoder.encodeCommands(&data->cmd_head);
          encoder.updateFence(fence_);
          encoder.endEncoding();
          break;
        }
        case EncoderType::SampleTimestamp: {
          auto data = static_cast<SampleTimestampEncoderData *>(current);
          WMTSampleBufferAttachmentInfo attachment{};
          attachment.sample_buffer = data->heap->TimestampSamples;
          attachment.start_of_encoder_sample_index = ~0ull; /* MTLCounterDontSample */
          attachment.end_of_encoder_sample_index = data->index;
          auto encoder = cmdbuf.blitCommandEncoderWithSampleBuffers(&attachment, 1);
          if (pass_labels)
            encoder.setLabel(WMT::String::string("SampleTimestamp", WMTUTF8StringEncoding));
          encoder.waitForFence(fence_);
          /* sample buffer attachments are ignored on an empty blit encoder */
          struct wmtcmd_blit_fillbuffer fill;
          fill.next.set(nullptr);
          fill.type = WMTBlitCommandFillBuffer;
          fill.buffer = timestamp_dummy_buffer_;
          fill.offset = 0;
          fill.length = 4;
          fill.value = 0;
          MTLBlitCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)&fill);
          encoder.updateFence(fence_);
          encoder.endEncoding();
          data->heap->LastSampleSeq.store(scope.seq, std::memory_order_relaxed);
          dbgstats::timestamp_samples++;
          break;
        }
        case EncoderType::ResolveTimestamps: {
          auto data = static_cast<ResolveTimestampsEncoderData *>(current);
          if (data->cpu_dst) {
            /* readback destination: resolved on the CPU when this command buffer completes, no GPU wait */
            scope.inflight->cpu_resolves.push_back(
                {WMT::CounterSampleBuffer{data->heap->TimestampSamples.handle}, data->start, data->count, data->cpu_dst, 1}
            );
            cpu_resolve_seq_.store(scope.seq, std::memory_order_release);
            dbgstats::timestamp_resolves++;
            break;
          }
          /* GPU-only destination: the samples are resolved on the CPU into the heap's shared staging buffer (now if
           * they have completed, else by the completion thread before the GPU continues), then copied on the GPU */
          constexpr uint32_t kStride = MTLD3D12QueryHeap::kTimestampResolveStride / sizeof(uint64_t);
          CpuTimestampResolve job{
              WMT::CounterSampleBuffer{data->heap->TimestampSamples.handle}, data->start, data->count,
              data->heap->TimestampResolvedCpu + uint64_t(data->start) * kStride, kStride
          };
          if (data->heap->LastSampleSeq.load(std::memory_order_relaxed) >
              completed_cmdbuf_seq_.load(std::memory_order_acquire)) {
            scope.inflight->cpu_resolves.push_back(job);
            scope.SplitAfterCompletion();
            cmdbuf = scope.inflight->cmdbuf;
            dbgstats::timestamp_splits++;
          } else {
            for (uint32_t i = 0; i < job.count; i++)
              job.samples.resolveCounterRange(job.start + i, 1, job.dst + uint64_t(i) * kStride, sizeof(uint64_t));
          }
          auto encoder = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            encoder.setLabel(WMT::String::string("ResolveTimestamps", WMTUTF8StringEncoding));
          encoder.waitForFence(fence_);
          small_vector<wmtcmd_blit_copy_from_buffer_to_buffer, 16> copies(data->count);
          for (uint32_t i = 0; i < data->count; i++) {
            auto &c = copies[i];
            c.type = WMTBlitCommandCopyFromBufferToBuffer;
            c.next.set(i + 1 < data->count ? (void *)&copies[i + 1] : nullptr);
            c.src = data->heap->TimestampResolved;
            c.src_offset = uint64_t(data->start + i) * MTLD3D12QueryHeap::kTimestampResolveStride;
            c.dst = data->dst_buffer;
            c.dst_offset = data->dst_offset + uint64_t(i) * sizeof(uint64_t);
            c.copy_length = sizeof(uint64_t);
          }
          MTLBlitCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)copies.data());
          encoder.updateFence(fence_);
          encoder.endEncoding();
          break;
        }
        case EncoderType::FrameInterpolate: {
          auto data = static_cast<FrameInterpolateEncoderData *>(current);
          auto begin = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            begin.setLabel(WMT::String::string("BeginFrameInterpolation", WMTUTF8StringEncoding));
          begin.waitForFence(fence_);
          begin.updateFence(data->fence);
          begin.endEncoding();
          auto props = data->props;
          props.color = data->color.texture();
          props.prev_color = data->prev_color.handle;
          props.depth = data->depth.texture();
          props.motion = data->fixed_motion ? data->fixed_motion.handle : data->motion.texture();
          props.output = data->output_override ? data->output_override.handle : data->output.texture();
          props.ui = data->ui.texture();
          props.fence = data->fence;
          cmdbuf.encodeFrameInterpolation(data->interpolator, props);
          auto end = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            end.setLabel(WMT::String::string("EndFrameInterpolation", WMTUTF8StringEncoding));
          end.waitForFence(data->fence);
          if (data->next_color && data->color_width && data->color_height) {
            struct wmtcmd_blit_copy_from_texture_to_texture cp{};
            cp.next.set(nullptr);
            cp.type = WMTBlitCommandCopyFromTextureToTexture;
            cp.src = data->color.texture();
            cp.src_level = 0;
            cp.src_slice = 0;
            cp.src_origin = {0, 0, 0};
            cp.src_size = {data->color_width, data->color_height, 1};
            cp.dst = data->next_color;
            cp.dst_level = 0;
            cp.dst_slice = 0;
            cp.dst_origin = {0, 0, 0};
            MTLBlitCommandEncoder_encodeCommands(end, (const struct wmtcmd_base *)&cp);
          }
          end.updateFence(fence_);
          end.endEncoding();
          break;
        }
        case EncoderType::TemporalDenoisedUpscale: {
          auto data = static_cast<TemporalDenoisedUpscaleEncoderData *>(current);
          auto begin = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            begin.setLabel(WMT::String::string("BeginDenoisedScaler", WMTUTF8StringEncoding));
          begin.waitForFence(fence_);
          begin.updateFence(data->fence);
          begin.endEncoding();
          auto props = data->props;
          props.color = data->clean_color ? data->clean_color.handle : data->color.texture();
          props.output = data->output.texture();
          props.depth = data->depth.texture();
          props.motion = data->motion.texture();
          props.exposure = data->exposure.texture();
          props.diffuse_albedo = data->diffuse_albedo.texture();
          props.specular_albedo = data->specular_albedo.texture();
          props.normal = data->normal.texture();
          props.roughness = data->roughness.texture();
          props.specular_hit_distance = data->specular_hit_distance.texture();
          props.reactive_mask = data->reactive_mask.texture();
          props.fence = data->fence;
          cmdbuf.encodeTemporalDenoisedScale(data->scaler, props);
          auto end = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            end.setLabel(WMT::String::string("EndDenoisedScaler", WMTUTF8StringEncoding));
          end.waitForFence(data->fence);
          end.updateFence(fence_);
          end.endEncoding();
          break;
        }
        case EncoderType::TemporalUpscale: {
          auto data = static_cast<TemporalUpscaleEncoderData *>(current);
          std::function<void()> dump_after_scale;
          if (auto dump_dir = env::getEnvVar("DXMT_DLSS_DUMP"); !dump_dir.empty()) {
            /* debug: with the file <dir>now.flag present, writes the upscaler's input to <dir>dlss_in_<n>.bin
               (u32 width, height, pixel format, then the pixels) */
            auto flag_path = dump_dir + "now.flag";
            if (FILE *flag = fopen(flag_path.c_str(), "rb")) {
              fclose(flag);
              remove(flag_path.c_str());
              static std::atomic<uint32_t> dump_index{0};
              uint32_t index = dump_index.fetch_add(1);
              auto dump_texture = [&, dump_dir, index](WMT::Texture src, const char *name) {
                uint32_t w = src.width(), h = src.height(), fmt = (uint32_t)src.pixelFormat();
                uint32_t depth = std::max<uint32_t>(src.depth(), 1);
                uint32_t bpp = fmt == WMTPixelFormatRGBA16Float ? 8
                               : fmt == WMTPixelFormatRGBA32Float ? 16
                               : fmt == WMTPixelFormatRG32Float ? 8
                               : (fmt == WMTPixelFormatR16Float || fmt == WMTPixelFormatR16Unorm) ? 2
                               : fmt == WMTPixelFormatR8Unorm ? 1 : 4;
                WMTBufferInfo binfo{};
                binfo.length = uint64_t(w) * h * depth * bpp;
                binfo.options = WMTResourceStorageModeShared;
                auto dump_buffer = device_->GetMTLDevice().newBuffer(binfo);
                if (!dump_buffer)
                  return;
                auto copy = cmdbuf.blitCommandEncoder();
                copy.waitForFence(fence_);
                wmtcmd_blit_nop head{};
                head.type = WMTBlitCommandNop;
                head.next.set(0);
                wmtcmd_blit_copy_from_texture_to_buffer_withblitoption cmd{};
                cmd.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
                cmd.next.set(0);
                cmd.src = src.handle;
                cmd.slice = 0;
                cmd.level = 0;
                cmd.options = fmt == WMTPixelFormatDepth32Float ? WMTBlitOptionDepthFromDepthStencil : WMTBlitOptionNone;
                cmd.origin = {0, 0, 0};
                cmd.size = {w, h, depth};
                cmd.dst = dump_buffer.handle;
                cmd.offset = 0;
                cmd.bytes_per_row = w * bpp;
                cmd.bytes_per_image = depth > 1 ? w * h * bpp : 0;
                head.next.set(&cmd);
                copy.encodeCommands(&head);
                copy.updateFence(fence_);
                copy.endEncoding();
                auto path = str::format(dump_dir, name, index, ".bin");
                void *mem = binfo.memory.ptr;
                std::thread([=]() mutable {
                  /* the command buffer's handle may be gone by now; frames take far less than this */
                  std::this_thread::sleep_for(std::chrono::seconds(5));
                  if (FILE *f = fopen(path.c_str(), "wb")) {
                    uint32_t hdr[3] = {w, h * depth, fmt};
                    fwrite(hdr, 4, 3, f);
                    fwrite(mem, 1, size_t(w) * h * depth * bpp, f);
                    fclose(f);
                  }
                  (void)dump_buffer;
                }).detach();
                WARN("DLSS dump queued: ", path, " format ", fmt);
              };
              dump_after_scale = [dump_texture, data]() { dump_texture(data->output.texture(), "dlss_out_"); };
              {
                std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
                uint32_t n = 0;
                for (auto &buf : g_small_buffers) {
                  auto *alloc = buf->current();
                  if (!alloc)
                    continue;
                  WMT::Buffer src = alloc->buffer();
                  uint64_t len = alloc->length();
                  if (!src || len == 0 || len > 4096)
                    continue;
                  WMTBufferInfo binfo{};
                  binfo.length = len;
                  binfo.options = WMTResourceStorageModeShared;
                  auto dump_buffer = device_->GetMTLDevice().newBuffer(binfo);
                  if (!dump_buffer)
                    continue;
                  auto copy = cmdbuf.blitCommandEncoder();
                  copy.waitForFence(fence_);
                  wmtcmd_blit_nop head{};
                  head.type = WMTBlitCommandNop;
                  head.next.set(0);
                  wmtcmd_blit_copy_from_buffer_to_buffer cmd{};
                  cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
                  cmd.next.set(0);
                  cmd.src = src.handle;
                  cmd.src_offset = 0;
                  cmd.dst = dump_buffer.handle;
                  cmd.dst_offset = 0;
                  cmd.copy_length = len;
                  head.next.set(&cmd);
                  copy.encodeCommands(&head);
                  copy.updateFence(fence_);
                  copy.endEncoding();
                  auto path = str::format(dump_dir, "buf_", n++, "_", len, "_", index, ".bin");
                  void *mem = binfo.memory.ptr;
                  std::thread([=]() mutable {
                    std::this_thread::sleep_for(std::chrono::seconds(5));
                    if (FILE *f = fopen(path.c_str(), "wb")) {
                      fwrite(mem, 1, size_t(len), f);
                      fclose(f);
                    }
                    (void)dump_buffer;
                  }).detach();
                }
              }
              dump_texture(data->input.texture(), "dlss_in_");
              dump_texture(data->depth.texture(), "dlss_depth_");
              dump_texture(data->motion.texture(), "dlss_mv_");
              {
                std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
                uint32_t n = 0;
                for (auto &tex : g_tiny_textures) {
                  TextureViewRef view;
                  view = tex->view(tex->fullView);
                  WMT::Texture mtl = view.texture();
                  if (!mtl)
                    continue;
                  dump_texture(mtl, str::format("tiny_", n++, "_", mtl.width(), "x", mtl.height(), "x", mtl.depth(), "_").c_str());
                }
              }
            }
          }
          auto begin = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            begin.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
          begin.waitForFence(fence_);
          begin.updateFence(data->scaler->fence());
          begin.endEncoding();
          WMT::Texture scale_input = data->input.texture();
          if (data->clean_input)
            scale_input = data->clean_input;
          cmdbuf.encodeTemporalScale(
              data->scaler->scaler(), scale_input, data->output.texture(), data->depth.texture(),
              data->motion.texture(), data->exposure.texture(), data->scaler->fence(), data->props
          );
          auto end = cmdbuf.blitCommandEncoder();
          if (pass_labels)
            end.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
          end.waitForFence(data->scaler->fence());
          end.updateFence(fence_);
          end.endEncoding();
          if (dump_after_scale)
            dump_after_scale();
          break;
        }
        }
        const uint32_t done_type = uint32_t(current->type);
        current = current->next;
        /* not between a clear and the pass it becomes the load action of */
        if (commit_ticks > 0 && current && (commit_queue & queue_bit) && (commit_after >> done_type & 1) &&
            (commit_before >> uint32_t(current->type) & 1) && current->type != EncoderType::Null && pending_clears.empty() &&
            ++encoders_in_buffer >= 4) {
          LARGE_INTEGER now;
          QueryPerformanceCounter(&now);
          if (now.QuadPart - committed_at.QuadPart >= commit_ticks) {
            if (held && inflight_cmdbuf_count_.load(std::memory_order_acquire) > kCommandQueueSize / 2) {
              hold_event_.signalValue(hold_value_);
              held = false;
            }
            if (commit_strict)
              cmdbuf.encodeSignalEvent(strict_event_, ++strict_value_);
            scope.CommitAndContinue();
            cmdbuf = scope.inflight->cmdbuf;
            if (commit_strict)
              cmdbuf.encodeWaitForEvent(strict_event_, strict_value_);
            committed_at = now;
            encoders_in_buffer = 0;
          }
        }
      }
      flush_pending_clears();
    }
    if (held)
      hold_event_.signalValue(hold_value_);
  };

  /* queue-level PIX events label the command buffers submitted inside them */
  void STDMETHODCALLTYPE SetMarker(UINT metadata, const void *data, UINT size) {
    Submit([this, name = DecodePixEventName(metadata, data, size)]() {
      std::lock_guard<dxmt::mutex> lock(mutex_commit_);
      queue_marker_ = name;
    });
  };

  void STDMETHODCALLTYPE BeginEvent(UINT metadata, const void *data, UINT size) {
    Submit([this, name = DecodePixEventName(metadata, data, size)]() {
      std::lock_guard<dxmt::mutex> lock(mutex_commit_);
      queue_events_.push_back(name);
    });
  };

  void STDMETHODCALLTYPE EndEvent() {
    Submit([this]() {
      std::lock_guard<dxmt::mutex> lock(mutex_commit_);
      if (!queue_events_.empty())
        queue_events_.pop_back();
    });
  };

  std::vector<std::string> queue_events_;
  std::string queue_marker_;

  HRESULT STDMETHODCALLTYPE
  Signal(ID3D12Fence *pFence, UINT64 Value) {
    if (device_->DeviceRemovedReason() != S_OK)
      return DXGI_ERROR_DEVICE_REMOVED;
    /* translated now, in the order of the game's calls; the queues encode in any order (see Fence) */
    auto &fence_now = static_cast<MTLD3D12Fence *>(pFence)->fence;
    uint64_t metal_value = fence_now->prepareSignal(Value);
    if (SyncTrace::get().active())
      SyncTrace::get().line(str::format("queue ", (void *)this, " type ", uint32_t(desc_.Type), " Signal fence ",
                                        (void *)fence_now.ptr(), " = ", Value, " metal ", metal_value, " (event at ",
                                        fence_now->metalValue(), ")"));
    if (!metal_value)
      return S_OK;
    Submit([this, fence = fence_now, metal_value]() {
      auto scope = StartCommitting();
      auto &cmdbuf = scope.inflight->cmdbuf;
      if (cpu_resolve_seq_.load(std::memory_order_acquire) > completed_cmdbuf_seq_.load(std::memory_order_acquire)) {
        /* timestamps resolved on the CPU for earlier work are written by the completion thread, which handles
         * command buffers in order: signal from there, after them */
        scope.inflight->cpu_fence_signals.push_back({fence, metal_value});
        return;
      }
      fence->signalMetal(cmdbuf, metal_value);
    });
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  Wait(ID3D12Fence *pFence, UINT64 Value) {
    auto &fence_now = static_cast<MTLD3D12Fence *>(pFence)->fence;
    if (SyncTrace::get().active())
      SyncTrace::get().line(str::format("queue ", (void *)this, " type ", uint32_t(desc_.Type), " Wait   fence ",
                                        (void *)fence_now.ptr(), " = ", Value, " metal ", fence_now->toMetal(Value),
                                        " (event at ", fence_now->metalValue(), ")"));
    Submit([this, fence = fence_now, metal_value = fence_now->toMetal(Value)]() {
      auto scope = StartCommitting();
      fence->waitMetal(scope.inflight->cmdbuf, metal_value);
    });
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetTimestampFrequency(UINT64 *pFrequency) {
    if (!pFrequency)
      return E_INVALIDARG;
    /* Metal timestamp counters on Apple silicon are nanoseconds (mach absolute time) */
    *pFrequency = 1000000000ULL;
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetClockCalibration(UINT64 *gpu_timestamp, UINT64 *cpu_timestamp) {
    /* GPU clock from Metal; the QPC value is the midpoint of the interval enclosing the Metal sample */
    LARGE_INTEGER before{}, after{};
    uint64_t metal_cpu = 0, metal_gpu = 0;
    QueryPerformanceCounter(&before);
    device_->GetMTLDevice().sampleTimestamps(&metal_cpu, &metal_gpu);
    QueryPerformanceCounter(&after);
    if (gpu_timestamp)
      *gpu_timestamp = metal_gpu;
    if (cpu_timestamp)
      *cpu_timestamp = static_cast<UINT64>(before.QuadPart + (after.QuadPart - before.QuadPart) / 2);
    return S_OK;
  };

  D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_COMMAND_QUEUE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) {
    return dxmt::CreateSwapChain(pFactory, device_, this, hWnd, pDesc, pFullscreenDesc, ppSwapChain);
  }

  void
  DrainSubmissions() override {
    if (GetCurrentThreadId() == submit_thread_id_.load(std::memory_order_acquire))
      return; /* the operations before this one are done by definition */
    std::unique_lock<dxmt::mutex> lock(submit_mutex_);
    uint64_t target = submit_posted_count_;
    submit_done_.wait(lock, [this, target] { return submit_done_count_ >= target; });
  }

  void
  WaitUntilGPUIdle() override {
    DrainSubmissions();
    uint64_t target = 0;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_commit_);
      uint64_t next_seq = inflight_cmdbuf_seq_.load(std::memory_order_acquire);
      target = next_seq > 1 ? next_seq - 1 : 0;
    }
    if (!target)
      return;
    for (;;) {
      uint64_t cur = completed_cmdbuf_seq_.load(std::memory_order_acquire);
      if (cur >= target)
        break;
      completed_cmdbuf_seq_.wait(cur, std::memory_order_acquire);
    }
  }

  HRESULT
  Present(
      Presenter *presenter, ID3D12Resource *backbuffer, HANDLE hLantecyWaitable, double after,
      PresentStatistics *stats
  ) {
    SyncTrace::get().frame();
    {
      /* one frame ahead at most: wait for the previous Present to have been encoded */
      std::unique_lock<dxmt::mutex> lock(submit_mutex_);
      submit_done_.wait(lock, [this] { return presents_pending_ == 0; });
      presents_pending_ = 1;
    }
    Submit([this, presenter = Rc<Presenter>(presenter), backbuffer = Com<ID3D12Resource>(backbuffer), hLantecyWaitable,
            after, stats]() {
      EncodePresent(presenter.ptr(), backbuffer.ptr(), hLantecyWaitable, after, stats);
      {
        std::lock_guard<dxmt::mutex> lock(submit_mutex_);
        presents_pending_ = 0;
      }
      submit_done_.notify_all();
    });
    return S_OK;
  }

  void
  EncodePresent(
      Presenter *presenter, ID3D12Resource *backbuffer, HANDLE hLantecyWaitable, double after,
      PresentStatistics *stats
  ) {
    device_->CommitResidencyIfDirty(true);
    auto scope = StartCommitting();
    auto &cmdbuf = scope.inflight->cmdbuf;

    auto g = reinterpret_cast<MTLD3D12Resource *>(backbuffer);
    auto &view = g->texture->view(g->texture->fullView);

    if (auto dump_dir = env::getEnvVar("DXMT_DLSS_DUMP"); !dump_dir.empty()) {
      /* debug: with the file <dir>present.flag, writes the finished frame (back buffer) to <dir>final_<n>.bin */
      {
        /* trace flag: <dir>trace.flag turns the dispatch/draw trace on for the next frame (1 = armed, 2 = tracing) */
        int s = g_trace_dispatch.load();
        if (s == 2)
          g_trace_dispatch.store(0);
        else if (s == 1)
          g_trace_dispatch.store(2);
        else if (FILE *tf = fopen((dump_dir + "trace.flag").c_str(), "rb")) {
          fclose(tf);
          remove((dump_dir + "trace.flag").c_str());
          g_trace_dispatch.store(1);
        }
      }
      auto flag_path = dump_dir + "present.flag";
      if (FILE *flag = fopen(flag_path.c_str(), "rb")) {
        fclose(flag);
        remove(flag_path.c_str());
        static std::atomic<uint32_t> final_index{0};
        WMT::Texture src = view.texture;
        {
          std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
          uint32_t total = std::min<uint32_t>(g_debug_draw_next, 4096);
          WARN("final frame: target handle ", src.handle, ", ", total, " recorded draws; draws to it, newest last:");
          for (uint32_t i = 0; i < total; i++) {
            auto &r = g_debug_draws[(g_debug_draw_next - total + i) % 4096];
            if (r.target == src.handle)
              WARN("  final-draw #", i, " pso ", r.pso_id, " ps ", std::hex, r.ps_hash, " vs ", r.vs_hash, std::dec, " ", r.width,
                   "x", r.height);
          }
          for (uint32_t i = total > 40 ? total - 40 : 0; i < total; i++) {
            auto &r = g_debug_draws[(g_debug_draw_next - total + i) % 4096];
            WARN("  last-draw #", i, " pso ", r.pso_id, " ps ", std::hex, r.ps_hash, " target ", r.target, std::dec, " ", r.width,
                 "x", r.height);
          }
        }
        std::vector<uint64_t> targets{src.handle};
        {
          std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
          uint32_t total = std::min<uint32_t>(g_debug_draw_next, 4096);
          for (uint32_t i = total; i-- > 0 && targets.size() < 4;) {
            auto &r = g_debug_draws[(g_debug_draw_next - total + i) % 4096];
            if (r.target && std::find(targets.begin(), targets.end(), r.target) == targets.end())
              targets.push_back(r.target);
          }
        }
        uint32_t final_n = final_index.fetch_add(1);
        {
          /* every texture of the output's size (the title's frame is one of them) */
          std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
          for (auto &tex : g_output_size_textures) {
            TextureViewRef view;
            view = tex->view(tex->fullView);
            WMT::Texture mtl = view.texture();
            if (mtl && std::find(targets.begin(), targets.end(), mtl.handle) == targets.end())
              targets.push_back(mtl.handle);
          }
        }
        for (size_t ti = 0; ti < targets.size(); ti++) {
          WMT::Texture tex;
          tex.handle = targets[ti];
          uint32_t w = tex.width(), h = tex.height(), fmt = (uint32_t)tex.pixelFormat();
          if (ti > 0 && (w < 40))
            continue;
          uint32_t bpp = 0;
          switch (fmt) {
          case 10: bpp = 1; break;
          case 20: case 25: bpp = 2; break;
          case 55: case 65: case 70: case 71: case 80: case 81: case 90: case 91: case 92: case 93: case 94: bpp = 4; break;
          case 105: case 115: bpp = 8; break;
          case 125: bpp = 16; break;
          default: break;
          }
          if (!bpp)
            continue;
          WMTBufferInfo binfo{};
          binfo.length = uint64_t(w) * h * bpp;
          binfo.options = WMTResourceStorageModeShared;
          auto dump_buffer = device_->GetMTLDevice().newBuffer(binfo);
          if (!dump_buffer)
            continue;
          auto copy = cmdbuf.blitCommandEncoder();
          copy.waitForFence(fence_);
          wmtcmd_blit_nop head{};
          head.type = WMTBlitCommandNop;
          head.next.set(0);
          wmtcmd_blit_copy_from_texture_to_buffer_withblitoption cmd{};
          cmd.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
          cmd.next.set(0);
          cmd.src = tex.handle;
          cmd.slice = 0;
          cmd.level = 0;
          cmd.options = WMTBlitOptionNone;
          cmd.origin = {0, 0, 0};
          cmd.size = {w, h, 1};
          cmd.dst = dump_buffer.handle;
          cmd.offset = 0;
          cmd.bytes_per_row = w * bpp;
          cmd.bytes_per_image = 0;
          head.next.set(&cmd);
          copy.encodeCommands(&head);
          copy.updateFence(fence_);
          copy.endEncoding();
          {
            std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
            uint32_t total = std::min<uint32_t>(g_debug_draw_next, 4096), shown = 0, count = 0;
            std::string who;
            for (uint32_t i = total; i-- > 0;) {
              auto &r = g_debug_draws[(g_debug_draw_next - total + i) % 4096];
              if (r.target != tex.handle)
                continue;
              count++;
              if (shown < 3) {
                who += str::format(" [pso ", r.pso_id, " ps ", std::hex, r.ps_hash, " vs ", r.vs_hash, std::dec, "]");
                shown++;
              }
            }
            WARN("final dump t", ti, " handle ", tex.handle, " fmt ", fmt, " ", w, "x", h, " draws-to-it ", count, who);
          }
          auto path = str::format(dump_dir, "final_", final_n, "_t", ti, ".bin");
          void *mem = binfo.memory.ptr;
          std::thread([=]() mutable {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            if (FILE *f = fopen(path.c_str(), "wb")) {
              uint32_t hdr[3] = {w, h, fmt};
              fwrite(hdr, 4, 3, f);
              fwrite(mem, 1, size_t(w) * h * bpp, f);
              fclose(f);
            }
            (void)dump_buffer;
          }).detach();
          WARN("final frame dump queued: ", path, " format ", fmt);
        }
      }
    }

    auto state = presenter->synchronizeLayerProperties();
    auto drawable = presenter->encodeCommands(
        cmdbuf, view.texture, state.metadata,
        [&](auto encoder) { encoder.waitForFence(fence_, WMTRenderStageFragment); },
        [&](auto encoder) { encoder.updateFence(fence_, WMTRenderStageFragment); }
    );

    if (after > 0)
      cmdbuf.presentDrawableAfterMinimumDuration(drawable, after);
    else
      cmdbuf.presentDrawable(drawable);
    scope.inflight->semaphore = hLantecyWaitable;
    scope.inflight->present_stats = stats;

    if (DebugPsoFilter::get().enabled()) {
      static uint64_t last_tick = GetTickCount64(), frames = 0;
      static int64_t last[12] = {};
      frames++;
      uint64_t now = GetTickCount64();
      if (now - last_tick >= 5000) {
        using namespace dbgstats;
        int64_t cur[12] = {encoders.load(), exec_lists.load(), draws.load(), icbs.load(), native_indirect.load(),
                           pso_variants.load(), residency_commits.load(), timestamp_samples.load(),
                           timestamp_resolves.load(), timestamp_splits.load(), 0, 0};
        double f = double(frames);
        WARN("stats: fps=", f * 1000.0 / double(now - last_tick), " per-frame encoders=", (cur[0] - last[0]) / f,
             " lists=", (cur[1] - last[1]) / f, " draws=", (cur[2] - last[2]) / f, " icbs=", (cur[3] - last[3]) / f,
             " native_ind=", (cur[4] - last[4]) / f, " | variants_total=", cur[5], " residency_live=",
             residency_live.load(), " res_commits/s=", (cur[6] - last[6]) * 1000.0 / double(now - last_tick),
             " metal_alloc_MB=", device_->GetMTLDevice().currentAllocatedSize() >> 20, " | ts samples=",
             (cur[7] - last[7]) / f, " resolves=", (cur[8] - last[8]) / f, " splits=", (cur[9] - last[9]) / f);
        memcpy(last, cur, sizeof(last));
        last_tick = now;
        frames = 0;
      }
    }
  }
};

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue) {
  auto command_queue = Com(new MTLD3D12CommandQueueImpl(pDevice));
  HRESULT hr = command_queue->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  return command_queue->QueryInterface(riid, ppCommandQueue);
};

} // namespace dxmt