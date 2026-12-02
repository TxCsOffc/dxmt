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

#include "d3d12_raytracing.hpp"
#include "d3d12_device.hpp"
#include "dxmt_buffer.hpp"
#include "log/log.hpp"
#include "util_math.hpp"
#include <algorithm>
#include <cstring>

namespace dxmt {

namespace {

/* log the first refusals only: a refused input repeats on every rebuild */
bool
RTWarnBudget() {
  static std::atomic<uint32_t> n{0};
  return n.fetch_add(1, std::memory_order_relaxed) < 64;
}

WMTAttributeFormat
TranslateVertexFormat(DXGI_FORMAT fmt) {
  switch (fmt) {
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
    return WMTAttributeFormatFloat3;
  case DXGI_FORMAT_R32G32_FLOAT:
    return WMTAttributeFormatFloat2;
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return WMTAttributeFormatHalf4;
  case DXGI_FORMAT_R16G16_FLOAT:
    return WMTAttributeFormatHalf2;
  case DXGI_FORMAT_R16G16B16A16_SNORM:
    return WMTAttributeFormatShort4Normalized;
  case DXGI_FORMAT_R16G16_SNORM:
    return WMTAttributeFormatShort2Normalized;
  case DXGI_FORMAT_R16G16B16A16_UNORM:
    return WMTAttributeFormatUShort4Normalized;
  case DXGI_FORMAT_R16G16_UNORM:
    return WMTAttributeFormatUShort2Normalized;
  default:
    return WMTAttributeFormatInvalid;
  }
}

uint32_t
VertexFormatByteSize(WMTAttributeFormat fmt) {
  switch (fmt) {
  case WMTAttributeFormatFloat3:
    return 12;
  case WMTAttributeFormatFloat2:
  case WMTAttributeFormatHalf4:
  case WMTAttributeFormatShort4Normalized:
  case WMTAttributeFormatUShort4Normalized:
    return 8;
  case WMTAttributeFormatHalf2:
  case WMTAttributeFormatShort2Normalized:
  case WMTAttributeFormatUShort2Normalized:
    return 4;
  default:
    return 12;
  }
}

uint32_t
TranslateASUsage(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS flags) {
  uint32_t u = WMTAccelerationStructureUsageNone;
  if (flags & (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE))
    u |= WMTAccelerationStructureUsageRefit;
  if (flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD)
    u |= WMTAccelerationStructureUsagePreferFastBuild;
  return u;
}

} // namespace

MTLD3D12AccelerationStructureRegistry::~MTLD3D12AccelerationStructureRegistry() {
  Cleanup();
}

HRESULT
MTLD3D12AccelerationStructureRegistry::Initialize(MTLD3D12Device *device) {
  device_ = device;
  WMTBufferInfo info{};
  info.length = size_t(kVATableCapacity) * sizeof(VATableEntry);
  info.options = WMTResourceStorageModeShared;
  va_table_ = device->GetMTLDevice().newBuffer(info);
  if (!va_table_)
    return E_OUTOFMEMORY;
  va_table_mapped_ = reinterpret_cast<VATableEntry *>(info.memory.get());
  va_table_gpu_addr_ = info.gpu_address;
  if (va_table_mapped_)
    std::memset(va_table_mapped_, 0, info.length);
  device->RegisterResidency(va_table_);
  return S_OK;
}

void
MTLD3D12AccelerationStructureRegistry::Cleanup() {
  std::unique_lock<dxmt::mutex> lock(mutex_);
  if (!device_)
    return;
  for (auto &[va, rec] : va_to_as_) {
    if (rec->mtl_as)
      device_->UnregisterResidency(rec->mtl_as);
    if (rec->sidecar)
      device_->UnregisterResidency(rec->sidecar);
  }
  va_to_as_.clear();
  for (auto &entry : retired_allocations_) {
    device_->UnregisterResidency(entry.alloc);
  }
  retired_allocations_.clear();
  snapshots_by_id_.clear();
  serial_id_by_dst_va_.clear();
  if (va_table_) {
    device_->UnregisterResidency(va_table_);
    va_table_ = {};
  }
  va_table_mapped_ = nullptr;
  va_table_gpu_addr_ = 0;
  has_any_as_.store(false, std::memory_order_relaxed);
  device_ = nullptr;
}

GUID
MTLD3D12AccelerationStructureRegistry::DriverUUID() const {
  return GUID{0x44584D54, 0x5254, 0x3031, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01}};
}

void
MTLD3D12AccelerationStructureRegistry::UpsertVATableLocked(uint64_t key, uint64_t val) {
  if (!va_table_mapped_ || !key)
    return;
  uint32_t start = HashVA(key);
  uint32_t first_tomb = UINT32_MAX;
  for (uint32_t step = 0; step < 256; step++) {
    uint32_t idx = (start + step) & (kVATableCapacity - 1u);
    auto &e = va_table_mapped_[idx];
    if (e.key == key) {
      e.val = val;
      std::atomic_thread_fence(std::memory_order_release);
      return;
    }
    if (e.key == kTombstoneKey) {
      if (first_tomb == UINT32_MAX)
        first_tomb = idx;
      continue;
    }
    if (e.key == 0) {
      uint32_t target = (first_tomb != UINT32_MAX) ? first_tomb : idx;
      if (first_tomb != UINT32_MAX && va_table_tombstones_)
        va_table_tombstones_--;
      va_table_mapped_[target].val = val;
      std::atomic_thread_fence(std::memory_order_release);
      va_table_mapped_[target].key = key;
      return;
    }
  }
  if (first_tomb != UINT32_MAX) {
    va_table_mapped_[first_tomb].val = val;
    std::atomic_thread_fence(std::memory_order_release);
    va_table_mapped_[first_tomb].key = key;
  } else {
    RebuildVATableLocked();
  }
}

void
MTLD3D12AccelerationStructureRegistry::EraseVATableLocked(uint64_t key) {
  if (!va_table_mapped_ || !key)
    return;
  uint32_t start = HashVA(key);
  for (uint32_t step = 0; step < 256; step++) {
    uint32_t idx = (start + step) & (kVATableCapacity - 1u);
    auto &e = va_table_mapped_[idx];
    if (e.key == key) {
      e.key = kTombstoneKey;
      e.val = 0;
      /* a tombstone keeps later keys of the chain reachable; inserts reuse it */
      return;
    }
    if (e.key == 0)
      return;
  }
}

void
MTLD3D12AccelerationStructureRegistry::RebuildVATableLocked() {
  /* Only when a whole probe window holds live keys. The table buffer is never replaced: command lists that are
   * recorded but not yet submitted keep its handle. */
  if (!va_table_mapped_ || !device_)
    return;
  std::memset(va_table_mapped_, 0, size_t(kVATableCapacity) * sizeof(VATableEntry));
  va_table_tombstones_ = 0;
  for (const auto &[va, rec] : va_to_as_) {
    UpsertVATableLocked(va, rec->gpu_resource_id);
    if (rec->sidecar_gpu_addr)
      UpsertVATableLocked(va | kSidecarKeyBit, rec->sidecar_gpu_addr);
  }
}

std::shared_ptr<ASRecord>
MTLD3D12AccelerationStructureRegistry::GetOrAllocateAS(
    D3D12_GPU_VIRTUAL_ADDRESS va, uint64_t required_size, bool is_tlas, uint32_t min_sidecar_instances,
    uint64_t backing_va_start, uint64_t backing_va_end, WMT::Buffer *out_sidecar, VATableWrites *out_table_writes
) {
  uint64_t alloc_size = std::max<uint64_t>(align(required_size, 256), 256);
  std::unique_lock<dxmt::mutex> lock(mutex_);
  uint64_t completed_seq = device_ ? device_->GetCompletedCmdBufSeq() : 0;
  if (!retired_allocations_.empty() && completed_seq > 0) {
    size_t keep = 0;
    for (size_t i = 0; i < retired_allocations_.size(); i++) {
      if (retired_allocations_[i].retire_seq <= completed_seq) {
        device_->UnregisterResidency(retired_allocations_[i].alloc);
      } else {
        if (keep != i)
          retired_allocations_[keep] = std::move(retired_allocations_[i]);
        keep++;
      }
    }
    retired_allocations_.resize(keep);
  }
  auto it = va_to_as_.find(va);
  std::shared_ptr<ASRecord> rec;
  if (it != va_to_as_.end()) {
    rec = it->second;
  } else {
    rec = std::make_shared<ASRecord>();
    rec->va = va;
    rec->backing_va_start = backing_va_start;
    rec->backing_va_end = backing_va_end;
    rec->is_tlas = is_tlas;
    va_to_as_.emplace(va, rec);
  }

  rec->is_tlas = is_tlas;
  rec->backing_va_start = backing_va_start;
  rec->backing_va_end = backing_va_end;

  /* this runs while a command list is recorded; lists recorded before it, which may use the old allocation, can
     reach the GPU a frame or two later, and a frame takes many command buffers: leave it resident well past that */
  uint64_t retire_at = (device_ ? device_->GetSubmittedCmdBufSeq() : 0) + 4096;
  /* A key already in the table may be looked up by recorded work that has not run yet: its new value is written
     by the GPU at the build (out_table_writes). Without a caller to do that, it is written here as before. */
  auto set_value = [&](uint64_t key, uint64_t val, bool key_known) {
    if (key_known && out_table_writes && out_table_writes->count < 2) {
      out_table_writes->key[out_table_writes->count] = key;
      out_table_writes->val[out_table_writes->count] = val;
      out_table_writes->count++;
    } else {
      UpsertVATableLocked(key, val);
    }
  };

  if (!rec->mtl_as || rec->size < alloc_size) {
    bool replacing = bool(rec->mtl_as);
    if (replacing) {
      retired_allocations_.push_back({retire_at, rec->mtl_as});
      /* instance counts and geometry grow a little at a time while a game streams its world: leave room, so the
         structure is not replaced at every new maximum */
      alloc_size = std::max<uint64_t>(alloc_size, align<uint64_t>(rec->size + rec->size / 2, 256));
      if (RTWarnBudget())
        WARN("acceleration structure at VA 0x", std::hex, va, std::dec, (is_tlas ? " (top level)" : " (bottom level)"),
             " outgrew ", rec->size, " bytes, reallocated with ", alloc_size);
    }
    auto new_as = device_->GetMTLDevice().newAccelerationStructure(alloc_size);
    if (!new_as)
      return nullptr;
    device_->RegisterResidency(new_as);
    rec->mtl_as = new_as;
    rec->gpu_resource_id = new_as.gpuResourceID();
    rec->size = new_as.size();
    set_value(va, rec->gpu_resource_id, replacing);
  }

  if (is_tlas && min_sidecar_instances > 0 &&
      (!rec->sidecar || rec->sidecar_capacity < min_sidecar_instances)) {
    bool replacing = bool(rec->sidecar);
    if (replacing)
      retired_allocations_.push_back({retire_at, rec->sidecar});
    uint32_t new_cap = std::max<uint32_t>({min_sidecar_instances, 64u, rec->sidecar_capacity + rec->sidecar_capacity / 2});
    WMTBufferInfo binfo{};
    binfo.length = align<size_t>(size_t(new_cap) * sizeof(uint32_t), 256);
    binfo.options = WMTResourceStorageModeShared;
    auto new_sc = device_->GetMTLDevice().newBuffer(binfo);
    if (new_sc) {
      device_->RegisterResidency(new_sc);
      rec->sidecar = new_sc;
      rec->sidecar_gpu_addr = binfo.gpu_address;
      rec->sidecar_capacity = new_cap;
      set_value(va | kSidecarKeyBit, rec->sidecar_gpu_addr, replacing);
    }
  }
  if (is_tlas && min_sidecar_instances > 0)
    rec->instance_count = min_sidecar_instances;

  if (out_sidecar)
    *out_sidecar = rec->sidecar;
  has_any_as_.store(true, std::memory_order_release);
  return rec;
}

std::shared_ptr<ASRecord>
MTLD3D12AccelerationStructureRegistry::LookupAS(D3D12_GPU_VIRTUAL_ADDRESS va) {
  std::unique_lock<dxmt::mutex> lock(mutex_);
  auto it = va_to_as_.find(va);
  return (it != va_to_as_.end()) ? it->second : nullptr;
}

void
MTLD3D12AccelerationStructureRegistry::EvictRange(uint64_t start_va, uint64_t end_va) {
  if (!has_any_as_.load(std::memory_order_acquire))
    return;
  std::unique_lock<dxmt::mutex> lock(mutex_);
  bool erased = false;
  for (auto it = va_to_as_.begin(); it != va_to_as_.end();) {
    uint64_t va = it->first;
    if (va >= start_va && va < end_va) {
      auto &rec = it->second;
      if (rec->mtl_as)
        device_->UnregisterResidency(rec->mtl_as);
      if (rec->sidecar)
        device_->UnregisterResidency(rec->sidecar);
      EraseVATableLocked(va);
      EraseVATableLocked(va | kSidecarKeyBit);
      it = va_to_as_.erase(it);
      erased = true;
    } else {
      ++it;
    }
  }
  for (auto sit = serial_id_by_dst_va_.begin(); sit != serial_id_by_dst_va_.end();) {
    if (sit->first >= start_va && sit->first < end_va) {
      snapshots_by_id_.erase(sit->second);
      sit = serial_id_by_dst_va_.erase(sit);
    } else {
      ++sit;
    }
  }
  for (auto mit = snapshots_by_id_.begin(); mit != snapshots_by_id_.end();) {
    auto &r = mit->second;
    if (r && r->va >= start_va && r->va < end_va)
      mit = snapshots_by_id_.erase(mit);
    else
      ++mit;
  }
  if (erased && va_to_as_.empty())
    has_any_as_.store(false, std::memory_order_release);
}

void
MTLD3D12AccelerationStructureRegistry::DrainRetired(uint64_t completed_seq) {
  std::unique_lock<dxmt::mutex> lock(mutex_);
  if (retired_allocations_.empty() || !device_)
    return;
  size_t keep = 0;
  for (size_t i = 0; i < retired_allocations_.size(); i++) {
    if (retired_allocations_[i].retire_seq <= completed_seq) {
      device_->UnregisterResidency(retired_allocations_[i].alloc);
    } else {
      if (keep != i)
        retired_allocations_[keep] = std::move(retired_allocations_[i]);
      keep++;
    }
  }
  retired_allocations_.resize(keep);
}

uint64_t
MTLD3D12AccelerationStructureRegistry::RegisterSerializedSnapshot(
    D3D12_GPU_VIRTUAL_ADDRESS src_va, D3D12_GPU_VIRTUAL_ADDRESS dst_va, const std::shared_ptr<ASRecord> &rec
) {
  std::unique_lock<dxmt::mutex> lock(mutex_);
  uint64_t id = next_serial_id_.fetch_add(1, std::memory_order_relaxed);
  snapshots_by_id_[id] = rec;
  serial_id_by_dst_va_[dst_va] = id;
  return id;
}

std::shared_ptr<ASRecord>
MTLD3D12AccelerationStructureRegistry::LookupSerializedSnapshot(D3D12_GPU_VIRTUAL_ADDRESS src_va) {
  std::unique_lock<dxmt::mutex> lock(mutex_);
  auto it_va = serial_id_by_dst_va_.find(src_va);
  if (it_va != serial_id_by_dst_va_.end()) {
    auto it_s = snapshots_by_id_.find(it_va->second);
    if (it_s != snapshots_by_id_.end())
      return it_s->second;
  }
  uint64_t off = 0;
  if (auto *alloc = device_->LookupBufferByVA(src_va, &off)) {
    if (alloc->mappedMemory(off)) {
      const auto *hdr = reinterpret_cast<const DXMTSerializedASHeader *>(alloc->mappedMemory(off));
      if (hdr->identifier.DriverOpaqueVersioningData[0] == DriverUUID().Data1) {
        auto it_s = snapshots_by_id_.find(hdr->magic_serial_id);
        if (it_s != snapshots_by_id_.end())
          return it_s->second;
      }
    }
  }
  return nullptr;
}

bool
MTLD3D12AccelerationStructureRegistry::TranslateInputsToWMT(
    MTLD3D12Device *device, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs,
    WMTASBuildDesc &out_desc, std::vector<WMTASGeometryDesc> &out_geoms, std::vector<WMT::Buffer> &out_used_buffers
) {
  out_desc = {};
  out_geoms.clear();
  out_used_buffers.clear();
  out_desc.usage = TranslateASUsage(inputs.Flags);

  if (inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
    out_desc.is_instance = 1;
    out_desc.max_instance_count = inputs.NumDescs;
    return true;
  }

  out_desc.is_instance = 0;
  out_geoms.reserve(inputs.NumDescs);

  for (UINT i = 0; i < inputs.NumDescs; i++) {
    const D3D12_RAYTRACING_GEOMETRY_DESC &gd =
        (inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS)
            ? *inputs.ppGeometryDescs[i]
            : inputs.pGeometryDescs[i];
    WMTASGeometryDesc wg{};
    wg.opaque = (gd.Flags & D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE) ? 1 : 0;
    wg.allow_duplicate_intersection_invocation =
        (gd.Flags & D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION) ? 0 : 1;

    if (gd.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
      wg.type = WMTASGeometryTypeTriangle;
      const auto &tri = gd.Triangles;
      wg.vertex_format = TranslateVertexFormat(tri.VertexFormat);
      if (wg.vertex_format == WMTAttributeFormatInvalid) {
        if (RTWarnBudget()) WARN("BuildRaytracingAccelerationStructure: unsupported vertex format ", tri.VertexFormat, ", read as float3");
        wg.vertex_format = WMTAttributeFormatFloat3;
      }
      uint32_t vfmt_size = VertexFormatByteSize(wg.vertex_format);
      wg.vertex_stride = tri.VertexBuffer.StrideInBytes
                             ? static_cast<uint32_t>(tri.VertexBuffer.StrideInBytes)
                             : vfmt_size;

      if (tri.VertexBuffer.StartAddress) {
        uint64_t off = 0;
        if (auto *alloc = device->LookupBufferByVA(tri.VertexBuffer.StartAddress, &off)) {
          wg.vertex_or_aabb_buffer = alloc->buffer().handle;
          wg.vertex_or_aabb_offset = off;
          out_used_buffers.push_back(alloc->buffer());
        } else {
          if (RTWarnBudget()) WARN("BuildRaytracingAccelerationStructure: vertex buffer VA ", std::hex, tri.VertexBuffer.StartAddress,
               std::dec, " not found, geometry ", i, " is empty");
        }
      }
      if (tri.IndexBuffer && tri.IndexCount > 0 && tri.IndexFormat != DXGI_FORMAT_UNKNOWN) {
        uint64_t off = 0;
        if (auto *alloc = device->LookupBufferByVA(tri.IndexBuffer, &off)) {
          wg.index_buffer = alloc->buffer().handle;
          wg.index_offset = off;
          wg.index_type = (tri.IndexFormat == DXGI_FORMAT_R16_UINT) ? WMTIndexTypeUInt16 : WMTIndexTypeUInt32;
          out_used_buffers.push_back(alloc->buffer());
        } else {
          if (RTWarnBudget()) WARN("BuildRaytracingAccelerationStructure: index buffer VA ", std::hex, tri.IndexBuffer, std::dec,
               " not found, geometry ", i);
        }
        wg.count = tri.IndexCount / 3;
      } else {
        wg.index_type = WMTIndexTypeUInt32;
        wg.count = tri.VertexCount / 3;
      }
      if (tri.Transform3x4) {
        uint64_t off = 0;
        if (auto *alloc = device->LookupBufferByVA(tri.Transform3x4, &off)) {
          wg.transform_buffer = alloc->buffer().handle;
          wg.transform_offset = off;
          out_used_buffers.push_back(alloc->buffer());
        } else {
          if (RTWarnBudget()) WARN("BuildRaytracingAccelerationStructure: transform VA ", std::hex, tri.Transform3x4, std::dec,
               " not found, geometry ", i, " untransformed");
        }
      }
    } else if (gd.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
      wg.type = WMTASGeometryTypeBoundingBox;
      const auto &ab = gd.AABBs;
      wg.aabb_stride = ab.AABBs.StrideInBytes ? static_cast<uint32_t>(ab.AABBs.StrideInBytes) : 24u;
      wg.count = static_cast<uint32_t>(ab.AABBCount);
      if (ab.AABBs.StartAddress) {
        uint64_t off = 0;
        if (auto *alloc = device->LookupBufferByVA(ab.AABBs.StartAddress, &off)) {
          wg.vertex_or_aabb_buffer = alloc->buffer().handle;
          wg.vertex_or_aabb_offset = off;
          out_used_buffers.push_back(alloc->buffer());
        }
      }
    }
    out_geoms.push_back(wg);
  }
  out_desc.geometries.set(out_geoms.empty() ? nullptr : out_geoms.data());
  out_desc.num_geometries = static_cast<uint32_t>(out_geoms.size());
  return true;
}

} // namespace dxmt
