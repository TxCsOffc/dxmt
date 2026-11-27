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

#include "com/com_pointer.hpp"
#include "d3d12_pageable.hpp"

namespace dxmt {

class MTLD3D12QueryHeapImpl : public MTLD3D12Pageable<MTLD3D12QueryHeap> {
public:
  MTLD3D12QueryHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12QueryHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_QUERY_HEAP_DESC *pDesc) {
    if (!pDesc || !pDesc->Count)
      return E_INVALIDARG;
    Type = pDesc->Type;
    Count = pDesc->Count;
    if (Type == D3D12_QUERY_HEAP_TYPE_TIMESTAMP || Type == D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP) {
      /* Metal timestamp counters sampled at encoder boundaries. Shared storage: resolved on the CPU by the queue's
       * completion thread once the sampling command buffer has finished (no GPU-side resolve, no GPU wait). */
      auto mtl_device = device_->GetMTLDevice();
      TimestampSamples = mtl_device.newCounterSampleBuffer(std::min(Count, 32768u), true);
      if (!TimestampSamples) {
        ERR("CreateQueryHeap: failed to create a timestamp counter sample buffer of ", Count);
        return E_OUTOFMEMORY;
      }
      WMTBufferInfo info{};
      info.length = uint64_t(Count) * kTimestampResolveStride;
      info.options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
      TimestampResolved = mtl_device.newBuffer(info);
      if (!TimestampResolved)
        return E_OUTOFMEMORY;
      TimestampResolvedCpu = reinterpret_cast<uint64_t *>(info.memory.get());
      WARN_ONCE("CreateQueryHeap: timestamp queries backed by Metal counter samples");
    } else if (Type == D3D12_QUERY_HEAP_TYPE_OCCLUSION) {
      WMTBufferInfo info{};
      info.length = std::max<uint64_t>(uint64_t(Count) * sizeof(uint64_t), 256ull);
      info.options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
      OcclusionResults = device_->GetMTLDevice().newBuffer(info);
      if (!OcclusionResults)
        return E_OUTOFMEMORY;
      device_->RegisterResidency(OcclusionResults);
    } else if (Type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS) {
      WMTBufferInfo info{};
      info.length = std::max<uint64_t>(uint64_t(Count) * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS), 256ull);
      info.options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
      PipelineStats = device_->GetMTLDevice().newBuffer(info);
      if (!PipelineStats)
        return E_OUTOFMEMORY;
      device_->RegisterResidency(PipelineStats);
    }
    return S_OK;
  }

  ~MTLD3D12QueryHeapImpl() {
    if (OcclusionResults)
      device_->UnregisterResidency(OcclusionResults);
    if (PipelineStats)
      device_->UnregisterResidency(PipelineStats);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12QueryHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12QueryHeap), riid)) {
      WARN("D3D12QueryHeap: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }
};

HRESULT
CreateQueryHeap(MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppQueryHeap) {
  auto heap = Com(new MTLD3D12QueryHeapImpl(pDevice));
  HRESULT hr = heap->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  if (!ppQueryHeap)
    return S_FALSE;
  return heap->QueryInterface(riid, ppQueryHeap);
}

} // namespace dxmt