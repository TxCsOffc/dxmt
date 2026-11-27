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
#include "d3d12_command_allocator.hpp"
#include "d3d12_debug_pso.hpp"
#include "com/com_pointer.hpp"

namespace dxmt {

MTLD3D12CommandAllocatorImpl::MTLD3D12CommandAllocatorImpl(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type) :
    MTLD3D12Pageable<MTLD3D12CommandAllocator>(pDevice),
    type_(Type),
    clear_uav_(device_->GetMTLDevice(), *this),
    clear_rtv_(device_->GetMTLDevice(), *this),
    copy_temp_allocator_(
        {device_->GetMTLDevice(), WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate}
    ),
    copy_temp_version_(0) {}

HRESULT
CreateCommandAllocator(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator) {
  switch (Type) {
  case D3D12_COMMAND_LIST_TYPE_DIRECT:
  case D3D12_COMMAND_LIST_TYPE_BUNDLE:
  case D3D12_COMMAND_LIST_TYPE_COMPUTE:
  case D3D12_COMMAND_LIST_TYPE_COPY:
    break;
  default:
    return E_INVALIDARG;
  }
  auto command_allocator = Com(new MTLD3D12CommandAllocatorImpl(pDevice, Type));
  HRESULT hr = command_allocator->Initialize();
  if (FAILED(hr))
    return hr;
  return command_allocator->QueryInterface(riid, ppCommandAllocator);
}

HRESULT
MTLD3D12CommandAllocatorImpl::Initialize() {

  if (!cpu_heap_)
    cpu_heap_ = malloc(kCPUHeapSize);
  if (!cpu_heap_)
    return E_OUTOFMEMORY;
  cpu_heap_offset_ = 0;

  if (!gpu_heap_)
    gpu_heap_ = malloc(kGPUHeapSize);
  if (!gpu_heap_)
    return E_OUTOFMEMORY;
  gpu_heap_offset_ = 0;

  if (!gpu_heap_buffer_) {
    WMTBufferInfo buffer_info;
    buffer_info.memory.set(gpu_heap_);
    buffer_info.length = kGPUHeapSize;
    buffer_info.options = WMTResourceHazardTrackingModeUntracked;
    gpu_heap_buffer_ = device_->GetMTLDevice().newBuffer(buffer_info);

    if (!gpu_heap_buffer_) {
      ERR("CommandAllocator: failed to allocate gpu buffer");
      return E_FAIL;
    }
    gpu_heap_buffer_address_ = buffer_info.gpu_address;
    device_->RegisterResidency(gpu_heap_buffer_);
  }

  if (!visibility_buffer_) {
    WMTBufferInfo vis_info{};
    vis_info.length = kMaxVisibilitySlots * sizeof(uint64_t);
    vis_info.options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
    visibility_buffer_ = device_->GetMTLDevice().newBuffer(vis_info);
    if (!visibility_buffer_) {
      ERR("CommandAllocator: failed to allocate visibility buffer");
      return E_FAIL;
    }
    device_->RegisterResidency(visibility_buffer_);
  }
  visibility_slot_cursor_ = 0;

  encoder_current = nullptr;
  encoder_last = nullptr;
  encoder_count_ = 0;

  /* the GPU is done with the lists of this allocator: their indirect command buffers can be reused */
  for (auto &e : icb_)
    if (icb_pool_.size() < 512)
      icb_pool_.push_back(std::move(e));
  icb_.clear();
  keep_alive_.clear();

  copy_temp_allocator_.free_blocks(copy_temp_version_++);

  return S_OK;
}

HRESULT
STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::QueryInterface(REFIID riid, void **ppvObject) {
  if (ppvObject == nullptr)
    return E_POINTER;

  *ppvObject = nullptr;

  if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
      riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12CommandAllocator)) {
    *ppvObject = ref(this);
    return S_OK;
  }

  if (logQueryInterfaceError(__uuidof(ID3D12CommandQueue), riid)) {
    WARN("D3D12CommandAllocator: Unknown interface query ", str::format(riid));
  }

  return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::Reset() {
  if (encoder_last)
    return E_FAIL;

  for (auto &encoder_list : encoder_lists_) {
    EncoderData *next = encoder_list.next;
    while (next) {
      switch (next->type) {
      case EncoderType::Null:
        break;
      case EncoderType::Clear:
        reinterpret_cast<ClearEncoderData *>(next)->~ClearEncoderData();
        break;
      case EncoderType::Render:
        reinterpret_cast<RenderEncoderData *>(next)->~RenderEncoderData();
        break;
      case EncoderType::Blit:
        reinterpret_cast<BlitEncoderData *>(next)->~BlitEncoderData();
        break;
      case EncoderType::Compute:
        reinterpret_cast<ComputeEncoderData *>(next)->~ComputeEncoderData();
        break;
      case EncoderType::Resolve:
        reinterpret_cast<ResolveEncoderData *>(next)->~ResolveEncoderData();
        break;
      case EncoderType::TemporalUpscale:
        reinterpret_cast<TemporalUpscaleEncoderData *>(next)->~TemporalUpscaleEncoderData();
        break;
      case EncoderType::FrameInterpolate:
        reinterpret_cast<FrameInterpolateEncoderData *>(next)->~FrameInterpolateEncoderData();
        break;
      case EncoderType::TemporalDenoisedUpscale:
        reinterpret_cast<TemporalDenoisedUpscaleEncoderData *>(next)->~TemporalDenoisedUpscaleEncoderData();
        break;
      case EncoderType::SampleTimestamp:
      case EncoderType::ResolveTimestamps:
      case EncoderType::AccelerationStructure:
        break;
      }
      next = next->next;
    }
  }
  encoder_lists_.clear();

  for (auto ptr : spilled_cpu_heap_)
    free(ptr);
  spilled_cpu_heap_.clear();

  for (auto &s : spilled_gpu_heaps_) {
    if (s.buffer)
      device_->UnregisterResidency(s.buffer);
    s.buffer = {};
    free(s.ptr);
  }
  spilled_gpu_heaps_.clear();

  return Initialize();
};

WMT::IndirectCommandBuffer
MTLD3D12CommandAllocatorImpl::AcquireICB(WMTIndirectCommandBufferInfo &info, size_t MaxCount, WMTResourceOptions options) {
  uint64_t key = uint64_t(info.type) | uint64_t(info.inherit_buffers) << 8 | uint64_t(info.inherit_pso) << 9 |
                 uint64_t(info.inherit_cull_mode) << 10 | uint64_t(info.inherit_depth_bias) << 11 |
                 uint64_t(info.inherit_depth_clip_mode) << 12 | uint64_t(info.inherit_depth_stencil_state) << 13 |
                 uint64_t(info.inherit_front_facing) << 14 | uint64_t(info.inherit_fill_mode) << 15 |
                 uint64_t(info.support_ray_tracing) << 16 | uint64_t(info.support_dynamic_attribute_stride) << 17 |
                 uint64_t(info.support_color_attachment_mapping) << 18 | uint64_t(info.max_vertex_buffer_binding) << 20 |
                 uint64_t(info.max_fragment_buffer_binding) << 26 | uint64_t(info.max_kernel_buffer_binding) << 32 |
                 uint64_t(info.max_mesh_buffer_binding) << 38 | uint64_t(info.max_object_buffer_binding) << 44 |
                 uint64_t(info.max_object_threadgroup_memory_binding) << 50 |
                 uint64_t(info.max_kernel_threadgroup_memory_binding) << 54 | uint64_t(options) << 58;
  for (size_t i = 0; i < icb_pool_.size(); i++) {
    if (icb_pool_[i].key != key || icb_pool_[i].max_count != MaxCount)
      continue;
    PooledICB e = std::move(icb_pool_[i]);
    icb_pool_[i] = std::move(icb_pool_.back());
    icb_pool_.pop_back();
    info.gpu_resource_id = e.gpu_resource_id;
    WMT::IndirectCommandBuffer handle = e.icb;
    icb_.push_back(std::move(e));
    return handle;
  }
  info.padding_bits = 0;
  info.gpu_resource_id = 0;
  auto icb = device_->GetMTLDevice().newIndirectCommandBuffer(info, MaxCount, options);
  WMT::IndirectCommandBuffer handle = icb;
  icb_.push_back({key, MaxCount, info.gpu_resource_id, std::move(icb)});
  return handle;
}

IndirectComputeCommandData *
MTLD3D12CommandAllocatorImpl::EncodeIndirectComputeCommand(MTLD3D12CommandSignature *pCmdSig, MTLD3D12ComputePipelineState *pPSO, size_t MaxCount) {
  WMTIndirectCommandBufferInfo info;
  info.inherit_buffers = !pCmdSig->UpdateRootArguments;
  info.inherit_pso = 1;
  info.inherit_cull_mode = 0;
  info.inherit_fill_mode = 0;
  info.inherit_front_facing = 0;
  info.inherit_depth_bias = 0;
  info.inherit_depth_clip_mode = 0;
  info.inherit_depth_stencil_state = 0;
  info.support_color_attachment_mapping = 0;
  info.support_dynamic_attribute_stride = 0;
  info.support_ray_tracing = 0;
  info.type = WMTIndirectCommandTypeConcurrentDispatch;
  info.max_vertex_buffer_binding = 0;
  info.max_fragment_buffer_binding = 0;
  info.max_object_buffer_binding = 0;
  info.max_mesh_buffer_binding = 0;
  info.max_kernel_buffer_binding = 31;
  info.max_kernel_threadgroup_memory_binding = 0;
  info.max_object_threadgroup_memory_binding = 0;
  info.gpu_resource_id = 0;

  auto icb = AcquireICB(info, MaxCount, WMTResourceStorageModeShared);

  auto [Ptr, Offset] = AllocateGPUHeap(sizeof(IndirectComputeCommandData), 16);

  auto data = reinterpret_cast<IndirectComputeCommandData *>(Ptr);

  data->cmd_buf = info.gpu_resource_id;
  data->max_count = MaxCount;
  data->tgsize_x = pPSO->threadgroup_size.width;
  data->tgsize_y = pPSO->threadgroup_size.height;
  data->tgsize_z = pPSO->threadgroup_size.depth;
  data->predication_buffer = 0;
  data->predication_op = 0;
  data->predication_pad = 0;

  {
    // populated outside
    data->max_count_buffer = 0;
    data->argument_buffer = 0;
    data->rootsig_qwords = 0;
    data->rootsig_qwords_stride = 0;
    data->static_samplers = 0;
  }

  {
    /**
     * TODO: move these out?
     */

    auto &cmd_use_icb = EncodeComputeCommand<wmtcmd_compute_useresource>();
    cmd_use_icb.type = WMTComputeCommandUseResource;
    cmd_use_icb.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
    cmd_use_icb.resource = icb;

    /* the resolver reads arguments that earlier dispatches in this pass may have written */
    auto &cmd_barrier_in = EncodeComputeCommand<wmtcmd_compute_memory_barrier>();
    cmd_barrier_in.type = WMTComputeCommandMemoryBarrier;
    cmd_barrier_in.scope = WMTBarrierScope(WMTBarrierScopeBuffers | WMTBarrierScopeTextures);

    auto &cmd_setpso_res = EncodeComputeCommand<wmtcmd_compute_setpso>();
    cmd_setpso_res.type = WMTComputeCommandSetPSO;
    cmd_setpso_res.pso = pCmdSig->compute_resolver;
    cmd_setpso_res.threadgroup_size = {1, 1, 1};

    auto &cmd_argbuf_res = EncodeComputeCommand<wmtcmd_compute_setbuffer>();
    cmd_argbuf_res.type = WMTComputeCommandSetBuffer;
    cmd_argbuf_res.buffer = gpu_heap_buffer_;
    cmd_argbuf_res.offset = Offset;
    cmd_argbuf_res.index = 30;

    auto &cmd_dispatch_res = EncodeComputeCommand<wmtcmd_compute_dispatch>();
    cmd_dispatch_res.type = WMTComputeCommandDispatch;
    cmd_dispatch_res.size = {1, 1, 1};

    /* the indirect command buffer is read only after the resolver has written it */
    auto &cmd_barrier = EncodeComputeCommand<wmtcmd_compute_memory_barrier>();
    cmd_barrier.type = WMTComputeCommandMemoryBarrier;
    cmd_barrier.scope = WMTBarrierScope(WMTBarrierScopeBuffers | WMTBarrierScopeTextures);

    auto &cmd_setpso = EncodeComputeCommand<wmtcmd_compute_setpso>();
    cmd_setpso.type = WMTComputeCommandSetPSO;
    cmd_setpso.pso = pPSO->pso;
    cmd_setpso.threadgroup_size = pPSO->threadgroup_size; // not really used
  }

  auto &cmd = EncodeComputeCommand<wmtcmd_compute_executecommands>();
  cmd.type = WMTComputeCommandExecuteCommandsInBuffer;
  cmd.indirect_command_buffer = icb;
  cmd.location = 0;
  cmd.length = MaxCount;


  return data;
}

IndirectRenderCommandData *
MTLD3D12CommandAllocatorImpl::EncodeIndirectRenderCommand(
    MTLD3D12CommandSignature *pCmdSig, WMT::RenderPipelineState RestorePSO, size_t MaxCount
) {
  WMTIndirectCommandBufferInfo info;
  info.inherit_buffers = !(pCmdSig->UpdateVertexBuffers || pCmdSig->UpdateIndexBuffer || pCmdSig->UpdateRootArguments);
  info.inherit_pso = 1;
  info.inherit_cull_mode = 1;
  info.inherit_fill_mode = 1;
  info.inherit_front_facing = 1;
  info.inherit_depth_bias = 1;
  info.inherit_depth_clip_mode = 1;
  info.inherit_depth_stencil_state = 1;
  info.support_color_attachment_mapping = 0;
  info.support_dynamic_attribute_stride = 0;
  info.support_ray_tracing = 0;
  info.type = pCmdSig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? WMTIndirectCommandTypeDrawIndexed
                                                                                : WMTIndirectCommandTypeDraw;
  info.max_vertex_buffer_binding = 31;
  info.max_fragment_buffer_binding = 31;
  info.max_object_buffer_binding = 0;
  info.max_mesh_buffer_binding = 0;
  info.max_kernel_buffer_binding = 0;
  info.max_kernel_threadgroup_memory_binding = 0;
  info.max_object_threadgroup_memory_binding = 0;
  info.gpu_resource_id = 0;

  auto icb = AcquireICB(info, MaxCount, WMTResourceStorageModePrivate);
  dbgstats::icbs++;

  auto [Ptr, Offset] = AllocateGPUHeap(sizeof(IndirectRenderCommandData), 16);

  auto data = reinterpret_cast<IndirectRenderCommandData *>(Ptr);

  data->cmd_buf = info.gpu_resource_id;
  data->max_count = MaxCount;

  {
    // populated outside
    data->max_count_buffer = 0;
    data->argument_buffer = 0;
    data->rootsig_qwords = 0;
    data->rootsig_qwords_stride = 0;
    data->static_samplers = 0;
    data->vertex_buffer = 0;
    data->vertex_argbuf_stride = 0;
    data->primitive_type = 0;
    data->index_buffer = 0;
    data->index_buffer_format = {};
    data->predication_buffer = 0;
    data->predication_op = 0;
    data->predication_pad = 0;
  }

  {
    /**
     * TODO: move these out?
     */

    auto &cmd_use_icb = EncodeRenderCommand<wmtcmd_render_useresource>();
    cmd_use_icb.type = WMTRenderCommandUseResource;
    cmd_use_icb.stages = WMTRenderStageVertex;
    cmd_use_icb.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
    cmd_use_icb.resource = icb;

    auto &cmd_setpso_res = EncodeRenderCommand<wmtcmd_render_setpso>();
    cmd_setpso_res.type = WMTRenderCommandSetPSO;
    cmd_setpso_res.pso = pCmdSig->render_resolver;

    auto &cmd_argbuf_res = EncodeRenderCommand<wmtcmd_render_setbuffer>();
    cmd_argbuf_res.type = WMTRenderCommandSetVertexBuffer;
    cmd_argbuf_res.buffer = gpu_heap_buffer_;
    cmd_argbuf_res.offset = Offset;
    cmd_argbuf_res.index = 30;

    auto &cmd_draw_res = EncodeRenderCommand<wmtcmd_render_draw>();
    cmd_draw_res.type = WMTRenderCommandDraw;
    cmd_draw_res.primitive_type = WMTPrimitiveTypePoint;
    cmd_draw_res.vertex_start = 0;
    cmd_draw_res.vertex_count = 1;
    cmd_draw_res.base_instance = 0;
    cmd_draw_res.instance_count = 1;

    /* the resolver writes the ICB from a vertex function; make those writes visible to the
     * draws executed from it below */
    if (DebugPsoFilter::get().flag(DebugPsoFilter::kIcbBarrier)) { /* experiment only: stalls the pass */
      auto &cmd_barrier = EncodeRenderCommand<wmtcmd_render_memory_barrier>();
      cmd_barrier.type = WMTRenderCommandMemoryBarrier;
      cmd_barrier.scope = WMTBarrierScopeBuffers;
      cmd_barrier.stages_after = WMTRenderStageVertex;
      cmd_barrier.stages_before = WMTRenderStages(WMTRenderStageVertex | WMTRenderStageFragment);
    }

    auto &cmd_setpso = EncodeRenderCommand<wmtcmd_render_setpso>();
    cmd_setpso.type = WMTRenderCommandSetPSO;
    cmd_setpso.pso = RestorePSO;
  }

  auto &cmd = EncodeRenderCommand<wmtcmd_render_executecommands>();
  cmd.type = WMTRenderCommandExecuteCommandsInBuffer;
  cmd.indirect_command_buffer = icb;
  cmd.location = 0;
  cmd.length = MaxCount;


  return data;
}

template <>
WMT::Reference<WMT::ComputePipelineState>
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::getComputePipeline(std::string name) {
  auto lib = ctx.device_->GetLib().getLibrary();
  auto func = lib.newFunction(name.c_str());
  if (!func)
    return {};
  WMT::Reference<WMT::Error> err;
  auto pso = ctx.device_->GetMTLDevice().newComputePipelineState(func, err);
  if (err) {
    ERR("Failed to create compute PSO: ", err.description().getUTF8String());
  }
  return pso;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::startComputePass() {
  ctx.InvalidateCurrentPass();
  auto compute = ctx.AllocatePass<ComputeEncoderData>();
  compute->type = EncoderType::Compute;
  compute->cmd_head.type = WMTComputeCommandNop;
  compute->cmd_head.next.set(0);
  compute->cmd_tail = (wmtcmd_base *)&compute->cmd_head;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::endPass() {
  ctx.InvalidateCurrentPass();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputePSO(WMT::ComputePipelineState pso, WMTSize tgsize) {
  auto &setpso = ctx.EncodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso;
  setpso.threadgroup_size = tgsize;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::dispatch(WMTSize size) {
  auto &dispatch = ctx.EncodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = size;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, int flags
) {
  auto &dst_ = texture->view(viewId);
  auto &settex = ctx.EncodeComputeCommand<wmtcmd_compute_settexture>();
  settex.type = WMTComputeCommandSetTexture;
  settex.texture = dst_.texture;
  settex.index = index;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeTexelBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t viewId, int flags
) {
  auto &dst_ = buffer->view_(viewId);
  auto &settexbuf = ctx.EncodeComputeCommand<wmtcmd_compute_settexture>();
  settexbuf.type = WMTComputeCommandSetTexture;
  settexbuf.texture = dst_.texture;
  settexbuf.index = index;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint32_t offset, uint32_t length, int flags
) {
  auto dst_ = buffer->current();
  auto &setbuf = ctx.EncodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = index;
  setbuf.offset = 0; // the `offset` and `length` parameter of this function are just for (potential) hazard tracking,
                     // which we don't need here
}

template <>
void *
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setComputeBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.EncodeComputeCommand<wmtcmd_compute_setbytes>();
  setmeta.type = WMTComputeCommandSetBytes;
  void *temp = ctx.AllocateCPUHeap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
WMT::Library
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::getDefaultLibrary() {
  return ctx.device_->GetLib().getLibrary();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::startRenderPass() {
  ctx.InvalidateCurrentPass();
  auto render = ctx.AllocatePass<RenderEncoderData>();
  render->type = EncoderType::Render;
  render->cmd_head.type = WMTRenderCommandNop;
  render->cmd_head.next.set(0);
  render->cmd_tail = (wmtcmd_base *)&render->cmd_head;
  render->dsv_planar_flags = 0;
  render->dsv_readonly_flags = 0;
  render->render_target_count = 0;
  render->render_target_width = 16384;
  render->render_target_height = 16384;
  render->render_target_array_length = 0;
  render->default_raster_sample_count = 1;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setColorAttachment(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, uint32_t depth_plane
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  encoder->colors[index].attachment = texture->view(viewId);
  encoder->colors[index].depth_plane = depth_plane;
  encoder->colors[index].load_action = WMTLoadActionLoad;
  encoder->colors[index].store_action = WMTStoreActionStore;
  encoder->render_target_count = std::max<uint32_t>(encoder->render_target_count, index + 1);
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->textureType() == WMTTextureType3D
                                            ? (texture->depth(viewId) - depth_plane)
                                            : texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setDepthStencilAttachment(
    const Rc<Texture> &texture, uint64_t viewId, uint32_t dsv_flag
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  if (dsv_flag & 1) {
    encoder->depth.attachment = texture->view(viewId);
    encoder->depth.load_action = WMTLoadActionLoad;
    encoder->depth.store_action = WMTStoreActionStore;
  }
  if (dsv_flag & 2) {
    encoder->stencil.attachment = texture->view(viewId);
    encoder->stencil.load_action = WMTLoadActionLoad;
    encoder->stencil.store_action = WMTStoreActionStore;
  }
  encoder->dsv_planar_flags = dsv_flag;
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setRenderPSO(WMT::RenderPipelineState pso) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setpso>();
  cmd.type = WMTRenderCommandSetPSO;
  cmd.pso = pso;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setViewport(WMTViewport viewport) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setviewport>();
  cmd.type = WMTRenderCommandSetViewport;
  cmd.viewport = viewport;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setDepthStencilState(WMT::DepthStencilState dsso) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
  cmd.type = WMTRenderCommandSetDepthStencilState;
  cmd.depth_stencil_state = dsso;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setScissorRect(WMTScissorRect rect) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setscissorrect>();
  cmd.type = WMTRenderCommandSetScissorRect;
  cmd.scissor_rect = rect;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setStencilReference(uint8_t stencil_ref) {
  auto &cmd = ctx.EncodeRenderCommand<wmtcmd_render_setstencilref>();
  cmd.type = WMTRenderCommandSetStencilRef;
  cmd.stencil_ref = stencil_ref;
}

template <>
void *
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::setFragmentBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.EncodeRenderCommand<wmtcmd_render_setbytes>();
  setmeta.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx.AllocateCPUHeap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
void
SimpleCommandContext<MTLD3D12CommandAllocatorImpl>::draw(
    WMTPrimitiveType primitive, uint32_t vertex_start, uint32_t vertex_count, int32_t base_instance,
    uint32_t instance_count
) {
  auto &draw = ctx.EncodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = primitive;
  draw.vertex_start = vertex_start;
  draw.vertex_count = vertex_count;
  draw.base_instance = base_instance;
  draw.instance_count = instance_count;
}

}; // namespace dxmt