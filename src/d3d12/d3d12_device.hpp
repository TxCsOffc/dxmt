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
#include <atomic>
#include "d3d12.h"
#include "d3d12_command_encoder.hpp"
#include "d3d12_descriptor_heap.hpp"
#include "d3d12_raytracing.hpp"
#include "d3d12_sparse.hpp"
#include "dxgi1_2.h"
#include "dxgi_interfaces.h"
#include "airconv_public.h"
#include "dxmt_buffer.hpp"
#include "dxmt_command.hpp"
#include "dxmt_fence.hpp"
#include "dxmt_format.hpp"
#include "dxmt_presenter.hpp"
#include "dxmt_texture.hpp"
#include "log/log.hpp"
#include <memory>

#define IMPLEMENT_ME                                                                                                   \
  do {                                                                                                                 \
    Logger::err(str::format(__FILE__, ":", __FUNCTION__, "(", __LINE__, ") is not implemented."));                     \
    abort();                                                                                                           \
    __builtin_unreachable();                                                                                           \
  } while (0);

namespace dxmt {

class MTLD3D12GraphicsCommandList : public ID3D12GraphicsCommandList7 {
public:
  EncoderData *entry;
  size_t encoder_count;
};

class MTLD3D12CommandAllocator : public ID3D12CommandAllocator {
public:
  virtual HRESULT STDMETHODCALLTYPE CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
      void **ppCommandList
  ) = 0;
};

class MTLD3D12CommandQueue : public ID3D12CommandQueue {
public:
  /* filled by the queue when a present's command buffer has completed (for GetFrameStatistics) */
  struct PresentStatistics {
    std::atomic<uint32_t> completed{0};
    std::atomic<int64_t> last_qpc{0};
  };
  virtual HRESULT Present(
      Presenter *presenter, ID3D12Resource *backbuffer, HANDLE hLantecyWaitable, double after,
      PresentStatistics *stats = nullptr
  ) = 0;
  virtual void WaitUntilGPUIdle() = 0;
  /* returns once every operation submitted so far has been encoded (the queue encodes on a thread of its own) */
  virtual void DrainSubmissions() = 0;
};

/* debug (DXMT_DLSS_DUMP): the 2D textures up to 4x4 texels, which hold things like an exposure value */
struct DebugDrawRecord {
  uint64_t target; /* handle of color attachment 0 */
  uint32_t pso_id;
  uint64_t ps_hash, vs_hash;
  uint32_t width, height;
};
extern std::vector<DebugDrawRecord> g_debug_draws; /* DXMT_DLSS_DUMP: the last draws, ring of 4096 */
extern uint32_t g_debug_draw_next;
extern std::atomic<int> g_trace_dispatch;
extern std::vector<Rc<Buffer>> g_small_buffers;
extern std::vector<Rc<Texture>> g_output_size_textures;
extern std::vector<Rc<Texture>> g_tiny_textures;
extern dxmt::mutex g_tiny_textures_lock;

class MTLD3D12Resource : public ID3D12Resource {
public:
  Rc<Texture> texture;
  Rc<Buffer> buffer;
  std::unique_ptr<SparseTilingInfo> sparse_info;
  bool is_reserved = false;
  bool is_sparse_fallback = false;
  /* Depth32Float twin of an R32 color texture that receives depth resolves (Metal resolves
   * depth only into a depth texture). Created on first use. */
  Rc<Texture> depth_resolve_twin;

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) = 0;

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) = 0;
};

class MTLD3D12Heap : public ID3D12Heap {
public:
  WMT::Reference<WMT::Heap> heap;
};

class MTLD3D12Fence : public ID3D12Fence1 {
public:
  Rc<Fence> fence;
};

class MTLD3D12RootSignature : public ID3D12RootSignature {
public:
  virtual UINT GetBlob(const void **ppBlob) = 0;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;

  uint32_t UploadQwords;
  uint32_t ParameterSlots;
  uint32_t const *SlotQwordOffsets;
  uint32_t DirectResourceHeapQwordOffset = ~0u;
  uint32_t DirectSamplerHeapQwordOffset = ~0u;

  size_t NumStaticSamplers;
  uint64_t const *EncodedStaticSamplers;

  /* debug: per-slot root parameter layout (filled at creation) */
  struct DebugRange {
    uint8_t type; // D3D12_DESCRIPTOR_RANGE_TYPE
    uint32_t base_register, space, count, offset;
  };
  struct DebugParam {
    uint8_t type;       // D3D12_ROOT_PARAMETER_TYPE
    uint8_t visibility; // D3D12_SHADER_VISIBILITY
    uint32_t register_, space;
    std::vector<DebugRange> ranges;
  };
  std::vector<DebugParam> DebugParams;
};

class MTLD3D12CommandSignature : public ID3D12CommandSignature {
public:
  D3D12_INDIRECT_ARGUMENT_TYPE CommandType;
  UINT UpdateRootArguments : 1;
  UINT UpdateVertexBuffers : 1;
  UINT UpdateIndexBuffer   : 1;
  UINT ByteStride = 0;
  UINT NumArgumentDescs = 0;

  WMT::Reference<WMT::ComputePipelineState> compute_resolver;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

class MTLD3D12QueryHeap : public ID3D12QueryHeap {
public:
  D3D12_QUERY_HEAP_TYPE Type;
  UINT Count = 0;
  /* TIMESTAMP / COPY_QUEUE_TIMESTAMP heaps: one Metal timestamp counter sample per query */
  WMT::Reference<WMT::CounterSampleBuffer> TimestampSamples;
  /* resolved timestamps, kTimestampResolveStride bytes per query (Metal resolves counters at 256-byte offsets) */
  WMT::Reference<WMT::Buffer> TimestampResolved;
  uint64_t *TimestampResolvedCpu = nullptr; /* CPU view of TimestampResolved (shared storage) */
  /* queue submission sequence of the latest command buffer that sampled into this heap */
  std::atomic<uint64_t> LastSampleSeq{0};
  static constexpr uint32_t kTimestampResolveStride = 256;
  /* OCCLUSION / BINARY_OCCLUSION heaps: Count * 8 bytes */
  WMT::Reference<WMT::Buffer> OcclusionResults;
  /* PIPELINE_STATISTICS heaps: Count * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS) bytes */
  WMT::Reference<WMT::Buffer> PipelineStats;
};

class MTLD3D12PipelineState : public ID3D12PipelineState {
public:
  UINT IsComputePipelineState;

  static HRESULT
  InitializeShader(D3D12_SHADER_BYTECODE Bytecode, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl);
};

inline uint64_t
DebugShaderHash(const D3D12_SHADER_BYTECODE &b) {
  if (!b.pShaderBytecode)
    return 0;
  uint64_t h = 0xcbf29ce484222325ull;
  auto *p = static_cast<const uint8_t *>(b.pShaderBytecode);
  for (SIZE_T i = 0; i < b.BytecodeLength; i++)
    h = (h * 0x100000001b3ull) ^ p[i];
  return h;
}

class MTLD3D12GraphicsPipelineState : public MTLD3D12PipelineState {
public:
  uint32_t slot_mask = 0;
  enum WMTTriangleFillMode fill_mode;
  enum WMTCullMode cull_mode;
  enum WMTDepthClipMode depth_clip_mode;
  enum WMTWinding winding;
  float depth_bias;
  float scole_scale;
  float depth_bias_clamp;
  uint32_t forced_sample_count;
  bool is_geometry = 0;
  /* D3D12 mesh shader pipeline (no amplification stage): DispatchMesh draws it */
  bool is_mesh = 0;
  uint32_t mesh_threads[3] = {1, 1, 1};
  uint32_t mesh_group_stride = 0;     /* uints of scratch per group */
  uint32_t mesh_max_primitives = 0;
  WMT::Reference<WMT::RenderPipelineState> pso_mesh_pass; /* pass 1: runs the mesh shader into the scratch buffer */
  /* Metal refused the pipeline with indirect command buffer support (a fragment shader with rasterizer ordered
     views): it exists without, so ExecuteIndirect cannot execute it from an indirect command buffer */
  bool no_indirect_commands = false;
  bool is_tess = 0;
  bool is_conservative = false;
  uint32_t debug_id = 0; /* DebugPsoFilter id, 0 when disabled */
  uint64_t debug_vs_hash = 0, debug_ps_hash = 0; /* FNV-1 of the bytecode, the names of vkd3d-proton's shader dumps */
  bool depth_bounds_test = false; /* set before Initialize; emulated in the pixel shader */
  bool writes_depth = false;
  uint32_t tess_threads_per_patch;

  virtual WMT::DepthStencilState GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) = 0;

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) = 0;

  /* Variant whose color attachment formats match the formats actually bound
   * in the render pass (Invalid for slots with no texture). Metal requires an
   * exact match; D3D12 allows null RTVs and compatible view formats. */
  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology, const WMTPixelFormat *AttachmentFormats) = 0;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

class MTLD3D12ComputePipelineState : public MTLD3D12PipelineState {
public:
  WMT::Reference<WMT::ComputePipelineState> pso;
  WMTSize threadgroup_size;
  uint64_t debug_hash = 0; /* FNV-1 of the CS bytecode, as vkd3d-proton names its shader dumps */
  bool writes_buffers = false; /* DXIL compute shader that stores to UAV buffers / textures or does atomics on them */

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

/* DRED settings set through D3D12GetDebugInterface before the device is created */
struct DredEnablement {
  D3D12_DRED_ENABLEMENT auto_breadcrumbs = D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED;
  D3D12_DRED_ENABLEMENT page_fault = D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED;
  D3D12_DRED_ENABLEMENT watson_dump = D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED;
  D3D12_DRED_ENABLEMENT breadcrumb_context = D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED;
};
inline DredEnablement &
GetDredEnablement() {
  static DredEnablement e;
  return e;
}

class MTLD3D12Device;
HRESULT CreatePipelineLibrary(MTLD3D12Device *device, const void *blob, SIZE_T size, REFIID riid, void **library);
HRESULT CreateShaderCacheSession(
    MTLD3D12Device *device, const D3D12_SHADER_CACHE_SESSION_DESC *desc, REFIID riid, void **session
);
HRESULT CreateLifetimeTracker(MTLD3D12Device *device, ID3D12LifetimeOwner *owner, REFIID riid, void **tracker);
HRESULT CreateProtectedResourceSession(
    MTLD3D12Device *device, const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *desc, REFIID riid, void **session
);
HRESULT CreateSharedHandleForObject(IUnknown *object, const SECURITY_ATTRIBUTES *attributes, const WCHAR *name, HANDLE *handle);
HRESULT OpenSharedObject(HANDLE handle, REFIID riid, void **object);
HRESULT OpenSharedHandleByNameImpl(const WCHAR *name, DWORD access, HANDLE *handle);

class MTLD3D12Device : public ID3D12Device10 {
public:
  /* Device removal (RemoveDevice, or a Metal command buffer error such as a GPU timeout): the reason is
   * reported by GetDeviceRemovedReason/Present/Signal, and every fence completes with UINT64_MAX like on
   * Windows, so that nothing waits forever on GPU work that will never finish. */
  void
  SetDeviceRemoved(HRESULT reason) {
    HRESULT expected = S_OK;
    if (!removed_reason_.compare_exchange_strong(expected, reason))
      return;
    std::lock_guard<dxmt::mutex> lock(fences_lock_);
    for (auto f : live_fences_)
      f->sharedEvent().signalValue(~0ull);
  }
  HRESULT
  DeviceRemovedReason() const {
    return removed_reason_.load(std::memory_order_acquire);
  }
  void
  TrackFence(Fence *f, bool live) {
    std::lock_guard<dxmt::mutex> lock(fences_lock_);
    if (live) {
      live_fences_.push_back(f);
      if (DeviceRemovedReason() != S_OK)
        f->sharedEvent().signalValue(~0ull);
    } else {
      live_fences_.erase(std::remove(live_fences_.begin(), live_fences_.end(), f), live_fences_.end());
    }
  }

  virtual WMT::Device GetMTLDevice() = 0;

  virtual SM50_SHADER_METAL_VERSION GetShaderMetalVersion() const = 0;

  virtual D3D_FEATURE_LEVEL GetFeatureLevel() = 0;

  virtual HRESULT GetAdapter(REFIID riid, void **ppAdapter) = 0;

  virtual WMT::ResidencySet GetGlobalResidencySet() = 0;

  virtual HRESULT RegisterResidency(WMT::Allocation allocation) = 0;

  /* GPU resource id of a zero-filled 1x1 texture of the Metal type a D3D12 view dimension lowers to, for null
     descriptors: D3D12 reads of a null SRV/UAV return 0, a Metal handle of 0 is undefined. `uav` selects a separate
     set (writes to a null UAV land there, not in what null SRVs read). 0 when no such texture can be made. */
  virtual uint64_t NullViewResourceID(bool uav, uint32_t view_dimension, DXGI_FORMAT format) = 0;

  virtual HRESULT UnregisterResidency(WMT::Allocation allocation) = 0;

  virtual HRESULT RegisterResidencyAndVA(BufferAllocation *allocation) = 0;

  virtual HRESULT UnregisterResidencyAndVA(BufferAllocation *allocation) = 0;

  virtual void CommitResidencyIfDirty(bool force_removes = false) = 0;

  /* Command buffers of all queues share one numbering. GetCompletedCmdBufSeq: every command buffer up to and
     including this number has completed, on whichever queue. */
  virtual uint64_t BeginCmdBufSeq() = 0;
  virtual uint64_t GetSubmittedCmdBufSeq() const = 0;
  virtual void EndCmdBufSeq(uint64_t seq) = 0;
  virtual uint64_t GetCompletedCmdBufSeq() const = 0;

  virtual BufferAllocation *LookupBufferByVA(D3D12_GPU_VIRTUAL_ADDRESS VA, uint64_t *pOffset) = 0;

  virtual InternalCommandLibrary& GetLib() = 0;

  virtual FormatCapability GetMTLPixelFormatCapability(WMTPixelFormat Format) = 0;

  virtual MTLD3D12AccelerationStructureRegistry &GetRTRegistry() = 0;

  EventListener event_listener;

private:
  std::atomic<HRESULT> removed_reason_{S_OK};
  dxmt::mutex fences_lock_;
  std::vector<Fence *> live_fences_;

public:

  WMT::Reference<WMT::DepthStencilState> default_depth_stencil_state;
  WMT::Reference<WMT::Function> empty_fragment_function;
  /* scratch buffer the mesh shader pipelines write their outputs to (DispatchMesh) */
  dxmt::mutex mesh_scratch_lock;
  WMT::Reference<WMT::Buffer> mesh_scratch;
  uint64_t mesh_scratch_size = 0;
  void *mesh_scratch_cpu = nullptr;
  /* depth bounds test emulation for PSOs without a pixel shader: [0] single-sampled, [1] multisampled */
  WMT::Reference<WMT::Function> depth_bounds_fragment_function[2];

  WMT::Reference<WMT::ComputePipelineState> pso_accumulate_occlusion;
  WMT::Reference<WMT::ComputePipelineState> pso_add_pipeline_stats;
  WMT::Reference<WMT::ComputePipelineState> pso_accumulate_indirect_stats;
  WMT::Reference<WMT::ComputePipelineState> pso_predicate_draw;
  WMT::Reference<WMT::ComputePipelineState> pso_predicate_draw_indexed;
  WMT::Reference<WMT::ComputePipelineState> pso_predicate_dispatch;
  WMT::Reference<WMT::ComputePipelineState> pso_predicate_copy_buffer;
  WMT::Reference<WMT::ComputePipelineState> pso_resolve_msaa_float;
  WMT::Reference<WMT::ComputePipelineState> pso_resolve_msaa_uint;
  WMT::Reference<WMT::ComputePipelineState> pso_resolve_msaa_depth;
  WMT::Reference<WMT::ComputePipelineState> pso_rt_convert_instances;
  WMT::Reference<WMT::ComputePipelineState> pso_rt_set_va_slots;
  WMT::Reference<WMT::ComputePipelineState> pso_rt_write_u64;
  WMT::Reference<WMT::ComputePipelineState> pso_rt_write_header;
  WMT::Reference<WMT::ComputePipelineState> pso_fg_fix_motion_depth;
  WMT::Reference<WMT::ComputePipelineState> pso_fg_fix_motion_color;
  WMT::Reference<WMT::ComputePipelineState> pso_fg_own_clear, pso_fg_own_splat_key, pso_fg_own_splat_index,
      pso_fg_own_interp, pso_fg_own_fuse;
  WMT::Reference<WMT::ComputePipelineState> pso_upscale_sanitize;
  /* frame generation pacing: the CPU time of the latest interpolation and the smoothed interval between rendered
   * frames (seconds); the swap chain keeps every presented frame on screen for half that interval */
  std::atomic<int64_t> fg_last_qpc{0};
  std::atomic<double> fg_frame_interval{0.0};
};

/* fragment slots used by the depth bounds test emulation */
constexpr uint32_t kDepthBoundsTextureSlot = 30;
constexpr uint32_t kDepthBoundsBufferSlot = 29;

HRESULT
CreateD3D12Device(IMTLDXGIAdapter *pAdapter, D3D_FEATURE_LEVEL MinimumFeatueLevel, REFIID riid, void **ppDevice);

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue);

HRESULT
CreateCommandAllocator(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator);

HRESULT CreateClosedCommandList(
    MTLD3D12Device *pDevice, UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, D3D12_COMMAND_LIST_FLAGS Flags, REFIID riid,
    void **ppCommandList
);

HRESULT
CreateDescriptorHeap(
    MTLD3D12Device *pDevice, const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap
);

HRESULT
CreateQueryHeap(MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppQueryHeap);

HRESULT CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
);

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
);

HRESULT
CreateReservedTexture(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
);

HRESULT CreateCommittedBuffer(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
);

HRESULT
CreatePlacedBuffer(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
);

HRESULT
CreateReservedBuffer(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
);

HRESULT
CreateHeap(MTLD3D12Device *pDevice, const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppHeap);

HRESULT
CreateRootSignature(
    MTLD3D12Device *pDevice, UINT NodeMask, const void *pBytecode, SIZE_T BytecodeLength, REFIID riid,
    void **ppRootSignature
);

HRESULT
CreateCommandSignature(
    MTLD3D12Device *pDevice, const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature,
    REFIID riid, void **ppCommandSignature
);

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState,
    bool DepthBoundsTestEnable = false, const D3D12_SHADER_BYTECODE *pMS = nullptr
);

HRESULT
CreateComputePipelineState(
    MTLD3D12Device *pDevice, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
);

HRESULT
CreateSwapChain(
    IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
    IDXGISwapChain1 **ppSwapChain
);

HRESULT
CreateFence(MTLD3D12Device *pDevice, UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void **ppFence);

void PopulateWMTSamplerInfo(WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_STATIC_SAMPLER_DESC const &Desc);

void PopulateWMTSamplerInfo(WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_SAMPLER_DESC const &Desc);

inline std::tuple<MTLD3D12RenderTargetDescriptorHeap *, UINT>
GetRenderTargetHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12RenderTargetDescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetRenderTargetDescriptor(MTLD3D12RenderTargetDescriptorHeap *pHeap, UINT Index) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline std::tuple<MTLD3D12DescriptorHeap *, UINT>
GetShaderVisibleDescriptorHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12DescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetShaderVisibleDescriptor(MTLD3D12DescriptorHeap *pHeap, UINT Index) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
  //
}

inline std::tuple<MTLD3D12SamplerDescriptorHeap *, UINT>
GetSamplerDescriptorHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12SamplerDescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetSamplerDescriptor(MTLD3D12SamplerDescriptorHeap *pHeap, UINT Index) {
#ifdef DXMT_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
}

template <typename VIEW_DESC>
HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &ResourceDesc, VIEW_DESC *pViewDescOut);

constexpr auto kDefaultShader4Component = 0b1'011'010'001'000;

HRESULT ValidateResourceStates(D3D12_RESOURCE_STATES State, const D3D12_HEAP_PROPERTIES *pHeapProps);

HRESULT ValidateResourceDescs(const D3D12_RESOURCE_DESC *pDesc, const D3D12_HEAP_PROPERTIES *pHeapProps);

HRESULT ValidateHeapProperties(const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS Flags, bool AdapterIsNUMA);

D3D12_BOX GetResourceExtent(const D3D12_RESOURCE_DESC &Desc, UINT MipSlice);

UINT DecomposeSubresource(
    const D3D12_RESOURCE_DESC &Desc, UINT Subresource = 0, UINT *pMipSlice = NULL, UINT *pArraySlice = NULL,
    UINT *pPlaneSlice = NULL
);

bool IsCpuVisibleHeap(const D3D12_HEAP_PROPERTIES *pHeapProps);

bool IsD3D12BoxInBounds(D3D12_BOX &box, D3D12_BOX &bounds);

} // namespace dxmt