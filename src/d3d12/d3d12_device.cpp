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

#include "util_wine_luid.hpp"
#include "d3d12_debug_stats.hpp"
#include "d3d12_state_object.hpp"
#include "d3d12_device.hpp"
#include "d3d12_device_child.hpp"
#include "Metal.hpp"
#include "com/com_pointer.hpp"
#include "com/com_object.hpp"
#include "dxgi_interfaces.h"
#include "dxmt_format.hpp"
#include "log/log.hpp"
#include "config/config.hpp"
#include "thread.hpp"
#include <set>
#include <cstring>
#include <atomic>
#include <cstdio>
#include "util_env.hpp"
#include "util_string.hpp"
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>
#include "d3d10_1.h"
#include "d3d11_4.h"


namespace {
/* Highball: report more than DXMT implements, for games that refuse to start
 * below a level (Forza Horizon 6: FH201/FH204-FH206). Off unless configured:
 * d3d12.maxFeatureLevel = 12_0 | 12_1 | 12_2, d3d12.highestShaderModel = 6_1 .. 6_8,
 * d3d12.waveOps = True, d3d12.resourceBindingTier = 3. */
D3D_FEATURE_LEVEL hb_max_feature_level() {
  auto s = dxmt::Config::getInstance().getOption<std::string>("d3d12.maxFeatureLevel", "");
  if (s == "12_0") return D3D_FEATURE_LEVEL_12_0;
  if (s == "12_1") return D3D_FEATURE_LEVEL_12_1;
  if (s == "12_2") return D3D_FEATURE_LEVEL_12_2;
  return D3D_FEATURE_LEVEL_11_1;
}
D3D_SHADER_MODEL hb_highest_shader_model() {
  auto s = dxmt::Config::getInstance().getOption<std::string>("d3d12.highestShaderModel", "");
  if (s.size() == 3 && s[0] == '6' && s[1] == '_' && s[2] >= '0' && s[2] <= '9')
    return D3D_SHADER_MODEL(0x60 + (s[2] - '0'));
  return D3D_SHADER_MODEL_6_0;
}
bool hb_wave_ops() { return dxmt::Config::getInstance().getOption<bool>("d3d12.waveOps", false); }
D3D12_RESOURCE_BINDING_TIER hb_binding_tier() {
  return dxmt::Config::getInstance().getOption<int32_t>("d3d12.resourceBindingTier", 2) >= 3
      ? D3D12_RESOURCE_BINDING_TIER_3 : D3D12_RESOURCE_BINDING_TIER_2;
}
/* D3D12_HEAP_TYPE_GPU_UPLOAD (5): device memory the CPU can write. Every Metal buffer and
 * texture DXMT makes on Apple silicon is in unified memory, so it is a CPU-visible
 * write-combined custom heap in L0. */
D3D12_HEAP_PROPERTIES hb_normalize_heap(const D3D12_HEAP_PROPERTIES *props) {
  D3D12_HEAP_PROPERTIES out = *props;
  if (props->Type == D3D12_HEAP_TYPE(5) /* GPU_UPLOAD */) {
    out.Type = D3D12_HEAP_TYPE_CUSTOM;
    out.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
    out.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
  }
  return out;
}
/* Enhanced barriers: the layout a resource starts in, as the legacy state DXMT tracks. */
D3D12_RESOURCE_STATES hb_layout_to_state(D3D12_BARRIER_LAYOUT layout, const D3D12_HEAP_PROPERTIES *props,
                                         D3D12_RESOURCE_DIMENSION dim) {
  if (props) {
    if (props->Type == D3D12_HEAP_TYPE_UPLOAD) return D3D12_RESOURCE_STATE_GENERIC_READ;
    if (props->Type == D3D12_HEAP_TYPE_READBACK) return D3D12_RESOURCE_STATE_COPY_DEST;
  }
  if (dim == D3D12_RESOURCE_DIMENSION_BUFFER) return D3D12_RESOURCE_STATE_COMMON;
  switch (layout) {
  case D3D12_BARRIER_LAYOUT_RENDER_TARGET: return D3D12_RESOURCE_STATE_RENDER_TARGET;
  case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
  case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
  case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
  case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ: return D3D12_RESOURCE_STATE_DEPTH_READ;
  case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
  case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
  case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE: return D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
  case D3D12_BARRIER_LAYOUT_COPY_SOURCE: return D3D12_RESOURCE_STATE_COPY_SOURCE;
  case D3D12_BARRIER_LAYOUT_COPY_DEST: return D3D12_RESOURCE_STATE_COPY_DEST;
  default: return D3D12_RESOURCE_STATE_COMMON;
  }
}
bool hb_flag(const char *name) { return dxmt::Config::getInstance().getOption<bool>(name, false); }
int32_t hb_tier(const char *name) { return dxmt::Config::getInstance().getOption<int32_t>(name, 0); }
} // namespace

namespace dxmt {

const GUID kD3D12DeviceDownlevelUUID = {0x74eaee3f, 0x2f4b, 0x476d, {0x82, 0xba, 0x2b, 0x85, 0xcb, 0x49, 0xe3, 0x10}};

HRESULT PopulateWMTTextureInfo(WMT::Device Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc);

class MTLD3D12DeviceImpl : public MTLD3D12Object<ComObject<MTLD3D12Device>> {

  Com<IMTLDXGIAdapter> adapter_;

  bool advertise_numa_ = false;

  dxmt::mutex residency_lock_;
  WMT::Reference<WMT::ResidencySet> residency_set_;
  std::atomic<bool> residency_adds_dirty_{false};
  std::atomic<uint32_t> residency_removes_pending_{0};
  std::atomic<uint64_t> submitted_cmdbuf_seq_{0};
  std::atomic<uint64_t> completed_cmdbuf_seq_{0};
  dxmt::mutex cmdbuf_seq_lock_;
  std::set<uint64_t> running_cmdbuf_seqs_;
  std::map<uint64_t, BufferAllocation *> interval_map_;

  InternalCommandLibrary command_library;
  FormatCapabilityInspector format_inspector_;

  D3D_FEATURE_LEVEL min_feature_level_;
  SM50_SHADER_METAL_VERSION shader_metal_version_ = SM50_SHADER_METAL_310;

public:
  MTLD3D12DeviceImpl(IMTLDXGIAdapter *adapter, D3D_FEATURE_LEVEL min_feature_level) :
      adapter_(adapter),
      /* d3d12.numa: report a discrete GPU (VRAM in pool L1, UMA = FALSE) like the spoofed NVIDIA card. On UMA
         Forza Horizon 6 classifies the device as integrated ("UMA"), shows 0 MB of video memory and streams
         reduced car LODs (small tyres). Metal memory stays unified; L1 heaps are just not CPU-mappable. */
      advertise_numa_(hb_flag("d3d12.numa")),
      command_library(adapter_->GetMTLDevice()),
      min_feature_level_(min_feature_level) {
    dred_data_.device = this;
  }

  ~MTLD3D12DeviceImpl() { rt_registry_.Cleanup(); }

  HRESULT
  Initialize() {
    {
      uint64_t macos_major_version = 0, macos_minor_version = 0;
      int version_conf = Config::getInstance().getOption<int>("dxmt.shaderMetalVersion", 0);
      uint32_t ver = (version_conf == WMTMetal310 || version_conf == WMTMetal320) ? (uint32_t)version_conf
                                                                                 : (uint32_t)WMTMetalVersionMax;
      WMTGetOSVersion(&macos_major_version, &macos_minor_version, nullptr);
      ver = std::min(ver, macos_major_version >= 15 ? (uint32_t)WMTMetal320 : (uint32_t)WMTMetal310);
      if (!GetMTLDevice().supportsFamily(WMTGPUFamilyApple7))
        ver = WMTMetal310;
      shader_metal_version_ = (SM50_SHADER_METAL_VERSION)ver;
    }
    WMT::Reference<WMT::Error> err;
    residency_set_ = adapter_->GetMTLDevice().newResidencySet(0, err);
    if (!residency_set_) {
      ERR("Failed to create MTLResidencySet: ", err.description().getUTF8String());
      return E_FAIL;
    }
    format_inspector_.Inspect(GetMTLDevice());
    
    WMTDepthStencilInfo info{};
    info.depth_compare_function = WMTCompareFunctionAlways;
    default_depth_stencil_state = GetMTLDevice().newDepthStencilState(info);

    auto empty_frag_lib = GetMTLDevice().newLibraryWithSource("fragment void dxmt_empty_fragment() {}", err);
    if (empty_frag_lib) {
      empty_fragment_function = empty_frag_lib.newFunction("dxmt_empty_fragment");
    } else {
      ERR("Failed to compile empty fragment function: ", err ? err.description().getUTF8String() : "unknown");
    }
    {
      /* depth bounds test without a pixel shader: compare the stored depth at the pixel with the bounds */
      static const char kDepthBoundsSource[] = R"(
#include <metal_stdlib>
using namespace metal;
fragment void dxmt_depth_bounds_fragment(float4 pos [[position]],
    depth2d<float, access::read> depth [[texture(30)]], constant float2 &bounds [[buffer(29)]]) {
  float z = depth.read(uint2(pos.xy));
  if (!(z >= bounds.x && z <= bounds.y))
    discard_fragment();
}
struct dxmt_depth_bounds_ms_out { uint mask [[sample_mask]]; };
fragment dxmt_depth_bounds_ms_out dxmt_depth_bounds_fragment_ms(float4 pos [[position]],
    depth2d_ms<float, access::read> depth [[texture(30)]], constant float2 &bounds [[buffer(29)]]) {
  uint mask = 0;
  for (uint s = 0; s < depth.get_num_samples(); s++) {
    float z = depth.read(uint2(pos.xy), s);
    if (z >= bounds.x && z <= bounds.y)
      mask |= 1u << s;
  }
  if (mask == 0)
    discard_fragment();
  return {mask};
}
)";
      auto lib = GetMTLDevice().newLibraryWithSource(kDepthBoundsSource, err);
      if (lib) {
        depth_bounds_fragment_function[0] = lib.newFunction("dxmt_depth_bounds_fragment");
        depth_bounds_fragment_function[1] = lib.newFunction("dxmt_depth_bounds_fragment_ms");
      } else {
        ERR("Failed to compile depth bounds fragment functions: ", err ? err.description().getUTF8String() : "unknown");
      }
    }
    {
      auto cmd_lib = command_library.getLibrary();
      auto make_cs = [&](const char *name, WMT::Reference<WMT::ComputePipelineState> &dst) {
        auto fn = cmd_lib.newFunction(name);
        if (!fn) {
          ERR("Internal compute function not found: ", name);
          return;
        }
        WMT::Reference<WMT::Error> cs_err;
        dst = GetMTLDevice().newComputePipelineState(fn, cs_err);
        if (!dst) {
          ERR("Failed to compile internal compute PSO ", name, ": ", cs_err ? cs_err.description().getUTF8String() : "unknown");
        }
      };
      make_cs("cs_accumulate_occlusion", pso_accumulate_occlusion);
      make_cs("cs_add_pipeline_stats", pso_add_pipeline_stats);
      make_cs("cs_accumulate_indirect_stats", pso_accumulate_indirect_stats);
      make_cs("cs_predicate_draw", pso_predicate_draw);
      make_cs("cs_predicate_draw_indexed", pso_predicate_draw_indexed);
      make_cs("cs_predicate_dispatch", pso_predicate_dispatch);
      make_cs("cs_predicate_copy_buffer", pso_predicate_copy_buffer);
      make_cs("cs_resolve_msaa_float", pso_resolve_msaa_float);
      make_cs("cs_resolve_msaa_uint", pso_resolve_msaa_uint);
      make_cs("cs_resolve_msaa_depth", pso_resolve_msaa_depth);
      make_cs("cs_rt_convert_instances", pso_rt_convert_instances);
      make_cs("cs_rt_write_u64", pso_rt_write_u64);
      make_cs("cs_rt_set_va_slots", pso_rt_set_va_slots);
      make_cs("cs_rt_write_header", pso_rt_write_header);
      make_cs("cs_fg_fix_motion_depth", pso_fg_fix_motion_depth);
      make_cs("cs_fg_fix_motion_color", pso_fg_fix_motion_color);
      make_cs("cs_fg_own_clear", pso_fg_own_clear);
      make_cs("cs_fg_own_splat_key", pso_fg_own_splat_key);
      make_cs("cs_fg_own_splat_index", pso_fg_own_splat_index);
      make_cs("cs_fg_own_interp", pso_fg_own_interp);
      make_cs("cs_fg_own_fuse", pso_fg_own_fuse);
      make_cs("cs_upscale_sanitize", pso_upscale_sanitize);
    }
    if (GetMTLDevice().supportsRaytracing()) {
      rt_registry_.Initialize(this);
    }

    return S_OK;
  };

  WMT::Device
  GetMTLDevice() {
    return adapter_->GetMTLDevice();
  };

  SM50_SHADER_METAL_VERSION
  GetShaderMetalVersion() const override {
    return shader_metal_version_;
  };

  D3D_FEATURE_LEVEL
  GetFeatureLevel() {
    /* the highest level this device supports (what CheckFeatureSupport reports), not the app's minimum */
    return std::max(min_feature_level_, hb_max_feature_level());
  };

  HRESULT
  GetAdapter(REFIID riid, void **ppAdapter) {
    return adapter_->QueryInterface(riid, ppAdapter);
  };

  UINT STDMETHODCALLTYPE
  GetNodeCount() {
    return 1; // FIXME
  };

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12Device) ||
        riid == __uuidof(ID3D12Device1) || riid == __uuidof(ID3D12Device2) || riid == __uuidof(ID3D12Device3) ||
        riid == __uuidof(ID3D12Device4) || riid == __uuidof(ID3D12Device5) || riid == __uuidof(ID3D12Device6) ||
        riid == __uuidof(ID3D12Device7) || riid == __uuidof(ID3D12Device8) || riid == __uuidof(ID3D12Device9) ||
        riid == __uuidof(ID3D12Device10)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D12DeviceRemovedExtendedData) || riid == __uuidof(ID3D12DeviceRemovedExtendedData1) ||
        riid == __uuidof(ID3D12DeviceRemovedExtendedData2)) {
      AddRef();
      *ppvObject = &dred_data_;
      return S_OK;
    }

    if (riid == __uuidof(IDXGIDevice) || riid == __uuidof(IDXGIDevice1) || riid == __uuidof(IDXGIDevice2) ||
        riid == __uuidof(IDXGIDevice3) || riid == __uuidof(IDXGIDevice4))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) || riid == __uuidof(ID3D11Device2) ||
        riid == __uuidof(ID3D11Device3) || riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5))
      return E_NOINTERFACE;

    if (riid == kD3D12DeviceDownlevelUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(ID3D12Device1), riid)) {
      WARN("D3D12Device: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue) {
    if (pDesc->Flags)
      WARN("CreateCommandQueue: flags ignored: ", pDesc->Flags);
    return dxmt::CreateCommandQueue(this, pDesc, riid, ppCommandQueue);
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator) {
    return dxmt::CreateCommandAllocator(this, Type, riid, ppCommandAllocator);
  };

  HRESULT STDMETHODCALLTYPE
  CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState) {
    HRESULT hr = dxmt::CreateGraphicsPipelineState(this, pDesc, riid, ppPipelineState);
    if (FAILED(hr))
      WARN("CreateGraphicsPipelineState failed hr=", std::hex, uint32_t(hr), std::dec);
    return hr;
  };

  HRESULT STDMETHODCALLTYPE
  CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState) {
    HRESULT hr = dxmt::CreateComputePipelineState(this, pDesc, riid, ppPipelineState);
    if (FAILED(hr))
      WARN("CreateComputePipelineState failed hr=", std::hex, uint32_t(hr), std::dec);
    return hr;
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12CommandAllocator *pCommandAllocator,
      ID3D12PipelineState *pInitialPipelineState, REFIID riid, void **ppCommandList
  ) {
    if (!pCommandAllocator)
      return E_INVALIDARG;
    auto allocator = static_cast<MTLD3D12CommandAllocator *>(pCommandAllocator);
    return allocator->CreateCommandList(NodeMask, Type, pInitialPipelineState, riid, ppCommandList);
  };

  HRESULT STDMETHODCALLTYPE
  CheckFeatureSupport(D3D12_FEATURE Feature, void *pFeatureData, UINT DataSize) {
    HRESULT hr = CheckFeatureSupportInner(Feature, pFeatureData, DataSize);
    DEBUG("CheckFeatureSupport: feature ", uint32_t(Feature), " size ", DataSize, " hr ", std::hex, uint32_t(hr), std::dec);
    return hr;
  }

  HRESULT
  CheckFeatureSupportInner(D3D12_FEATURE Feature, void *pFeatureData, UINT DataSize) {
    auto metal = GetMTLDevice();
    switch (Feature) {
    case D3D12_FEATURE_ARCHITECTURE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_ARCHITECTURE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_ARCHITECTURE *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      out->CacheCoherentUMA = FALSE;
      out->TileBasedRenderer = !advertise_numa_; /* like D3DMetal for a discrete-GPU profile */
      out->UMA = !advertise_numa_;
      return S_OK;
    }
    case D3D12_FEATURE_ARCHITECTURE1: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_ARCHITECTURE1))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_ARCHITECTURE1 *>(pFeatureData);
      if (out->NodeIndex > 0)
        return E_INVALIDARG;
      out->CacheCoherentUMA = FALSE;
      out->TileBasedRenderer = !advertise_numa_; /* like D3DMetal for a discrete-GPU profile */
      out->UMA = !advertise_numa_;
      out->IsolatedMMU = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS *>(pFeatureData);

      if (out->SampleCount == 0) {
        out->Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        out->NumQualityLevels = 0;
        return E_FAIL;
      }

      if (out->Format == DXGI_FORMAT_UNKNOWN) {
        out->NumQualityLevels = out->SampleCount == 1 ? 1 : 0;
        return S_OK;
      }

      MTL_DXGI_FORMAT_DESC format_desc;
      HRESULT hr = MTLQueryDXGIFormat(metal, out->Format, format_desc);
      if (SUCCEEDED(hr) && out->SampleCount) {
        out->Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        out->NumQualityLevels = metal.supportsTextureSampleCount(out->SampleCount) ? 1 : 0;
      } else {
        out->Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        out->NumQualityLevels = 0;
        return E_FAIL;
      }
      return S_OK;
    }
    case D3D12_FEATURE_ROOT_SIGNATURE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_ROOT_SIGNATURE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_ROOT_SIGNATURE *>(pFeatureData);
      switch (out->HighestVersion) {
      default:
        return E_INVALIDARG;
      case D3D_ROOT_SIGNATURE_VERSION_1:
        out->HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1;
        break;
      case D3D_ROOT_SIGNATURE_VERSION_1_1:
        out->HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
        break;
      }
      return S_OK;
    }
    case D3D12_FEATURE_FEATURE_LEVELS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS *>(pFeatureData);
      if (!out->NumFeatureLevels)
        return E_INVALIDARG;
      D3D_FEATURE_LEVEL max_level = {};
      for (unsigned i = 0; i < out->NumFeatureLevels; i++)
        max_level = std::max(out->pFeatureLevelsRequested[i], max_level);
      out->MaxSupportedFeatureLevel = std::min(max_level, hb_max_feature_level());
      return S_OK;
    }
    case D3D12_FEATURE_FORMAT_INFO:  {
       if (DataSize != sizeof(D3D12_FEATURE_DATA_FORMAT_INFO))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_FORMAT_INFO *>(pFeatureData);
      if (out->Format == DXGI_FORMAT_UNKNOWN) {
        out->PlaneCount = 1;
        return S_OK;
      }
      MTL_DXGI_FORMAT_DESC format_desc;
      HRESULT hr = MTLQueryDXGIFormat(metal, out->Format, format_desc);
      if (FAILED(hr))
        return E_FAIL;

      out->PlaneCount = format_desc.PlanarCount;
      return S_OK;
    }
    case D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT *>(pFeatureData);
      out->MaxGPUVirtualAddressBitsPerProcess = 48;
      out->MaxGPUVirtualAddressBitsPerResource = 48;
      return S_OK;
    }
    case D3D12_FEATURE_SHADER_MODEL: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_SHADER_MODEL))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_SHADER_MODEL *>(pFeatureData);
      WARN("CheckFeatureSupport: shader model requested ", std::hex, uint32_t(out->HighestShaderModel), std::dec);
      /* A newer Agility SDK can ask for a model this header does not name; answer with ours. */
      out->HighestShaderModel = std::min(hb_highest_shader_model(), out->HighestShaderModel);
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS *>(pFeatureData);
      out->DoublePrecisionFloatShaderOps = FALSE;
      out->OutputMergerLogicOp = FALSE;
      out->MinPrecisionSupport = hb_flag("d3d12.native16Bit") ? D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT : D3D12_SHADER_MIN_PRECISION_SUPPORT_NONE;
      out->TiledResourcesTier = D3D12_TILED_RESOURCES_TIER(hb_tier("d3d12.tiledResourcesTier"));
      out->ResourceBindingTier = hb_binding_tier();
      out->PSSpecifiedStencilRefSupported = TRUE;
      out->TypedUAVLoadAdditionalFormats = TRUE;
      out->ROVsSupported = TRUE;
      out->ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER(
          dxmt::Config::getInstance().getOption<int32_t>("d3d12.conservativeRasterizationTier", 1)
      );
      out->MaxGPUVirtualAddressBitsPerResource = 48;
      out->StandardSwizzle64KBSupported = TRUE;
      out->CrossNodeSharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
      out->CrossAdapterRowMajorTextureSupported = FALSE;
      out->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation = TRUE;
      out->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_2;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS16: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS16))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS16 *>(pFeatureData);
      out->GPUUploadHeapSupported = hb_flag("d3d12.gpuUploadHeap"); // TODO(d3d12): gpu upload heap
      out->DynamicDepthBiasSupported = FALSE; // TODO(d3d12): ID3D12GraphicsCommandList9::RSSetDepthBias
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS2: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS2))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS2 *>(pFeatureData);
      out->DepthBoundsTestSupported = TRUE; /* emulated in the pixel shader */
      out->ProgrammableSamplePositionsTier = D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_1; /* Metal per-pass positions */
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS3: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS3))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS3 *>(pFeatureData);
      out->CastingFullyTypedFormatSupported = TRUE;
      out->BarycentricsSupported = FALSE;
      out->CopyQueueTimestampQueriesSupported = TRUE; /* Metal counter samples on any queue */
      out->ViewInstancingTier = D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
      // DIRECT + BUNDLE + COPY + COMPUTE
      out->WriteBufferImmediateSupportFlags = (D3D12_COMMAND_LIST_SUPPORT_FLAGS)0xF;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS1: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS1))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS1 *>(pFeatureData);
      out->WaveOps = hb_wave_ops();
      out->WaveLaneCountMin = out->WaveOps ? 32 : 0;
      out->WaveLaneCountMax = out->WaveOps ? 32 : 0;
      out->TotalLaneCount = out->WaveOps ? 32 * 40 : 0;
      // If CheckFeatureSupport succeeds this value will always be true.
      out->ExpandedComputeResourceStates = TRUE;
      out->Int64ShaderOps = TRUE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS12: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS12))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS12 *>(pFeatureData);
      out->RelaxedFormatCastingSupported = hb_flag("d3d12.relaxedFormatCasting");
      out->EnhancedBarriersSupported = hb_flag("d3d12.enhancedBarriers");
      out->MSPrimitivesPipelineStatisticIncludesCulledPrimitives = D3D12_TRI_STATE_FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS4: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS4))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS4 *>(pFeatureData);
      out->MSAA64KBAlignedTextureSupported = TRUE;
      out->Native16BitShaderOpsSupported = hb_flag("d3d12.native16Bit");
      // TODO(d3d12): revise when d3d12 shared resource is implemented
      out->SharedResourceCompatibilityTier = D3D12_SHARED_RESOURCE_COMPATIBILITY_TIER_0;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS5: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS5 *>(pFeatureData);
      out->SRVOnlyTiledResourceTier3 = FALSE;
      out->RenderPassesTier = D3D12_RENDER_PASS_TIER_0;
      /* DXR 1.1: inline RayQuery and state objects, on Metal ray tracing (visible function tables) */
      out->RaytracingTier =
          (GetMTLDevice().supportsRaytracing() && env::getEnvVar("DXMT_NO_RT") != "1") ? D3D12_RAYTRACING_TIER_1_1
                                                                                          : D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS6: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS6))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS6 *>(pFeatureData);
      out->AdditionalShadingRatesSupported = FALSE;
      out->PerPrimitiveShadingRateSupportedWithViewportIndexing = FALSE;
      out->VariableShadingRateTier = D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
      out->ShadingRateImageTileSize = 0;
      out->BackgroundProcessingSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS7: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS7 *>(pFeatureData);
      out->MeshShaderTier = env::getEnvVar("DXMT_MESH") == "1" ? D3D12_MESH_SHADER_TIER_1
                                                                  : D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
      out->SamplerFeedbackTier = D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS8: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS8))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS8 *>(pFeatureData);
      out->UnalignedBlockTexturesSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS9: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS9))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS9 *>(pFeatureData);
      out->MeshShaderPipelineStatsSupported = FALSE;
      out->MeshShaderSupportsFullRangeRenderTargetArrayIndex = FALSE;
      out->AtomicInt64OnTypedResourceSupported = FALSE;
      out->AtomicInt64OnGroupSharedSupported = FALSE;
      out->DerivativesInMeshAndAmplificationShadersSupported = FALSE;
      out->WaveMMATier = D3D12_WAVE_MMA_TIER_NOT_SUPPORTED;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS10: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS10))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS10 *>(pFeatureData);
      out->VariableRateShadingSumCombinerSupported = FALSE;
      out->MeshShaderPerPrimitiveShadingRateSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS11: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS11))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS11 *>(pFeatureData);
      out->AtomicInt64OnDescriptorHeapResourceSupported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS13: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS13))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS13 *>(pFeatureData);
      *out = {};
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS14: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS14))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS14 *>(pFeatureData);
      *out = {};
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS15: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS15))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS15 *>(pFeatureData);
      *out = {};
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS17: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS17))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS17 *>(pFeatureData);
      *out = {};
      return S_OK;
    }
    case D3D12_FEATURE_D3D12_OPTIONS18: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS18))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS18 *>(pFeatureData);
      *out = {};
      return S_OK;
    }
    case D3D12_FEATURE(48): { // D3D12_FEATURE_D3D12_OPTIONS19
      if (DataSize < 40)
        return E_INVALIDARG;
      std::memset(pFeatureData, 0, DataSize);
      return S_OK;
    }
    case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT))
        return E_INVALIDARG;
      /* sessions can be created but Metal has no protected memory: report no protected content support */
      reinterpret_cast<D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT *>(pFeatureData)->Support =
          D3D12_PROTECTED_RESOURCE_SESSION_SUPPORT_FLAG_NONE;
      return S_OK;
    }
    case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPE_COUNT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPE_COUNT))
        return E_INVALIDARG;
      reinterpret_cast<D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPE_COUNT *>(pFeatureData)->Count = 0;
      return S_OK;
    }
    case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPES: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPES))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPES *>(pFeatureData);
      return out->Count == 0 ? S_OK : E_INVALIDARG;
    }
    case D3D12_FEATURE_EXISTING_HEAPS: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_EXISTING_HEAPS))
        return E_INVALIDARG;
      reinterpret_cast<D3D12_FEATURE_DATA_EXISTING_HEAPS *>(pFeatureData)->Supported = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_SERIALIZATION: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_SERIALIZATION))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_SERIALIZATION *>(pFeatureData);
      if (out->NodeIndex)
        return E_INVALIDARG;
      out->HeapSerializationTier = D3D12_HEAP_SERIALIZATION_TIER_0;
      return S_OK;
    }
    case D3D12_FEATURE_CROSS_NODE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_CROSS_NODE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_CROSS_NODE *>(pFeatureData);
      out->SharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED; /* one GPU node */
      out->AtomicShaderInstructions = FALSE;
      return S_OK;
    }
    case D3D12_FEATURE_DISPLAYABLE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_DISPLAYABLE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_DISPLAYABLE *>(pFeatureData);
      out->DisplayableTexture = TRUE; /* any presentable texture can be shown through the CAMetalLayer */
      out->SharedResourceCompatibilityTier = D3D12_SHARED_RESOURCE_COMPATIBILITY_TIER_0;
      return S_OK;
    }
    case D3D12_FEATURE_COMMAND_QUEUE_PRIORITY: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY *>(pFeatureData);
      /* Metal queues have no priority classes: normal and high are accepted (and run alike); realtime needs a
       * privilege the process does not have, like on Windows */
      out->PriorityForTypeIsSupported =
          out->Priority == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL || out->Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
      return S_OK;
    }
    case D3D12_FEATURE_QUERY_META_COMMAND: {
      return E_INVALIDARG; /* EnumerateMetaCommands reports none, so no meta command can be queried */
    }
    case D3D12_FEATURE_SHADER_CACHE: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_SHADER_CACHE))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_SHADER_CACHE *>(pFeatureData);
      out->SupportFlags =
          D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_INPROC_CACHE | D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_DISK_CACHE;
      return S_OK;
    }
    case D3D12_FEATURE_FORMAT_SUPPORT: {
      if (DataSize != sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT))
        return E_INVALIDARG;
      auto *out = reinterpret_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT *>(pFeatureData);

      if (out->Format == DXGI_FORMAT_UNKNOWN) {
        out->Support1 = D3D12_FORMAT_SUPPORT1_BUFFER;
        out->Support2 = {};
        return S_OK;
      }

      MTL_DXGI_FORMAT_DESC fmt_desc{};
      if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), out->Format, fmt_desc))) {
        out->Support1 = {};
        out->Support2 = {};
        return E_FAIL;
      }

      uint32_t s1 = 0;
      uint32_t s2 = 0;
      if (fmt_desc.Flag & MTL_DXGI_FORMAT_TYPELESS) {
        s1 |= D3D12_FORMAT_SUPPORT1_TEXTURE1D | D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TEXTURE3D |
              D3D12_FORMAT_SUPPORT1_TEXTURECUBE | D3D12_FORMAT_SUPPORT1_CAST_WITHIN_BIT_LAYOUT |
              D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_MIP;
        if (!(fmt_desc.Flag & MTL_DXGI_FORMAT_BC)) {
          s1 |= D3D12_FORMAT_SUPPORT1_BUFFER;
        }
        if ((fmt_desc.PixelFormat != WMTPixelFormatInvalid) &&
            format_inspector_.textureCapabilities.count(ORIGINAL_FORMAT(fmt_desc.PixelFormat))) {
          auto cap = (uint32_t)format_inspector_.textureCapabilities[ORIGINAL_FORMAT(fmt_desc.PixelFormat)];
          if (cap & (uint32_t)FormatCapability::DepthStencil)
            s1 |= D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL;
          if (cap & (uint32_t)FormatCapability::MSAA)
            s1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD;
          if (cap & (uint32_t)FormatCapability::Resolve)
            s1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE;
        }
      } else {
        auto cap_it = format_inspector_.textureCapabilities.find(fmt_desc.PixelFormat);
        if (cap_it == format_inspector_.textureCapabilities.end())
          cap_it = format_inspector_.textureCapabilities.find(ORIGINAL_FORMAT(fmt_desc.PixelFormat));
        uint32_t cap = cap_it != format_inspector_.textureCapabilities.end() ? (uint32_t)cap_it->second : 0u;

        s1 |= D3D12_FORMAT_SUPPORT1_TEXTURE1D | D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TEXTURE3D |
              D3D12_FORMAT_SUPPORT1_TEXTURECUBE | D3D12_FORMAT_SUPPORT1_CAST_WITHIN_BIT_LAYOUT |
              D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_MIP |
              D3D12_FORMAT_SUPPORT1_SHADER_GATHER | D3D12_FORMAT_SUPPORT1_DECODER_OUTPUT;
        if (!(fmt_desc.Flag & MTL_DXGI_FORMAT_BC))
          s1 |= D3D12_FORMAT_SUPPORT1_BUFFER;
        if (fmt_desc.AttributeFormat != WMTAttributeFormatInvalid)
          s1 |= D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER;
        if (out->Format == DXGI_FORMAT_R16_UINT || out->Format == DXGI_FORMAT_R32_UINT)
          s1 |= D3D12_FORMAT_SUPPORT1_IA_INDEX_BUFFER;
        if (cap & (uint32_t)FormatCapability::Filter)
          s1 |= D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
        if (cap & (uint32_t)FormatCapability::Color)
          s1 |= D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
        if (cap & (uint32_t)FormatCapability::Blend)
          s1 |= D3D12_FORMAT_SUPPORT1_BLENDABLE;
        if (cap & (uint32_t)FormatCapability::MSAA)
          s1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD;
        if (cap & (uint32_t)FormatCapability::Resolve)
          s1 |= D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE;
        if (cap & (uint32_t)FormatCapability::DepthStencil)
          s1 |= D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE_COMPARISON |
                D3D12_FORMAT_SUPPORT1_SHADER_GATHER_COMPARISON;
        if (fmt_desc.Flag & MTL_DXGI_FORMAT_BACKBUFFER)
          s1 |= D3D12_FORMAT_SUPPORT1_DISPLAY;
        if (cap & (uint32_t)FormatCapability::Sparse)
          s2 |= D3D12_FORMAT_SUPPORT2_TILED;
        if (cap & (uint32_t)FormatCapability::Write) {
          s1 |= D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
          s2 |= D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
        }
        if (cap & (uint32_t)FormatCapability::Atomic) {
          s2 |= D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_ADD | D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
                D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE |
                D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE | D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX |
                D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX;
        }
      }

      if (fmt_desc.BytesPerTexel == 12) {
        /* R32G32B32: Metal has no 3-component texture format; buffers and vertex input work, textures are not
         * offered (they would be stored as R32 and lose two components) */
        s1 &= ~(D3D12_FORMAT_SUPPORT1_TEXTURE1D | D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TEXTURE3D |
                D3D12_FORMAT_SUPPORT1_TEXTURECUBE | D3D12_FORMAT_SUPPORT1_MIP | D3D12_FORMAT_SUPPORT1_SHADER_GATHER |
                D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_BLENDABLE |
                D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET |
                D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE);
        s2 &= ~(D3D12_FORMAT_SUPPORT2_TILED | D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
      }
      if (out->Format == DXGI_FORMAT_B4G4R4A4_UNORM) {
        /* stored as Metal ABGR4 with a sampling swizzle; render target writes cannot be swizzled */
        s1 &= ~(D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_BLENDABLE |
                D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET | D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE |
                D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW);
        s2 &= ~(D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
      }
      out->Support1 = (D3D12_FORMAT_SUPPORT1)s1;
      out->Support2 = (D3D12_FORMAT_SUPPORT2)s2;
      return S_OK;
    }
    default:
      break;
    }
    ERR("CheckFeatureSupport: unhandled feature ", Feature);
    return E_NOTIMPL;
  };

  HRESULT STDMETHODCALLTYPE
  CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap) {
    return dxmt::CreateDescriptorHeap(this, pDesc, riid, ppDescriptorHeap);
  };

  UINT STDMETHODCALLTYPE
  GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType) {
    switch (DescriptorHeapType) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
      return 32;
    default:
      break;
    }
    return 0;
  };

  HRESULT STDMETHODCALLTYPE
  CreateRootSignature(
      UINT NodeMask, const void *pBytecode, SIZE_T BytecodeLength, REFIID riid, void **ppRootSignature
  ) {
    HRESULT hr = dxmt::CreateRootSignature(this, NodeMask, pBytecode, BytecodeLength, riid, ppRootSignature);
    if (FAILED(hr))
      WARN("CreateRootSignature failed hr=", std::hex, uint32_t(hr), std::dec);
    return hr;
  };

  void STDMETHODCALLTYPE
  CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(this, Descriptor);
    if (pDesc)
      Heap->AddConstantBufferView(Index, pDesc->BufferLocation, pDesc->SizeInBytes);
    else
      Heap->AddConstantBufferView(Index, 0, 0);
  };

  void STDMETHODCALLTYPE
  CreateShaderResourceView(
      ID3D12Resource *pResource, const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetShaderVisibleDescriptorHeap(this, Descriptor);
      Heap->AddShaderResourceView(Index, pDesc);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateShaderResourceView(pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pResource, ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
      D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetShaderVisibleDescriptorHeap(this, Descriptor);
      Heap->AddUnorderedAccessView(Index, pDesc);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateUnorderedAccessView(pCounter, pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateRenderTargetView(
      ID3D12Resource *pResource, const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetRenderTargetHeap(this, Descriptor);
      Heap->AddRenderTarget(Index, nullptr);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateRenderTargetView(pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateDepthStencilView(
      ID3D12Resource *pResource, const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    if (!pResource) {
      auto [Heap, Index] = GetRenderTargetHeap(this, Descriptor);
      Heap->AddRenderTarget(Index, nullptr);
      return;
    }
    auto d3d12res = static_cast<MTLD3D12Resource *>(pResource);
    d3d12res->CreateDepthStencilView(pDesc, Descriptor);
  };

  void STDMETHODCALLTYPE
  CreateSampler(const D3D12_SAMPLER_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    auto [Heap, Index] = GetSamplerDescriptorHeap(this, Descriptor);
    Heap->AddSampler(Index, pDesc);
  };

  void STDMETHODCALLTYPE
  CopyDescriptors(
      UINT DstDescriptorRangeCount, const D3D12_CPU_DESCRIPTOR_HANDLE *DstDescriptorRangeOffsets,
      const UINT *DstDescriptorRangeSizes, UINT SrcDescriptorRangeCount,
      const D3D12_CPU_DESCRIPTOR_HANDLE *SrcDescriptorRangeOffsets, const UINT *SrcDescriptorRangeSizes,
      D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType
  ) {
    unsigned int dst_range_idx, dst_idx, src_range_idx, src_idx;
    unsigned int dst_range_size, src_range_size, copy_count;

    dst_range_idx = dst_idx = 0;
    src_range_idx = src_idx = 0;
    while (dst_range_idx < DstDescriptorRangeCount && src_range_idx < SrcDescriptorRangeCount) {
      dst_range_size = DstDescriptorRangeSizes ? DstDescriptorRangeSizes[dst_range_idx] : 1;
      src_range_size = SrcDescriptorRangeSizes ? SrcDescriptorRangeSizes[src_range_idx] : 1;

      copy_count = std::min(dst_range_size - dst_idx, src_range_size - src_idx);

      switch (DescriptorHeapType) {
      case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
        auto [DstRangeHeap, DstRangeIndex] =
            GetShaderVisibleDescriptorHeap(this, DstDescriptorRangeOffsets[dst_range_idx]);
        auto [SrcRangeHeap, SrcRangeIndex] =
            GetShaderVisibleDescriptorHeap(this, SrcDescriptorRangeOffsets[src_range_idx]);
        SrcRangeHeap->CopyDescriptors(SrcRangeIndex + src_idx, DstRangeHeap, DstRangeIndex + dst_idx, copy_count);
        break;
      }

      case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
        auto [DstRangeHeap, DstRangeIndex] = GetSamplerDescriptorHeap(this, DstDescriptorRangeOffsets[dst_range_idx]);
        auto [SrcRangeHeap, SrcRangeIndex] = GetSamplerDescriptorHeap(this, SrcDescriptorRangeOffsets[src_range_idx]);
        SrcRangeHeap->CopyDescriptors(SrcRangeIndex + src_idx, DstRangeHeap, DstRangeIndex + dst_idx, copy_count);
        break;
      }
      case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
      case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: {
        auto [DstRangeHeap, DstRangeIndex] = GetRenderTargetHeap(this, DstDescriptorRangeOffsets[dst_range_idx]);
        auto [SrcRangeHeap, SrcRangeIndex] = GetRenderTargetHeap(this, SrcDescriptorRangeOffsets[src_range_idx]);
        SrcRangeHeap->CopyDescriptors(SrcRangeIndex + src_idx, DstRangeHeap, DstRangeIndex + dst_idx, copy_count);
        break;
      }
      default:
        return;
      }

      dst_idx += copy_count;
      src_idx += copy_count;

      if (dst_idx >= dst_range_size) {
        ++dst_range_idx;
        dst_idx = 0;
      }
      if (src_idx >= src_range_size) {
        ++src_range_idx;
        src_idx = 0;
      }
    }
  };

  void STDMETHODCALLTYPE
  CopyDescriptorsSimple(
      UINT DescriptorCount, const D3D12_CPU_DESCRIPTOR_HANDLE DstDescriptorRangeOffset,
      const D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeOffset, D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType
  ) {
    CopyDescriptors(
        1, &DstDescriptorRangeOffset, &DescriptorCount, 1, &SrcDescriptorRangeOffset, &DescriptorCount,
        DescriptorHeapType
    );
  };

  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
  GetResourceAllocationInfo(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT ResourceDestCount, const D3D12_RESOURCE_DESC *pDescs
  ) {
    return GetResourceAllocationInfo1(__ret, VisibleMask, ResourceDestCount, pDescs, nullptr);
  };

  D3D12_HEAP_PROPERTIES *STDMETHODCALLTYPE
  GetCustomHeapProperties(D3D12_HEAP_PROPERTIES *__ret, UINT NodeMask, D3D12_HEAP_TYPE HeapType) {
    __ret->Type = D3D12_HEAP_TYPE_CUSTOM;
    __ret->CreationNodeMask = 1;
    __ret->VisibleNodeMask = 1;
    switch (HeapType) {
    case D3D12_HEAP_TYPE_DEFAULT:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
      __ret->MemoryPoolPreference = advertise_numa_ ? D3D12_MEMORY_POOL_L1 : D3D12_MEMORY_POOL_L0;
      break;
    case D3D12_HEAP_TYPE_UPLOAD:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
      __ret->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      break;
    case D3D12_HEAP_TYPE_READBACK:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
      __ret->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      break;
    case D3D12_HEAP_TYPE(5) /* GPU_UPLOAD */:
      __ret->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
      __ret->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      break;
    default:
      E_INVALIDARG;
    }

    return __ret;
  };

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
  ) {
    InitReturnPtr(ppResource);
    HRESULT hr = S_OK;
    D3D12_HEAP_PROPERTIES heap_props = hb_normalize_heap(pHeapProps);
    pHeapProps = &heap_props;
    hr = ValidateHeapProperties(pHeapProps, HeapFlags, advertise_numa_);
    if (FAILED(hr)) {
      WARN("CreateCommittedResource: ValidateHeapProperties failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    hr = ValidateResourceDescs(pDesc, pHeapProps);
    if (FAILED(hr)) {
      WARN("CreateCommittedResource: ValidateResourceDescs failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    hr = ValidateResourceStates(InitialState, pHeapProps);
    if (FAILED(hr)) {
      WARN("CreateCommittedResource: ValidateResourceStates failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    switch (pDesc->Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      hr = CreateCommittedTexture(
          this, pHeapProps, HeapFlags, pDesc, InitialState, OptimizedClearValue, riid, ppResource
      );
      if (FAILED(hr))
        WARN("CreateCommittedTexture failed hr=", std::hex, uint32_t(hr), std::dec, " dim=", pDesc->Dimension,
             " format=", pDesc->Format, " size=", pDesc->Width, "x", pDesc->Height, "x", pDesc->DepthOrArraySize,
             " mips=", pDesc->MipLevels, " samples=", pDesc->SampleDesc.Count, "/", pDesc->SampleDesc.Quality,
             " layout=", pDesc->Layout, " flags=0x", std::hex, uint32_t(pDesc->Flags), " heapflags=0x",
             uint32_t(HeapFlags), " state=0x", uint32_t(InitialState), std::dec, " align=", pDesc->Alignment,
             " heap=", pHeapProps->Type, "/", pHeapProps->CPUPageProperty, "/", pHeapProps->MemoryPoolPreference);
      return hr;
    case D3D12_RESOURCE_DIMENSION_BUFFER:
      hr = CreateCommittedBuffer(
          this, pHeapProps, HeapFlags, pDesc, InitialState, OptimizedClearValue, riid, ppResource
      );
      if (FAILED(hr))
        WARN("CreateCommittedBuffer failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    default:
      break;
    }
    WARN("CreateCommittedResource: invalid dimension ", pDesc->Dimension);
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE
  CreateHeap(const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppHeap) {
    HRESULT hr = S_OK;
    D3D12_HEAP_DESC heap_desc = *pDesc;
    heap_desc.Properties = hb_normalize_heap(&pDesc->Properties);
    pDesc = &heap_desc;
    hr = ValidateHeapProperties(&pDesc->Properties, pDesc->Flags, advertise_numa_);
    if (FAILED(hr)) {
      WARN("CreateHeap: ValidateHeapProperties failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    hr = dxmt::CreateHeap(this, pDesc, riid, ppHeap);
    if (FAILED(hr))
      WARN("CreateHeap failed hr=", std::hex, uint32_t(hr), std::dec);
    return hr;
  };

  HRESULT STDMETHODCALLTYPE
  CreatePlacedResource(
      ID3D12Heap *pHeap, UINT64 Offset, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
  ) {
    InitReturnPtr(ppResource);
    if (!pHeap)
      return E_INVALIDARG;
    auto d3d12heap = static_cast<MTLD3D12Heap *>(pHeap);
    auto heap_desc = d3d12heap->GetDesc();
    HRESULT hr = S_OK;
    hr = ValidateHeapProperties(&heap_desc.Properties, heap_desc.Flags, advertise_numa_);
    if (FAILED(hr)) {
      WARN("CreatePlacedResource: ValidateHeapProperties failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    hr = ValidateResourceDescs(pDesc, &heap_desc.Properties);
    if (FAILED(hr)) {
      WARN("CreatePlacedResource: ValidateResourceDescs failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    hr = ValidateResourceStates(InitialState, &heap_desc.Properties);
    if (FAILED(hr)) {
      WARN("CreatePlacedResource: ValidateResourceStates failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    switch (pDesc->Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      hr = CreatePlacedTexture(this, d3d12heap, Offset, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
      if (FAILED(hr))
        WARN("CreatePlacedTexture failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    case D3D12_RESOURCE_DIMENSION_BUFFER:
      hr = CreatePlacedBuffer(this, d3d12heap, Offset, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
      if (FAILED(hr))
        WARN("CreatePlacedBuffer failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    default:
      break;
    }
    WARN("CreatePlacedResource: invalid dimension ", pDesc->Dimension);
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE
  CreateReservedResource(
      const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
  ) {
    InitReturnPtr(ppResource);
    if (!pDesc)
      return E_INVALIDARG;
    D3D12_HEAP_PROPERTIES default_props{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1
    };
    HRESULT hr = ValidateResourceDescs(pDesc, &default_props);
    if (FAILED(hr)) {
      WARN("CreateReservedResource: ValidateResourceDescs failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    hr = ValidateResourceStates(InitialState, &default_props);
    if (FAILED(hr)) {
      WARN("CreateReservedResource: ValidateResourceStates failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    }
    switch (pDesc->Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      hr = CreateReservedTexture(this, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
      if (FAILED(hr))
        WARN("CreateReservedTexture failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    case D3D12_RESOURCE_DIMENSION_BUFFER:
      hr = CreateReservedBuffer(this, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
      if (FAILED(hr))
        WARN("CreateReservedBuffer failed hr=", std::hex, uint32_t(hr), std::dec);
      return hr;
    default:
      break;
    }
    WARN("CreateReservedResource: invalid dimension ", pDesc->Dimension);
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE
  CreateSharedHandle(
      ID3D12DeviceChild *object, const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle
  ) {
    return dxmt::CreateSharedHandleForObject(object, attributes, name, handle);
  };

  HRESULT STDMETHODCALLTYPE
  OpenSharedHandle(HANDLE handle, REFIID riid, void **object) {
    return dxmt::OpenSharedObject(handle, riid, object);
  };

  HRESULT STDMETHODCALLTYPE
  OpenSharedHandleByName(const WCHAR *name, DWORD access, HANDLE *handle) {
    return dxmt::OpenSharedHandleByNameImpl(name, access, handle);
  };

  /* Residency: a pageable object's Metal allocations (a heap, or a committed resource's buffer / texture) leave the
   * device's residency set when it is evicted and return when it is made resident again. Like D3D12, residency
   * is counted: an object created resident needs as many MakeResident calls as Evict calls to be resident. */
  std::vector<WMT::Allocation>
  PageableAllocations(ID3D12Pageable *object) {
    std::vector<WMT::Allocation> out;
    if (!object)
      return out;
    Com<ID3D12Heap> heap;
    if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&heap)))) {
      auto h = static_cast<MTLD3D12Heap *>(heap.ptr());
      if (h->heap)
        out.push_back(WMT::Allocation{h->heap.handle});
      return out;
    }
    Com<ID3D12Resource> res;
    if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&res)))) {
      auto r = static_cast<MTLD3D12Resource *>(res.ptr());
      if (r->is_reserved)
        return out; /* tiles live in heaps, which are evicted on their own */
      if (r->texture && r->texture->current() &&
          !r->texture->current()->flags().test(TextureAllocationFlag::AllocatedOnHeap))
        out.push_back(WMT::Allocation{r->texture->current()->texture().handle});
      if (r->buffer && r->buffer->current() &&
          !r->buffer->current()->flags().test(BufferAllocationFlag::AllocatedOnHeap))
        out.push_back(WMT::Allocation{r->buffer->current()->buffer().handle});
    }
    return out;
  }

  HRESULT STDMETHODCALLTYPE
  MakeResident(UINT ObjectCount, ID3D12Pageable *const *objects) {
    if (ObjectCount && !objects)
      return E_INVALIDARG;
    std::lock_guard<dxmt::mutex> lock(evict_lock_);
    for (UINT i = 0; i < ObjectCount; i++) {
      auto it = evicted_.find(objects[i]);
      if (it == evicted_.end())
        continue; /* already resident */
      if (--it->second == 0) {
        for (auto &a : PageableAllocations(objects[i]))
          RegisterResidency(a);
        evicted_.erase(it);
      }
    }
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  Evict(UINT ObjectCount, ID3D12Pageable *const *objects) {
    if (ObjectCount && !objects)
      return E_INVALIDARG;
    std::lock_guard<dxmt::mutex> lock(evict_lock_);
    for (UINT i = 0; i < ObjectCount; i++) {
      if (!objects[i])
        continue;
      if (evicted_[objects[i]]++ == 0) {
        for (auto &a : PageableAllocations(objects[i]))
          UnregisterResidency(a);
      }
    }
    return S_OK;
  };

  dxmt::mutex evict_lock_;
  std::unordered_map<ID3D12Pageable *, uint32_t> evicted_;

  HRESULT STDMETHODCALLTYPE
  CreateFence(UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void **ppFence) {
    return dxmt::CreateFence(this, InitialValue, Flags, riid, ppFence);
  };

  HRESULT STDMETHODCALLTYPE
  GetDeviceRemovedReason() {
    return DeviceRemovedReason();
  };

  void STDMETHODCALLTYPE GetCopyableFootprints(
      const D3D12_RESOURCE_DESC *pDesc, UINT FirstSubresource, UINT SubresourceCount, UINT64 BaseOffset,
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, UINT *pNumRows, UINT64 *pRowSizeInBytes, UINT64 *pTotalBytes
  ) {
    UINT64 TotalBytes = 0;
    UINT64 Offset = 0;
    UINT BlockWidth = 1;
    do {
      if (!pDesc)
        break;

      UINT PlaneCount = 1;
      UINT PerPlaneSubresources = DecomposeSubresource(*pDesc, 0);
      DXGI_FORMAT PlaneFormats[2] = {};
      UINT PlaneBytesPerTexel[2] = {};

      MTL_DXGI_FORMAT_DESC FormatDesc;

      if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (pDesc->Format != DXGI_FORMAT_UNKNOWN)
          break;
        PlaneFormats[0] = DXGI_FORMAT_UNKNOWN;
        PlaneBytesPerTexel[0] = 1;
      } else {
        if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), pDesc->Format, FormatDesc)))
          break;

        if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && pDesc->Height != 1)
          break;

        if (FormatDesc.Flag & MTL_DXGI_FORMAT_BC)
          BlockWidth = 4;

        if (FormatDesc.PlanarCount > 1) {
          assert(FormatDesc.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER));
          PlaneCount = FormatDesc.PlanarCount;
          PlaneFormats[0] = DXGI_FORMAT_R32_TYPELESS;
          PlaneBytesPerTexel[0] = 4;
          PlaneFormats[1] = DXGI_FORMAT_R8_TYPELESS;
          PlaneBytesPerTexel[1] = 1;
        } else {
          PlaneFormats[0] = pDesc->Format;
          PlaneBytesPerTexel[0] = FormatDesc.BytesPerTexel;
          if (PlaneBytesPerTexel[0] == 0)
            break;
        }
      }

      if (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        PerPlaneSubresources *= pDesc->DepthOrArraySize;

      if (FirstSubresource >= PerPlaneSubresources * PlaneCount ||
          SubresourceCount > PerPlaneSubresources * PlaneCount - FirstSubresource) {
        WARN("GetCopyableFootprints: subresource is out of range");
        break;
      }

      for (unsigned i = 0; i < SubresourceCount; i++) {
        auto Subresource = FirstSubresource + i;
        auto Plane = 0u, MipLevel = 0u;
        DecomposeSubresource(*pDesc, Subresource, &MipLevel, NULL, &Plane);
        auto Extent = GetResourceExtent(*pDesc, MipLevel);
        auto Width = align(Extent.right, BlockWidth);
        auto Height = align(Extent.bottom, BlockWidth);
        auto RowCount = Height / BlockWidth;
        auto Depth = Extent.back;
        auto RowSize = (Width / BlockWidth) * PlaneBytesPerTexel[Plane];
        auto RowPitch = align(RowSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * PlaneCount);
        if (pLayouts) {
          pLayouts[i].Offset = BaseOffset + Offset;
          pLayouts[i].Footprint.Format = PlaneFormats[Plane];
          pLayouts[i].Footprint.Width = Width;
          pLayouts[i].Footprint.Height = Height;
          pLayouts[i].Footprint.Depth = Depth;
          pLayouts[i].Footprint.RowPitch = RowPitch;
        }
        if (pNumRows)
          pNumRows[i] = RowCount;
        if (pRowSizeInBytes)
          pRowSizeInBytes[i] = RowSize;

        auto SubresourceSize = RowPitch * (RowCount - 1) + RowSize;
        SubresourceSize =
            align(SubresourceSize, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * PlaneCount) * (Depth - 1) + SubresourceSize;

        TotalBytes = Offset + SubresourceSize;
        Offset = align(TotalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
      }
      if (pTotalBytes)
        *pTotalBytes = TotalBytes;
      return;
    } while (0);
    for (unsigned i = 0; i < SubresourceCount; i++) {
      if (pLayouts) {
        pLayouts[i].Offset = ~0ull;
        pLayouts[i].Footprint.Format = ~(DXGI_FORMAT)0u;
        pLayouts[i].Footprint.Width = ~0u;
        pLayouts[i].Footprint.Height = ~0u;
        pLayouts[i].Footprint.Depth = ~0u;
        pLayouts[i].Footprint.RowPitch = ~0u;
      }
      if (pNumRows)
        pNumRows[i] = ~0u;
      if (pRowSizeInBytes)
        pRowSizeInBytes[i] = ~0ull;
    }
    if (pTotalBytes)
      *pTotalBytes = UINT64_MAX;
  };

  HRESULT STDMETHODCALLTYPE
  CreateQueryHeap(const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppHeap) {
    return dxmt::CreateQueryHeap(this, pDesc, riid, ppHeap);
  };

  /* Metal does not let applications pin GPU clocks; the request is recorded (the GPU keeps its own DVFS) */
  HRESULT STDMETHODCALLTYPE
  SetStablePowerState(WINBOOL Enable) {
    stable_power_state_ = Enable != FALSE;
    return S_OK;
  };
  bool stable_power_state_ = false;

  /* DRED: available once the device is removed (like Windows); the device state follows the removal reason.
   * Breadcrumb and page fault node lists are empty: Metal reports neither the faulting command nor address. */
  class DredData final : public ID3D12DeviceRemovedExtendedData2 {
  public:
    MTLD3D12DeviceImpl *device = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override { return device->QueryInterface(riid, ppv); }
    ULONG STDMETHODCALLTYPE AddRef() override { return device->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return device->Release(); }
    HRESULT STDMETHODCALLTYPE GetAutoBreadcrumbsOutput(D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT *out) override {
      if (!out)
        return E_INVALIDARG;
      if (GetDredEnablement().auto_breadcrumbs == D3D12_DRED_ENABLEMENT_FORCED_OFF ||
          device->DeviceRemovedReason() == S_OK)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
      out->pHeadAutoBreadcrumbNode = nullptr;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPageFaultAllocationOutput(D3D12_DRED_PAGE_FAULT_OUTPUT *out) override {
      if (!out)
        return E_INVALIDARG;
      if (GetDredEnablement().page_fault == D3D12_DRED_ENABLEMENT_FORCED_OFF || device->DeviceRemovedReason() == S_OK)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
      *out = {};
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAutoBreadcrumbsOutput1(D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 *out) override {
      if (!out)
        return E_INVALIDARG;
      if (GetDredEnablement().auto_breadcrumbs == D3D12_DRED_ENABLEMENT_FORCED_OFF ||
          device->DeviceRemovedReason() == S_OK)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
      out->pHeadAutoBreadcrumbNode = nullptr;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPageFaultAllocationOutput1(D3D12_DRED_PAGE_FAULT_OUTPUT1 *out) override {
      if (!out)
        return E_INVALIDARG;
      if (GetDredEnablement().page_fault == D3D12_DRED_ENABLEMENT_FORCED_OFF || device->DeviceRemovedReason() == S_OK)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
      *out = {};
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPageFaultAllocationOutput2(D3D12_DRED_PAGE_FAULT_OUTPUT2 *out) override {
      if (!out)
        return E_INVALIDARG;
      if (GetDredEnablement().page_fault == D3D12_DRED_ENABLEMENT_FORCED_OFF || device->DeviceRemovedReason() == S_OK)
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
      *out = {};
      return S_OK;
    }
    D3D12_DRED_DEVICE_STATE STDMETHODCALLTYPE GetDeviceState() override {
      switch (device->DeviceRemovedReason()) {
      case S_OK: return D3D12_DRED_DEVICE_STATE_UNKNOWN;
      case DXGI_ERROR_DEVICE_HUNG: return D3D12_DRED_DEVICE_STATE_HUNG;
      case DXGI_ERROR_DEVICE_RESET: return D3D12_DRED_DEVICE_STATE_PAGEFAULT;
      default: return D3D12_DRED_DEVICE_STATE_FAULT;
      }
    }
  };
  DredData dred_data_;

  HRESULT STDMETHODCALLTYPE
  CreateCommandSignature(
      const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature, REFIID riid,
      void **ppCommandSignature
  ) {
    return dxmt::CreateCommandSignature(this, pDesc, pRootSignature, riid, ppCommandSignature);
  };

  void STDMETHODCALLTYPE GetResourceTiling(
      ID3D12Resource *pResource, UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo,
      D3D12_TILE_SHAPE *StandardTileShape, UINT *SubresourceTilingCount, UINT FirstSubresourceTiling,
      D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) {
    if (!pResource)
      return;
    static_cast<MTLD3D12Resource *>(pResource)->GetResourceTiling(
        TotalTileCount, PackedMipInfo, StandardTileShape, SubresourceTilingCount, FirstSubresourceTiling,
        SubresourceTilings
    );
  };

  LUID *STDMETHODCALLTYPE
  GetAdapterLuid(LUID *ret) {
    *ret = WineAdapterLuid(adapter_->GetMTLDevice().registryID());
    return ret;
  }

  HRESULT STDMETHODCALLTYPE
  CreatePipelineLibrary(const void *blob, SIZE_T blob_size, REFIID iid, void **lib) {
    return dxmt::CreatePipelineLibrary(this, blob, blob_size, iid, lib);
  };

  HRESULT STDMETHODCALLTYPE
  SetEventOnMultipleFenceCompletion(
      ID3D12Fence *const *pFences, const UINT64 *pValues, UINT FenceCount, D3D12_MULTIPLE_FENCE_WAIT_FLAGS Flags,
      HANDLE hEvent
  ) {
    WARN_ONCE("SetEventOnMultipleFenceCompletion: called count=", FenceCount, " flags=", uint32_t(Flags));
    if (!FenceCount || !pFences || !pValues)
      return E_INVALIDARG;
    if (Flags != D3D12_MULTIPLE_FENCE_WAIT_FLAG_NONE && Flags != D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY)
      return E_INVALIDARG;
    if (FenceCount == 1)
      return pFences[0]->SetEventOnCompletion(pValues[0], hEvent);

    bool wait_any = (Flags == D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY);
    bool satisfied = wait_any ? false : true;
    for (UINT i = 0; i < FenceCount; i++) {
      if (!pFences[i])
        return E_INVALIDARG;
      bool done = pFences[i]->GetCompletedValue() >= pValues[i];
      if (wait_any && done) {
        satisfied = true;
        break;
      }
      if (!wait_any && !done) {
        satisfied = false;
      }
    }
    if (satisfied) {
      if (hEvent)
        SetEvent(hEvent);
      return S_OK;
    }

    if (wait_any) {
      if (hEvent) {
        for (UINT i = 0; i < FenceCount; i++) {
          event_listener.setEventOnValue(static_cast<MTLD3D12Fence *>(pFences[i])->fence.ptr(), hEvent, pValues[i]);
        }
        return S_OK;
      }
      HANDLE tmp = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!tmp)
        return E_FAIL;
      for (UINT i = 0; i < FenceCount; i++) {
        event_listener.setEventOnValue(static_cast<MTLD3D12Fence *>(pFences[i])->fence.ptr(), tmp, pValues[i]);
      }
      WaitForSingleObject(tmp, INFINITE);
      CloseHandle(tmp);
      return S_OK;
    }

    if (!hEvent) {
      for (UINT i = 0; i < FenceCount; i++) {
        static_cast<MTLD3D12Fence *>(pFences[i])->fence->wait(pValues[i]);
      }
      return S_OK;
    }

    std::vector<std::pair<Com<MTLD3D12Fence>, UINT64>> items;
    items.reserve(FenceCount);
    for (UINT i = 0; i < FenceCount; i++) {
      items.emplace_back(static_cast<MTLD3D12Fence *>(pFences[i]), pValues[i]);
    }
    HANDLE dup_event = nullptr;
    bool owns_handle =
        DuplicateHandle(GetCurrentProcess(), hEvent, GetCurrentProcess(), &dup_event, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0;
    HANDLE signal_handle = owns_handle ? dup_event : hEvent;

    dxmt::thread([items = std::move(items), signal_handle, owns_handle]() mutable {
      for (auto &item : items) {
        item.first->fence->wait(item.second);
      }
      SetEvent(signal_handle);
      if (owns_handle)
        CloseHandle(signal_handle);
    }).detach();
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  SetResidencyPriority(UINT ObjectCount, ID3D12Pageable *const *pObjects, const D3D12_RESIDENCY_PRIORITY *pPriorities) {
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC *pDesc, REFIID riid, void **ppPipelineState) {
    const char *stream_start = reinterpret_cast<const char *>(pDesc->pPipelineStateSubobjectStream);
    const char *stream_end = stream_start + pDesc->SizeInBytes;

    D3D12_COMPUTE_PIPELINE_STATE_DESC desc_cs{};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc_graphics{};
    {
      desc_graphics.DepthStencilState.DepthEnable = TRUE;
      desc_graphics.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      desc_graphics.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
      desc_graphics.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
      desc_graphics.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
      desc_graphics.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
      desc_graphics.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
      desc_graphics.DepthStencilState.BackFace = desc_graphics.DepthStencilState.FrontFace;
      desc_graphics.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      desc_graphics.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
      desc_graphics.RasterizerState.DepthClipEnable = TRUE;
      desc_graphics.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
      desc_graphics.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      desc_graphics.SampleDesc.Count = 1;
      desc_graphics.SampleDesc.Quality = 0;
      desc_graphics.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
    }

    uint32_t defined_type = 0;
    bool depth_bounds_test = false;
    D3D12_SHADER_BYTECODE desc_ms{};

    while (stream_start < stream_end) {
      if (stream_start + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) > stream_end) {
        ERR("CreatePipelineState: invalid stream");
        return E_INVALIDARG;
      }
      auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE *>(stream_start);

      if (defined_type & (1 << type)) {
        ERR("CreatePipelineState: duplicated subobejct type ", type);
        return E_INVALIDARG;
      }
      defined_type |= (1 << type);

#define GET_STREAM_DATA(data_type)                                                                                     \
  using subobject_t = struct {                                                                                         \
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;                                                                          \
    data_type data;                                                                                                    \
  };                                                                                                                   \
  auto subobject = reinterpret_cast<subobject_t const *>(stream_start);                                                \
  if (stream_start + sizeof(*subobject) > stream_end) {                                                                \
    ERR("CreatePipelineState: invalid stream");                                                                        \
    return E_INVALIDARG;                                                                                               \
  }                                                                                                                    \
  stream_start += align(sizeof(*subobject), sizeof(void *));

      switch (type) {
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: {
        GET_STREAM_DATA(ID3D12RootSignature *);
        desc_cs.pRootSignature = subobject->data;
        desc_graphics.pRootSignature = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.VS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.PS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.DS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.HS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_graphics.GS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        desc_cs.CS = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
        GET_STREAM_DATA(D3D12_STREAM_OUTPUT_DESC);
        desc_graphics.StreamOutput = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: {
        GET_STREAM_DATA(D3D12_BLEND_DESC);
        desc_graphics.BlendState = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: {
        GET_STREAM_DATA(UINT);
        desc_graphics.SampleMask = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: {
        GET_STREAM_DATA(D3D12_RASTERIZER_DESC);
        desc_graphics.RasterizerState = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: {
        GET_STREAM_DATA(D3D12_DEPTH_STENCIL_DESC);
        desc_graphics.DepthStencilState = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
        GET_STREAM_DATA(D3D12_INPUT_LAYOUT_DESC);
        desc_graphics.InputLayout = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: {
        GET_STREAM_DATA(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
        desc_graphics.IBStripCutValue = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: {
        GET_STREAM_DATA(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
        desc_graphics.PrimitiveTopologyType = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
        GET_STREAM_DATA(D3D12_RT_FORMAT_ARRAY);
        memcpy(desc_graphics.RTVFormats, subobject->data.RTFormats, sizeof(desc_graphics.RTVFormats));
        desc_graphics.NumRenderTargets = subobject->data.NumRenderTargets;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: {
        GET_STREAM_DATA(DXGI_FORMAT);
        desc_graphics.DSVFormat = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: {
        GET_STREAM_DATA(DXGI_SAMPLE_DESC);
        desc_graphics.SampleDesc = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: {
        GET_STREAM_DATA(UINT);
        desc_graphics.NodeMask = subobject->data;
        desc_cs.NodeMask = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: {
        GET_STREAM_DATA(D3D12_CACHED_PIPELINE_STATE);
        desc_graphics.CachedPSO = subobject->data;
        desc_cs.CachedPSO = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: {
        GET_STREAM_DATA(D3D12_PIPELINE_STATE_FLAGS);
        desc_graphics.Flags = subobject->data;
        desc_cs.Flags = subobject->data;
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
        GET_STREAM_DATA(D3D12_DEPTH_STENCIL_DESC1);
        desc_graphics.DepthStencilState.StencilEnable = subobject->data.StencilEnable;
        desc_graphics.DepthStencilState.DepthEnable = subobject->data.DepthEnable;
        desc_graphics.DepthStencilState.DepthFunc = subobject->data.DepthFunc;
        desc_graphics.DepthStencilState.DepthWriteMask = subobject->data.DepthWriteMask;
        desc_graphics.DepthStencilState.StencilWriteMask = subobject->data.StencilWriteMask;
        desc_graphics.DepthStencilState.StencilReadMask = subobject->data.StencilReadMask;
        desc_graphics.DepthStencilState.BackFace = subobject->data.BackFace;
        desc_graphics.DepthStencilState.FrontFace = subobject->data.FrontFace;
        if (subobject->data.DepthBoundsTestEnable) {
          depth_bounds_test = true;
        }
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
        GET_STREAM_DATA(D3D12_VIEW_INSTANCING_DESC);
        if (subobject->data.Flags) {
          WARN("CreatePipelineState: ignore ViewInstancing");
        }
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        if (subobject->data.pShaderBytecode) {
          /* debug: DXMT_AIR_DUMP=C:\\dir\\ saves the DXIL of every mesh / amplification shader */
          if (auto dump_dir = env::getEnvVar("DXMT_AIR_DUMP"); !dump_dir.empty()) {
            static std::atomic<uint32_t> n{0};
            auto path = str::format(dump_dir, "as_", n.fetch_add(1), ".dxil");
            if (FILE *f = fopen(path.c_str(), "wb")) {
              fwrite(subobject->data.pShaderBytecode, 1, subobject->data.BytecodeLength, f);
              fclose(f);
            }
          }
          ERR("CreatePipelineState: amplification shaders are not supported");
          return E_NOTIMPL;
        }
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: {
        GET_STREAM_DATA(D3D12_SHADER_BYTECODE);
        if (subobject->data.pShaderBytecode) {
          /* debug: DXMT_AIR_DUMP=C:\\dir\\ saves the DXIL of every mesh / amplification shader */
          if (auto dump_dir = env::getEnvVar("DXMT_MS_DUMP"); !dump_dir.empty()) {
            static std::atomic<uint32_t> n{0};
            auto path = str::format(dump_dir, "ms_", n.fetch_add(1), ".dxil");
            if (FILE *f = fopen(path.c_str(), "wb")) {
              fwrite(subobject->data.pShaderBytecode, 1, subobject->data.BytecodeLength, f);
              fclose(f);
            }
          }
          desc_ms = subobject->data;
        }
        break;
      }
      default:
        ERR("CreatePipelineState: unhandled subobject type ", type);
        return E_INVALIDARG;
      }
    }

    if (desc_cs.CS.pShaderBytecode) {
      uint32_t incompatible_type =
          (1 << D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS | 1 << D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS |
           1 << D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS);
      if (defined_type & incompatible_type) {
        ERR("CreatePipelineState: invalid compute pipeline state stream");
        return E_INVALIDARG;
      }
      return CreateComputePipelineState(&desc_cs, riid, ppPipelineState);
    }

    return dxmt::CreateGraphicsPipelineState(this, &desc_graphics, riid, ppPipelineState, depth_bounds_test, &desc_ms);
  }

  HRESULT STDMETHODCALLTYPE
  OpenExistingHeapFromAddress(const void *pAddress, REFIID riid, void **ppHeap) {
    WARN_ONCE("OpenExistingHeapFromAddress: E_NOTIMPL");
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  OpenExistingHeapFromFileMapping(HANDLE hFileMapping, REFIID riid, void **ppHeap) {
    WARN_ONCE("OpenExistingHeapFromFileMapping: E_NOTIMPL");
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  EnqueueMakeResident(
      D3D12_RESIDENCY_FLAGS Flags, UINT NumObjects, ID3D12Pageable *const *ppObjects, ID3D12Fence *pFence,
      UINT64 FenceValue
  ) {
    WARN_ONCE("EnqueueMakeResident: called");
    MakeResident(NumObjects, ppObjects);
    if (pFence)
      return pFence->Signal(FenceValue);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommandList1(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, D3D12_COMMAND_LIST_FLAGS Flags, REFIID riid, void **ppCommandList
  ) {
    WARN_ONCE("CreateCommandList1: called");
    return dxmt::CreateClosedCommandList(this, NodeMask, Type, Flags, riid, ppCommandList);
  }

  HRESULT STDMETHODCALLTYPE
  CreateProtectedResourceSession(const D3D12_PROTECTED_RESOURCE_SESSION_DESC *pDesc, REFIID riid, void **ppSession) {
    if (!pDesc)
      return E_INVALIDARG;
    D3D12_PROTECTED_RESOURCE_SESSION_DESC1 desc1{};
    desc1.NodeMask = pDesc->NodeMask;
    desc1.Flags = pDesc->Flags;
    return dxmt::CreateProtectedResourceSession(this, &desc1, riid, ppSession);
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource1(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
      ID3D12ProtectedResourceSession *pSession, REFIID riid, void **ppResource
  ) {
    (void)pSession; /* no protected memory on Metal: the resource is created normally */
    return CreateCommittedResource(pHeapProps, HeapFlags, pDesc, InitialState, OptimizedClearValue, riid, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
  CreateHeap1(const D3D12_HEAP_DESC *pDesc, ID3D12ProtectedResourceSession *pSession, REFIID riid, void **ppHeap) {
    (void)pSession; /* no protected memory on Metal: the resource is created normally */
    return CreateHeap(pDesc, riid, ppHeap);
  }

  HRESULT STDMETHODCALLTYPE
  CreateReservedResource1(
      const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, ID3D12ProtectedResourceSession *pSession, REFIID riid,
      void **ppResource
  ) {
    (void)pSession; /* no protected memory on Metal: the resource is created normally */
    return CreateReservedResource(pDesc, InitialState, OptimizedClearValue, riid, ppResource);
  }

  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
  GetResourceAllocationInfo1(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT ResourceDestCount,
      const D3D12_RESOURCE_DESC *pDescs, D3D12_RESOURCE_ALLOCATION_INFO1 *pAllocationInfos
  ) {
    D3D12_RESOURCE_ALLOCATION_INFO1 resource_info;
    bool has_msaa_resource = false;

    __ret->SizeInBytes = 0;
    __ret->Alignment = 1;

    for (unsigned i = 0; i < ResourceDestCount; i++) {
      const D3D12_RESOURCE_DESC *desc = &pDescs[i];
      has_msaa_resource |= desc->SampleDesc.Count > 1;

      if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
          DEBUG("GetResourceAllocationInfo: invalid alignment ", desc->Alignment, " for buffer resource.\n");
          goto invalid;
        }
        resource_info.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        auto size_and_align = GetMTLDevice().heapBufferSizeAndAlign(desc->Width, {});
        resource_info.SizeInBytes = size_and_align.size;
      } else {
        WMTTextureInfo texture_info;
        if (FAILED(PopulateWMTTextureInfo(GetMTLDevice(), texture_info, *desc))) {
          DEBUG("GetResourceAllocationInfo: invalid texture descriptor\n");
          goto invalid;
        }
        auto size_and_align = GetMTLDevice().heapTextureSizeAndAlign(texture_info);
        resource_info.SizeInBytes = size_and_align.size;
        resource_info.Alignment = size_and_align.align;
        auto requested_alignment = desc->Alignment              ? desc->Alignment
                                   : desc->SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                                : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        resource_info.Alignment = std::max(resource_info.Alignment, requested_alignment);
      }

      resource_info.SizeInBytes = align(resource_info.SizeInBytes, resource_info.Alignment);
      resource_info.Offset = align(__ret->SizeInBytes, resource_info.Alignment);

      if (pAllocationInfos)
        pAllocationInfos[i] = resource_info;

      __ret->SizeInBytes = resource_info.Offset + resource_info.SizeInBytes;
      __ret->Alignment = std::max(__ret->Alignment, resource_info.Alignment);
    }

    __ret->SizeInBytes = align(__ret->SizeInBytes, __ret->Alignment);
    return __ret;

  invalid:

    __ret->SizeInBytes = ~(uint64_t)0;
    __ret->Alignment = has_msaa_resource ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                         : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    return __ret;
  }

  /* ID3D12Device5: no ray tracing or meta commands (both reported unsupported). */
  HRESULT STDMETHODCALLTYPE
  CreateLifetimeTracker(ID3D12LifetimeOwner *owner, REFIID riid, void **tracker) {
    return dxmt::CreateLifetimeTracker(this, owner, riid, tracker);
  }
  void STDMETHODCALLTYPE RemoveDevice() {
    SetDeviceRemoved(DXGI_ERROR_DEVICE_REMOVED);
  }
  HRESULT STDMETHODCALLTYPE
  EnumerateMetaCommands(UINT *count, D3D12_META_COMMAND_DESC *descs) {
    if (!count) return E_INVALIDARG;
    *count = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  EnumerateMetaCommandParameters(REFGUID id, D3D12_META_COMMAND_PARAMETER_STAGE stage, UINT *size, UINT *count,
                                 D3D12_META_COMMAND_PARAMETER_DESC *descs) { return E_INVALIDARG; }
  HRESULT STDMETHODCALLTYPE
  CreateMetaCommand(REFGUID id, UINT mask, const void *data, SIZE_T size, REFIID riid, void **cmd) { return E_INVALIDARG; }
  HRESULT STDMETHODCALLTYPE
  CreateStateObject(const D3D12_STATE_OBJECT_DESC *desc, REFIID riid, void **obj) {
    return dxmt::CreateStateObject(this, desc, riid, obj);
  }
  void STDMETHODCALLTYPE GetRaytracingAccelerationStructurePrebuildInfo(
      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *desc,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *info
  ) {
    if (!info)
      return;
    *info = {};
    if (!desc || !GetMTLDevice().supportsRaytracing())
      return;
    WMTASBuildDesc wdesc{};
    std::vector<WMTASGeometryDesc> geoms;
    std::vector<WMT::Buffer> used;
    if (!MTLD3D12AccelerationStructureRegistry::TranslateInputsToWMT(this, *desc, wdesc, geoms, used))
      return;
    auto sizes = GetMTLDevice().accelerationStructureSizes(wdesc);
    info->ResultDataMaxSizeInBytes = std::max<uint64_t>(align<uint64_t>(sizes.acceleration_structure_size, 256), 256);
    info->ScratchDataSizeInBytes = std::max<uint64_t>(align<uint64_t>(sizes.build_scratch_buffer_size, 256), 256);
    info->UpdateScratchDataSizeInBytes = std::max<uint64_t>(align<uint64_t>(sizes.refit_scratch_buffer_size, 256), 256);
  }
  D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS STDMETHODCALLTYPE
  CheckDriverMatchingIdentifier(D3D12_SERIALIZED_DATA_TYPE type, const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER *id) {
    if (!id)
      return D3D12_DRIVER_MATCHING_IDENTIFIER_UNRECOGNIZED;
    if (type != D3D12_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE)
      return D3D12_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
    auto uuid = rt_registry_.DriverUUID();
    if (std::memcmp(&id->DriverOpaqueGUID, &uuid, sizeof(GUID)) != 0 ||
        id->DriverOpaqueVersioningData[0] != uuid.Data1)
      return D3D12_DRIVER_MATCHING_IDENTIFIER_INCOMPATIBLE_VERSION;
    return D3D12_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE;
  }

  /* ID3D12Device6 */
  HRESULT STDMETHODCALLTYPE
  SetBackgroundProcessingMode(D3D12_BACKGROUND_PROCESSING_MODE mode, D3D12_MEASUREMENTS_ACTION action, HANDLE event,
                              WINBOOL *further) {
    if (further) *further = FALSE;
    if (event) SetEvent(event);
    return S_OK;
  }

  /* ID3D12Device7 */
  HRESULT STDMETHODCALLTYPE
  AddToStateObject(const D3D12_STATE_OBJECT_DESC *addition, ID3D12StateObject *from, REFIID riid, void **obj) {
    return dxmt::AddToStateObject(this, addition, from, riid, obj);
  }
  HRESULT STDMETHODCALLTYPE
  CreateProtectedResourceSession1(const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *desc, REFIID riid, void **session) {
    return dxmt::CreateProtectedResourceSession(this, desc, riid, session);
  }

  /* ID3D12Device8: D3D12_RESOURCE_DESC1 is D3D12_RESOURCE_DESC plus the sampler feedback mip
   * region, which only sampler feedback maps use (reported unsupported). */
  static D3D12_RESOURCE_DESC desc_from_desc1(const D3D12_RESOURCE_DESC1 *d) {
    D3D12_RESOURCE_DESC r;
    r.Dimension = d->Dimension;
    r.Alignment = d->Alignment;
    r.Width = d->Width;
    r.Height = d->Height;
    r.DepthOrArraySize = d->DepthOrArraySize;
    r.MipLevels = d->MipLevels;
    r.Format = d->Format;
    r.SampleDesc = d->SampleDesc;
    r.Layout = d->Layout;
    r.Flags = d->Flags;
    return r;
  }

  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
  GetResourceAllocationInfo2(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT Count, const D3D12_RESOURCE_DESC1 *pDescs,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pInfos
  ) {
    std::vector<D3D12_RESOURCE_DESC> descs(Count);
    for (UINT i = 0; i < Count; i++)
      descs[i] = desc_from_desc1(&pDescs[i]);
    return GetResourceAllocationInfo1(__ret, VisibleMask, Count, descs.data(), pInfos);
  }

  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource2(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1 *pDesc,
      D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
      ID3D12ProtectedResourceSession *pSession, REFIID riid, void **ppResource
  ) {
    if (!pDesc) return E_INVALIDARG;
    auto desc = desc_from_desc1(pDesc);
    return CreateCommittedResource1(pHeapProps, HeapFlags, &desc, InitialState, OptimizedClearValue, pSession, riid, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
  CreatePlacedResource1(
      ID3D12Heap *pHeap, UINT64 Offset, const D3D12_RESOURCE_DESC1 *pDesc, D3D12_RESOURCE_STATES InitialState,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
  ) {
    if (!pDesc) return E_INVALIDARG;
    auto desc = desc_from_desc1(pDesc);
    return CreatePlacedResource(pHeap, Offset, &desc, InitialState, OptimizedClearValue, riid, ppResource);
  }

  void STDMETHODCALLTYPE
  CreateSamplerFeedbackUnorderedAccessView(ID3D12Resource *target, ID3D12Resource *feedback, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    WARN("CreateSamplerFeedbackUnorderedAccessView: sampler feedback is not supported");
  }

  void STDMETHODCALLTYPE
  GetCopyableFootprints1(
      const D3D12_RESOURCE_DESC1 *pDesc, UINT First, UINT Count, UINT64 BaseOffset,
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, UINT *pNumRows, UINT64 *pRowSize, UINT64 *pTotal
  ) {
    auto desc = desc_from_desc1(pDesc);
    GetCopyableFootprints(&desc, First, Count, BaseOffset, pLayouts, pNumRows, pRowSize, pTotal);
  }

  /* ID3D12Device9 */
  HRESULT STDMETHODCALLTYPE
  CreateShaderCacheSession(const D3D12_SHADER_CACHE_SESSION_DESC *desc, REFIID riid, void **session) {
    return dxmt::CreateShaderCacheSession(this, desc, riid, session);
  }
  HRESULT STDMETHODCALLTYPE
  /* Shader caches DXMT owns: Metal's compiled-pipeline cache (managed by Metal), and the application's
   * shader cache sessions. Disable/enable is recorded; CLEAR of APPLICATION_MANAGED caches is the sessions'
   * own SetDeleteOnDestroy; the driver-side kinds have nothing DXMT can clear from here. */
  ShaderCacheControl(D3D12_SHADER_CACHE_KIND_FLAGS kinds, D3D12_SHADER_CACHE_CONTROL_FLAGS control) {
    if (!kinds || !control)
      return E_INVALIDARG;
    if ((control & D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE) && (control & D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE))
      return E_INVALIDARG;
    if (control & D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE)
      shader_cache_disabled_kinds_ |= kinds;
    if (control & D3D12_SHADER_CACHE_CONTROL_FLAG_ENABLE)
      shader_cache_disabled_kinds_ &= ~kinds;
    return S_OK;
  }
  UINT shader_cache_disabled_kinds_ = 0;
  HRESULT STDMETHODCALLTYPE
  CreateCommandQueue1(const D3D12_COMMAND_QUEUE_DESC *desc, REFIID creator, REFIID riid, void **queue) {
    return CreateCommandQueue(desc, riid, queue);
  }

  /* ID3D12Device10: enhanced barriers start a resource in a layout instead of a state. */
  HRESULT STDMETHODCALLTYPE
  CreateCommittedResource3(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC1 *pDesc,
      D3D12_BARRIER_LAYOUT InitialLayout, const D3D12_CLEAR_VALUE *OptimizedClearValue,
      ID3D12ProtectedResourceSession *pSession, UINT32 NumCastableFormats, DXGI_FORMAT *pCastableFormats,
      REFIID riid, void **ppResource
  ) {
    if (!pDesc || !pHeapProps) return E_INVALIDARG;
    D3D12_HEAP_PROPERTIES props = hb_normalize_heap(pHeapProps);
    auto state = hb_layout_to_state(InitialLayout, &props, pDesc->Dimension);
    return CreateCommittedResource2(pHeapProps, HeapFlags, pDesc, state, OptimizedClearValue, pSession, riid, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
  CreatePlacedResource2(
      ID3D12Heap *pHeap, UINT64 Offset, const D3D12_RESOURCE_DESC1 *pDesc, D3D12_BARRIER_LAYOUT InitialLayout,
      const D3D12_CLEAR_VALUE *OptimizedClearValue, UINT32 NumCastableFormats, DXGI_FORMAT *pCastableFormats,
      REFIID riid, void **ppResource
  ) {
    if (!pDesc || !pHeap) return E_INVALIDARG;
    auto heap_desc = static_cast<MTLD3D12Heap *>(pHeap)->GetDesc();
    auto state = hb_layout_to_state(InitialLayout, &heap_desc.Properties, pDesc->Dimension);
    return CreatePlacedResource1(pHeap, Offset, pDesc, state, OptimizedClearValue, riid, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
  CreateReservedResource2(
      const D3D12_RESOURCE_DESC *pDesc, D3D12_BARRIER_LAYOUT InitialLayout, const D3D12_CLEAR_VALUE *OptimizedClearValue,
      ID3D12ProtectedResourceSession *pSession, UINT32 NumCastableFormats, DXGI_FORMAT *pCastableFormats,
      REFIID riid, void **ppResource
  ) {
    if (!pDesc)
      return E_INVALIDARG;
    auto state = hb_layout_to_state(InitialLayout, nullptr, pDesc->Dimension);
    return CreateReservedResource1(pDesc, state, OptimizedClearValue, pSession, riid, ppResource);
  }

  dxmt::mutex null_views_lock_;
  WMT::Reference<WMT::Buffer> null_texbuf_backing_[2];
  std::unordered_map<uint32_t, std::pair<WMT::Reference<WMT::Texture>, uint64_t>> null_views_;

  WMT::ResidencySet
  GetGlobalResidencySet() {
    return residency_set_;
  };

  uint64_t
  NullViewResourceID(bool uav, uint32_t view_dimension, DXGI_FORMAT format) {
    /* sample type: 0 float, 1 uint, 2 sint */
    int cls = 0;
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
      cls = 1;
      break;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
      cls = 2;
      break;
    default:
      break;
    }
    /* SRV and UAV dimension values that matter here coincide for buffer/1D/2D/2D array/3D; cubes are SRV only */
    WMTTextureType type;
    uint32_t array_length = 1, slices = 1;
    switch (view_dimension) {
    case D3D12_SRV_DIMENSION_BUFFER: type = WMTTextureTypeTextureBuffer; break;
    case D3D12_SRV_DIMENSION_TEXTURE1D: case D3D12_SRV_DIMENSION_TEXTURE2D: type = WMTTextureType2D; break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: type = WMTTextureType2DArray; break;
    case D3D12_SRV_DIMENSION_TEXTURE3D: type = WMTTextureType3D; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
      if (uav) return 0;
      type = WMTTextureTypeCube; slices = 6; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
      if (uav) return 0;
      type = WMTTextureTypeCubeArray; slices = 6; break;
    default:
      return 0; /* multisample: left as before */
    }
    uint32_t key = (uav ? 1u : 0u) | (uint32_t(cls) << 1) | (uint32_t(type) << 3);
    std::unique_lock<dxmt::mutex> lock(null_views_lock_);
    if (auto it = null_views_.find(key); it != null_views_.end())
      return it->second.second;
    static const WMTPixelFormat formats[3] = {WMTPixelFormatRGBA32Float, WMTPixelFormatRGBA32Uint, WMTPixelFormatRGBA32Sint};
    WMTTextureInfo info{};
    info.pixel_format = formats[cls];
    info.width = 1;
    info.height = 1;
    info.depth = 1;
    info.array_length = array_length;
    info.type = type;
    info.mipmap_level_count = 1;
    info.sample_count = 1;
    info.usage = WMTTextureUsage(WMTTextureUsageShaderRead | (uav ? WMTTextureUsageShaderWrite : 0));
    info.options = WMTResourceStorageModeShared;
    WMT::Reference<WMT::Texture> tex;
    if (type == WMTTextureTypeTextureBuffer) {
      auto &backing = null_texbuf_backing_[uav ? 1 : 0];
      if (!backing) {
        WMTBufferInfo binfo{};
        binfo.length = 64;
        binfo.options = WMTResourceStorageModeShared;
        backing = GetMTLDevice().newBuffer(binfo);
        if (backing) {
          if (binfo.memory.get())
            memset(binfo.memory.get(), 0, 64);
          RegisterResidency(backing);
        }
      }
      if (backing)
        tex = backing.newTexture(info, 0, 16);
    } else {
      tex = GetMTLDevice().newTexture(info);
    }
    uint64_t id = 0;
    if (tex) {
      if (type != WMTTextureTypeTextureBuffer) {
        static const uint32_t zeros[4] = {0, 0, 0, 0};
        for (uint32_t s = 0; s < slices; s++)
          tex.replaceRegion({0, 0, 0}, {1, 1, 1}, 0, s, zeros, 16, 0);
      }
      id = info.gpu_resource_id;
      RegisterResidency(tex);
      TRACE("null descriptor texture: type ", uint32_t(type), " class ", cls, uav ? " uav" : " srv");
    }
    null_views_.emplace(key, std::make_pair(std::move(tex), id));
    return id;
  }

  HRESULT
  RegisterResidency(WMT::Allocation allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    residency_set_.addAllocations(&allocation, 1);
    residency_adds_dirty_.store(true, std::memory_order_release);
    dbgstats::residency_live++;
    return S_OK;
  }

  HRESULT
  UnregisterResidency(WMT::Allocation allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    residency_set_.removeAllocations(&allocation, 1);
    residency_removes_pending_.fetch_add(1, std::memory_order_release);
    dbgstats::residency_live--;
    return S_OK;
  }

  HRESULT
  RegisterResidencyAndVA(BufferAllocation *allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    interval_map_.emplace(allocation->gpuAddress(), allocation);
    if (allocation->flags().test(BufferAllocationFlag::AllocatedOnHeap))
      return S_OK;
    auto buffer = allocation->buffer();
    residency_set_.addAllocations(&buffer, 1);
    residency_adds_dirty_.store(true, std::memory_order_release);
    dbgstats::residency_live++;
    return S_OK;
  }

  HRESULT
  UnregisterResidencyAndVA(BufferAllocation *allocation) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    interval_map_.erase(allocation->gpuAddress());
    if (allocation->flags().test(BufferAllocationFlag::AllocatedOnHeap))
      return S_OK;
    auto buffer = allocation->buffer();
    residency_set_.removeAllocations(&buffer, 1);
    residency_removes_pending_.fetch_add(1, std::memory_order_release);
    dbgstats::residency_live--;
    return S_OK;
  }

  void
  CommitResidencyIfDirty(bool force_removes = false) final {
    bool adds = residency_adds_dirty_.load(std::memory_order_acquire);
    uint32_t removes = residency_removes_pending_.load(std::memory_order_acquire);
    if (!adds && !(removes >= 64 || (force_removes && removes > 0)))
      return;
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    adds = residency_adds_dirty_.exchange(false, std::memory_order_acq_rel);
    removes = residency_removes_pending_.load(std::memory_order_acquire);
    if (!adds && !(removes >= 64 || (force_removes && removes > 0)))
      return;
    residency_removes_pending_.store(0, std::memory_order_release);
    residency_set_.commit();
    dbgstats::residency_commits++;
  }

  uint64_t BeginCmdBufSeq() final {
    std::lock_guard<dxmt::mutex> lock(cmdbuf_seq_lock_);
    uint64_t seq = submitted_cmdbuf_seq_.load(std::memory_order_relaxed) + 1;
    running_cmdbuf_seqs_.insert(running_cmdbuf_seqs_.end(), seq);
    submitted_cmdbuf_seq_.store(seq, std::memory_order_release);
    return seq;
  }
  uint64_t GetSubmittedCmdBufSeq() const final {
    return submitted_cmdbuf_seq_.load(std::memory_order_acquire);
  }
  void EndCmdBufSeq(uint64_t seq) final {
    std::lock_guard<dxmt::mutex> lock(cmdbuf_seq_lock_);
    running_cmdbuf_seqs_.erase(seq);
    completed_cmdbuf_seq_.store(
        running_cmdbuf_seqs_.empty() ? submitted_cmdbuf_seq_.load(std::memory_order_relaxed)
                                     : *running_cmdbuf_seqs_.begin() - 1,
        std::memory_order_release
    );
  }
  uint64_t GetCompletedCmdBufSeq() const final {
    return completed_cmdbuf_seq_.load(std::memory_order_acquire);
  }

  BufferAllocation *
  LookupBufferByVA(D3D12_GPU_VIRTUAL_ADDRESS VA, uint64_t *pOffset) {
    std::unique_lock<dxmt::mutex> lock(residency_lock_);
    auto iter = interval_map_.upper_bound(VA);
    if (iter == interval_map_.begin()) {
      *pOffset = 0;
      return {};
    }
    --iter;
    *pOffset = VA - iter->first;
    return iter->second;
  }

  InternalCommandLibrary &
  GetLib() {
    return command_library;
  }

  virtual FormatCapability
  GetMTLPixelFormatCapability(WMTPixelFormat Format) final {
    Format = ORIGINAL_FORMAT(Format);
    if (!format_inspector_.textureCapabilities.contains(Format))
      return FormatCapability(0);
    return format_inspector_.textureCapabilities.at(Format);
  };

  MTLD3D12AccelerationStructureRegistry &
  GetRTRegistry() final {
    return rt_registry_;
  }

  MTLD3D12AccelerationStructureRegistry rt_registry_;
};

HRESULT
CreateD3D12Device(IMTLDXGIAdapter *pAdapter, D3D_FEATURE_LEVEL MinimumFeatueLevel, const IID &riid, void **ppDevice) {
  auto device = Com(new MTLD3D12DeviceImpl(pAdapter, MinimumFeatueLevel));
  HRESULT hr = device->Initialize();
  if (FAILED(hr))
    return hr;
  return device->QueryInterface(riid, ppDevice);
};

} // namespace dxmt