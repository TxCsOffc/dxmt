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
#include "d3d12.h"
#include "thread.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace dxmt {

class MTLD3D12Device;
class BufferAllocation;

struct ASRecord {
  WMT::Reference<WMT::AccelerationStructure> mtl_as;
  uint64_t gpu_resource_id = 0;
  uint64_t size = 0;
  uint64_t va = 0;
  uint64_t backing_va_start = 0;
  uint64_t backing_va_end = 0;
  bool is_tlas = false;
  WMT::Reference<WMT::Buffer> sidecar;
  uint64_t sidecar_gpu_addr = 0;
  uint32_t sidecar_capacity = 0;
  uint32_t instance_count = 0;
  bool allow_update = false;
  uint32_t built_geom_count = 0;
};

struct alignas(8) DXMTSerializedASHeader {
  D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER identifier; // 32 bytes
  uint64_t serialized_size;                                    // 8 bytes
  uint64_t deserialized_size;                                  // 8 bytes
  uint64_t num_blas_ptrs;                                      // 8 bytes
  uint64_t magic_serial_id;                                    // 8 bytes -> total 64 bytes
};
static_assert(sizeof(DXMTSerializedASHeader) == 64);

class MTLD3D12AccelerationStructureRegistry {
public:
  static constexpr uint32_t kVATableCapacity = 65536u;
  static constexpr uint64_t kSidecarKeyBit = (1ULL << 63);
  static constexpr uint64_t kTombstoneKey = 1ULL;

  struct VATableEntry {
    uint64_t key;
    uint64_t val;
  };

  /* Changed values of keys that work already recorded may look up. They must take effect in the GPU's order, at
     the build that needs them, not when the command list is recorded: work recorded earlier and still to run would
     otherwise trace a new, not yet built acceleration structure (ray traced effects flicker or drop out for a frame
     whenever an acceleration structure outgrows its allocation). */
  struct VATableWrites {
    uint64_t key[2];
    uint64_t val[2];
    uint32_t count = 0;
  };

  MTLD3D12AccelerationStructureRegistry() = default;
  ~MTLD3D12AccelerationStructureRegistry();

  HRESULT Initialize(MTLD3D12Device *device);
  void Cleanup();

  bool
  IsInitialized() const {
    return va_table_.handle != NULL_OBJECT_HANDLE;
  }

  bool
  HasAnyAS() const {
    return has_any_as_.load(std::memory_order_relaxed);
  }

  WMT::Buffer
  VATableBuffer() const {
    return va_table_;
  }

  uint64_t
  VATableGPUAddress() const {
    return va_table_gpu_addr_;
  }

  GUID DriverUUID() const;

  std::shared_ptr<ASRecord> GetOrAllocateAS(
      D3D12_GPU_VIRTUAL_ADDRESS va, uint64_t required_size, bool is_tlas,
      uint32_t min_sidecar_instances, uint64_t backing_va_start, uint64_t backing_va_end,
      WMT::Buffer *out_sidecar = nullptr, VATableWrites *out_table_writes = nullptr
  );

  std::shared_ptr<ASRecord> LookupAS(D3D12_GPU_VIRTUAL_ADDRESS va);

  void EvictRange(uint64_t start_va, uint64_t end_va);
  void DrainRetired(uint64_t completed_seq);

  uint64_t RegisterSerializedSnapshot(D3D12_GPU_VIRTUAL_ADDRESS src_va, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
                                      const std::shared_ptr<ASRecord> &rec);
  std::shared_ptr<ASRecord> LookupSerializedSnapshot(D3D12_GPU_VIRTUAL_ADDRESS src_va);

  static uint32_t
  HashVA(uint64_t key) {
    uint64_t h = (key >> 8) ^ (key >> 24);
    h *= 0x9E3779B97F4A7C15ULL;
    return uint32_t(h ^ (h >> 32)) & (kVATableCapacity - 1u);
  }

  static bool TranslateInputsToWMT(
      MTLD3D12Device *device, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs,
      WMTASBuildDesc &out_desc, std::vector<WMTASGeometryDesc> &out_geoms,
      std::vector<WMT::Buffer> &out_used_buffers
  );

private:
  void UpsertVATableLocked(uint64_t key, uint64_t val);
  void EraseVATableLocked(uint64_t key);
  void RebuildVATableLocked();

  MTLD3D12Device *device_ = nullptr;
  dxmt::mutex mutex_;
  std::atomic<bool> has_any_as_{false};
  WMT::Reference<WMT::Buffer> va_table_;
  VATableEntry *va_table_mapped_ = nullptr;
  uint64_t va_table_gpu_addr_ = 0;
  uint32_t va_table_tombstones_ = 0;

  struct RetiredAllocation {
    uint64_t retire_seq;
    WMT::Reference<WMT::Allocation> alloc;
  };

  std::unordered_map<uint64_t, std::shared_ptr<ASRecord>> va_to_as_;
  std::vector<RetiredAllocation> retired_allocations_;
  std::unordered_map<uint64_t, std::shared_ptr<ASRecord>> snapshots_by_id_;
  std::unordered_map<uint64_t, uint64_t> serial_id_by_dst_va_;
  std::atomic<uint64_t> next_serial_id_{0x44584D5452540001ULL};
};

} // namespace dxmt
