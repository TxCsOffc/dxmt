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
#include "com/com_pointer.hpp"
#include "dxmt_format.hpp"
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_set>
#include <cmath>
#include "d3d12_debug_pso.hpp"
#include "d3d12_live.hpp"
#include "d3d12_interfaces_ext.hpp"
#include "d3d12_raytracing.hpp"
#include "d3d12_state_object.hpp"
#include "d3d12_pix.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include "dxmt_scaler.hpp"
#include <vector>

namespace dxmt {
HRESULT PopulateWMTTextureInfo(WMT::Device Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc);


enum class DirtyState {
  VertexBuffer,
  GraphicsRootArguments,
  GraphicsRootSignature,
  Viewport,
  ScissorRect,
  ComputeRootArguments,
  ComputeRootSignature,
  BlendFactor,
  StencilRef,
  GraphicsPipelineState,
  ComputePipelineState,
  Topology,
};

enum class DrawCallStatus {
  Invalid,
  Ordinary,
  Geometry,
  Tessellation,
  Mesh,
};

inline bool
to_metal_primitive_type(D3D12_PRIMITIVE_TOPOLOGY topo, WMTPrimitiveType &primitive, uint32_t &control_point_num) {
  control_point_num = 0;
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    primitive = WMTPrimitiveTypeLine;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    primitive = WMTPrimitiveTypeLineStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    primitive = WMTPrimitiveTypeTriangle;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    primitive = WMTPrimitiveTypeTriangleStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    // geometry
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    primitive = WMTPrimitiveTypePoint;
    control_point_num = topo - 32;
    break;
  default:
    return false;
  }
  return true;
}

inline std::pair<uint32_t, uint32_t>
get_gs_vertex_count(D3D12_PRIMITIVE_TOPOLOGY primitive) {
  switch (primitive) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    return {32, 31};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    return {32, 30};
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    return {32, 29};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return {32, 28};
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
    return {28, 28};
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
    return {27, 27};
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
    return {22, 22};
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
    return {24, 24};
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
    return {26, 26};
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
    return {28, 28};
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    return {
        uint32_t(primitive) - uint32_t(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1,
        uint32_t(primitive) - uint32_t(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1
    };
  default:
    break;
  }
  return {}; // unreachable
}

// `Graphics`CommandList is a really confusing name
class MTLD3D12GraphicsCommandListImpl : public MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList> {

  Com<MTLD3D12CommandAllocatorImpl, false> allocator_;

  /* state */

  Flags<DirtyState> dirty_state_;
  bool compute_pending_barrier_ = false; /* previous dispatch in this compute encoder wrote buffers */

  std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffers_;

  uint64_t index_buffer_address;
  WMT::Buffer index_buffer;
  WMTIndexType index_type;
  uint64_t index_offset;

  UINT num_rtvs;
  D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8];
  D3D12_CPU_DESCRIPTOR_HANDLE dsv;

  D3D12_PRIMITIVE_TOPOLOGY topology_;

  UINT num_viewports;
  D3D12_VIEWPORT
  viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {{}};

  UINT num_scissors;
  D3D12_RECT
  scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {{}};

  Com<MTLD3D12GraphicsPipelineState, false> pso_graphics_;
  Com<MTLD3D12RootSignature, false> rootsig_graphics_;
  uint64_t rootarg_graphics_staging_[68];

  Com<MTLD3D12ComputePipelineState, false> pso_compute_;
  MTLD3D12StateObject *rt_state_ = nullptr; /* SetPipelineState1; the app keeps it alive */
  Com<MTLD3D12RootSignature, false> rootsig_compute_;
  uint64_t rootarg_compute_staging_[68];

  uint64_t cbv_srv_uav_heap_addr_ = 0;
  uint32_t num_sample_positions_ = 0;
  float depth_bounds_[2] = {0.0f, 1.0f};
  WMTSamplePosition sample_positions_[16] = {};
  MTLD3D12DescriptorHeap *dbg_resource_heap_ = nullptr; // debug trace only
  uint32_t dd_rec_ = 0, dd_idx_ = 0; /* dump-draw: id of this recording, draws recorded in it */
  uint64_t sampler_heap_addr_ = 0;

  FLOAT blend_factor_[4];
  UINT8 stencil_ref_;
  D3D12_COMMAND_LIST_TYPE type_ = D3D12_COMMAND_LIST_TYPE_DIRECT;

  struct PendingOcclusionOp {
    MTLD3D12QueryHeap *heap;
    uint32_t dst_index;
    uint32_t vis_slot;
    uint32_t is_binary;
    uint32_t is_first_segment;
    uint32_t has_samples;
  };
  struct ActiveOcclusionState {
    bool active = false;
    MTLD3D12QueryHeap *heap = nullptr;
    uint32_t index = 0;
    bool is_binary = false;
    bool is_first_segment = true;
    bool in_render_pass = false;
    bool has_draw = false;
    uint32_t slot = 0;
  } active_occlusion_;
  std::vector<PendingOcclusionOp> pending_occlusion_ops_;

  struct PendingStatsOp {
    MTLD3D12QueryHeap *heap;
    uint32_t dst_index;
    uint32_t vis_slot;
    uint32_t has_vis_samples;
    uint32_t is_first_segment;
    uint64_t fields[11];
  };
  struct PendingIndirectStatsOp {
    MTLD3D12QueryHeap *heap;
    uint32_t dst_index;
    uint32_t cmd_type;
    uint32_t max_count;
    uint32_t arg_stride;
    uint32_t topo_kind;
    uint32_t cp_count;
    uint32_t is_gs;
    uint32_t is_tess;
    uint32_t tg_x, tg_y, tg_z;
    WMT::Buffer arg_buf;
    uint64_t arg_offset;
    WMT::Buffer count_buf;
    uint64_t count_offset;
  };
  struct ActiveStatsState {
    bool active = false;
    MTLD3D12QueryHeap *heap = nullptr;
    uint32_t index = 0;
    bool is_first_segment = true;
    bool vis_in_render_pass = false;
    bool has_draw = false;
    uint32_t vis_slot = 0;
    uint64_t fields[11] = {};
  } active_stats_;
  std::vector<PendingStatsOp> pending_stats_ops_;
  std::vector<PendingIndirectStatsOp> pending_indirect_stats_ops_;

  bool predication_active_ = false;
  WMT::Buffer predication_mtl_buffer_ = {};
  uint64_t predication_buffer_offset_ = 0;
  D3D12_GPU_VIRTUAL_ADDRESS predication_gpu_addr_ = 0;
  D3D12_PREDICATION_OP predication_op_ = D3D12_PREDICATION_OP_EQUAL_ZERO;

  struct BundleCmd {
    enum Kind {
      SetPSO,
      SetGfxRootSig,
      SetCompRootSig,
      SetDescHeaps,
      SetGfxRootTable,
      SetCompRootTable,
      SetGfxRootConst,
      SetCompRootConst,
      SetGfxRootConsts,
      SetCompRootConsts,
      SetGfxRootCBV,
      SetCompRootCBV,
      SetGfxRootSRV,
      SetCompRootSRV,
      SetGfxRootUAV,
      SetCompRootUAV,
      IASetTopo,
      IASetVBs,
      IASetIB,
      OMSetBlend,
      OMSetStencil,
      SetPredication,
      Draw,
      DrawIndexed,
      Dispatch,
      ExecuteIndirect,
    } kind;
    ID3D12PipelineState *pso = nullptr;
    ID3D12RootSignature *rootsig = nullptr;
    std::array<ID3D12DescriptorHeap *, 2> desc_heaps = {};
    UINT desc_heap_count = 0;
    UINT u0 = 0, u1 = 0, u2 = 0, u3 = 0;
    INT i0 = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_desc = {};
    D3D12_GPU_VIRTUAL_ADDRESS gpu_va = 0;
    UINT64 u64_0 = 0, u64_1 = 0;
    std::vector<uint32_t> consts;
    std::vector<D3D12_VERTEX_BUFFER_VIEW> vbs;
    D3D12_INDEX_BUFFER_VIEW ib = {};
    bool has_ib = false;
    float blend[4] = {};
    bool has_blend = false;
    ID3D12CommandSignature *cmd_sig = nullptr;
    ID3D12Resource *res0 = nullptr, *res1 = nullptr;
  };
  std::vector<BundleCmd> bundle_cmds_;

  static uint32_t
  TopologyToStatsKind(D3D12_PRIMITIVE_TOPOLOGY topo, uint32_t &cp_out) {
    cp_out = 0;
    switch (topo) {
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: return 0u;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: return 1u;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: return 2u;
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: return 3u;
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return 4u;
    default:
      if (topo >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
          topo <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
        cp_out = topo - 32u;
        return 5u;
      }
      return 0u;
    }
  }

  static uint64_t
  ComputePrimCount(D3D12_PRIMITIVE_TOPOLOGY topo, uint32_t verts_per_inst, uint32_t inst) {
    uint32_t cp = 0;
    uint32_t k = TopologyToStatsKind(topo, cp);
    uint64_t per = 0;
    if (k == 0u) per = verts_per_inst / 3u;
    else if (k == 1u) per = verts_per_inst >= 2u ? verts_per_inst - 2u : 0u;
    else if (k == 2u) per = verts_per_inst / 2u;
    else if (k == 3u) per = verts_per_inst >= 1u ? verts_per_inst - 1u : 0u;
    else if (k == 4u) per = verts_per_inst;
    else if (k == 5u && cp > 0) per = verts_per_inst / cp;
    return per * uint64_t(inst);
  }

  void
  AccumulateDrawStats(uint32_t verts_per_inst, uint32_t inst) {
    if (!active_stats_.active)
      return;
    uint64_t verts = uint64_t(verts_per_inst) * uint64_t(inst);
    uint64_t prims = ComputePrimCount(topology_, verts_per_inst, inst);
    active_stats_.fields[0] += verts;
    active_stats_.fields[1] += prims;
    active_stats_.fields[2] += verts;
    if (pso_graphics_ && pso_graphics_->is_geometry) {
      active_stats_.fields[3] += prims;
      active_stats_.fields[4] += prims;
    }
    active_stats_.fields[5] += prims;
    active_stats_.fields[6] += prims;
    if (pso_graphics_ && pso_graphics_->is_tess) {
      active_stats_.fields[8] += prims;
      active_stats_.fields[9] += verts;
    }
  }

  /* Compute encoders run dispatches concurrently; a memory barrier orders everything after it behind
   * everything before it, which is what D3D12 UAV, transition and aliasing barriers ask for. */
  void
  EncodeComputeMemoryBarrier() {
    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::Compute)
      return;
    auto &c = allocator_->EncodeComputeCommand<wmtcmd_compute_memory_barrier>();
    c.type = WMTComputeCommandMemoryBarrier;
    c.scope = WMTBarrierScope(WMTBarrierScopeBuffers | WMTBarrierScopeTextures);
  }

  void
  StartInternalComputePass() {
    /* internal work reads what the application's dispatches in this pass wrote */
    EncodeComputeMemoryBarrier();
    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::Compute) {
      allocator_->InvalidateCurrentPass();
      auto compute = allocator_->AllocatePass<ComputeEncoderData>();
      compute->type = EncoderType::Compute;
      compute->cmd_head.type = WMTComputeCommandNop;
      compute->cmd_head.next.set(0);
      compute->cmd_tail = (wmtcmd_base *)&compute->cmd_head;
    }
  }

  void
  EncodeComputeBuffer(WMT::Buffer buf, uint64_t off, uint32_t slot) {
    auto &c = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
    c.type = WMTComputeCommandSetBuffer;
    c.buffer = buf;
    c.offset = off;
    c.index = slot;
  }

  template <typename T>
  void
  EncodeComputeBytes(const T &val, uint32_t slot) {
    auto *dst = allocator_->AllocateCommandData<T>(1);
    *dst = val;
    auto &c = allocator_->EncodeComputeCommand<wmtcmd_compute_setbytes>();
    c.type = WMTComputeCommandSetBytes;
    c.bytes.set(dst);
    c.length = sizeof(T);
    c.index = slot;
  }

  void
  FlushPendingQueries(bool invalidate_current_pass) {
    if (active_occlusion_.active && active_occlusion_.in_render_pass) {
      pending_occlusion_ops_.push_back({
          active_occlusion_.heap,
          active_occlusion_.index,
          active_occlusion_.slot,
          active_occlusion_.is_binary ? 1u : 0u,
          active_occlusion_.is_first_segment ? 1u : 0u,
          active_occlusion_.has_draw ? 1u : 0u,
      });
      active_occlusion_.is_first_segment = false;
      active_occlusion_.in_render_pass = false;
      active_occlusion_.has_draw = false;
    }
    if (active_stats_.active && active_stats_.vis_in_render_pass) {
      PendingStatsOp op{};
      op.heap = active_stats_.heap;
      op.dst_index = active_stats_.index;
      op.vis_slot = active_stats_.vis_slot;
      op.has_vis_samples = active_stats_.has_draw ? 1u : 0u;
      op.is_first_segment = active_stats_.is_first_segment ? 1u : 0u;
      memcpy(op.fields, active_stats_.fields, sizeof(op.fields));
      pending_stats_ops_.push_back(op);
      memset(active_stats_.fields, 0, sizeof(active_stats_.fields));
      active_stats_.is_first_segment = false;
      active_stats_.vis_in_render_pass = false;
      active_stats_.has_draw = false;
    }
    if (invalidate_current_pass) {
      allocator_->InvalidateCurrentPass();
    }
    if (pending_occlusion_ops_.empty() && pending_stats_ops_.empty() && pending_indirect_stats_ops_.empty())
      return;

    StartInternalComputePass();
    auto *comp = static_cast<ComputeEncoderData *>(allocator_->encoder_current);
    comp->has_work = true;

    for (const auto &op : pending_occlusion_ops_) {
      if (!device_->pso_accumulate_occlusion || !op.heap || !op.heap->OcclusionResults)
        continue;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = device_->pso_accumulate_occlusion;
      setpso.threadgroup_size = {1, 1, 1};
      EncodeComputeBuffer(allocator_->visibility_buffer_, 0, 0);
      EncodeComputeBuffer(op.heap->OcclusionResults, 0, 1);
      struct {
        uint32_t vis_slot, dst_index, is_binary, is_first_segment, has_samples;
      } params{op.vis_slot, op.dst_index, op.is_binary, op.is_first_segment, op.has_samples};
      EncodeComputeBytes(params, 2);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatch;
      d.size = {1, 1, 1};
    }
    pending_occlusion_ops_.clear();

    for (const auto &op : pending_stats_ops_) {
      if (!device_->pso_add_pipeline_stats || !op.heap || !op.heap->PipelineStats)
        continue;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = device_->pso_add_pipeline_stats;
      setpso.threadgroup_size = {1, 1, 1};
      EncodeComputeBuffer(allocator_->visibility_buffer_, 0, 0);
      EncodeComputeBuffer(op.heap->PipelineStats, 0, 1);
      struct {
        uint32_t dst_index, vis_slot, has_vis_samples, is_first_segment;
        uint64_t fields[11];
      } params;
      params.dst_index = op.dst_index;
      params.vis_slot = op.vis_slot;
      params.has_vis_samples = op.has_vis_samples;
      params.is_first_segment = op.is_first_segment;
      memcpy(params.fields, op.fields, sizeof(params.fields));
      EncodeComputeBytes(params, 2);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatch;
      d.size = {1, 1, 1};
    }
    pending_stats_ops_.clear();

    for (const auto &op : pending_indirect_stats_ops_) {
      if (!device_->pso_accumulate_indirect_stats || !op.heap || !op.heap->PipelineStats || !op.arg_buf)
        continue;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = device_->pso_accumulate_indirect_stats;
      setpso.threadgroup_size = {1, 1, 1};
      EncodeComputeBuffer(op.arg_buf, op.arg_offset, 0);
      EncodeComputeBuffer(op.count_buf ? op.count_buf : allocator_->visibility_buffer_, op.count_buf ? op.count_offset : 0, 1);
      EncodeComputeBuffer(op.heap->PipelineStats, 0, 2);
      struct {
        uint32_t dst_index, cmd_type, max_count, arg_stride, topo_kind, cp_count, is_gs, is_tess, tg_x, tg_y, tg_z,
            has_count_buf;
      } params{op.dst_index, op.cmd_type, op.max_count, op.arg_stride, op.topo_kind, op.cp_count, op.is_gs,
               op.is_tess,   op.tg_x,     op.tg_y,      op.tg_z,       op.count_buf ? 1u : 0u};
      EncodeComputeBytes(params, 3);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatch;
      d.size = {1, 1, 1};
    }
    pending_indirect_stats_ops_.clear();

    allocator_->InvalidateCurrentPass();
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
  }

  uint64_t
  PreparePredicatedIndirectArgs(
      WMT::ComputePipelineState pso, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4
  ) {
    FlushPendingQueries(true);
    auto [Ptr, Offset] = allocator_->AllocateGPUHeap(32, 16);
    memset(Ptr, 0, 32);
    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
    setpso.type = WMTComputeCommandSetPSO;
    setpso.pso = pso;
    setpso.threadgroup_size = {1, 1, 1};
    EncodeComputeBuffer(predication_mtl_buffer_, predication_buffer_offset_, 0);
    EncodeComputeBuffer(allocator_->gpu_heap_buffer_, Offset, 1);
    struct {
      uint32_t a0, a1, a2, a3, a4, pred_op;
    } params{a0, a1, a2, a3, a4, (uint32_t)predication_op_};
    EncodeComputeBytes(params, 2);
    auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    d.type = WMTComputeCommandDispatch;
    d.size = {1, 1, 1};
    allocator_->InvalidateCurrentPass();
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
    return Offset;
  }

public:
  MTLD3D12GraphicsCommandListImpl(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT) :
      MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList>(pDevice),
      type_(type) {}

  ~MTLD3D12GraphicsCommandListImpl() {}

  void
  ResetState(ID3D12PipelineState *pInitialPipelineState) {
    pso_graphics_ = nullptr;
    pso_compute_ = nullptr;
    rt_state_ = nullptr;
    if (auto pso = static_cast<MTLD3D12PipelineState *>(pInitialPipelineState)) {
      if (!pso->IsComputePipelineState)
        pso_graphics_ = static_cast<MTLD3D12GraphicsPipelineState *>(pInitialPipelineState);
      else
        pso_compute_ = static_cast<MTLD3D12ComputePipelineState *>(pInitialPipelineState);
    }

    num_rtvs = {};
    memset(rtvs, 0, sizeof(rtvs));
    dsv = {};

    topology_ = {};

    num_viewports = {};
    memset(viewports, 0, sizeof(viewports));

    num_scissors = {};
    memset(scissors, 0, sizeof(scissors));

    blend_factor_[0] = 1.0f;
    blend_factor_[1] = 1.0f;
    blend_factor_[2] = 1.0f;
    blend_factor_[3] = 1.0f;
    stencil_ref_ = 0;

    rootsig_graphics_ = nullptr;
    memset(rootarg_graphics_staging_, 0, sizeof(rootarg_graphics_staging_));

    rootsig_compute_ = nullptr;
    memset(rootarg_compute_staging_, 0, sizeof(rootarg_compute_staging_));

    cbv_srv_uav_heap_addr_ = 0;
    num_sample_positions_ = 0;
    depth_bounds_[0] = 0.0f;
    depth_bounds_[1] = 1.0f;
    dbg_resource_heap_ = nullptr;
    sampler_heap_addr_ = 0;

    memset(vertex_buffers_.data(), 0, sizeof(vertex_buffers_));

    index_buffer_address = 0;
    index_buffer = {};
    index_type = {};
    index_offset = 0;

    active_occlusion_ = {};
    pending_occlusion_ops_.clear();
    active_stats_ = {};
    pending_stats_ops_.clear();
    pending_indirect_stats_ops_.clear();
    predication_active_ = false;
    predication_mtl_buffer_ = {};
    predication_buffer_offset_ = 0;
    predication_gpu_addr_ = 0;
    predication_op_ = D3D12_PREDICATION_OP_EQUAL_ZERO;
    bundle_cmds_.clear();

    dirty_state_.clrAll();
  }

  HRESULT
  Initialize(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialPipelineState) {
    auto allocator = static_cast<MTLD3D12CommandAllocatorImpl *>(pAllocator);

    if (allocator_ != allocator)
      allocator_ = allocator;

    ResetState(pInitialPipelineState);

    encoder_count = std::numeric_limits<size_t>::max();
    return allocator_->StartRecord(&entry);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12CommandList) || riid == __uuidof(ID3D12GraphicsCommandList) ||
        riid == __uuidof(ID3D12GraphicsCommandList1) || riid == __uuidof(ID3D12GraphicsCommandList2) ||
        riid == __uuidof(ID3D12GraphicsCommandList3) || riid == __uuidof(ID3D12GraphicsCommandList4) ||
        riid == __uuidof(ID3D12GraphicsCommandList5) || riid == __uuidof(ID3D12GraphicsCommandList6) ||
        riid == __uuidof(ID3D12GraphicsCommandList7)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLD3D12CommandListExt)) {
      AddRef();
      *ppvObject = static_cast<IMTLD3D12CommandListExt *>(&ext_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12GraphicsCommandList), riid)) {
      WARN("D3D12GraphicsCommandList: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE
  GetType() {
    return type_;
  }

  HRESULT STDMETHODCALLTYPE
  Close() {
    if (encoder_count < std::numeric_limits<size_t>::max()) {
      ERR("D3D12GraphicsCommandList::Close: the list is not open");
      return E_FAIL;
    }
    if (type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      if (active_occlusion_.active) {
        pending_occlusion_ops_.push_back({
            active_occlusion_.heap, active_occlusion_.index, active_occlusion_.slot,
            active_occlusion_.is_binary ? 1u : 0u, active_occlusion_.is_first_segment ? 1u : 0u,
            active_occlusion_.has_draw ? 1u : 0u
        });
        active_occlusion_ = {};
      }
      if (active_stats_.active) {
        PendingStatsOp op{};
        op.heap = active_stats_.heap;
        op.dst_index = active_stats_.index;
        op.vis_slot = active_stats_.vis_slot;
        op.has_vis_samples = active_stats_.has_draw ? 1u : 0u;
        op.is_first_segment = active_stats_.is_first_segment ? 1u : 0u;
        memcpy(op.fields, active_stats_.fields, sizeof(op.fields));
        pending_stats_ops_.push_back(op);
        active_stats_ = {};
      }
      FlushPendingQueries(true);
    }
    return allocator_->EndRecord(&encoder_count);
  };

  HRESULT STDMETHODCALLTYPE
  Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) {
    if (encoder_count == std::numeric_limits<size_t>::max()) {
      ERR("D3D12GraphicsCommandList::Reset: the list is still open (Close was not called or failed)");
      return E_FAIL;
    }
    pix_events_.clear();
    discarded_.clear();
    dd_rec_ = 0;
    dd_idx_ = 0;
    HRESULT hr = Initialize(pAllocator, pInitialState);
    if (FAILED(hr))
      ERR("D3D12GraphicsCommandList::Reset: Initialize failed ", std::hex, hr);
    if (SUCCEEDED(hr) && allocator_)
      allocator_->pass_label_ = nullptr;
    return hr;
  };

  void STDMETHODCALLTYPE
  ClearState(ID3D12PipelineState *pPipelineState) {
    FlushPendingQueries(true);
    ResetState(pPipelineState);
  };

  std::tuple<uint64_t, uint64_t>
  PopulateVertexBufferTable(uint32_t Count) {
    auto slot_mask = pso_graphics_ ? pso_graphics_->slot_mask : 0;
    if (!slot_mask)
      return {0, 0};
    uint32_t max_slot = 32 - __builtin_clz(slot_mask);
    struct VERTEX_BUFFER_ENTRY {
      uint64_t buffer_handle;
      uint32_t stride;
      uint32_t length;
    };
    auto stride = align(sizeof(VERTEX_BUFFER_ENTRY) * max_slot, 16);

    auto [mapped, offset] = allocator_->AllocateGPUHeap(stride * Count, 16);

    for (unsigned i = 0; i < Count; i++) {
      VERTEX_BUFFER_ENTRY *entries = (VERTEX_BUFFER_ENTRY *)(reinterpret_cast<char *>(mapped) + i * stride);
      for (unsigned slot = 0, index = 0; slot < max_slot; slot++) {
        if (!(slot_mask & (1 << slot)))
          continue;
        auto &state = vertex_buffers_[slot];
        entries[index].buffer_handle = state.BufferLocation;
        entries[index].stride = state.StrideInBytes;
        entries[index++].length = state.SizeInBytes;
      };
    }

    return {offset, stride};
  }

  /* debug: decode the graphics root arguments of a traced draw */
  void
  TraceRootArguments() {
    static const char *kDescType[] = {"null", "tex", "cbv", "uavtex", "uavtexbuf", "uavbuf", "texbuf", "buf", "rtas"};
    static const char *kRangeType[] = {"t", "u", "b", "s"};
    auto dump_floats = [&](uint64_t va, unsigned n) -> std::string {
      uint64_t off = 0;
      auto *alloc = va > 0x10000 ? device_->LookupBufferByVA(va, &off) : nullptr;
      if (!alloc || !alloc->mappedMemory(0))
        return " (no cpu mapping)";
      auto *f = reinterpret_cast<const float *>(reinterpret_cast<const char *>(alloc->mappedMemory(0)) + off);
      unsigned nan = 0, zero = 0;
      std::string head;
      for (unsigned i = 0; i < n; i++) {
        if (f[i] != f[i]) nan++;
        else if (f[i] == 0.0f) zero++;
        if (i < 24) head += str::format(" ", f[i]);
      }
      return str::format(" nan=", nan, " zero=", zero, "/", n, " :", head);
    };
    auto describe = [&](uint32_t index) -> std::string {
      if (!dbg_resource_heap_)
        return "no-heap";
      auto &d = dbg_resource_heap_->GetDescriptor(index);
      std::string r = kDescType[(unsigned)d.type];
      switch (d.type) {
      case ShaderVisibleDescriptorType::SRVTexture:
      case ShaderVisibleDescriptorType::UAVTexture:
        if (d.SRVTexture.texture)
          r += str::format(" type=", (unsigned)d.SRVTexture.texture->textureType(), " fmt=",
                           (unsigned)d.SRVTexture.texture->pixelFormat(), " w=", d.SRVTexture.texture->width());
        break;
      case ShaderVisibleDescriptorType::ConstantBuffer:
        r += str::format(" size=", d.ConstantBuffer.size) + dump_floats(d.ConstantBuffer.address, 64);
        break;
      case ShaderVisibleDescriptorType::SRVBuffer:
      case ShaderVisibleDescriptorType::UAVBuffer:
      case ShaderVisibleDescriptorType::SRVTexelBuffer:
      case ShaderVisibleDescriptorType::UAVTexelBuffer:
        if (d.SRVBuffer.buffer)
          r += str::format(" off=", d.SRVBuffer.slice.byteOffset, " len=", d.SRVBuffer.slice.byteLength, " first=",
                           d.SRVBuffer.slice.firstElement, " count=", d.SRVBuffer.slice.elementCount) +
               dump_floats(d.SRVBuffer.buffer->current()->gpuAddress() + d.SRVBuffer.slice.byteOffset, 32);
        break;
      default:
        break;
      }
      return r;
    };
    auto &params = rootsig_graphics_->DebugParams;
    for (unsigned slot = 0; slot < rootsig_graphics_->ParameterSlots && slot < params.size(); slot++) {
      auto &p = params[slot];
      uint64_t va = rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[slot]];
      switch (p.type) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        if (!cbv_srv_uav_heap_addr_ || va < cbv_srv_uav_heap_addr_) {
          WARN("  root[", slot, "] table (sampler or unbound) va=", std::hex, va, std::dec, " vis=", (unsigned)p.visibility);
          break;
        }
        uint32_t base = (va - cbv_srv_uav_heap_addr_) / 32;
        for (auto &r : p.ranges) {
          if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
            continue;
          uint32_t n = r.count == ~0u ? 1 : std::min(r.count, 40u);
          for (uint32_t k = 0; k < n; k++)
            WARN("  root[", slot, "] vis=", (unsigned)p.visibility, " ", kRangeType[r.type], r.base_register + k,
                 ",space", r.space, (r.count == ~0u ? " (unbounded)" : ""), " heap#", base + r.offset + k, " = ",
                 describe(base + r.offset + k));
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
        auto *c = reinterpret_cast<const float *>(&rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[slot]]);
        WARN("  root[", slot, "] consts b", p.register_, ",space", p.space, " : ", c[0], " ", c[1], " ", c[2], " ", c[3]);
        break;
      }
      default:
        WARN("  root[", slot, "] root-", (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV ? "b" : p.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "t" : "u"),
             p.register_, ",space", p.space, " vis=", (unsigned)p.visibility, dump_floats(va, 64));
        break;
      }
    }
  }

  DrawCallStatus
  PreDraw(bool SkipResourceBinding = false) {
    /* The depth bounds emulation reads the depth buffer from memory, which holds what the pass loaded: if a draw in
       this pass has written depth, store it first by starting a new pass. */
    if (pso_graphics_ && pso_graphics_->depth_bounds_test && allocator_->encoder_current &&
        allocator_->encoder_current->type == EncoderType::Render &&
        static_cast<RenderEncoderData *>(allocator_->encoder_current)->depth_written)
      FlushPendingQueries(true);

    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::Render) {

      FlushPendingQueries(true);
      auto render = allocator_->AllocatePass<RenderEncoderData>();
      render->type = EncoderType::Render;
      render->cmd_head.type = WMTRenderCommandNop;
      render->cmd_head.next.set(0);
      render->cmd_tail = (wmtcmd_base *)&render->cmd_head;
      render->cmd_prepass_head.type = WMTComputeCommandNop;
      render->cmd_prepass_head.next.set(nullptr);
      render->cmd_prepass_tail = (wmtcmd_base *)&render->cmd_prepass_head;
      render->dsv_planar_flags = 0;
      render->dsv_readonly_flags = 0;
      render->render_target_count = num_rtvs;

      unsigned render_target_width = 16384, render_target_height = 16384, render_target_array_length = 0;

      unsigned effective_rtvs = 0;
      for (unsigned i = 0; i < 8; i++)
        pass_color_formats_[i] = WMTPixelFormatInvalid;
      for (unsigned i = 0; i < num_rtvs; i++) {
        if (!rtvs[i].ptr)
          continue;
        effective_rtvs++;
        auto [Heap, Index] = GetRenderTargetHeap(device_, rtvs[i]);
        auto AttachmentDesc = Heap->GetRenderTarget(Index);
        if (!AttachmentDesc.Texture)
          continue;
        auto &rt = render->colors[i];
        rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
        rt.depth_plane = AttachmentDesc.DepthPlane;
        render->pass_sample_count = AttachmentDesc.Texture->sampleCount();
        pass_color_formats_[i] = AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View);
        rt.load_action = TakeDiscarded(AttachmentDesc.Texture) ? WMTLoadActionDontCare : WMTLoadActionLoad;
        rt.store_action = WMTStoreActionStore;
        render_target_width = std::min(render_target_width, AttachmentDesc.Width);
        render_target_height = std::min(render_target_height, AttachmentDesc.Height);
        render_target_array_length = std::max(render_target_array_length, AttachmentDesc.RenderTargetArrayLength);
      }
      while (dsv.ptr) {
        effective_rtvs++;
        auto [Heap, Index] = GetRenderTargetHeap(device_, dsv);
        auto AttachmentDesc = Heap->GetRenderTarget(Index);
        if (!AttachmentDesc.Texture)
          break; /* null DSV descriptor (was an endless `continue`) */
        auto dsv_planar_flags = DepthStencilPlanarFlags(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View));
        bool dsv_discarded = TakeDiscarded(AttachmentDesc.Texture);
        render->pass_sample_count = AttachmentDesc.Texture->sampleCount();
        if (dsv_planar_flags & 1) {
          auto &rt = render->depth;
          rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
          rt.depth_plane = 0; // DSV cannot be 3D
          rt.load_action = dsv_discarded ? WMTLoadActionDontCare : WMTLoadActionLoad;
          rt.store_action = WMTStoreActionStore;
        }
        if (dsv_planar_flags & 2) {
          auto &rt = render->stencil;
          rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
          rt.depth_plane = 0; // DSV cannot be 3D
          rt.load_action = dsv_discarded ? WMTLoadActionDontCare : WMTLoadActionLoad;
          rt.store_action = WMTStoreActionStore;
        }
        render->dsv_planar_flags = dsv_planar_flags;
        render_target_width = std::min(render_target_width, AttachmentDesc.Width);
        render_target_height = std::min(render_target_height, AttachmentDesc.Height);
        render_target_array_length = std::max(render_target_array_length, AttachmentDesc.RenderTargetArrayLength);
        break;
      }
      render->render_target_width = render_target_width;
      render->render_target_height = render_target_height;
      pass_rt_width_ = render_target_width;
      pass_rt_height_ = render_target_height;
      render->render_target_array_length = render_target_array_length;
      if (effective_rtvs == 0) {
        render->default_raster_sample_count = std::max(1u, pso_graphics_->forced_sample_count);
        render->pass_sample_count = render->default_raster_sample_count;
      }
      if (num_sample_positions_ > 1 && num_sample_positions_ == render->pass_sample_count) {
        render->num_sample_positions = num_sample_positions_;
        memcpy(render->sample_positions, sample_positions_, sizeof(WMTSamplePosition) * num_sample_positions_);
      }

      dirty_state_.set(DirtyState::VertexBuffer, DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature);
      dirty_state_.set(DirtyState::Viewport, DirtyState::ScissorRect);
      dirty_state_.set(DirtyState::BlendFactor, DirtyState::StencilRef);
      dirty_state_.set(DirtyState::Topology);
      dirty_state_.set(DirtyState::GraphicsPipelineState);
    }

    if (pso_graphics_ && pso_graphics_->is_conservative) {
      auto [vp_ptr, vp_off] = allocator_->AllocateGPUHeap(sizeof(float) * 4, 16);
      float *half_ndc = reinterpret_cast<float *>(vp_ptr);
      half_ndc[0] = 1.0f / std::max(viewports[0].Width, 1.0f);
      half_ndc[1] = 1.0f / std::max(viewports[0].Height, 1.0f);
      half_ndc[2] = viewports[0].TopLeftX;
      half_ndc[3] = viewports[0].TopLeftY;
      auto &cmd_vp = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_vp.type = WMTRenderCommandSetMeshBuffer;
      cmd_vp.buffer = allocator_->gpu_heap_buffer_;
      cmd_vp.offset = vp_off;
      cmd_vp.index = 28;
    }

    {
      auto *render = static_cast<RenderEncoderData *>(allocator_->encoder_current);
      if (active_occlusion_.active && !active_occlusion_.in_render_pass) {
        uint32_t slot = allocator_->AllocateVisibilitySlot();
        if (slot != UINT32_MAX) {
          render->visibility_buffer = allocator_->visibility_buffer_;
          auto &cmd_vis = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
          cmd_vis.type = WMTRenderCommandSetVisibilityMode;
          cmd_vis.mode = active_occlusion_.is_binary ? WMTVisibilityResultModeBoolean : WMTVisibilityResultModeCounting;
          cmd_vis.offset = uint64_t(slot) * sizeof(uint64_t);
          active_occlusion_.in_render_pass = true;
          active_occlusion_.has_draw = false;
          active_occlusion_.slot = slot;
        }
      } else if (active_stats_.active && !active_stats_.vis_in_render_pass && !active_occlusion_.active) {
        uint32_t slot = allocator_->AllocateVisibilitySlot();
        if (slot != UINT32_MAX) {
          render->visibility_buffer = allocator_->visibility_buffer_;
          auto &cmd_vis = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
          cmd_vis.type = WMTRenderCommandSetVisibilityMode;
          cmd_vis.mode = WMTVisibilityResultModeCounting;
          cmd_vis.offset = uint64_t(slot) * sizeof(uint64_t);
          active_stats_.vis_in_render_pass = true;
          active_stats_.has_draw = false;
          active_stats_.vis_slot = slot;
        }
      }
    }

    if (!pso_graphics_)
      return DrawCallStatus::Invalid;
    dbgstats::draws++;
    /* live.txt label_passes 1: name unlabelled passes after their first pipeline, so Instruments' Metal System Trace
       shows which shader each GPU interval belongs to (vkd3d-dump names) */
    if (allocator_->encoder_current && LiveConfig::get().value("label_passes", 0) != 0)
      LabelPassWithShader(str::format(
          "R ps", std::hex, pso_graphics_->debug_ps_hash, " vs", pso_graphics_->debug_vs_hash, std::dec, " ", pass_rt_width_, "x",
          pass_rt_height_, " f", (unsigned)pass_color_formats_[0]));
    {
      static const bool record_draws = !env::getEnvVar("DXMT_DLSS_DUMP").empty();
      if (record_draws && allocator_->encoder_current) {
        auto *enc = static_cast<RenderEncoderData *>(allocator_->encoder_current);
        DebugDrawRecord rec{enc->colors[0].attachment ? enc->colors[0].attachment.texture().handle : 0, pso_graphics_->debug_id,
                            pso_graphics_->debug_ps_hash, pso_graphics_->debug_vs_hash, enc->render_target_width,
                            enc->render_target_height};
        std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
        if (g_debug_draws.size() < 4096)
          g_debug_draws.resize(4096);
        g_debug_draws[g_debug_draw_next++ % 4096] = rec;
        if (g_trace_dispatch.load() == 2)
          WARN("TRACE G ps ", std::hex, rec.ps_hash, std::dec, " rt ", rec.width, "x", rec.height);
        if (rec.width <= 4 && rec.height <= 4) {
          static std::set<uint64_t> seen_tiny;
          if (seen_tiny.insert(rec.ps_hash).second)
            WARN("tiny-RT draw ", rec.width, "x", rec.height, " pso ", rec.pso_id, " ps ", std::hex, rec.ps_hash, " vs ",
                 rec.vs_hash, std::dec, " fmt ", (unsigned)pass_color_formats_[0]);
        }
      }
    }
    if (pso_graphics_->debug_id && DebugPsoFilter::get().skip(pso_graphics_->debug_id))
      return DrawCallStatus::Invalid;
    if (pso_graphics_->debug_id && DebugPsoFilter::get().trace(pso_graphics_->debug_id)) {
      auto *enc = static_cast<RenderEncoderData *>(allocator_->encoder_current);
      WARN("trace PSO#", pso_graphics_->debug_id, " ", debug_draw_desc_, " topo=", (unsigned)topology_, " rt0fmt=",
           (unsigned)pass_color_formats_[0], " rt1fmt=", (unsigned)pass_color_formats_[1], " rts=", num_rtvs,
           " pass=", enc->render_target_width, "x", enc->render_target_height, " vp=", num_viewports ? viewports[0].Width : 0.f,
           "x", num_viewports ? viewports[0].Height : 0.f, " sc=", num_scissors ? scissors[0].right - scissors[0].left : 0,
           "x", num_scissors ? scissors[0].bottom - scissors[0].top : 0);
      if (rootsig_graphics_)
        TraceRootArguments();
    }

    {
      auto *render = static_cast<RenderEncoderData *>(allocator_->encoder_current);
      if (pso_graphics_->depth_bounds_test && render->depth.attachment) {
        auto &cmd_tex = allocator_->EncodeRenderCommand<wmtcmd_render_settexture>();
        cmd_tex.type = WMTRenderCommandSetFragmentTexture;
        cmd_tex.texture = render->depth.attachment.texture();
        cmd_tex.index = kDepthBoundsTextureSlot;
        auto bounds = allocator_->AllocateCommandData<float>(2);
        bounds[0] = depth_bounds_[0];
        bounds[1] = depth_bounds_[1];
        auto &cmd_bounds = allocator_->EncodeRenderCommand<wmtcmd_render_setbytes>();
        cmd_bounds.type = WMTRenderCommandSetFragmentBytes;
        cmd_bounds.bytes.set(bounds);
        cmd_bounds.length = sizeof(float) * 2;
        cmd_bounds.index = kDepthBoundsBufferSlot;
      }
      if (pso_graphics_->writes_depth)
        render->depth_written = true;
    }

    if (pso_graphics_->is_geometry && dirty_state_.test(DirtyState::Topology)) {
      dirty_state_.set(DirtyState::GraphicsPipelineState);
      dirty_state_.clr(DirtyState::Topology);
    }

    if (dirty_state_.test(DirtyState::GraphicsPipelineState)) {
      auto &cmd_setpso = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
      cmd_setpso.type = WMTRenderCommandSetPSO;
      cmd_setpso.pso = pso_graphics_->GetRenderPipelineVariant(topology_, pass_color_formats_);

      auto &cmd_setdsso = allocator_->EncodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
      cmd_setdsso.type = WMTRenderCommandSetDepthStencilState;
      cmd_setdsso.depth_stencil_state = pso_graphics_->GetDepthStencilState(
        static_cast<RenderEncoderData *>(allocator_->encoder_current)->dsv_planar_flags,
        static_cast<RenderEncoderData *>(allocator_->encoder_current)->dsv_readonly_flags
      );

      auto &cmd_setrs = allocator_->EncodeRenderCommand<wmtcmd_render_setrasterizerstate>();
      cmd_setrs.type = WMTRenderCommandSetRasterizerState;
      cmd_setrs.cull_mode = pso_graphics_->cull_mode;
      cmd_setrs.depth_clip_mode = pso_graphics_->depth_clip_mode;
      cmd_setrs.fill_mode = pso_graphics_->fill_mode;
      cmd_setrs.depth_bias = pso_graphics_->depth_bias;
      cmd_setrs.depth_bias_clamp = pso_graphics_->depth_bias_clamp;
      cmd_setrs.scole_scale = pso_graphics_->scole_scale;
      cmd_setrs.winding = pso_graphics_->winding;

      if (device_->GetRTRegistry().HasAnyAS()) {
        auto va_buf = device_->GetRTRegistry().VATableBuffer();
        auto &cmd_vs = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vs.type = WMTRenderCommandSetVertexBuffer;
        cmd_vs.buffer = va_buf;
        cmd_vs.offset = 0;
        cmd_vs.index = SM50_BINDING_INDEX_RT_VA_TABLE;
        auto &cmd_fs = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fs.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fs.buffer = va_buf;
        cmd_fs.offset = 0;
        cmd_fs.index = SM50_BINDING_INDEX_RT_VA_TABLE;
        auto &cmd_os = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_os.type = WMTRenderCommandSetObjectBuffer;
        cmd_os.buffer = va_buf;
        cmd_os.offset = 0;
        cmd_os.index = SM50_BINDING_INDEX_RT_VA_TABLE;
        auto &cmd_ms = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_ms.type = WMTRenderCommandSetMeshBuffer;
        cmd_ms.buffer = va_buf;
        cmd_ms.offset = 0;
        cmd_ms.index = SM50_BINDING_INDEX_RT_VA_TABLE;
      }

      dirty_state_.clr(DirtyState::GraphicsPipelineState);
    }

    auto status = pso_graphics_->is_mesh       ? DrawCallStatus::Mesh
                  : pso_graphics_->is_geometry ? DrawCallStatus::Geometry
                  : pso_graphics_->is_tess     ? DrawCallStatus::Tessellation
                                               : DrawCallStatus::Ordinary;

    if (dirty_state_.test(DirtyState::VertexBuffer)) {
      auto [Offset, Stride] = PopulateVertexBufferTable(1);
      if (Stride) {
        auto &cmd_vsvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsvb.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsvb.buffer = allocator_->gpu_heap_buffer_;
        cmd_vsvb.offset = Offset;
        cmd_vsvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
        auto &cmd_osvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osvb.type = WMTRenderCommandSetObjectBuffer;
        cmd_osvb.buffer = allocator_->gpu_heap_buffer_;
        cmd_osvb.offset = Offset;
        cmd_osvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
      }
      dirty_state_.clr(DirtyState::VertexBuffer);
    }

    if (dirty_state_.test(DirtyState::GraphicsRootArguments) && !SkipResourceBinding) {
      if (rootsig_graphics_) {
        auto Offset = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_);
        auto &cmd_vsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsargbuf.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_vsargbuf.offset = Offset;
        cmd_vsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_fsargbuf.offset = Offset;
        cmd_fsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
        cmd_osargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_osargbuf.offset = Offset;
        cmd_osargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
        cmd_msargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_msargbuf.offset = Offset;
        cmd_msargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      }
      dirty_state_.clr(DirtyState::GraphicsRootArguments);
    }

    if (dirty_state_.test(DirtyState::GraphicsRootSignature) && !SkipResourceBinding) {
      if (rootsig_graphics_) {
        auto Offset = EncodeStaticSamplers(rootsig_graphics_.ptr());
        auto &cmd_vsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsargbuf.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_vsargbuf.offset = Offset;
        cmd_vsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fsargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_fsargbuf.offset = Offset;
        cmd_fsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
        cmd_osargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_osargbuf.offset = Offset;
        cmd_osargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
        cmd_msargbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_msargbuf.offset = Offset;
        cmd_msargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      }
      dirty_state_.clr(DirtyState::GraphicsRootSignature);
    }

    if (dirty_state_.test(DirtyState::Viewport)) {
      auto metal_viewport = allocator_->AllocateCommandData<WMTViewport>(num_viewports);
      for (auto i = 0u; i < num_viewports; i++) {
        auto &viewport = viewports[i];
        metal_viewport[i] = {viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
                             viewport.Height,   viewport.MinDepth, viewport.MaxDepth};
      }
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setviewports>();
      cmd.type = WMTRenderCommandSetViewports;
      cmd.viewports.set(metal_viewport);
      cmd.viewport_count = num_viewports;
      dirty_state_.clr(DirtyState::Viewport);
    }

    if (dirty_state_.test(DirtyState::ScissorRect)) {
      auto metal_scissors = allocator_->AllocateCommandData<WMTScissorRect>(num_viewports /* yes */);
      for (auto i = 0u; i < num_viewports; i++) {
        if (i < num_scissors) {
          auto &d3d_rect = scissors[i];
          /* Metal requires the scissor inside the render pass; D3D12 clips it there. */
          LONG max_w = (LONG)pass_rt_width_, max_h = (LONG)pass_rt_height_;
          LONG left = std::clamp(d3d_rect.left, (LONG)0, max_w);
          LONG top = std::clamp(d3d_rect.top, (LONG)0, max_h);
          LONG right = std::clamp(d3d_rect.right, left, max_w);
          LONG bottom = std::clamp(d3d_rect.bottom, top, max_h);
          metal_scissors[i] = {uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
        } else {
          metal_scissors[i] = {0, 0, pass_rt_width_, pass_rt_height_};
        }
      }
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setscissorrects>();
      cmd.type = WMTRenderCommandSetScissorRects;
      cmd.scissor_rects.set(metal_scissors);
      cmd.rect_count = num_viewports;
      dirty_state_.clr(DirtyState::ScissorRect);
    }

    if (dirty_state_.test(DirtyState::BlendFactor)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setblendcolor>();
      cmd.type = WMTRenderCommandSetBlendFactor;
      cmd.red = blend_factor_[0];
      cmd.green = blend_factor_[1];
      cmd.blue = blend_factor_[2];
      cmd.alpha = blend_factor_[3];
      dirty_state_.clr(DirtyState::BlendFactor);
    }

    if (dirty_state_.test(DirtyState::StencilRef)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setstencilref>();
      cmd.type = WMTRenderCommandSetStencilRef;
      cmd.stencil_ref = stencil_ref_;
      dirty_state_.clr(DirtyState::StencilRef);
    }

    return status;
  }

  struct DXMT_DRAW_DYNAMIC_IB_ARGUMENTS {
    UINT VertexOrIndexCountPerInstance;
    UINT InstanceCount;
    UINT StartVertexOrIndexLocation;
    INT BaseVertexLocation;
    UINT StartInstanceLocation;
    DXGI_FORMAT IndexFormat;
    D3D12_GPU_VIRTUAL_ADDRESS IndexBuffer;
  };

  void STDMETHODCALLTYPE
  DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::Draw};
      c.u0 = VertexCountPerInstance;
      c.u1 = InstanceCount;
      c.u2 = StartVertexLocation;
      c.u3 = StartInstanceLocation;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!VertexCountPerInstance || !InstanceCount)
      return;
    if (pso_graphics_ && pso_graphics_->debug_id)
      debug_draw_desc_ = str::format("Draw v=", VertexCountPerInstance, " i=", InstanceCount, " sv=", StartVertexLocation,
                                     " si=", StartInstanceLocation);
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;

    uint64_t pred_ind_offset = 0;
    if (predication_active_ && pso_graphics_) {
      if (pso_graphics_->is_geometry) {
        auto [vpw, vinc] = get_gs_vertex_count(topology_);
        (void)vpw;
        uint32_t warp_count = (VertexCountPerInstance - 1) / vinc + 1;
        pred_ind_offset = PreparePredicatedIndirectArgs(device_->pso_predicate_dispatch, warp_count, InstanceCount, 1, 0, 0);
      } else if (pso_graphics_->is_tess) {
        uint32_t pc = cp_count ? VertexCountPerInstance / cp_count : 1;
        uint32_t ppg = 32 / std::max(pso_graphics_->tess_threads_per_patch, 1u);
        uint32_t ppo = pc ? (pc - 1) / std::max(ppg, 1u) + 1 : 1;
        pred_ind_offset = PreparePredicatedIndirectArgs(device_->pso_predicate_dispatch, ppo, InstanceCount, 1, 0, 0);
      } else {
        pred_ind_offset = PreparePredicatedIndirectArgs(
            device_->pso_predicate_draw, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation, 0
        );
      }
    }

    DrawProbe probe(this, "Draw", VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;
    static_cast<RenderEncoderData *>(allocator_->encoder_current)->has_work = true;
    if (active_occlusion_.active && active_occlusion_.in_render_pass)
      active_occlusion_.has_draw = true;
    if (active_stats_.active) {
      if (active_stats_.vis_in_render_pass)
        active_stats_.has_draw = true;
      AccumulateDrawStats(VertexCountPerInstance, InstanceCount);
    }

    if (status == DrawCallStatus::Geometry) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->VertexOrIndexCountPerInstance = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->BaseVertexLocation = 0;
      draw_argument->IndexFormat = DXGI_FORMAT_UNKNOWN;
      draw_argument->IndexBuffer = 0;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topology_);
      auto warp_count = (VertexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      if (predication_active_) {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
        cmd.indirect_args_buffer = allocator_->gpu_heap_buffer_;
        cmd.indirect_args_offset = pred_ind_offset;
        cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
        cmd.mesh_threadgroup_size = {1, 1, 1};
      } else {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroups;
        cmd.threadgroup_per_grid = {warp_count, InstanceCount, 1};
        cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
        cmd.mesh_threadgroup_size = {1, 1, 1};
      }
      return;
    }

    if (status == DrawCallStatus::Tessellation) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->VertexOrIndexCountPerInstance = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->BaseVertexLocation = 0;
      draw_argument->IndexFormat = DXGI_FORMAT_UNKNOWN;
      draw_argument->IndexBuffer = 0;

      auto PatchCountPerInstance = VertexCountPerInstance / cp_count;
      auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
      auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      if (predication_active_) {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
        cmd.indirect_args_buffer = allocator_->gpu_heap_buffer_;
        cmd.indirect_args_offset = pred_ind_offset;
        cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
        cmd.mesh_threadgroup_size = {32, 1, 1};
      } else {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroups;
        cmd.threadgroup_per_grid = {PatchPerObjectInstance, InstanceCount, 1};
        cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
        cmd.mesh_threadgroup_size = {32, 1, 1};
      }
      return;
    }

    if (predication_active_) {
      auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indirect>();
      cmd_draw.type = WMTRenderCommandDrawIndirect;
      cmd_draw.primitive_type = primitive_type;
      cmd_draw.indirect_args_buffer = allocator_->gpu_heap_buffer_;
      cmd_draw.indirect_args_offset = pred_ind_offset;
    } else {
      auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw>();
      cmd_draw.type = WMTRenderCommandDraw;
      cmd_draw.primitive_type = primitive_type;
      cmd_draw.base_instance = StartInstanceLocation;
      cmd_draw.instance_count = InstanceCount;
      cmd_draw.vertex_start = StartVertexLocation;
      cmd_draw.vertex_count = VertexCountPerInstance;
    }
  };

  void STDMETHODCALLTYPE
  DrawIndexedInstanced(
      UINT IndexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, INT BaseVertexLocation,
      UINT StartInstanceLocation
  ) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::DrawIndexed};
      c.u0 = IndexCountPerInstance;
      c.u1 = InstanceCount;
      c.u2 = StartVertexLocation;
      c.i0 = BaseVertexLocation;
      c.u3 = StartInstanceLocation;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!IndexCountPerInstance || !InstanceCount)
      return;
    if (pso_graphics_ && pso_graphics_->debug_id)
      debug_draw_desc_ = str::format("DrawIndexed n=", IndexCountPerInstance, " i=", InstanceCount, " si=",
                                     StartVertexLocation, " bv=", BaseVertexLocation, " sinst=", StartInstanceLocation);
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;

    uint64_t pred_ind_offset = 0;
    if (predication_active_ && pso_graphics_) {
      if (pso_graphics_->is_geometry) {
        auto [vpw, vinc] = get_gs_vertex_count(topology_);
        (void)vpw;
        uint32_t warp_count = (IndexCountPerInstance - 1) / vinc + 1;
        pred_ind_offset = PreparePredicatedIndirectArgs(device_->pso_predicate_dispatch, warp_count, InstanceCount, 1, 0, 0);
      } else if (pso_graphics_->is_tess) {
        uint32_t pc = cp_count ? IndexCountPerInstance / cp_count : 1;
        uint32_t ppg = 32 / std::max(pso_graphics_->tess_threads_per_patch, 1u);
        uint32_t ppo = pc ? (pc - 1) / std::max(ppg, 1u) + 1 : 1;
        pred_ind_offset = PreparePredicatedIndirectArgs(device_->pso_predicate_dispatch, ppo, InstanceCount, 1, 0, 0);
      } else {
        pred_ind_offset = PreparePredicatedIndirectArgs(
            device_->pso_predicate_draw_indexed, IndexCountPerInstance, InstanceCount, StartVertexLocation,
            static_cast<uint32_t>(BaseVertexLocation), StartInstanceLocation
        );
      }
    }

    DrawProbe probe(this, "DrawIndexed", IndexCountPerInstance, InstanceCount, StartVertexLocation, BaseVertexLocation);
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;
    static_cast<RenderEncoderData *>(allocator_->encoder_current)->has_work = true;
    if (active_occlusion_.active && active_occlusion_.in_render_pass)
      active_occlusion_.has_draw = true;
    if (active_stats_.active) {
      if (active_stats_.vis_in_render_pass)
        active_stats_.has_draw = true;
      AccumulateDrawStats(IndexCountPerInstance, InstanceCount);
    }

    if (status == DrawCallStatus::Geometry) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->VertexOrIndexCountPerInstance = IndexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->BaseVertexLocation = BaseVertexLocation;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->IndexFormat = index_type == WMTIndexTypeUInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
      draw_argument->IndexBuffer = index_buffer_address;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topology_);
      auto warp_count = (IndexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      if (predication_active_) {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
        cmd.indirect_args_buffer = allocator_->gpu_heap_buffer_;
        cmd.indirect_args_offset = pred_ind_offset;
        cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
        cmd.mesh_threadgroup_size = {1, 1, 1};
      } else {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroups;
        cmd.threadgroup_per_grid = {warp_count, InstanceCount, 1};
        cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
        cmd.mesh_threadgroup_size = {1, 1, 1};
      }
      return;
    }

    if (status == DrawCallStatus::Tessellation) {
      auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 64);
      DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Ptr);
      draw_argument->VertexOrIndexCountPerInstance = IndexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->BaseVertexLocation = BaseVertexLocation;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->IndexFormat = index_type == WMTIndexTypeUInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
      draw_argument->IndexBuffer = index_buffer_address;

      auto PatchCountPerInstance = IndexCountPerInstance / cp_count;
      auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
      auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = allocator_->gpu_heap_buffer_;
      cmd_update_draw_args.offset = Offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      if (predication_active_) {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
        cmd.indirect_args_buffer = allocator_->gpu_heap_buffer_;
        cmd.indirect_args_offset = pred_ind_offset;
        cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
        cmd.mesh_threadgroup_size = {32, 1, 1};
      } else {
        auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
        cmd.type = WMTRenderCommandDrawMeshThreadgroups;
        cmd.threadgroup_per_grid = {PatchPerObjectInstance, InstanceCount, 1};
        cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
        cmd.mesh_threadgroup_size = {32, 1, 1};
      }
      return;
    }

    if (predication_active_) {
      auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indexed_indirect>();
      cmd_draw.type = WMTRenderCommandDrawIndexedIndirect;
      cmd_draw.primitive_type = primitive_type;
      cmd_draw.index_type = index_type;
      cmd_draw.index_buffer = index_buffer;
      cmd_draw.index_buffer_offset = index_offset;
      cmd_draw.indirect_args_buffer = allocator_->gpu_heap_buffer_;
      cmd_draw.indirect_args_offset = pred_ind_offset;
    } else {
      auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indexed>();
      cmd_draw.type = WMTRenderCommandDrawIndexed;
      cmd_draw.primitive_type = primitive_type;
      cmd_draw.index_type = index_type;
      cmd_draw.index_count = IndexCountPerInstance;
      cmd_draw.index_buffer = index_buffer;
      cmd_draw.index_buffer_offset = index_offset + StartVertexLocation * (index_type == WMTIndexTypeUInt32 ? 4 : 2);
      cmd_draw.instance_count = InstanceCount;
      cmd_draw.base_vertex = BaseVertexLocation;
      cmd_draw.base_instance = StartInstanceLocation;
    }
  };

  uint64_t
  EncodeRootArgument(MTLD3D12RootSignature *pRootSig, uint64_t const pStaging[68], UINT Count = 1) {
    auto [Ptr, Offset] = allocator_->AllocateGPUHeap(sizeof(uint64_t) * pRootSig->UploadQwords * Count, 64);
    for (unsigned i = 0; i < Count; i++) {
      uint64_t *dst = reinterpret_cast<uint64_t *>(Ptr) + i * pRootSig->UploadQwords;
      memcpy(dst, pStaging, pRootSig->UploadQwords * sizeof(uint64_t));
      if (pRootSig->DirectResourceHeapQwordOffset != ~0u)
        dst[pRootSig->DirectResourceHeapQwordOffset] = cbv_srv_uav_heap_addr_;
      if (pRootSig->DirectSamplerHeapQwordOffset != ~0u)
        dst[pRootSig->DirectSamplerHeapQwordOffset] = sampler_heap_addr_;
    }
    return Offset;
  }

  uint64_t
  EncodeStaticSamplers(MTLD3D12RootSignature *pRootSig) {
    auto static_sampler_encode_size = sizeof(uint64_t) * pRootSig->NumStaticSamplers * 4;
    auto [Ptr, Offset] = allocator_->AllocateGPUHeap(static_sampler_encode_size, 64);
    memcpy(Ptr, pRootSig->EncodedStaticSamplers, static_sampler_encode_size);
    return Offset;
  }

  bool
  PreDispatch(bool SkipResourceBinding = false) {
    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::Compute) {
      FlushPendingQueries(true);
      auto compute = allocator_->AllocatePass<ComputeEncoderData>();
      compute->type = EncoderType::Compute;
      compute->cmd_head.type = WMTComputeCommandNop;
      compute->cmd_head.next.set(0);
      compute->cmd_tail = (wmtcmd_base *)&compute->cmd_head;
      dirty_state_.set(DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
      dirty_state_.set(DirtyState::ComputePipelineState);
      compute_pending_barrier_ = false;
    }
    if (allocator_->encoder_current && LiveConfig::get().value("label_passes", 0) != 0)
      LabelPassWithShader(
          pso_compute_ ? str::format("C cs", std::hex, pso_compute_->debug_hash)
                       : std::string("C rays ") + (rt_state_ ? rt_state_->debug_raygens : std::string()));

    if (!pso_compute_)
        return false;

    {
      /* debug: the title relies on the console running dispatches in order (a clear followed by an atomic add
       * without a barrier in between); DXMT_COMPUTE_BARRIERS=1 puts a barrier before every dispatch */
      static const bool every_dispatch = env::getEnvVar("DXMT_COMPUTE_BARRIERS") == "1";
      /* a dispatch that stored to buffers or did atomics is ordered before the next one: the title (built for a
       * console that runs dispatches in order) puts no barrier between e.g. a histogram clear, the atomic adds
       * and the reduction, and Metal would run them concurrently */
      static const bool auto_barrier = env::getEnvVar("DXMT_COMPUTE_AUTO_BARRIER") != "0";
      if (every_dispatch || (auto_barrier && compute_pending_barrier_))
        EncodeComputeMemoryBarrier();
      compute_pending_barrier_ = auto_barrier && pso_compute_->writes_buffers;
    }

    if (dirty_state_.test(DirtyState::ComputePipelineState)) {
      auto &cmd_setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      cmd_setpso.type = WMTComputeCommandSetPSO;
      cmd_setpso.pso = pso_compute_->pso;
      cmd_setpso.threadgroup_size = pso_compute_->threadgroup_size;
      if (device_->GetRTRegistry().HasAnyAS()) {
        auto &cmd_rt = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_rt.type = WMTComputeCommandSetBuffer;
        cmd_rt.buffer = device_->GetRTRegistry().VATableBuffer();
        cmd_rt.offset = 0;
        cmd_rt.index = SM50_BINDING_INDEX_RT_VA_TABLE;
      }
      dirty_state_.clr(DirtyState::ComputePipelineState);
    }

    if (dirty_state_.test(DirtyState::ComputeRootArguments) && !SkipResourceBinding) {
      if (rootsig_compute_) {
        auto Offset = EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_);
        auto &cmd_argbuf = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_argbuf.type = WMTComputeCommandSetBuffer;
        cmd_argbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_argbuf.offset = Offset;
        cmd_argbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      }
      dirty_state_.clr(DirtyState::ComputeRootArguments);
    }

    if (dirty_state_.test(DirtyState::ComputeRootSignature) && !SkipResourceBinding) {
      if (rootsig_compute_) {
        auto Offset = EncodeStaticSamplers(rootsig_compute_.ptr());
        auto &cmd_argbuf = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_argbuf.type = WMTComputeCommandSetBuffer;
        cmd_argbuf.buffer = allocator_->gpu_heap_buffer_;
        cmd_argbuf.offset = Offset;
        cmd_argbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      }
      dirty_state_.clr(DirtyState::ComputeRootSignature);
    }

    return true;
  }

  /* debugging: compute shaders whose FNV-1 hash (hex, as vkd3d-proton names its dumps) is listed in
     C:\highball\cs-skip.txt are not dispatched; the file is read again every 1024 dispatches */
  static bool ComputeSkipped(uint64_t hash) {
    static std::atomic<int> calls{0};
    static std::atomic<uint64_t> list[8];
    static std::atomic<int> count{0};
    if ((calls.fetch_add(1) & 1023) == 0) {
      int n = 0;
      if (FILE *f = fopen("C:\\highball\\cs-skip.txt", "r")) {
        char line[64];
        while (n < 8 && fgets(line, sizeof(line), f))
          if (uint64_t h = strtoull(line, nullptr, 16))
            list[n++].store(h);
        fclose(f);
      }
      count.store(n);
    }
    for (int i = 0, n = count.load(); i < n; i++)
      if (list[i].load() == hash)
        return true;
    return false;
  }

  void STDMETHODCALLTYPE
  Dispatch(UINT X, UINT Y, UINT Z) {
    if (g_trace_dispatch.load() == 2 && pso_compute_)
      WARN("TRACE D cs ", std::hex, pso_compute_->debug_hash, std::dec, " ", X, "x", Y, "x", Z);
    {
      static const bool log_small = !env::getEnvVar("DXMT_DLSS_DUMP").empty();
      if (log_small && pso_compute_ && uint64_t(X) * Y * Z <= 4) {
        static std::set<uint64_t> seen;
        static dxmt::mutex seen_lock;
        std::lock_guard<dxmt::mutex> lock(seen_lock);
        if (seen.insert(pso_compute_->debug_hash).second)
          WARN("small dispatch ", X, "x", Y, "x", Z, " cs ", std::hex, pso_compute_->debug_hash);
      }
    }
    if (type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE && pso_compute_ && ComputeSkipped(pso_compute_->debug_hash))
      return;
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::Dispatch};
      c.u0 = X;
      c.u1 = Y;
      c.u2 = Z;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!X || !Y || !Z)
      return;
    uint64_t pred_ind_offset = 0;
    if (predication_active_) {
      pred_ind_offset = PreparePredicatedIndirectArgs(device_->pso_predicate_dispatch, X, Y, Z, 0, 0);
    }
    if (!PreDispatch())
      return;
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    if (active_stats_.active) {
      auto &tg = pso_compute_->threadgroup_size;
      active_stats_.fields[10] += uint64_t(X) * Y * Z * tg.width * tg.height * tg.depth;
    }

    if (predication_active_) {
      auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch_indirect>();
      cmd_dispatch.type = WMTComputeCommandDispatchIndirect;
      cmd_dispatch.indirect_args_buffer = allocator_->gpu_heap_buffer_;
      cmd_dispatch.indirect_args_offset = pred_ind_offset;
    } else {
      auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      cmd_dispatch.type = WMTComputeCommandDispatch;
      cmd_dispatch.size = {X, Y, Z};
    }
  };

  bool
  PreBlit() {
    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::Blit) {
      FlushPendingQueries(true);
      auto render = allocator_->AllocatePass<BlitEncoderData>();
      render->type = EncoderType::Blit;
      render->cmd_head.type = WMTBlitCommandNop;
      render->cmd_head.next.set(0);
      render->cmd_tail = (wmtcmd_base *)&render->cmd_head;
    }
    return true;
  }

  void STDMETHODCALLTYPE
  CopyBufferRegion(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT64 ByteCount
  ) {
    if (!pDstBuffer || !pSrcBuffer || !ByteCount)
      return;
    auto *src_res = static_cast<MTLD3D12Resource *>(pSrcBuffer);
    auto *dst_res = static_cast<MTLD3D12Resource *>(pDstBuffer);
    if (!src_res->buffer || !dst_res->buffer)
      return;
    if (predication_active_ && device_->pso_predicate_copy_buffer) {
      FlushPendingQueries(true);
      StartInternalComputePass();
      static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = device_->pso_predicate_copy_buffer;
      setpso.threadgroup_size = {64, 1, 1};
      EncodeComputeBuffer(predication_mtl_buffer_, predication_buffer_offset_, 0);
      EncodeComputeBuffer(src_res->buffer->current()->buffer(), SrcOffset, 1);
      EncodeComputeBuffer(dst_res->buffer->current()->buffer(), DstOffset, 2);
      struct {
        uint32_t a0, a1, a2, a3, a4, pred_op;
      } params{uint32_t(ByteCount & 0xffffffffu), uint32_t(ByteCount >> 32), (uint32_t)predication_op_, 0, 0,
               (uint32_t)predication_op_};
      EncodeComputeBytes(params, 3);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatchThreads;
      d.size = {uint32_t(std::min<uint64_t>((ByteCount + 15) / 16, UINT32_MAX)), 1, 1};
      allocator_->InvalidateCurrentPass();
      dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
      return;
    }
    if (!PreBlit())
      return;

    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
    cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd_cp.src = src_res->buffer->current()->buffer();
    cmd_cp.dst = dst_res->buffer->current()->buffer();
    cmd_cp.src_offset = SrcOffset;
    cmd_cp.dst_offset = DstOffset;
    cmd_cp.copy_length = ByteCount;
  };

  void STDMETHODCALLTYPE
  CopyTextureRegion(
      const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ, const D3D12_TEXTURE_COPY_LOCATION *pSrc,
      const D3D12_BOX *pSrcBox
  ) {
    if (!pDst || !pSrc)
      return;
    if (!PreBlit())
      return;

    auto src_desc = pSrc->pResource->GetDesc();
    auto dst_desc = pDst->pResource->GetDesc();
    uint32_t src_level = 0, src_slice = 0, src_planar = 0;
    uint32_t dst_level = 0, dst_slice = 0, dst_planar = 0;
    D3D12_BOX src_box, full_src_box;

    if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      full_src_box = {
          0, 0, 0,
          pSrc->PlacedFootprint.Footprint.Width,
          pSrc->PlacedFootprint.Footprint.Height,
          pSrc->PlacedFootprint.Footprint.Depth
      };
    } else {
      DecomposeSubresource(src_desc, pSrc->SubresourceIndex, &src_level, &src_slice, &src_planar);
      full_src_box = GetResourceExtent(src_desc, src_level);
    }
    src_box = pSrcBox ? *pSrcBox : full_src_box;

    // discard invalid & empty box
    if (src_box.left >= src_box.right || src_box.front >= src_box.back || src_box.top >= src_box.bottom)
      return;

    if (pDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
      auto &dst = static_cast<MTLD3D12Resource *>(pDst->pResource)->texture;
      if (!dst)
        return;

      DecomposeSubresource(dst_desc, pDst->SubresourceIndex, &dst_level, &dst_slice, &dst_planar);

      MTL_DXGI_FORMAT_DESC dst_format;
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), dst_desc.Format, dst_format))) {
        WARN("CopyTextureRegion: unsupported format ", dst_desc.Format);
        return;
      }
      auto dst_planar_count = dst_format.PlanarCount;

      if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->buffer;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), pSrc->PlacedFootprint.Footprint.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", pSrc->PlacedFootprint.Footprint.Format);
          return;
        }

        auto block_width = src_format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
        auto src_depth_pitch = dst->textureType() == WMTTextureType3D
                                   ? (pSrc->PlacedFootprint.Footprint.Height / block_width) * pSrc->PlacedFootprint.Footprint.RowPitch
                                   : 0;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
        cmd_cp.src = src->current()->buffer();
        cmd_cp.src_offset = pSrc->PlacedFootprint.Offset + (src_box.left / block_width) * src_format.BytesPerTexel +
                            (src_box.top / block_width) * pSrc->PlacedFootprint.Footprint.RowPitch + src_box.front * src_depth_pitch;
        cmd_cp.bytes_per_row = pSrc->PlacedFootprint.Footprint.RowPitch;
        cmd_cp.bytes_per_image = src_depth_pitch;
        {
          /* D3D12 copies whole blocks; Metal wants the size clipped at the mip's edge. */
          uint32_t mip_w = std::max(dst->width() >> dst_level, 1u);
          uint32_t mip_h = std::max(dst->height() >> dst_level, 1u);
          uint32_t mip_d = dst->textureType() == WMTTextureType3D ? std::max(dst->depth() >> dst_level, 1u) : 1u;
          uint32_t w = src_box.right - src_box.left, h = src_box.bottom - src_box.top, d = src_box.back - src_box.front;
          if (DstX < mip_w) w = std::min(w, mip_w - DstX);
          if (DstY < mip_h) h = std::min(h, mip_h - DstY);
          if (dst->textureType() == WMTTextureType3D && DstZ < mip_d) d = std::min(d, mip_d - DstZ);
          cmd_cp.size = {w, h, d};
        }
        cmd_cp.dst = dst->current()->texture();
        cmd_cp.level = dst_level;
        cmd_cp.slice = dst_slice;
        cmd_cp.options = (dst_planar_count > 1)
                             ? (dst_planar ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                             : WMTBlitOptionNone;
        cmd_cp.origin = {DstX, DstY, DstZ};
      } else {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->texture;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), src_desc.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", src_desc.Format);
          return;
        }
        auto src_planar_count = src_format.PlanarCount;

        // copy between depth-stencil texture is tricky
        if (dst_planar_count > 1 || src_planar_count > 1) {
          // in this path, one/both of dst/src would be depth-stencil texture

          if (dst_planar_count > 1 && src_planar_count > 1 && dst_planar != src_planar) {
            WARN("CopyTextureRegion: unmatched planar"); // just in case
            return;
          }

          auto texel_size = (dst_planar == 1 || src_planar == 1) ? 1 : 4;
          auto width = src_box.right - src_box.left;
          auto height = src_box.bottom - src_box.top;
          auto bytes_per_row = align(width * texel_size, 256);
          auto bytes_per_image = bytes_per_row * height;

          auto [temp_buffer, temp_buffer_offset] = allocator_->AllocateTempBuffer(bytes_per_image, 256);

          auto &cmd_to_tmp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
          cmd_to_tmp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
          cmd_to_tmp.src = src->current()->texture();
          cmd_to_tmp.level = src_level;
          cmd_to_tmp.slice = src_slice;
          cmd_to_tmp.origin = {src_box.left, src_box.top, src_box.front};
          cmd_to_tmp.size = {width, height, src_box.back - src_box.front};
          cmd_to_tmp.dst = temp_buffer;
          cmd_to_tmp.offset = temp_buffer_offset;
          cmd_to_tmp.bytes_per_image = 0; // DSV cannot be 3D
          cmd_to_tmp.bytes_per_row = bytes_per_row;
          cmd_to_tmp.options = (src_planar_count > 1) ? (src_planar ? WMTBlitOptionStencilFromDepthStencil
                                                                    : WMTBlitOptionDepthFromDepthStencil)
                                                      : WMTBlitOptionNone;

          auto &cmd_to_tex = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
          cmd_to_tex.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
          cmd_to_tex.src = temp_buffer;
          cmd_to_tex.src_offset = temp_buffer_offset;
          cmd_to_tex.bytes_per_image = 0; // DSV cannot be 3D
          cmd_to_tex.bytes_per_row = bytes_per_row;
          cmd_to_tex.dst = dst->current()->texture();
          cmd_to_tex.level = dst_level;
          cmd_to_tex.slice = dst_slice;
          cmd_to_tex.origin = {DstX, DstY, DstZ};
          cmd_to_tex.size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
          cmd_to_tex.options = (dst_planar_count > 1) ? (dst_planar ? WMTBlitOptionStencilFromDepthStencil
                                                                    : WMTBlitOptionDepthFromDepthStencil)
                                                      : WMTBlitOptionNone;
          return;
        }

        if (ORIGINAL_FORMAT(src->pixelFormat()) != ORIGINAL_FORMAT(dst->pixelFormat())) {
          /* Reinterpreting copy (D3D12 allows copies between formats of the same block size,
           * e.g. R32G32_UINT blocks written by a compute shader into a BC1 texture). Metal only
           * copies between textures of the same format, so the bytes go through a buffer. */
          bool src_bc = src_format.Flag & MTL_DXGI_FORMAT_BC;
          bool dst_bc = dst_format.Flag & MTL_DXGI_FORMAT_BC;
          WARN_ONCE("CopyTextureRegion: reinterpreting copy ", src_desc.Format, " -> ", dst_desc.Format);
          uint32_t bpb = src_format.BytesPerTexel;
          if (!bpb || bpb != dst_format.BytesPerTexel) {
            WARN_ONCE("CopyTextureRegion: copy between formats of different size ", src_desc.Format, " -> ", dst_desc.Format);
            return;
          }
          uint32_t sw = src_box.right - src_box.left, sh = src_box.bottom - src_box.top, sd = src_box.back - src_box.front;
          uint32_t blocks_w = src_bc ? (sw + 3) / 4 : sw;
          uint32_t blocks_h = src_bc ? (sh + 3) / 4 : sh;
          uint32_t bytes_per_row = blocks_w * bpb;
          uint32_t bytes_per_image = bytes_per_row * blocks_h;
          bool is_3d = src->textureType() == WMTTextureType3D;
          auto [temp_buffer, temp_buffer_offset] = allocator_->AllocateTempBuffer(bytes_per_image * sd, 256);

          auto &cmd_to_tmp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
          cmd_to_tmp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
          cmd_to_tmp.src = src->current()->texture();
          cmd_to_tmp.level = src_level;
          cmd_to_tmp.slice = src_slice;
          cmd_to_tmp.origin = {src_box.left, src_box.top, src_box.front};
          cmd_to_tmp.size = {sw, sh, sd};
          cmd_to_tmp.dst = temp_buffer;
          cmd_to_tmp.offset = temp_buffer_offset;
          cmd_to_tmp.bytes_per_image = is_3d ? bytes_per_image : 0;
          cmd_to_tmp.bytes_per_row = bytes_per_row;
          cmd_to_tmp.options = WMTBlitOptionNone;

          uint32_t dw = (dst_bc && !src_bc) ? blocks_w * 4 : (!dst_bc && src_bc) ? blocks_w : sw;
          uint32_t dh = (dst_bc && !src_bc) ? blocks_h * 4 : (!dst_bc && src_bc) ? blocks_h : sh;
          uint32_t mip_w = std::max(dst->width() >> dst_level, 1u);
          uint32_t mip_h = std::max(dst->height() >> dst_level, 1u);
          dw = std::min(dw, mip_w > DstX ? mip_w - DstX : 0u);
          dh = std::min(dh, mip_h > DstY ? mip_h - DstY : 0u);
          if (!dw || !dh)
            return;

          auto &cmd_to_tex = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
          cmd_to_tex.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
          cmd_to_tex.src = temp_buffer;
          cmd_to_tex.src_offset = temp_buffer_offset;
          cmd_to_tex.bytes_per_image = is_3d ? bytes_per_image : 0;
          cmd_to_tex.bytes_per_row = bytes_per_row;
          cmd_to_tex.dst = dst->current()->texture();
          cmd_to_tex.level = dst_level;
          cmd_to_tex.slice = dst_slice;
          cmd_to_tex.origin = {DstX, DstY, DstZ};
          cmd_to_tex.size = {dw, dh, sd};
          cmd_to_tex.options = WMTBlitOptionNone;
          return;
        }

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
        cmd_cp.type = WMTBlitCommandCopyFromTextureToTexture;
        cmd_cp.src = src->current()->texture();
        cmd_cp.src_level = src_level;
        cmd_cp.src_slice = src_slice;
        cmd_cp.src_origin = {src_box.left, src_box.top, src_box.front};
        cmd_cp.src_size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
        cmd_cp.dst = dst->current()->texture();
        cmd_cp.dst_level = dst_level;
        cmd_cp.dst_slice = dst_slice;
        cmd_cp.dst_origin = {DstX, DstY, DstZ};
      }
    } else if (pDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      auto &dst = static_cast<MTLD3D12Resource *>(pDst->pResource)->buffer;
      if (!dst)
        return;

      MTL_DXGI_FORMAT_DESC dst_format;
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), pDst->PlacedFootprint.Footprint.Format, dst_format))) {
        WARN("CopyTextureRegion: unsupported format ", pDst->PlacedFootprint.Footprint.Format);
        return;
      }

      if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->texture;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), src_desc.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", src_desc.Format);
          return;
        }
        auto src_planar_count = src_format.PlanarCount;

        auto block_width = dst_format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
        auto dst_depth_pitch = src->textureType() == WMTTextureType3D
                                   ? (pDst->PlacedFootprint.Footprint.Height / block_width) * pDst->PlacedFootprint.Footprint.RowPitch
                                   : 0;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
        cmd_cp.src = src->current()->texture();
        cmd_cp.level = src_level;
        cmd_cp.slice = src_slice;
        cmd_cp.origin = {src_box.left, src_box.top, src_box.front};
        cmd_cp.size = {src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front};
        cmd_cp.dst = dst->current()->buffer();
        cmd_cp.offset = pDst->PlacedFootprint.Offset + (DstX / block_width) * dst_format.BytesPerTexel +
                        (DstY / block_width) * pDst->PlacedFootprint.Footprint.RowPitch + DstZ * dst_depth_pitch;
        cmd_cp.bytes_per_row = pDst->PlacedFootprint.Footprint.RowPitch;
        cmd_cp.bytes_per_image = dst_depth_pitch;
        cmd_cp.options = (src_planar_count > 1)
                             ? (src_planar ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                             : WMTBlitOptionNone;
      } else if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->buffer;
        if (!src)
          return;
        auto block_width = dst_format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
        auto src_row_pitch = pSrc->PlacedFootprint.Footprint.RowPitch;
        auto dst_row_pitch = pDst->PlacedFootprint.Footprint.RowPitch;
        auto src_depth_pitch =
            (pSrc->PlacedFootprint.Footprint.Height / block_width) * src_row_pitch;
        auto dst_depth_pitch =
            (pDst->PlacedFootprint.Footprint.Height / block_width) * dst_row_pitch;
        uint32_t copy_w = (src_box.right - src_box.left + block_width - 1) / block_width;
        uint32_t copy_h = (src_box.bottom - src_box.top + block_width - 1) / block_width;
        uint64_t row_bytes = uint64_t(copy_w) * dst_format.BytesPerTexel;
        if (!row_bytes || !copy_h)
          return;
        for (uint32_t z = 0; z < src_box.back - src_box.front; z++) {
          for (uint32_t y = 0; y < copy_h; y++) {
            uint64_t s_off = pSrc->PlacedFootprint.Offset +
                             uint64_t(src_box.left / block_width) * dst_format.BytesPerTexel +
                             uint64_t(src_box.top / block_width + y) * src_row_pitch +
                             uint64_t(src_box.front + z) * src_depth_pitch;
            uint64_t d_off = pDst->PlacedFootprint.Offset +
                             uint64_t(DstX / block_width) * dst_format.BytesPerTexel +
                             uint64_t(DstY / block_width + y) * dst_row_pitch +
                             uint64_t(DstZ + z) * dst_depth_pitch;
            auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
            cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
            cmd_cp.src = src->current()->buffer();
            cmd_cp.src_offset = s_off;
            cmd_cp.dst = dst->current()->buffer();
            cmd_cp.dst_offset = d_off;
            cmd_cp.copy_length = row_bytes;
          }
        }
      }
    }
  };

  void STDMETHODCALLTYPE
  CopyResource(ID3D12Resource *pDstResource, ID3D12Resource *pSrcResource) {
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);
    if (!pDst || !pSrc || (pDst == pSrc))
      return;

    auto DstDesc = pDst->GetDesc();
    auto SrcDesc = pSrc->GetDesc();
    if (DstDesc.Dimension != SrcDesc.Dimension)
      return;

    if (!PreBlit())
      return;

    if (DstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      CopyBufferRegion(pDstResource, 0, pSrcResource, 0, SrcDesc.Width);
      return;
    }

    if (ORIGINAL_FORMAT(pDst->texture->pixelFormat()) != ORIGINAL_FORMAT(pSrc->texture->pixelFormat())) {
      /* Reinterpreting copy: every subresource through CopyTextureRegion's buffer path. */
      UINT layers = DstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : DstDesc.DepthOrArraySize;
      UINT count = DstDesc.MipLevels * layers;
      for (UINT i = 0; i < count; i++) {
        D3D12_TEXTURE_COPY_LOCATION dst_loc = {pDstResource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src_loc = {pSrcResource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst_loc.SubresourceIndex = i;
        src_loc.SubresourceIndex = i;
        CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
      }
      return;
    }

    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_texture>();
    cmd_cp.type = WMTBlitCommandCopyTexture;
    cmd_cp.src = pSrc->texture->current()->texture();
    cmd_cp.dst = pDst->texture->current()->texture();
  };

  void STDMETHODCALLTYPE CopyTiles(
      ID3D12Resource *tiled_resource, const D3D12_TILED_RESOURCE_COORDINATE *tile_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *tile_region_size, ID3D12Resource *buffer, UINT64 buffer_offset,
      D3D12_TILE_COPY_FLAGS flags
  ) {
    WARN_ONCE("CopyTiles: called");
    if (!tiled_resource || !buffer)
      return;

    auto *tiled_res = static_cast<MTLD3D12Resource *>(tiled_resource);
    auto *linear_res = static_cast<MTLD3D12Resource *>(buffer);
    if (!tiled_res->sparse_info || !linear_res->buffer)
      return;

    if (!PreBlit())
      return;

    const SparseTilingInfo *sparse = tiled_res->sparse_info.get();
    D3D12_TILED_RESOURCE_COORDINATE coord{};
    if (tile_region_start_coordinate)
      coord = *tile_region_start_coordinate;

    D3D12_TILE_REGION_SIZE region{};
    if (tile_region_size) {
      region = *tile_region_size;
    } else {
      region.NumTiles = tile_region_start_coordinate ? 1u : sparse->total_tile_count;
      region.UseBox = FALSE;
    }

    if (!region.NumTiles)
      return;

    bool copy_to_buffer = !(flags & D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

    if (sparse->is_buffer) {
      if (!tiled_res->buffer)
        return;
      auto tiled_desc = tiled_res->GetDesc();
      auto mtl_tiled = tiled_res->buffer->current()->buffer();
      auto mtl_linear = linear_res->buffer->current()->buffer();
      for (UINT i = 0; i < region.NumTiles; i++) {
        UINT tile_idx = sparse->getTileIndexFromRegion(coord, region, i);
        if (tile_idx == kInvalidTileIndex)
          continue;
        uint64_t tiled_byte_off = sparse->tiles[tile_idx].buffer_tile_index * kD3D12TileSize;
        if (tiled_byte_off >= tiled_desc.Width)
          continue;
        uint64_t len = std::min<uint64_t>(kD3D12TileSize, tiled_desc.Width - tiled_byte_off);
        uint64_t lin_byte_off = buffer_offset + kD3D12TileSize * i;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
        cmd_cp.copy_length = len;
        if (copy_to_buffer) {
          cmd_cp.src = mtl_tiled;
          cmd_cp.src_offset = tiled_byte_off;
          cmd_cp.dst = mtl_linear;
          cmd_cp.dst_offset = lin_byte_off;
        } else {
          cmd_cp.src = mtl_linear;
          cmd_cp.src_offset = lin_byte_off;
          cmd_cp.dst = mtl_tiled;
          cmd_cp.dst_offset = tiled_byte_off;
        }
      }
      return;
    }

    if (!tiled_res->texture)
      return;

    auto tiled_desc = tiled_res->GetDesc();
    MTL_DXGI_FORMAT_DESC fmt_desc{};
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), tiled_desc.Format, fmt_desc))) {
      WARN("CopyTiles: unsupported format ", tiled_desc.Format);
      return;
    }

    UINT block_width = (fmt_desc.Flag & MTL_DXGI_FORMAT_BC) ? 4u : 1u;
    UINT bytes_per_block = fmt_desc.BytesPerTexel ? fmt_desc.BytesPerTexel : 4u;
    UINT row_pitch = (sparse->tile_shape.WidthInTexels / block_width) * bytes_per_block;
    UINT slice_pitch = (sparse->tile_shape.HeightInTexels / block_width) * row_pitch;
    bool is_3d = tiled_res->texture->textureType() == WMTTextureType3D;
    auto mtl_tex = tiled_res->texture->current()->texture();
    auto mtl_buf = linear_res->buffer->current()->buffer();

    for (UINT i = 0; i < region.NumTiles; i++) {
      UINT tile_idx = sparse->getTileIndexFromRegion(coord, region, i);
      if (tile_idx == kInvalidTileIndex)
        continue;
      const auto &td = sparse->tiles[tile_idx];
      if (td.is_mtl_tail || td.pixel_w == 0 || td.pixel_h == 0 || td.pixel_d == 0) {
        WARN("CopyTiles: skipping packed mip tail tile ", tile_idx);
        continue;
      }

      uint64_t buf_off = buffer_offset + kD3D12TileSize * i;
      if (copy_to_buffer) {
        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
        cmd_cp.src = mtl_tex;
        cmd_cp.level = td.d3d_mip;
        cmd_cp.slice = td.array_slice;
        cmd_cp.origin = {td.pixel_x, td.pixel_y, td.pixel_z};
        cmd_cp.size = {td.pixel_w, td.pixel_h, td.pixel_d};
        cmd_cp.dst = mtl_buf;
        cmd_cp.offset = buf_off;
        cmd_cp.bytes_per_row = row_pitch;
        cmd_cp.bytes_per_image = is_3d ? slice_pitch : 0;
        cmd_cp.options = (fmt_desc.Flag & MTL_DXGI_FORMAT_DEPTH_PLANER) ? WMTBlitOptionDepthFromDepthStencil
                                                                        : WMTBlitOptionNone;
      } else {
        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
        cmd_cp.src = mtl_buf;
        cmd_cp.src_offset = buf_off;
        cmd_cp.bytes_per_row = row_pitch;
        cmd_cp.bytes_per_image = is_3d ? slice_pitch : 0;
        cmd_cp.dst = mtl_tex;
        cmd_cp.level = td.d3d_mip;
        cmd_cp.slice = td.array_slice;
        cmd_cp.origin = {td.pixel_x, td.pixel_y, td.pixel_z};
        cmd_cp.size = {td.pixel_w, td.pixel_h, td.pixel_d};
        cmd_cp.options = (fmt_desc.Flag & MTL_DXGI_FORMAT_DEPTH_PLANER) ? WMTBlitOptionDepthFromDepthStencil
                                                                        : WMTBlitOptionNone;
      }
    }
  };

  void STDMETHODCALLTYPE ResolveSubresource(
      ID3D12Resource *pDstResource, UINT DstSubresource, ID3D12Resource *pSrcResource, UINT SrcSubresource,
      DXGI_FORMAT Format
  ) {
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);

    if (!pDst->texture || !pSrc->texture)
      return;

    auto DstMips = pDst->texture->miplevelCount();
    auto DstLevel = DstSubresource % DstMips;
    auto DstSlice = DstSubresource / DstMips;

    allocator_->InvalidateCurrentPass();
    auto resolve = allocator_->AllocatePass<ResolveEncoderData>();
    resolve->type = EncoderType::Resolve;

    MTL_DXGI_FORMAT_DESC format_desc;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
      ERR("ResolveSubresource: invalid format ", Format);
      return;
    }
    {
      auto format = format_desc.PixelFormat;
      TextureViewDescriptor src_desc;
      auto &src = pSrc->texture;
      auto &dst = pDst->texture;
      src_desc.format = format;
      src_desc.type = src->textureType();
      src_desc.arraySize = 1;
      src_desc.firstArraySlice = SrcSubresource; // src must be a MS(Array) texture which has exactly 1 mipmap level
      src_desc.miplevelCount = 1;
      src_desc.firstMiplevel = 0;

      TextureViewDescriptor dst_desc;
      dst_desc.format = format;
      dst_desc.type = WMTTextureType2D;
      dst_desc.arraySize = 1;
      dst_desc.firstArraySlice = DstSlice;
      dst_desc.miplevelCount = 1;
      dst_desc.firstMiplevel = DstLevel;

      auto is_depth = [](WMTPixelFormat f) {
        return f == WMTPixelFormatDepth32Float || f == WMTPixelFormatDepth16Unorm ||
               f == WMTPixelFormatDepth32Float_Stencil8 || f == WMTPixelFormatX32_Stencil8;
      };
      resolve->depth = is_depth(src->pixelFormat());
      if (resolve->depth) {
        /* Metal views a depth texture only in its own format, and resolves it only into
         * a depth texture of that format. */
        src_desc.format = src->pixelFormat();
        if (dst->pixelFormat() != src->pixelFormat()) {
          /* Depth into a color texture of the same size (R32_FLOAT): resolve into a depth twin
           * of the destination, then copy its bytes over through a buffer. */
          if (src->pixelFormat() != WMTPixelFormatDepth32Float ||
              (ORIGINAL_FORMAT(dst->pixelFormat()) != WMTPixelFormatR32Float &&
               ORIGINAL_FORMAT(dst->pixelFormat()) != WMTPixelFormatR32Uint &&
               ORIGINAL_FORMAT(dst->pixelFormat()) != WMTPixelFormatR32Sint)) {
            WARN_ONCE("ResolveSubresource: depth ", src->pixelFormat(), " into ", dst->pixelFormat(), " is not supported");
            resolve->type = EncoderType::Null;
            allocator_->InvalidateCurrentPass();
            return;
          }
          if (!pDst->depth_resolve_twin) {
            auto twin_desc = pDst->GetDesc();
            twin_desc.Format = DXGI_FORMAT_R32_FLOAT;
            twin_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            twin_desc.SampleDesc = {1, 0};
            WMTTextureInfo twin_info;
            if (FAILED(PopulateWMTTextureInfo(device_->GetMTLDevice(), twin_info, twin_desc))) {
              resolve->type = EncoderType::Null;
              allocator_->InvalidateCurrentPass();
              return;
            }
            Rc<Texture> twin = new Texture(twin_info, device_->GetMTLDevice());
            Flags<TextureAllocationFlag> twin_flags = {};
            twin_flags.set(TextureAllocationFlag::GpuPrivate);
            twin->rename(twin->allocate(twin_flags));
            device_->RegisterResidency(twin->current()->texture());
            pDst->depth_resolve_twin = std::move(twin);
          }
          auto &twin = pDst->depth_resolve_twin;
          dst_desc.format = WMTPixelFormatDepth32Float;
          auto src_view = src->createView(src_desc);
          auto twin_view = twin->createView(dst_desc);
          resolve->src = src->view(src_view);
          resolve->dst = twin->view(twin_view);
          allocator_->InvalidateCurrentPass();

          if (!PreBlit())
            return;
          uint32_t w = std::max(twin->width() >> DstLevel, 1u);
          uint32_t h = std::max(twin->height() >> DstLevel, 1u);
          uint32_t bytes_per_row = align(w * 4, 256);
          auto [temp_buffer, temp_buffer_offset] = allocator_->AllocateTempBuffer(bytes_per_row * h, 256);
          auto &cmd_to_tmp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
          cmd_to_tmp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
          cmd_to_tmp.src = twin->current()->texture();
          cmd_to_tmp.level = DstLevel;
          cmd_to_tmp.slice = DstSlice;
          cmd_to_tmp.origin = {0, 0, 0};
          cmd_to_tmp.size = {w, h, 1};
          cmd_to_tmp.dst = temp_buffer;
          cmd_to_tmp.offset = temp_buffer_offset;
          cmd_to_tmp.bytes_per_image = 0;
          cmd_to_tmp.bytes_per_row = bytes_per_row;
          cmd_to_tmp.options = WMTBlitOptionNone;
          auto &cmd_to_tex = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
          cmd_to_tex.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
          cmd_to_tex.src = temp_buffer;
          cmd_to_tex.src_offset = temp_buffer_offset;
          cmd_to_tex.bytes_per_image = 0;
          cmd_to_tex.bytes_per_row = bytes_per_row;
          cmd_to_tex.dst = dst->current()->texture();
          cmd_to_tex.level = DstLevel;
          cmd_to_tex.slice = DstSlice;
          cmd_to_tex.origin = {0, 0, 0};
          cmd_to_tex.size = {w, h, 1};
          cmd_to_tex.options = WMTBlitOptionNone;
          return;
        }
        dst_desc.format = dst->pixelFormat();
      }

      auto src_view = src->createView(src_desc);
      auto dst_view = dst->createView(dst_desc);

      resolve->src = src->view(src_view);
      resolve->dst = dst->view(dst_view);
    }
    allocator_->InvalidateCurrentPass();
  };

  void STDMETHODCALLTYPE
  IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::IASetTopo};
      c.u0 = (UINT)Topology;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (topology_ != Topology) {
      topology_ = Topology;
      dirty_state_.set(DirtyState::Topology);
    }
  };

  void STDMETHODCALLTYPE
  RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT *pViewports) {
    if (NumViewports > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
      return;
    num_viewports = NumViewports;
    for (auto i = 0u; i < NumViewports; i++) {
      viewports[i] = pViewports[i];
    }
    dirty_state_.set(DirtyState::Viewport);
  };

  void STDMETHODCALLTYPE
  RSSetScissorRects(UINT NumRects, const D3D12_RECT *rects) {
    if (NumRects > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
      return;
    num_scissors = NumRects;
    for (auto i = 0u; i < NumRects; i++) {
      scissors[i] = rects[i];
    }
    dirty_state_.set(DirtyState::ScissorRect);
  };

  void STDMETHODCALLTYPE
  OMSetBlendFactor(const FLOAT BlendFactors[4]) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::OMSetBlend};
      if (BlendFactors) {
        c.has_blend = true;
        memcpy(c.blend, BlendFactors, sizeof(c.blend));
      }
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (BlendFactors) {
      memcpy(blend_factor_, BlendFactors, std::size(blend_factor_) * sizeof(blend_factor_[0]));
    } else {
      blend_factor_[0] = 1.0f;
      blend_factor_[1] = 1.0f;
      blend_factor_[2] = 1.0f;
      blend_factor_[3] = 1.0f;
    }
    dirty_state_.set(DirtyState::BlendFactor);
  };

  void STDMETHODCALLTYPE
  OMSetStencilRef(UINT StencilRef) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::OMSetStencil};
      c.u0 = StencilRef;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (stencil_ref_ == (UINT8)StencilRef)
      return;
    stencil_ref_ = (UINT8)StencilRef;
    dirty_state_.set(DirtyState::StencilRef);
  };

  void STDMETHODCALLTYPE
  SetPipelineState(ID3D12PipelineState *pPSO) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetPSO};
      c.pso = pPSO;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!pPSO) {
      pso_graphics_ = nullptr;
      pso_compute_ = nullptr;
      dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState);
      return;
    }

    auto pso = static_cast<MTLD3D12PipelineState *>(pPSO);
    if (pso->IsComputePipelineState) {
      auto compute_pso = static_cast<MTLD3D12ComputePipelineState *>(pPSO);
      if (pso_compute_.ptr() == compute_pso)
        return;
      pso_compute_ = compute_pso;
      pso_graphics_ = nullptr;
      dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState);
      return;
    }

    auto graphics_pso = static_cast<MTLD3D12GraphicsPipelineState *>(pPSO);
    if (pso_graphics_.ptr() == graphics_pso)
      return;
    pso_graphics_ = graphics_pso;
    pso_compute_ = nullptr;
    dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState, DirtyState::VertexBuffer);
  };

  void STDMETHODCALLTYPE ResourceBarrier(UINT Count, const D3D12_RESOURCE_BARRIER *barriers) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !Count || !barriers)
      return;
    /* Passes are ordered against each other by the queue's fence; within a compute pass, UAV, transition and
     * aliasing barriers order the dispatches before them against those after. A split barrier orders at its end. */
    for (UINT i = 0; i < Count; i++) {
      if (barriers[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
        continue;
      EncodeComputeMemoryBarrier();
      return;
    }
  };

  void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList *CommandList) {
    if (!CommandList)
      return;
    auto *bundle = static_cast<MTLD3D12GraphicsCommandListImpl *>(CommandList);
    for (const auto &c : bundle->bundle_cmds_) {
      switch (c.kind) {
      case BundleCmd::SetPSO: SetPipelineState(c.pso); break;
      case BundleCmd::SetGfxRootSig: SetGraphicsRootSignature(c.rootsig); break;
      case BundleCmd::SetCompRootSig: SetComputeRootSignature(c.rootsig); break;
      case BundleCmd::SetDescHeaps: SetDescriptorHeaps(c.desc_heap_count, c.desc_heaps.data()); break;
      case BundleCmd::SetGfxRootTable: SetGraphicsRootDescriptorTable(c.u0, c.gpu_desc); break;
      case BundleCmd::SetCompRootTable: SetComputeRootDescriptorTable(c.u0, c.gpu_desc); break;
      case BundleCmd::SetGfxRootConst: SetGraphicsRoot32BitConstant(c.u0, c.u1, c.u2); break;
      case BundleCmd::SetCompRootConst: SetComputeRoot32BitConstant(c.u0, c.u1, c.u2); break;
      case BundleCmd::SetGfxRootConsts: SetGraphicsRoot32BitConstants(c.u0, (UINT)c.consts.size(), c.consts.data(), c.u1); break;
      case BundleCmd::SetCompRootConsts: SetComputeRoot32BitConstants(c.u0, (UINT)c.consts.size(), c.consts.data(), c.u1); break;
      case BundleCmd::SetGfxRootCBV: SetGraphicsRootConstantBufferView(c.u0, c.gpu_va); break;
      case BundleCmd::SetCompRootCBV: SetComputeRootConstantBufferView(c.u0, c.gpu_va); break;
      case BundleCmd::SetGfxRootSRV: SetGraphicsRootShaderResourceView(c.u0, c.gpu_va); break;
      case BundleCmd::SetCompRootSRV: SetComputeRootShaderResourceView(c.u0, c.gpu_va); break;
      case BundleCmd::SetGfxRootUAV: SetGraphicsRootUnorderedAccessView(c.u0, c.gpu_va); break;
      case BundleCmd::SetCompRootUAV: SetComputeRootUnorderedAccessView(c.u0, c.gpu_va); break;
      case BundleCmd::IASetTopo: IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)c.u0); break;
      case BundleCmd::IASetVBs: IASetVertexBuffers(c.u0, (UINT)c.vbs.size(), c.vbs.data()); break;
      case BundleCmd::IASetIB: IASetIndexBuffer(c.has_ib ? &c.ib : nullptr); break;
      case BundleCmd::OMSetBlend: OMSetBlendFactor(c.has_blend ? c.blend : nullptr); break;
      case BundleCmd::OMSetStencil: OMSetStencilRef(c.u0); break;
      case BundleCmd::SetPredication: SetPredication(c.res0, c.u64_0, (D3D12_PREDICATION_OP)c.u0); break;
      case BundleCmd::Draw: DrawInstanced(c.u0, c.u1, c.u2, c.u3); break;
      case BundleCmd::DrawIndexed: DrawIndexedInstanced(c.u0, c.u1, c.u2, c.i0, c.u3); break;
      case BundleCmd::Dispatch: Dispatch(c.u0, c.u1, c.u2); break;
      case BundleCmd::ExecuteIndirect: ExecuteIndirect(c.cmd_sig, c.u0, c.res0, c.u64_0, c.res1, c.u64_1); break;
      }
    }
  };

  void STDMETHODCALLTYPE SetDescriptorHeaps(UINT HeapCount, ID3D12DescriptorHeap *const *Heaps) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetDescHeaps};
      c.desc_heap_count = std::min<UINT>(HeapCount, 2u);
      for (UINT i = 0; i < c.desc_heap_count; i++)
        c.desc_heaps[i] = Heaps[i];
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    cbv_srv_uav_heap_addr_ = 0;
    sampler_heap_addr_ = 0;
    for (UINT i = 0; i < HeapCount; i++) {
      if (!Heaps[i])
        continue;
      auto desc = Heaps[i]->GetDesc();
      auto gpu_start = Heaps[i]->GetGPUDescriptorHandleForHeapStart();
      if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        cbv_srv_uav_heap_addr_ = gpu_start.ptr;
        dbg_resource_heap_ = static_cast<MTLD3D12DescriptorHeap *>(Heaps[i]);
      }
      else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
        sampler_heap_addr_ = gpu_start.ptr;
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments, DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetComputeRootSignature(ID3D12RootSignature *pRootSignature) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootSig};
      c.rootsig = pRootSignature;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (rootsig_compute_.ptr() == pRootSignature)
      return;
    if (pRootSignature) {
      rootsig_compute_ = static_cast<MTLD3D12RootSignature *>(pRootSignature);
      assert(rootsig_compute_->UploadQwords <= std::size(rootarg_compute_staging_));
    } else {
      rootsig_compute_ = nullptr;
    }
    dirty_state_.set(DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootSignature(ID3D12RootSignature *pRootSignature) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootSig};
      c.rootsig = pRootSignature;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (rootsig_graphics_.ptr() == pRootSignature)
      return;
    if (pRootSignature) {
      rootsig_graphics_ = static_cast<MTLD3D12RootSignature *>(pRootSignature);
      assert(rootsig_graphics_->UploadQwords <= std::size(rootarg_graphics_staging_));
    } else {
      rootsig_graphics_ = nullptr;
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature);
  };

  void STDMETHODCALLTYPE SetComputeRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootTable};
      c.u0 = Index;
      c.gpu_desc = BaseDescriptor;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = BaseDescriptor.ptr;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootTable};
      c.u0 = Index;
      c.gpu_desc = BaseDescriptor;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = BaseDescriptor.ptr;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootConst};
      c.u0 = Index; c.u1 = Data; c.u2 = DstOffset;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    auto dst = reinterpret_cast<uint32_t *>(rootarg_compute_staging_ + rootsig_compute_->SlotQwordOffsets[Index]);
    dst[DstOffset] = Data;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootConst};
      c.u0 = Index; c.u1 = Data; c.u2 = DstOffset;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    auto dst = reinterpret_cast<uint32_t *>(rootarg_graphics_staging_ + rootsig_graphics_->SlotQwordOffsets[Index]);
    dst[DstOffset] = Data;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE
  SetComputeRoot32BitConstants(UINT Index, UINT ConstantCount, const void *pData, UINT DstOffset) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootConsts};
      c.u0 = Index; c.u1 = DstOffset;
      auto *src = reinterpret_cast<const uint32_t *>(pData);
      c.consts.assign(src, src + ConstantCount);
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    auto src = reinterpret_cast<const uint32_t *>(pData);
    auto dst = reinterpret_cast<uint32_t *>(rootarg_compute_staging_ + rootsig_compute_->SlotQwordOffsets[Index]);
    for (unsigned i = 0; i < ConstantCount; i++) {
      dst[i + DstOffset] = src[i];
    }
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstants(UINT Index, UINT ConstantCount, const void *pData, UINT DstOffset) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootConsts};
      c.u0 = Index; c.u1 = DstOffset;
      auto *src = reinterpret_cast<const uint32_t *>(pData);
      c.consts.assign(src, src + ConstantCount);
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    auto src = reinterpret_cast<const uint32_t *>(pData);
    auto dst = reinterpret_cast<uint32_t *>(rootarg_graphics_staging_ + rootsig_graphics_->SlotQwordOffsets[Index]);
    for (unsigned i = 0; i < ConstantCount; i++) {
      dst[i + DstOffset] = src[i];
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootCBV}; c.u0 = Index; c.gpu_va = VA;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootCBV}; c.u0 = Index; c.gpu_va = VA;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootSRV}; c.u0 = Index; c.gpu_va = VA;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootSRV}; c.u0 = Index; c.gpu_va = VA;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetCompRootUAV}; c.u0 = Index; c.gpu_va = VA;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetGfxRootUAV}; c.u0 = Index; c.gpu_va = VA;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE
  IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::IASetIB};
      if (pView) { c.has_ib = true; c.ib = *pView; }
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    auto index_buffer_allocation = pView ? device_->LookupBufferByVA(pView->BufferLocation, &index_offset) : nullptr;
    if (index_buffer_allocation) {
      index_buffer_address = pView->BufferLocation;
      index_buffer = index_buffer_allocation->buffer();
      index_type = pView->Format == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
    } else {
      index_buffer_address = 0;
      index_buffer = {};
      index_type = {};
      index_offset = {};
    }
  };

  void STDMETHODCALLTYPE
  IASetVertexBuffers(UINT StartSlot, UINT Count, const D3D12_VERTEX_BUFFER_VIEW *Views) {
    if (!Views)
      return;
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::IASetVBs};
      c.u0 = StartSlot;
      c.vbs.assign(Views, Views + Count);
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    
    for (unsigned Slot = StartSlot; Slot < StartSlot + Count; Slot++) {
      vertex_buffers_[Slot] = Views[Slot - StartSlot];
    }
    dirty_state_.set(DirtyState::VertexBuffer);
  };

  void STDMETHODCALLTYPE SOSetTargets(UINT StartSlot, UINT Count, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *Views) {
    if (Count == 0 || !Views)
      return;
    WARN_ONCE("SOSetTargets: ignoring");
  };

  void STDMETHODCALLTYPE
  OMSetRenderTargets(
      UINT NumRTV, const D3D12_CPU_DESCRIPTOR_HANDLE *RTVs, WINBOOL SingleDescriptor,
      const D3D12_CPU_DESCRIPTOR_HANDLE *DSV
  ) {
    FlushPendingQueries(true);

    num_rtvs = NumRTV;
    for (unsigned i = 0; i < NumRTV; i++) {
      auto RTV = SingleDescriptor ? D3D12_CPU_DESCRIPTOR_HANDLE{RTVs[0].ptr + i * 32 /* kRTVDSVHeapIncrementalSize */}
                                  : RTVs[i];
      rtvs[i] = RTV;
    }
    dsv = DSV ? *DSV : D3D12_CPU_DESCRIPTOR_HANDLE();
  };

  void STDMETHODCALLTYPE
  ClearDepthStencilView(
      D3D12_CPU_DESCRIPTOR_HANDLE DSV, D3D12_CLEAR_FLAGS Flags, FLOAT Depth, UINT8 Stencil, UINT RectCount,
      const D3D12_RECT *Rects
  ) {
    auto [Heap, Index] = GetRenderTargetHeap(device_, DSV);
    auto AttachmentDesc = Heap->GetRenderTarget(Index);
    if (!AttachmentDesc.Texture)
      return;
    auto CheckedFlags = Flags & DepthStencilPlanarFlags(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View));
    if (!CheckedFlags)
      return;
    if (Rects) {
      allocator_->clear_rtv_.begin(AttachmentDesc.Texture, AttachmentDesc.View, 0, CheckedFlags);
      for (unsigned i = 0; i < RectCount; i++) {
        auto rect = Rects[i];
        uint32_t rect_offset_x = std::max(rect.left, (LONG)0);
        uint32_t rect_offset_y = std::max(rect.top, (LONG)0);
        int32_t rect_width = rect.right - rect_offset_x;
        int32_t rect_height = rect.bottom - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        allocator_->clear_rtv_.clear(rect_offset_x, rect_offset_y, rect_width, rect_height, Depth, Stencil);
      }
      allocator_->clear_rtv_.end();
      return;
    }
    FlushPendingQueries(true);
    auto encoder_info = allocator_->AllocatePass<ClearEncoderData>();
    encoder_info->type = EncoderType::Clear;
    encoder_info->clear_dsv = CheckedFlags;
    encoder_info->depth_stencil = {Depth, Stencil};
    encoder_info->attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
    encoder_info->array_length = AttachmentDesc.RenderTargetArrayLength;
    encoder_info->width = AttachmentDesc.Width;
    encoder_info->height = AttachmentDesc.Height;
    encoder_info->depth_plane = 0;

    allocator_->InvalidateCurrentPass();
  };

  void STDMETHODCALLTYPE
  ClearRenderTargetView(
      D3D12_CPU_DESCRIPTOR_HANDLE RTV, const FLOAT Color[4], UINT RectCount, const D3D12_RECT *Rects
  ) {
    auto [Heap, Index] = GetRenderTargetHeap(device_, RTV);
    auto AttachmentDesc = Heap->GetRenderTarget(Index);
    if (!AttachmentDesc.Texture)
      return;
    if (Rects) {
      allocator_->clear_rtv_.begin(AttachmentDesc.Texture, AttachmentDesc.View, AttachmentDesc.DepthPlane);
      for (unsigned i = 0; i < RectCount; i++) {
        auto rect = Rects[i];
        uint32_t rect_offset_x = std::max(rect.left, (LONG)0);
        uint32_t rect_offset_y = std::max(rect.top, (LONG)0);
        int32_t rect_width = rect.right - rect_offset_x;
        int32_t rect_height = rect.bottom - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        allocator_->clear_rtv_.clear(
            rect_offset_x, rect_offset_y, rect_width, rect_height, AttachmentDesc.RenderTargetArrayLength,
            {Color[0], Color[1], Color[2], Color[3]}
        );
      }
      allocator_->clear_rtv_.end();
      return;
    }
    FlushPendingQueries(true);
    auto encoder_info = allocator_->AllocatePass<ClearEncoderData>();
    encoder_info->type = EncoderType::Clear;
    encoder_info->clear_dsv = 0;
    encoder_info->color = {Color[0], Color[1], Color[2], Color[3]};
    SanitizeRTVClearColor(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View), encoder_info->color);
    encoder_info->attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
    encoder_info->array_length = AttachmentDesc.RenderTargetArrayLength;
    encoder_info->width = AttachmentDesc.Width;
    encoder_info->height = AttachmentDesc.Height;
    encoder_info->depth_plane = AttachmentDesc.DepthPlane;

    allocator_->InvalidateCurrentPass();
  };

  void STDMETHODCALLTYPE
  ClearUnorderedAccessViewUint(
      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle, D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, ID3D12Resource *pResource,
      const UINT Values[4], UINT RectCount, const D3D12_RECT *pRects
  ) {
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, CpuHandle);
    auto &Descriptor = Heap->GetDescriptor(Index);
    auto color = std::array<uint32_t, 4>({Values[0], Values[1], Values[2], Values[3]});
    D3D12_RECT full_rect;
    switch (Descriptor.type) {
    case ShaderVisibleDescriptorType::UAVBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVBuffer.buffer);
      full_rect = {
          (LONG)Descriptor.UAVBuffer.slice.byteOffset >> 2, 0,
          (LONG)((Descriptor.UAVBuffer.slice.byteOffset + Descriptor.UAVBuffer.slice.byteLength) >> 2), 1
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexture: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexture.texture, Descriptor.UAVTexture.view);
      full_rect = {
          0, 0, (LONG)Descriptor.UAVTexture.texture->width(Descriptor.UAVTexture.view),
          (LONG)Descriptor.UAVTexture.texture->height(Descriptor.UAVTexture.view)
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexelBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexelBuffer.buffer, Descriptor.UAVTexelBuffer.view);
      full_rect = {
          (LONG)Descriptor.UAVTexelBuffer.slice.firstElement, 0,
          (LONG)(Descriptor.UAVTexelBuffer.slice.firstElement + Descriptor.UAVTexelBuffer.slice.elementCount), 1
      };
      break;
    }
    default:
      allocator_->clear_uav_.end();
      return;
    }

    const D3D12_RECT *rects = RectCount > 0 ? pRects : &full_rect;
    UINT rect_count = RectCount > 0 ? RectCount : 1;

    for (unsigned i = 0; i < rect_count; i++) {
      auto &rect = rects[i];
      auto width = rect.right - rect.left;
      auto height = rect.bottom - rect.top;
      if (width <= 0 || height <= 0)
        continue;
      allocator_->clear_uav_.clear(rect.left, rect.top, width, height);
    }

    allocator_->clear_uav_.end();
  };

  void STDMETHODCALLTYPE
  ClearUnorderedAccessViewFloat(
      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle, D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, ID3D12Resource *pResource,
      const float Values[4], UINT RectCount, const D3D12_RECT *pRects
  ) {
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, CpuHandle);
    auto &Descriptor = Heap->GetDescriptor(Index);
    auto color = std::array<float, 4>({Values[0], Values[1], Values[2], Values[3]});
    D3D12_RECT full_rect;
    switch (Descriptor.type) {
    case ShaderVisibleDescriptorType::UAVBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVBuffer.buffer);
      full_rect = {
          (LONG)Descriptor.UAVBuffer.slice.byteOffset >> 2, 0,
          (LONG)((Descriptor.UAVBuffer.slice.byteOffset + Descriptor.UAVBuffer.slice.byteLength) >> 2), 1
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexture: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexture.texture, Descriptor.UAVTexture.view);
      full_rect = {
          0, 0, (LONG)Descriptor.UAVTexture.texture->width(Descriptor.UAVTexture.view),
          (LONG)Descriptor.UAVTexture.texture->height(Descriptor.UAVTexture.view)
      };
      break;
    }
    case ShaderVisibleDescriptorType::UAVTexelBuffer: {
      allocator_->clear_uav_.begin(color, Descriptor.UAVTexelBuffer.buffer, Descriptor.UAVTexelBuffer.view);
      full_rect = {
          (LONG)Descriptor.UAVTexelBuffer.slice.firstElement, 0,
          (LONG)(Descriptor.UAVTexelBuffer.slice.firstElement + Descriptor.UAVTexelBuffer.slice.elementCount), 1
      };
      break;
    }
    default:
      allocator_->clear_uav_.end();
      return;
    }

    const D3D12_RECT *rects = RectCount > 0 ? pRects : &full_rect;
    UINT rect_count = RectCount > 0 ? RectCount : 1;

    for (unsigned i = 0; i < rect_count; i++) {
      auto &rect = rects[i];
      auto width = rect.right - rect.left;
      auto height = rect.bottom - rect.top;
      if (width <= 0 || height <= 0)
        continue;
      allocator_->clear_uav_.clear(rect.left, rect.top, width, height);
    }

    allocator_->clear_uav_.end();
  };

  /* A discarded render target or depth-stencil has undefined contents: its next render pass skips loading it
   * into tile memory (load action DontCare). Buffers have nothing to skip. */
  void STDMETHODCALLTYPE DiscardResource(ID3D12Resource *pResource, const D3D12_DISCARD_REGION *pRegion) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !pResource)
      return;
    auto res = static_cast<MTLD3D12Resource *>(pResource);
    if (!res->texture)
      return;
    auto desc = pResource->GetDesc();
    if (!(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
      return;
    /* only whole-resource discards: a partial region keeps the rest, which must still be loaded */
    if (pRegion && (pRegion->NumRects || pRegion->FirstSubresource ||
                    pRegion->NumSubresources < UINT(desc.MipLevels) * (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize)))
      return;
    /* what is recorded from here on goes into passes of its own, so that TakeDiscarded can tell it apart */
    FlushPendingQueries(true);
    allocator_->InvalidateCurrentPass();
    discarded_[res->texture.ptr()] = allocator_->ClosedPassCount();
  };

  bool
  TakeDiscarded(Texture *texture) {
    if (discarded_.empty())
      return false;
    auto it = discarded_.find(texture);
    if (it == discarded_.end())
      return false;
    /* a pass recorded since then (a clear, a copy, a dispatch) may have written the contents that this one loads */
    bool discarded = it->second == allocator_->ClosedPassCount();
    discarded_.erase(it);
    return discarded;
  }

  /* with the number of passes recorded by then */
  std::unordered_map<Texture *, size_t> discarded_;

  void STDMETHODCALLTYPE
  BeginQuery(ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT Index) {
    auto *heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
    if (!heap || Index >= heap->Count)
      return;
    if (Type == D3D12_QUERY_TYPE_OCCLUSION || Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
      if (!heap->OcclusionResults)
        return;
      if (active_stats_.active && active_stats_.vis_in_render_pass) {
        PendingStatsOp op{};
        op.heap = active_stats_.heap;
        op.dst_index = active_stats_.index;
        op.vis_slot = active_stats_.vis_slot;
        op.has_vis_samples = active_stats_.has_draw ? 1u : 0u;
        op.is_first_segment = active_stats_.is_first_segment ? 1u : 0u;
        memcpy(op.fields, active_stats_.fields, sizeof(op.fields));
        pending_stats_ops_.push_back(op);
        memset(active_stats_.fields, 0, sizeof(active_stats_.fields));
        active_stats_.is_first_segment = false;
        active_stats_.vis_in_render_pass = false;
        active_stats_.has_draw = false;
      }
      active_occlusion_ = {};
      active_occlusion_.active = true;
      active_occlusion_.heap = heap;
      active_occlusion_.index = Index;
      active_occlusion_.is_binary = (Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION);
      active_occlusion_.is_first_segment = true;
      if (allocator_->encoder_current && allocator_->encoder_current->type == EncoderType::Render) {
        auto *render = static_cast<RenderEncoderData *>(allocator_->encoder_current);
        uint32_t slot = allocator_->AllocateVisibilitySlot();
        if (slot != UINT32_MAX) {
          render->visibility_buffer = allocator_->visibility_buffer_;
          auto &cmd_vis = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
          cmd_vis.type = WMTRenderCommandSetVisibilityMode;
          cmd_vis.mode = active_occlusion_.is_binary ? WMTVisibilityResultModeBoolean : WMTVisibilityResultModeCounting;
          cmd_vis.offset = uint64_t(slot) * sizeof(uint64_t);
          active_occlusion_.in_render_pass = true;
          active_occlusion_.slot = slot;
        }
      }
      return;
    }
    if (Type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS) {
      if (!heap->PipelineStats)
        return;
      active_stats_ = {};
      active_stats_.active = true;
      active_stats_.heap = heap;
      active_stats_.index = Index;
      active_stats_.is_first_segment = true;
      if (!active_occlusion_.active && allocator_->encoder_current &&
          allocator_->encoder_current->type == EncoderType::Render) {
        auto *render = static_cast<RenderEncoderData *>(allocator_->encoder_current);
        uint32_t slot = allocator_->AllocateVisibilitySlot();
        if (slot != UINT32_MAX) {
          render->visibility_buffer = allocator_->visibility_buffer_;
          auto &cmd_vis = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
          cmd_vis.type = WMTRenderCommandSetVisibilityMode;
          cmd_vis.mode = WMTVisibilityResultModeCounting;
          cmd_vis.offset = uint64_t(slot) * sizeof(uint64_t);
          active_stats_.vis_in_render_pass = true;
          active_stats_.vis_slot = slot;
        }
      }
      return;
    }
  };

  void STDMETHODCALLTYPE
  EndQuery(ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT Index) {
    auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
    if (!heap)
      return;
    if (Type == D3D12_QUERY_TYPE_TIMESTAMP) {
      if (!heap->TimestampSamples || Index >= std::min(heap->Count, 32768u))
        return;
      if (auto *cur = allocator_->encoder_current) {
        if (cur->type == EncoderType::Render) {
          auto *render = static_cast<RenderEncoderData *>(cur);
          if (render->has_work && !render->end_timestamp_heap) {
            render->end_timestamp_heap = heap;
            render->end_timestamp_index = Index;
            FlushPendingQueries(true);
            return;
          }
        } else if (cur->type == EncoderType::Compute) {
          auto *compute = static_cast<ComputeEncoderData *>(cur);
          if (compute->has_work && !compute->end_timestamp_heap) {
            compute->end_timestamp_heap = heap;
            compute->end_timestamp_index = Index;
            FlushPendingQueries(true);
            return;
          }
        } else if (cur->type == EncoderType::Blit) {
          auto *blit = static_cast<BlitEncoderData *>(cur);
          if (blit->cmd_head.next.get() != nullptr && !blit->end_timestamp_heap) {
            blit->end_timestamp_heap = heap;
            blit->end_timestamp_index = Index;
            FlushPendingQueries(true);
            return;
          }
        }
      }
      /* fallback: a timestamp is taken at the end of a tiny blit encoder that waits for all previous work */
      FlushPendingQueries(true);
      auto data = allocator_->AllocatePass<SampleTimestampEncoderData>();
      data->type = EncoderType::SampleTimestamp;
      data->heap = heap;
      data->index = Index;
      return;
    }
    if (Type == D3D12_QUERY_TYPE_OCCLUSION || Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
      if (!heap->OcclusionResults || Index >= heap->Count)
        return;
      bool is_bin = (Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION);
      if (active_occlusion_.active && active_occlusion_.heap == heap && active_occlusion_.index == Index) {
        if (allocator_->encoder_current && allocator_->encoder_current->type == EncoderType::Render &&
            active_occlusion_.in_render_pass) {
          auto &cmd_vis = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
          cmd_vis.type = WMTRenderCommandSetVisibilityMode;
          cmd_vis.mode = WMTVisibilityResultModeDisabled;
          cmd_vis.offset = 0;
          pending_occlusion_ops_.push_back({heap, Index, active_occlusion_.slot, is_bin ? 1u : 0u,
                                            active_occlusion_.is_first_segment ? 1u : 0u,
                                            active_occlusion_.has_draw ? 1u : 0u});
        } else if (active_occlusion_.is_first_segment) {
          pending_occlusion_ops_.push_back({heap, Index, 0u, is_bin ? 1u : 0u, 1u, 0u});
        }
        active_occlusion_ = {};
      }
      return;
    }
    if (Type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS) {
      if (!heap->PipelineStats || Index >= heap->Count)
        return;
      if (active_stats_.active && active_stats_.heap == heap && active_stats_.index == Index) {
        if (allocator_->encoder_current && allocator_->encoder_current->type == EncoderType::Render &&
            active_stats_.vis_in_render_pass) {
          auto &cmd_vis = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
          cmd_vis.type = WMTRenderCommandSetVisibilityMode;
          cmd_vis.mode = WMTVisibilityResultModeDisabled;
          cmd_vis.offset = 0;
        }
        PendingStatsOp op{};
        op.heap = heap;
        op.dst_index = Index;
        op.vis_slot = active_stats_.vis_slot;
        op.has_vis_samples = (active_stats_.vis_in_render_pass && active_stats_.has_draw) ? 1u : 0u;
        op.is_first_segment = active_stats_.is_first_segment ? 1u : 0u;
        memcpy(op.fields, active_stats_.fields, sizeof(op.fields));
        pending_stats_ops_.push_back(op);
        active_stats_ = {};
      }
      return;
    }
  };

  void STDMETHODCALLTYPE
  ResolveQueryData(
      ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT StartIndex, UINT QueryCount, ID3D12Resource *pDstBuffer,
      UINT64 AlignedDstBufferOffset
  ) {
    if (!pDstBuffer || !QueryCount)
      return;
    auto *dst_res = static_cast<MTLD3D12Resource *>(pDstBuffer);
    if (!dst_res->buffer)
      return;
    auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
    if (!heap || StartIndex + QueryCount > heap->Count)
      return;
    if (Type == D3D12_QUERY_TYPE_TIMESTAMP) {
      if (!heap->TimestampSamples || StartIndex + QueryCount > std::min(heap->Count, 32768u))
        return;
      dbgstats::timestamp_resolves++;
      /* resolved by the queue once the sampling command buffer has completed (see SampleTimestamp) */
      FlushPendingQueries(true);
      auto data = allocator_->AllocatePass<ResolveTimestampsEncoderData>();
      data->type = EncoderType::ResolveTimestamps;
      data->heap = heap;
      data->start = StartIndex;
      data->count = QueryCount;
      data->dst_buffer = dst_res->buffer->current()->buffer();
      data->dst_offset = AlignedDstBufferOffset;
      {
        D3D12_HEAP_PROPERTIES hp{};
        D3D12_HEAP_FLAGS hf{};
        void *mapped = dst_res->buffer->current()->mappedMemory(0);
        if (mapped && SUCCEEDED(pDstBuffer->GetHeapProperties(&hp, &hf)) &&
            (hp.Type == D3D12_HEAP_TYPE_READBACK ||
             (hp.Type == D3D12_HEAP_TYPE_CUSTOM && hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)))
          data->cpu_dst = reinterpret_cast<uint64_t *>(static_cast<char *>(mapped) + AlignedDstBufferOffset);
      }
      return;
    }
    FlushPendingQueries(true);
    if (!PreBlit())
      return;

    if ((Type == D3D12_QUERY_TYPE_OCCLUSION || Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) && heap->OcclusionResults) {
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.src = heap->OcclusionResults;
      cmd_cp.dst = dst_res->buffer->current()->buffer();
      cmd_cp.src_offset = uint64_t(StartIndex) * sizeof(uint64_t);
      cmd_cp.dst_offset = AlignedDstBufferOffset;
      cmd_cp.copy_length = uint64_t(QueryCount) * sizeof(uint64_t);
      return;
    }

    if (Type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS && heap->PipelineStats) {
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.src = heap->PipelineStats;
      cmd_cp.dst = dst_res->buffer->current()->buffer();
      cmd_cp.src_offset = uint64_t(StartIndex) * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
      cmd_cp.dst_offset = AlignedDstBufferOffset;
      cmd_cp.copy_length = uint64_t(QueryCount) * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
      return;
    }

    size_t elem_size = sizeof(uint64_t);
    if (Type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 || Type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1 ||
        Type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2 || Type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3)
      elem_size = sizeof(D3D12_QUERY_DATA_SO_STATISTICS);

    size_t total_bytes = elem_size * QueryCount;
    auto [Mapped, Offset] = allocator_->AllocateGPUHeap(total_bytes, 16);
    memset(Mapped, 0, total_bytes);

    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
    cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd_cp.src = allocator_->gpu_heap_buffer_;
    cmd_cp.dst = dst_res->buffer->current()->buffer();
    cmd_cp.src_offset = Offset;
    cmd_cp.dst_offset = AlignedDstBufferOffset;
    cmd_cp.copy_length = total_bytes;
  };

  void STDMETHODCALLTYPE SetPredication(ID3D12Resource *pBuffer, UINT64 AlignedBufferOffset, D3D12_PREDICATION_OP Op) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::SetPredication};
      c.res0 = pBuffer;
      c.u64_0 = AlignedBufferOffset;
      c.u0 = (UINT)Op;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    if (!pBuffer) {
      predication_active_ = false;
      predication_mtl_buffer_ = {};
      predication_buffer_offset_ = 0;
      predication_gpu_addr_ = 0;
      predication_op_ = D3D12_PREDICATION_OP_EQUAL_ZERO;
      return;
    }
    auto *res = static_cast<MTLD3D12Resource *>(pBuffer);
    if (!res->buffer) {
      predication_active_ = false;
      predication_mtl_buffer_ = {};
      predication_buffer_offset_ = 0;
      predication_gpu_addr_ = 0;
      return;
    }
    predication_active_ = true;
    predication_mtl_buffer_ = res->buffer->current()->buffer();
    predication_buffer_offset_ = AlignedBufferOffset;
    predication_gpu_addr_ = res->buffer->current()->gpuAddress() + AlignedBufferOffset;
    predication_op_ = Op;
  };

  /* PIX events and markers name the Metal passes recorded inside them (encoder labels), so Metal captures and
   * Instruments show the application's pass names; a marker names the pass it lands in if that has none. */
  /* label_passes: the pass gets the shader of its first draw / dispatch, after the application's pass name when it
     has one ("RenderRTBufferEffects # C cs1234"), so Instruments shows which shader each GPU interval runs */
  void
  LabelPassWithShader(const std::string &shader) {
    auto *enc = allocator_->encoder_current;
    if (!enc->label) {
      enc->label = LabelPass(shader);
      return;
    }
    if (strstr(enc->label, " # ") || !strncmp(enc->label, "R ps", 4) || !strncmp(enc->label, "C ", 2))
      return;
    enc->label = LabelPass(std::string(enc->label) + " # " + shader);
  }

  const char *
  LabelPass(const std::string &name) {
    auto *copy = allocator_->AllocateCommandData<char>(name.size() + 1);
    memcpy(copy, name.c_str(), name.size() + 1);
    return copy;
  }

  const char *
  CopyPixName(UINT Metadata, const void *data, UINT size) {
    auto name = DecodePixEventName(Metadata, data, size);
    if (name.empty())
      return nullptr;
    auto *copy = allocator_->AllocateCommandData<char>(name.size() + 1);
    memcpy(copy, name.c_str(), name.size() + 1);
    return copy;
  }

  void STDMETHODCALLTYPE SetMarker(UINT Metadata, const void *data, UINT size) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !allocator_)
      return;
    if (allocator_->encoder_current && !allocator_->encoder_current->label)
      allocator_->encoder_current->label = CopyPixName(Metadata, data, size);
  };

  void STDMETHODCALLTYPE BeginEvent(UINT Metadata, const void *data, UINT size) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !allocator_)
      return;
    const char *name = CopyPixName(Metadata, data, size);
    pix_events_.push_back(name);
    if (name)
      allocator_->pass_label_ = name;
  };

  void STDMETHODCALLTYPE EndEvent() {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !allocator_ || pix_events_.empty())
      return;
    pix_events_.pop_back();
    const char *outer = nullptr;
    for (auto it = pix_events_.rbegin(); it != pix_events_.rend(); ++it)
      if (*it) {
        outer = *it;
        break;
      }
    allocator_->pass_label_ = outer;
  };

  std::vector<const char *> pix_events_;

  static D3D12_GPU_VIRTUAL_ADDRESS
  ArgBufferAddressVA(MTLD3D12Resource *res, UINT64 offset) {
    return res->GetGPUVirtualAddress() + offset;
  }

  /* Geometry and tessellation pipelines run as mesh pipelines: the resolver writes the draw arguments, the root
   * arguments and the vertex buffers of every command, and each command is an indirect mesh dispatch. */
  void
  ExecuteIndirectMesh(MTLD3D12CommandSignature *sig, UINT MaxCommandCount, uint64_t ArgBufferAddress,
                      uint64_t CountBufferAddress, uint32_t cp_count) {
    DrawProbe probe(this, "IndirectMesh", MaxCommandCount, 0, 0, 0);
    const bool encode_binding = sig->UpdateRootArguments || sig->UpdateIndexBuffer || sig->UpdateVertexBuffers;
    DrawCallStatus status = PreDraw(encode_binding);
    if (status == DrawCallStatus::Invalid)
      return;
    static_cast<RenderEncoderData *>(allocator_->encoder_current)->has_work = true;
    if (active_occlusion_.active && active_occlusion_.in_render_pass)
      active_occlusion_.has_draw = true;
    if (active_stats_.active && active_stats_.vis_in_render_pass)
      active_stats_.has_draw = true;

    const auto heap_va = allocator_->gpu_heap_buffer_address_;
    auto cmd = allocator_->EncodeIndirectRenderCommand(sig, pso_graphics_.ptr(), MaxCommandCount);
    cmd->max_count_buffer = CountBufferAddress;
    cmd->argument_buffer = ArgBufferAddress;
    cmd->index_buffer = index_buffer_address;
    cmd->index_buffer_format = index_type == WMTIndexTypeUInt32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    cmd->predication_buffer = predication_active_ ? predication_gpu_addr_ : 0;
    cmd->predication_op = (uint32_t)predication_op_;
    WMTSize object_size, mesh_size;
    uint64_t mesh_scratch_capacity = 0;
    if (status == DrawCallStatus::Mesh) {
      EnsureMeshScratch();
      if (!device_->mesh_scratch || !pso_graphics_->mesh_group_stride)
        return;
      {
        static std::atomic<uint32_t> n_total{0};
        uint32_t t = ++n_total;
        if (t <= 20 || (t % 2000) == 0)
          WARN("ExecuteIndirect mesh #", t, ": max ", MaxCommandCount, " stride ", pso_graphics_->mesh_group_stride,
               " maxprim ", pso_graphics_->mesh_max_primitives);
      }
      mesh_scratch_capacity = device_->mesh_scratch_size / (uint64_t(pso_graphics_->mesh_group_stride) * 4);
      cmd->mesh_arg1 = pso_graphics_->mesh_max_primitives * 3;
      cmd->mesh_arg2 = (uint32_t)std::min<uint64_t>(mesh_scratch_capacity, 0x7fffffffu);
      object_size = {pso_graphics_->mesh_threads[0], pso_graphics_->mesh_threads[1], pso_graphics_->mesh_threads[2]};
      mesh_size = {1, 1, 1};
    } else if (status == DrawCallStatus::Tessellation) {
      const uint32_t threads_per_patch = std::max<uint32_t>(pso_graphics_->tess_threads_per_patch, 1u);
      cmd->control_point_count = cp_count;
      cmd->threads_per_patch = threads_per_patch;
      object_size = {threads_per_patch, 32u / threads_per_patch, 1};
      mesh_size = {32, 1, 1};
    } else {
      std::tie(cmd->vertex_per_warp, cmd->vertex_increment_per_warp) = get_gs_vertex_count(topology_);
      object_size = {cmd->vertex_per_warp, 1, 1};
      mesh_size = {1, 1, 1};
    }

    const auto ib_args_offset =
        std::get<1>(allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS) * MaxCommandCount, 32));
    const auto draw_args_offset =
        std::get<1>(allocator_->AllocateGPUHeap(sizeof(D3D12_DISPATCH_ARGUMENTS) * MaxCommandCount, 32));
    cmd->dyn_ib_args = heap_va + ib_args_offset;
    cmd->mesh_draw_args = heap_va + draw_args_offset;

    auto set_buffer = [&](WMTRenderCommandType type, uint64_t offset, uint32_t index) {
      auto &c = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      c.type = type;
      c.buffer = allocator_->gpu_heap_buffer_;
      c.offset = offset;
      c.index = index;
    };

    uint64_t rootargs_offset = 0, vb_offset = 0;
    uint32_t vb_stride = 0;
    if (encode_binding) {
      if (!rootsig_graphics_)
        return;
      rootargs_offset = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_, MaxCommandCount);
      cmd->rootsig_qwords = heap_va + rootargs_offset;
      cmd->rootsig_qwords_stride = rootsig_graphics_->UploadQwords;
      std::tie(vb_offset, vb_stride) = PopulateVertexBufferTable(MaxCommandCount);
      cmd->vertex_buffer = heap_va + vb_offset;
      cmd->vertex_argbuf_stride = vb_stride;
      auto samplers_offset = EncodeStaticSamplers(rootsig_graphics_.ptr());
      set_buffer(WMTRenderCommandSetFragmentBuffer, samplers_offset, SM50_BINDING_INDEX_STATIC_SAMPLERS);
      set_buffer(WMTRenderCommandSetObjectBuffer, samplers_offset, SM50_BINDING_INDEX_STATIC_SAMPLERS);
      set_buffer(WMTRenderCommandSetMeshBuffer, samplers_offset, SM50_BINDING_INDEX_STATIC_SAMPLERS);
    }

    auto pass2_pso = status == DrawCallStatus::Mesh ? pso_graphics_->GetRenderPipelineVariant(topology_, pass_color_formats_)
                                                    : WMT::RenderPipelineState{};
    for (UINT i = 0; i < MaxCommandCount; i++) {
      if (encode_binding) {
        auto rootargs = rootargs_offset + i * sizeof(uint64_t) * rootsig_graphics_->UploadQwords;
        set_buffer(WMTRenderCommandSetFragmentBuffer, rootargs, SM50_BINDING_INDEX_ROOT_ARGUMENTS);
        set_buffer(WMTRenderCommandSetObjectBuffer, rootargs, SM50_BINDING_INDEX_ROOT_ARGUMENTS);
        set_buffer(WMTRenderCommandSetMeshBuffer, rootargs, SM50_BINDING_INDEX_ROOT_ARGUMENTS);
        if (vb_stride)
          set_buffer(WMTRenderCommandSetObjectBuffer, vb_offset + uint64_t(i) * vb_stride, SM50_BINDING_INDEX_VERTEX_BUFFER);
      }
      if (status == DrawCallStatus::Mesh) {
        /* two passes per command (see DispatchMesh); the resolver wrote the draw arguments of the second pass and
           the object function's arguments into the command's slot (32 bytes) */
        const uint64_t slot = ib_args_offset + uint64_t(i) * sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS);
        auto &cmd_pso1 = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
        cmd_pso1.type = WMTRenderCommandSetPSO;
        cmd_pso1.pso = pso_graphics_->pso_mesh_pass.handle;
        set_buffer(WMTRenderCommandSetObjectBuffer, slot + 16, 28);
        auto &cmd_scratch1 = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_scratch1.type = WMTRenderCommandSetObjectBuffer;
        cmd_scratch1.buffer = device_->mesh_scratch.handle;
        cmd_scratch1.offset = 0;
        cmd_scratch1.index = 29;
        auto &cmd_mesh1 = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
        cmd_mesh1.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
        cmd_mesh1.indirect_args_buffer = allocator_->gpu_heap_buffer_;
        cmd_mesh1.indirect_args_offset = draw_args_offset + i * sizeof(D3D12_DISPATCH_ARGUMENTS);
        cmd_mesh1.object_threadgroup_size = object_size;
        cmd_mesh1.mesh_threadgroup_size = mesh_size;
        auto &barrier1 = allocator_->EncodeRenderCommand<wmtcmd_render_memory_barrier>();
        barrier1.type = WMTRenderCommandMemoryBarrier;
        barrier1.scope = WMTBarrierScopeBuffers;
        barrier1.stages_before = WMTRenderStages(WMTRenderStageObject | WMTRenderStageMesh);
        barrier1.stages_after = WMTRenderStageVertex;
        auto &cmd_pso2 = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
        cmd_pso2.type = WMTRenderCommandSetPSO;
        cmd_pso2.pso = pass2_pso;
        auto &cmd_scratch2 = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_scratch2.type = WMTRenderCommandSetVertexBuffer;
        cmd_scratch2.buffer = device_->mesh_scratch.handle;
        cmd_scratch2.offset = 0;
        cmd_scratch2.index = 29;
        auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indirect>();
        cmd_draw.type = WMTRenderCommandDrawIndirect;
        cmd_draw.primitive_type = WMTPrimitiveTypeTriangle;
        cmd_draw.indirect_args_buffer = allocator_->gpu_heap_buffer_;
        cmd_draw.indirect_args_offset = slot;
        auto &barrier2 = allocator_->EncodeRenderCommand<wmtcmd_render_memory_barrier>();
        barrier2.type = WMTRenderCommandMemoryBarrier;
        barrier2.scope = WMTBarrierScopeBuffers;
        barrier2.stages_before = WMTRenderStageVertex;
        barrier2.stages_after = WMTRenderStages(WMTRenderStageObject | WMTRenderStageMesh);
        continue;
      }
      set_buffer(WMTRenderCommandSetObjectBuffer, ib_args_offset + i * sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS),
                 SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      auto &cmd_mesh = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
      cmd_mesh.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
      cmd_mesh.indirect_args_buffer = allocator_->gpu_heap_buffer_;
      cmd_mesh.indirect_args_offset = draw_args_offset + i * sizeof(D3D12_DISPATCH_ARGUMENTS);
      cmd_mesh.object_threadgroup_size = object_size;
      cmd_mesh.mesh_threadgroup_size = mesh_size;
    }
    if (encode_binding) /* the bindings are the last command's now */
      dirty_state_.set(DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature, DirtyState::VertexBuffer);
  }

  void STDMETHODCALLTYPE ExecuteIndirect(
      ID3D12CommandSignature *pCommandSignature, UINT MaxCommandCount, ID3D12Resource *pArgBuffer,
      UINT64 ArgBufferOffset, ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset
  ) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
      BundleCmd c{BundleCmd::ExecuteIndirect};
      c.cmd_sig = pCommandSignature;
      c.u0 = MaxCommandCount;
      c.res0 = pArgBuffer;
      c.u64_0 = ArgBufferOffset;
      c.res1 = pCountBuffer;
      c.u64_1 = CountBufferOffset;
      bundle_cmds_.push_back(std::move(c));
      return;
    }
    auto sig = static_cast<MTLD3D12CommandSignature *>(pCommandSignature);
    auto arg_buffer = static_cast<MTLD3D12Resource *>(pArgBuffer);
    if (!arg_buffer || !arg_buffer->buffer || !MaxCommandCount)
      return;
    auto ArgBufferAddress = arg_buffer->buffer->current()->gpuAddress() + ArgBufferOffset;
    uint64_t CountBufferAddress = 0;
    WMT::Buffer count_mtl_buf = {};
    if (auto count_buffer = static_cast<MTLD3D12Resource *>(pCountBuffer)) {
      if (!count_buffer->buffer)
        return;
      CountBufferAddress = count_buffer->buffer->current()->gpuAddress() + CountBufferOffset;
      count_mtl_buf = count_buffer->buffer->current()->buffer();
    }
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS) {
      ExecuteIndirectRays(sig, MaxCommandCount, ArgBufferAddress, CountBufferAddress);
      return;
    }
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
      if (pso_compute_ && ComputeSkipped(pso_compute_->debug_hash))
        return;
      if (!PreDispatch(sig->UpdateRootArguments))
        return;
      static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
      if (active_stats_.active) {
        PendingIndirectStatsOp op{};
        op.heap = active_stats_.heap;
        op.dst_index = active_stats_.index;
        op.cmd_type = 2u;
        op.max_count = MaxCommandCount;
        op.arg_stride = sig->ByteStride ? sig->ByteStride : 12u;
        op.tg_x = pso_compute_->threadgroup_size.width;
        op.tg_y = pso_compute_->threadgroup_size.height;
        op.tg_z = pso_compute_->threadgroup_size.depth;
        op.arg_buf = arg_buffer->buffer->current()->buffer();
        op.arg_offset = ArgBufferOffset;
        op.count_buf = count_mtl_buf;
        op.count_offset = CountBufferOffset;
        pending_indirect_stats_ops_.push_back(std::move(op));
      }

      {
        static std::atomic<uint32_t> seen_keys{0};
        static std::atomic<uint64_t> keys[64];
        uint64_t key = uint64_t(MaxCommandCount) | (uint64_t(sig->ByteStride) << 24) | (uint64_t(pCountBuffer ? 1 : 0) << 40) |
                       (uint64_t(sig->UpdateRootArguments ? 1 : 0) << 41) | (uint64_t(sig->NumArgumentDescs) << 42) |
                       (uint64_t(predication_active_ ? 1 : 0) << 50);
        bool known = false;
        for (uint32_t k = 0; k < seen_keys && k < 64; k++)
          if (keys[k].load() == key)
            known = true;
        if (!known && seen_keys < 64) {
          keys[seen_keys++] = key;
          WARN("ExecuteIndirect compute: max ", MaxCommandCount, " stride ", sig->ByteStride, " count ", pCountBuffer ? 1 : 0,
               " rootargs ", sig->UpdateRootArguments ? 1 : 0, " descs ", sig->NumArgumentDescs, " pred ",
               predication_active_ ? 1 : 0);
        }
      }
      static const bool native_cs_indirect = env::getEnvVar("DXMT_NATIVE_CS_INDIRECT") == "1";
      if (native_cs_indirect && !pCountBuffer && !predication_active_ && sig->NumArgumentDescs == 1 &&
          !sig->UpdateRootArguments && MaxCommandCount <= 256) {
        uint64_t arg_offset = 0;
        auto *arg_alloc = device_->LookupBufferByVA(ArgBufferAddressVA(arg_buffer, ArgBufferOffset), &arg_offset);
        if (arg_alloc) {
          auto stride = sig->ByteStride ? sig->ByteStride : 12u;
          for (UINT i = 0; i < MaxCommandCount; i++) {
            auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch_indirect>();
            cmd_dispatch.type = WMTComputeCommandDispatchIndirect;
            cmd_dispatch.indirect_args_buffer = arg_alloc->buffer();
            cmd_dispatch.indirect_args_offset = arg_offset + uint64_t(i) * stride;
          }
          return;
        }
      }
      auto cmd = allocator_->EncodeIndirectComputeCommand(sig, pso_compute_.ptr(), MaxCommandCount);
      cmd->max_count_buffer = CountBufferAddress;
      cmd->argument_buffer = ArgBufferAddress;
      cmd->predication_buffer = predication_active_ ? predication_gpu_addr_ : 0;
      cmd->predication_op = (uint32_t)predication_op_;

      if (sig->UpdateRootArguments) {
        cmd->rootsig_qwords = EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_, MaxCommandCount);
        cmd->rootsig_qwords += allocator_->gpu_heap_buffer_address_;
        cmd->rootsig_qwords_stride = rootsig_compute_->UploadQwords;
        cmd->static_samplers = EncodeStaticSamplers(rootsig_compute_.ptr());
        cmd->static_samplers += allocator_->gpu_heap_buffer_address_;
      }
      if (PostRTComputeDumps().load() > 0 && PostRTComputeDumps().fetch_sub(1) > 0)
        DumpRTBindings(str::format("ExecuteIndirect dispatch cs ", std::hex, pso_compute_->debug_hash, std::dec, " max ",
                                   MaxCommandCount).c_str(), true);

      return;
    }
    WMTPrimitiveType primitive_type = WMTPrimitiveTypeTriangle;
    uint32_t cp_count = 0;
    if (!(pso_graphics_ && pso_graphics_->is_mesh) && !to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    bool encode_binding = sig->UpdateRootArguments || sig->UpdateIndexBuffer || sig->UpdateVertexBuffers;
    if (pso_graphics_ && pso_graphics_->debug_id)
      debug_draw_desc_ = str::format("ExecuteIndirect max=", MaxCommandCount, " count_buf=", pCountBuffer ? 1 : 0,
                                     " type=", (unsigned)sig->CommandType, " rootargs=", sig->UpdateRootArguments);

    if (!pso_graphics_)
      return;
    if (pso_graphics_->is_geometry || pso_graphics_->is_tess || pso_graphics_->is_mesh) {
      ExecuteIndirectMesh(sig, MaxCommandCount, ArgBufferAddress, CountBufferAddress, cp_count);
      return;
    }

    DrawProbe probe(this, "Indirect", MaxCommandCount, 0, 0, 0);
    DrawCallStatus status = PreDraw(encode_binding);
    if (status == DrawCallStatus::Invalid)
      return;
    static_cast<RenderEncoderData *>(allocator_->encoder_current)->has_work = true;
    if (active_occlusion_.active && active_occlusion_.in_render_pass)
      active_occlusion_.has_draw = true;
    if (active_stats_.active) {
      if (active_stats_.vis_in_render_pass)
        active_stats_.has_draw = true;
      uint32_t s_cp = 0;
      uint32_t s_topo = TopologyToStatsKind(topology_, s_cp);
      bool is_idx = (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED);
      PendingIndirectStatsOp op{};
      op.heap = active_stats_.heap;
      op.dst_index = active_stats_.index;
      op.cmd_type = is_idx ? 1u : 0u;
      op.max_count = MaxCommandCount;
      op.arg_stride = sig->ByteStride ? sig->ByteStride : (is_idx ? 20u : 16u);
      op.topo_kind = s_topo;
      op.cp_count = s_cp;
      op.arg_buf = arg_buffer->buffer->current()->buffer();
      op.arg_offset = ArgBufferOffset;
      op.count_buf = count_mtl_buf;
      op.count_offset = CountBufferOffset;
      pending_indirect_stats_ops_.push_back(std::move(op));
    }

    /* A pipeline without indirect command buffer support can only run Metal's own indirect draws. */
    const bool native_only = pso_graphics_ && pso_graphics_->no_indirect_commands;

    /* A lone DRAW / DRAW_INDEXED argument with no count buffer and no predication has Metal's indirect layout. */
    if (!encode_binding && !pCountBuffer && !predication_active_ && sig->NumArgumentDescs == 1 &&
        (native_only ? MaxCommandCount <= 4096
                     : MaxCommandCount <= 64 && !DebugPsoFilter::get().flag(DebugPsoFilter::kNoNativeIndirect)) &&
        (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ||
         (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && index_buffer))) {
      uint64_t arg_offset = 0;
      auto *arg_alloc = device_->LookupBufferByVA(ArgBufferAddressVA(arg_buffer, ArgBufferOffset), &arg_offset);
      if (arg_alloc) {
        auto stride = sig->ByteStride ? sig->ByteStride
                                      : (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ? 16u : 20u);
        for (UINT i = 0; i < MaxCommandCount; i++) {
          if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW) {
            auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indirect>();
            cmd_draw.type = WMTRenderCommandDrawIndirect;
            cmd_draw.primitive_type = primitive_type;
            cmd_draw.indirect_args_buffer = arg_alloc->buffer();
            cmd_draw.indirect_args_offset = arg_offset + uint64_t(i) * stride;
            dbgstats::native_indirect++;
          } else {
            auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indexed_indirect>();
            cmd_draw.type = WMTRenderCommandDrawIndexedIndirect;
            cmd_draw.primitive_type = primitive_type;
            cmd_draw.index_type = index_type;
            cmd_draw.index_buffer = index_buffer;
            cmd_draw.index_buffer_offset = index_offset;
            cmd_draw.indirect_args_buffer = arg_alloc->buffer();
            cmd_draw.indirect_args_offset = arg_offset + uint64_t(i) * stride;
          }
        }
        return;
      }
    }

    if (native_only) {
      WARN_ONCE("ExecuteIndirect: draws skipped, the pipeline has no indirect command buffer support and the call needs "
                "one (max ", MaxCommandCount, ", count buffer ", pCountBuffer ? 1 : 0, ", root arguments ",
                encode_binding ? 1 : 0, ")");
      return;
    }
    auto cmd = allocator_->EncodeIndirectRenderCommand(sig, pso_graphics_.ptr(), MaxCommandCount);
    cmd->max_count_buffer = CountBufferAddress;
    cmd->argument_buffer = ArgBufferAddress;
    cmd->primitive_type = primitive_type;
    cmd->index_buffer = index_buffer_address;
    cmd->index_buffer_format = index_type == WMTIndexTypeUInt32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    cmd->predication_buffer = predication_active_ ? predication_gpu_addr_ : 0;
    cmd->predication_op = (uint32_t)predication_op_;
    if (!encode_binding)
      return;
    cmd->rootsig_qwords = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_, MaxCommandCount);
    cmd->rootsig_qwords += allocator_->gpu_heap_buffer_address_;
    cmd->rootsig_qwords_stride = rootsig_graphics_->UploadQwords;
    cmd->static_samplers = EncodeStaticSamplers(rootsig_graphics_.ptr());
    cmd->static_samplers += allocator_->gpu_heap_buffer_address_;
    auto [VBOffset, VBStride] = PopulateVertexBufferTable(MaxCommandCount);
    cmd->vertex_buffer = allocator_->gpu_heap_buffer_address_ + VBOffset;
    cmd->vertex_argbuf_stride = VBStride;
  };

  void STDMETHODCALLTYPE
  AtomicCopyBufferUINT(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources, const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges
  ) {
    CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, sizeof(uint32_t));
  }

  void STDMETHODCALLTYPE
  AtomicCopyBufferUINT64(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources, const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges
  ) {
    CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, sizeof(uint64_t));
  }

  void STDMETHODCALLTYPE
  OMSetDepthBounds(FLOAT Min, FLOAT Max) {
    /* applied per draw by PSOs with DepthBoundsTestEnable (emulated in the pixel shader) */
    depth_bounds_[0] = Min;
    depth_bounds_[1] = Max;
  }

  void STDMETHODCALLTYPE
  SetSamplePositions(UINT NumSamplesPerPixel, UINT NumPixels, D3D12_SAMPLE_POSITION *pSamplePositions) {
    /* Tier 1: one pattern for every pixel, which Metal supports per MSAA render pass (count > 1). D3D12 positions
       are 1/16 pixel offsets from the center in [-8, 7]; Metal wants [0, 15/16] with 0.5 at the center. */
    uint32_t count = (pSamplePositions && NumSamplesPerPixel > 1 && NumSamplesPerPixel <= 16) ? NumSamplesPerPixel : 0;
    if (NumPixels > 1)
      WARN_ONCE("SetSamplePositions: ", NumPixels, "-pixel patterns (tier 2) use the first pixel's pattern");
    WMTSamplePosition positions[16];
    for (uint32_t i = 0; i < count; i++) {
      positions[i].x = std::clamp(0.5f + float(pSamplePositions[i].X) / 16.0f, 0.0f, 15.0f / 16.0f);
      positions[i].y = std::clamp(0.5f + float(pSamplePositions[i].Y) / 16.0f, 0.0f, 15.0f / 16.0f);
    }
    if (count == num_sample_positions_ && !memcmp(positions, sample_positions_, sizeof(WMTSamplePosition) * count))
      return;
    num_sample_positions_ = count;
    memcpy(sample_positions_, positions, sizeof(WMTSamplePosition) * count);
    /* sample positions are render pass state in Metal: the next draw starts a new pass */
    if (allocator_->encoder_current && allocator_->encoder_current->type == EncoderType::Render)
      allocator_->InvalidateCurrentPass();
  }

  void STDMETHODCALLTYPE
  ResolveSubresourceRegion(
      ID3D12Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, ID3D12Resource *pSrcResource,
      UINT SrcSubresource, D3D12_RECT *pSrcRect, DXGI_FORMAT Format, D3D12_RESOLVE_MODE ResolveMode
  ) {
    if (ResolveMode == D3D12_RESOLVE_MODE_DECOMPRESS)
      return;
    if (!DstX && !DstY && !pSrcRect && ResolveMode == D3D12_RESOLVE_MODE_AVERAGE) {
      ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
      return;
    }
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);
    if (!pDst || !pSrc || !pDst->texture || !pSrc->texture)
      return;
    auto &src = pSrc->texture;
    auto &dst = pDst->texture;
    if (src->sampleCount() <= 1 || dst->sampleCount() != 1)
      return;
    MTL_DXGI_FORMAT_DESC format_desc;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc)))
      return;

    auto src_desc_d3d = pSrc->GetDesc();
    auto dst_desc_d3d = pDst->GetDesc();
    uint32_t SrcLevel = 0, SrcSlice = 0, SrcPlanar = 0;
    uint32_t DstLevel = 0, DstSlice = 0, DstPlanar = 0;
    DecomposeSubresource(src_desc_d3d, SrcSubresource, &SrcLevel, &SrcSlice, &SrcPlanar);
    DecomposeSubresource(dst_desc_d3d, DstSubresource, &DstLevel, &DstSlice, &DstPlanar);

    uint32_t full_w = src->width(SrcLevel);
    uint32_t full_h = src->height(SrcLevel);
    uint32_t sx = pSrcRect ? (uint32_t)std::max<LONG>(0, pSrcRect->left) : 0u;
    uint32_t sy = pSrcRect ? (uint32_t)std::max<LONG>(0, pSrcRect->top) : 0u;
    uint32_t ex = pSrcRect ? (uint32_t)std::min<LONG>((LONG)full_w, pSrcRect->right) : full_w;
    uint32_t ey = pSrcRect ? (uint32_t)std::min<LONG>((LONG)full_h, pSrcRect->bottom) : full_h;
    if (ex <= sx || ey <= sy)
      return;
    uint32_t w = std::min(ex - sx, std::max(dst->width(DstLevel), 1u) > DstX ? std::max(dst->width(DstLevel), 1u) - DstX : 0u);
    uint32_t h = std::min(ey - sy, std::max(dst->height(DstLevel), 1u) > DstY ? std::max(dst->height(DstLevel), 1u) - DstY : 0u);
    if (!w || !h)
      return;

    bool is_depth = (format_desc.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)) ||
                    src->pixelFormat() == WMTPixelFormatDepth32Float ||
                    src->pixelFormat() == WMTPixelFormatDepth16Unorm;
    TextureViewDescriptor src_vdesc{};
    src_vdesc.type = WMTTextureType2DMultisample;
    src_vdesc.format = is_depth ? src->pixelFormat() : format_desc.PixelFormat;
    src_vdesc.firstMiplevel = SrcLevel;
    src_vdesc.miplevelCount = 1;
    src_vdesc.firstArraySlice = SrcSlice;
    src_vdesc.arraySize = 1;

    TextureViewDescriptor dst_vdesc{};
    dst_vdesc.type = WMTTextureType2D;
    dst_vdesc.format = is_depth ? dst->pixelFormat() : format_desc.PixelFormat;
    dst_vdesc.firstMiplevel = DstLevel;
    dst_vdesc.miplevelCount = 1;
    dst_vdesc.firstArraySlice = DstSlice;
    dst_vdesc.arraySize = 1;

    auto src_key = src->createView(src_vdesc);
    auto dst_key = dst->createView(dst_vdesc);

    bool is_uint = !is_depth && IsIntegerFormat(format_desc.PixelFormat);
    auto pso = is_depth ? device_->pso_resolve_msaa_depth
             : is_uint  ? device_->pso_resolve_msaa_uint
                        : device_->pso_resolve_msaa_float;
    if (!pso)
      return;

    uint32_t mode = 0u;
    if (ResolveMode == D3D12_RESOLVE_MODE_MIN) mode = 1u;
    else if (ResolveMode == D3D12_RESOLVE_MODE_MAX) mode = 2u;

    FlushPendingQueries(true);
    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
    setpso.type = WMTComputeCommandSetPSO;
    setpso.pso = pso;
    setpso.threadgroup_size = {8, 8, 1};
    auto &t0 = allocator_->EncodeComputeCommand<wmtcmd_compute_settexture>();
    t0.type = WMTComputeCommandSetTexture;
    t0.texture = src->view(src_key).texture;
    t0.index = 0;
    auto &t1 = allocator_->EncodeComputeCommand<wmtcmd_compute_settexture>();
    t1.type = WMTComputeCommandSetTexture;
    t1.texture = dst->view(dst_key).texture;
    t1.index = 1;
    struct {
      uint32_t src_x, src_y, dst_x, dst_y, width, height, mode, pad;
    } params{sx, sy, DstX, DstY, w, h, mode, 0u};
    EncodeComputeBytes(params, 0);
    auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    d.type = WMTComputeCommandDispatchThreads;
    d.size = {w, h, 1};
    allocator_->InvalidateCurrentPass();
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
  }

  void STDMETHODCALLTYPE
  SetViewInstanceMask(UINT Mask) {
    if (Mask && Mask != 1)
      WARN_ONCE("SetViewInstanceMask: ignoring (", Mask, ")");
  }

  void STDMETHODCALLTYPE
  WriteBufferImmediate(
      UINT Count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams, const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes
  ) {
    /**
    FIXME: mode is deliberately ignored for now
    TODO(fence): needs guarantee of this blit pass waiting all previous commands
    */
    if (!pParams || !PreBlit())
      return;

    auto [Mapped, Offset] = allocator_->AllocateGPUHeap(Count * sizeof(uint32_t), 16);
    for (unsigned i = 0; i < Count; i++) {
      uint64_t DstOffset;
      auto Dst = device_->LookupBufferByVA(pParams[i].Dest, &DstOffset);
      if (!Dst)
        continue;

      reinterpret_cast<uint32_t *>(Mapped)[i] = pParams[i].Value;
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.src = allocator_->gpu_heap_buffer_;
      cmd_cp.dst = Dst->buffer();
      cmd_cp.src_offset = Offset + i * sizeof(uint32_t);
      cmd_cp.dst_offset = DstOffset;
      cmd_cp.copy_length = sizeof(uint32_t);
    }
  }

  /* ID3D12GraphicsCommandList3 */
  /* sessions protect nothing on Metal (see CreateProtectedResourceSession); recording continues unprotected */
  void STDMETHODCALLTYPE SetProtectedResourceSession(ID3D12ProtectedResourceSession *session) {
    protected_session_ = session;
  }
  ID3D12ProtectedResourceSession *protected_session_ = nullptr;

  /* ID3D12GraphicsCommandList4: render passes as the legacy calls they stand for. */
  void STDMETHODCALLTYPE BeginRenderPass(
      UINT NumRenderTargets, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets,
      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil, D3D12_RENDER_PASS_FLAGS Flags
  ) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8] = {};
    NumRenderTargets = std::min(NumRenderTargets, 8u);
    for (UINT i = 0; i < NumRenderTargets; i++)
      rtvs[i] = pRenderTargets[i].cpuDescriptor;
    OMSetRenderTargets(NumRenderTargets, rtvs, FALSE, pDepthStencil ? &pDepthStencil->cpuDescriptor : nullptr);
    pass_ending_rts_.assign(pRenderTargets, pRenderTargets + NumRenderTargets);
    has_pass_ending_ds_ = pDepthStencil != nullptr;
    if (pDepthStencil)
      pass_ending_ds_ = *pDepthStencil;
    for (UINT i = 0; i < NumRenderTargets; i++) {
      if (pRenderTargets[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
        ClearRenderTargetView(pRenderTargets[i].cpuDescriptor, pRenderTargets[i].BeginningAccess.Clear.ClearValue.Color, 0, nullptr);
    }
    if (pDepthStencil) {
      D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAGS(0);
      FLOAT depth = 0.0f;
      UINT8 stencil = 0;
      if (pDepthStencil->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
        flags |= D3D12_CLEAR_FLAG_DEPTH;
        depth = pDepthStencil->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth;
      }
      if (pDepthStencil->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
        flags |= D3D12_CLEAR_FLAG_STENCIL;
        stencil = pDepthStencil->StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil;
      }
      if (flags)
        ClearDepthStencilView(pDepthStencil->cpuDescriptor, flags, depth, stencil, 0, nullptr);
    }
  }

  void resolve_ending(const D3D12_RENDER_PASS_ENDING_ACCESS &access) {
    if (access.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE)
      return;
    auto &r = access.Resolve;
    for (UINT i = 0; i < r.SubresourceCount; i++)
      ResolveSubresource(r.pDstResource, r.pSubresourceParameters[i].DstSubresource, r.pSrcResource,
                         r.pSubresourceParameters[i].SrcSubresource, r.Format);
  }

  void STDMETHODCALLTYPE EndRenderPass() {
    for (auto &rt : pass_ending_rts_)
      resolve_ending(rt.EndingAccess);
    if (has_pass_ending_ds_) {
      resolve_ending(pass_ending_ds_.DepthEndingAccess);
      resolve_ending(pass_ending_ds_.StencilEndingAccess);
    }
    pass_ending_rts_.clear();
    has_pass_ending_ds_ = false;
  }

  void
  StartASPass() {
    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::AccelerationStructure) {
      allocator_->InvalidateCurrentPass();
      auto as_enc = allocator_->AllocatePass<AccelerationStructureEncoderData>();
      as_enc->type = EncoderType::AccelerationStructure;
      as_enc->cmd_head.type = WMTASCommandNop;
      as_enc->cmd_head.next.set(0);
      as_enc->cmd_tail = (wmtcmd_base *)&as_enc->cmd_head;
    }
  }

  void
  EmitSingleASPostbuildInfo(
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC &info_desc,
      const std::shared_ptr<ASRecord> &rec
  ) {
    if (!rec || !rec->mtl_as || !info_desc.DestBuffer)
      return;
    uint64_t dst_off = 0;
    auto *dst_alloc = device_->LookupBufferByVA(info_desc.DestBuffer, &dst_off);
    if (!dst_alloc)
      return;

    auto write_u64 = [&](uint64_t byte_off, uint64_t val) {
      if (!device_->pso_rt_write_u64)
        return;
      StartInternalComputePass();
      static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = device_->pso_rt_write_u64;
      setpso.threadgroup_size = {1, 1, 1};
      EncodeComputeBuffer(dst_alloc->buffer(), dst_off + byte_off, 0);
      struct { uint32_t lo, hi; } params{uint32_t(val & 0xFFFFFFFFull), uint32_t(val >> 32)};
      EncodeComputeBytes(params, 1);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatch;
      d.size = {1, 1, 1};
      allocator_->InvalidateCurrentPass();
      dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
    };

    switch (info_desc.InfoType) {
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE: {
      StartASPass();
      auto &cmd = allocator_->EncodeASCommand<wmtcmd_as_write_compacted_size>();
      cmd.type = WMTASCommandWriteCompactedSize;
      cmd.as = rec->mtl_as.handle;
      allocator_->keep_alive_.emplace_back(WMT::Object(rec->mtl_as));
      cmd.buffer = dst_alloc->buffer().handle;
      cmd.offset = dst_off;
      allocator_->InvalidateCurrentPass();
      break;
    }
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE:
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TOOLS_VISUALIZATION:
      write_u64(0, rec->size);
      break;
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION:
      write_u64(0, sizeof(DXMTSerializedASHeader));
      write_u64(8, 0);
      break;
    }
  }

  void STDMETHODCALLTYPE InitializeMetaCommand(ID3D12MetaCommand *cmd, const void *data, SIZE_T size) {}
  void STDMETHODCALLTYPE ExecuteMetaCommand(ID3D12MetaCommand *cmd, const void *data, SIZE_T size) {}
  /* table values that change for a structure being built: written by the GPU right before the build, after the
     work recorded earlier has looked up the old ones */
  void
  EncodeASTableWrites(const MTLD3D12AccelerationStructureRegistry::VATableWrites &writes) {
    if (!writes.count || !device_->pso_rt_set_va_slots)
      return;
    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
    setpso.type = WMTComputeCommandSetPSO;
    setpso.pso = device_->pso_rt_set_va_slots;
    setpso.threadgroup_size = {1, 1, 1};
    EncodeComputeBuffer(device_->GetRTRegistry().VATableBuffer(), 0, 0);
    struct {
      uint64_t key[2];
      uint64_t val[2];
      uint32_t count, pad[3];
    } params{};
    for (uint32_t i = 0; i < writes.count && i < 2; i++) {
      params.key[i] = writes.key[i];
      params.val[i] = writes.val[i];
    }
    params.count = writes.count;
    EncodeComputeBytes(params, 1);
    auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    d.type = WMTComputeCommandDispatch;
    d.size = {1, 1, 1};
    allocator_->InvalidateCurrentPass();
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
  }

  void STDMETHODCALLTYPE BuildRaytracingAccelerationStructure(
      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, UINT count,
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *infos
  ) {
    if (!desc || !device_->GetRTRegistry().IsInitialized())
      return;
    FlushPendingQueries(true);

    auto &reg = device_->GetRTRegistry();
    bool is_tlas = (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL);
    bool is_update = (desc->Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) != 0;

    std::shared_ptr<ASRecord> src_rec =
        (is_update && desc->SourceAccelerationStructureData)
            ? reg.LookupAS(desc->SourceAccelerationStructureData)
            : nullptr;
    /* A top level update may point instances at other bottom level structures (D3D12 allows it), which a Metal
       refit keeps from the build; and a refit only moves the boxes of a tree built for where the instances were.
       Top level structures are small: build them anew (live.txt rt_tlas_refit 1 for the refit). */
    bool tlas_refit = LiveConfig::get().value("rt_tlas_refit", 0.0f) != 0.0f;
    bool src_can_refit =
        (!is_tlas || tlas_refit) &&
        is_update && src_rec && src_rec->mtl_as && src_rec->allow_update && src_rec->is_tlas == is_tlas &&
        (is_tlas ? (src_rec->instance_count == desc->Inputs.NumDescs)
                 : (src_rec->built_geom_count == desc->Inputs.NumDescs));

    WMTASBuildDesc wdesc{};
    std::vector<WMTASGeometryDesc> geoms;
    std::vector<WMT::Buffer> used_bufs;
    if (!MTLD3D12AccelerationStructureRegistry::TranslateInputsToWMT(device_, desc->Inputs, wdesc, geoms, used_bufs))
      return;

    auto sizes = device_->GetMTLDevice().accelerationStructureSizes(wdesc);
    uint64_t req_as_size = std::max<uint64_t>(sizes.acceleration_structure_size, 256);
    uint64_t req_scratch = src_can_refit ? std::max<uint64_t>(sizes.refit_scratch_buffer_size, 256)
                                         : std::max<uint64_t>(sizes.build_scratch_buffer_size, 256);

    uint64_t dst_off = 0;
    auto *dst_alloc = device_->LookupBufferByVA(desc->DestAccelerationStructureData, &dst_off);
    uint64_t back_start = dst_alloc ? dst_alloc->gpuAddress() : 0;
    uint64_t back_end = dst_alloc ? (back_start + dst_alloc->length()) : 0;

    WMT::Buffer sidecar_buf{};
    MTLD3D12AccelerationStructureRegistry::VATableWrites table_writes{};
    auto dst_rec = reg.GetOrAllocateAS(
        desc->DestAccelerationStructureData, req_as_size, is_tlas,
        is_tlas ? desc->Inputs.NumDescs : 0u, back_start, back_end, &sidecar_buf, &table_writes
    );
    if (!dst_rec || !dst_rec->mtl_as)
      return;
    EncodeASTableWrites(table_writes);
    dst_rec->allow_update =
        (desc->Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) != 0 || src_can_refit;
    dst_rec->built_geom_count = desc->Inputs.NumDescs;

    if (is_tlas) {
      uint32_t inst_count = desc->Inputs.NumDescs;
      auto [inst_buf, inst_off] = allocator_->AllocateTempBuffer(std::max<uint64_t>(inst_count, 1u) * 72ull, 64);
      auto [cnt_buf, cnt_off] = allocator_->AllocateTempBuffer(16, 16);

      uint64_t src_off = 0;
      BufferAllocation *src_alloc =
          (inst_count > 0 && desc->Inputs.InstanceDescs)
              ? device_->LookupBufferByVA(desc->Inputs.InstanceDescs, &src_off)
              : nullptr;

      if (device_->pso_rt_convert_instances) {
        StartInternalComputePass();
        static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
        auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
        setpso.type = WMTComputeCommandSetPSO;
        setpso.pso = device_->pso_rt_convert_instances;
        setpso.threadgroup_size = {64, 1, 1};
        EncodeComputeBuffer(src_alloc ? src_alloc->buffer() : inst_buf, src_alloc ? src_off : 0, 0);
        EncodeComputeBuffer(reg.VATableBuffer(), 0, 1);
        EncodeComputeBuffer(inst_buf, inst_off, 2);
        EncodeComputeBuffer(sidecar_buf ? sidecar_buf : inst_buf, 0, 3);
        if (sidecar_buf)
          allocator_->keep_alive_.emplace_back(WMT::Object(sidecar_buf));
        EncodeComputeBuffer(cnt_buf, cnt_off, 4);
        struct {
          uint32_t max_instances;
          uint32_t is_array_of_ptrs;
          uint32_t has_sidecar;
          uint32_t pad;
        } params{
            src_alloc ? inst_count : 0u,
            desc->Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS ? 1u : 0u,
            sidecar_buf ? 1u : 0u,
            0u,
        };
        EncodeComputeBytes(params, 5);
        auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
        d.type = WMTComputeCommandDispatchThreads;
        d.size = {std::max(inst_count, 1u), 1, 1};
        allocator_->InvalidateCurrentPass();
        dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
      }

      wdesc.instance_descriptor_buffer = inst_buf.handle;
      wdesc.instance_descriptor_offset = inst_off;
      wdesc.instance_count_buffer = cnt_buf.handle;
      wdesc.instance_count_offset = cnt_off;
    }

    WMT::Buffer scratch_buf{};
    uint64_t scratch_off = 0;
    if (desc->ScratchAccelerationStructureData) {
      auto *sc_alloc = device_->LookupBufferByVA(desc->ScratchAccelerationStructureData, &scratch_off);
      if (sc_alloc && (scratch_off + req_scratch <= sc_alloc->length())) {
        scratch_buf = sc_alloc->buffer();
      }
    }
    if (!scratch_buf) {
      std::tie(scratch_buf, scratch_off) = allocator_->AllocateTempBuffer(req_scratch, 256);
    }

    auto *desc_heap = allocator_->AllocateCommandData<WMTASBuildDesc>(1);
    *desc_heap = wdesc;
    if (!geoms.empty()) {
      auto *geom_heap = allocator_->AllocateCommandData<WMTASGeometryDesc>(geoms.size());
      memcpy(geom_heap, geoms.data(), sizeof(WMTASGeometryDesc) * geoms.size());
      desc_heap->geometries.set(geom_heap);
    }

    StartASPass();
    if (src_can_refit) {
      auto &cmd = allocator_->EncodeASCommand<wmtcmd_as_refit>();
      cmd.type = WMTASCommandRefit;
      cmd.src_as = src_rec->mtl_as.handle;
      allocator_->keep_alive_.emplace_back(WMT::Object(src_rec->mtl_as));
      cmd.dst_as = dst_rec->mtl_as.handle;
      allocator_->keep_alive_.emplace_back(WMT::Object(dst_rec->mtl_as));
      cmd.desc.set(desc_heap);
      cmd.scratch_buffer = scratch_buf.handle;
      cmd.scratch_offset = scratch_off;
      cmd.refit_options = 3; // VertexData | PerPrimitiveData
    } else {
      auto &cmd = allocator_->EncodeASCommand<wmtcmd_as_build>();
      cmd.type = WMTASCommandBuild;
      cmd.as = dst_rec->mtl_as.handle;
      allocator_->keep_alive_.emplace_back(WMT::Object(dst_rec->mtl_as));
      cmd.desc.set(desc_heap);
      cmd.scratch_buffer = scratch_buf.handle;
      cmd.scratch_offset = scratch_off;
    }
    allocator_->InvalidateCurrentPass();

    if (infos && count) {
      for (UINT i = 0; i < count; i++) {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC d = infos[i];
        EmitSingleASPostbuildInfo(d, dst_rec);
      }
    }
  }
  void STDMETHODCALLTYPE EmitRaytracingAccelerationStructurePostbuildInfo(
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *desc, UINT count,
      const D3D12_GPU_VIRTUAL_ADDRESS *src
  ) {
    if (!desc || !src || !count || !device_->GetRTRegistry().IsInitialized())
      return;
    FlushPendingQueries(true);
    auto &reg = device_->GetRTRegistry();
    uint64_t stride = 8;
    switch (desc->InfoType) {
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION:
      stride = sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION_DESC);
      break;
    default:
      stride = 8;
      break;
    }
    for (UINT i = 0; i < count; i++) {
      auto rec = reg.LookupAS(src[i]);
      if (!rec)
        continue;
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC single = *desc;
      single.DestBuffer += uint64_t(i) * stride;
      EmitSingleASPostbuildInfo(single, rec);
    }
  }
  void STDMETHODCALLTYPE CopyRaytracingAccelerationStructure(
      D3D12_GPU_VIRTUAL_ADDRESS dst, D3D12_GPU_VIRTUAL_ADDRESS src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode
  ) {
    if (!device_->GetRTRegistry().IsInitialized())
      return;
    FlushPendingQueries(true);
    auto &reg = device_->GetRTRegistry();
    std::shared_ptr<ASRecord> src_rec =
        (mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE)
            ? reg.LookupSerializedSnapshot(src)
            : reg.LookupAS(src);
    if (!src_rec || !src_rec->mtl_as)
      return;

    if (mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE) {
      uint64_t dst_off = 0;
      auto *dst_alloc = device_->LookupBufferByVA(dst, &dst_off);
      if (!dst_alloc || !device_->pso_rt_write_header)
        return;
      uint64_t serial_id = reg.RegisterSerializedSnapshot(src, dst, src_rec);
      DXMTSerializedASHeader hdr{};
      auto uuid = reg.DriverUUID();
      hdr.identifier.DriverOpaqueGUID = uuid;
      hdr.identifier.DriverOpaqueVersioningData[0] = uuid.Data1;
      hdr.serialized_size = sizeof(DXMTSerializedASHeader);
      hdr.deserialized_size = src_rec->size;
      hdr.num_blas_ptrs = 0;
      hdr.magic_serial_id = serial_id;

      StartInternalComputePass();
      static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = device_->pso_rt_write_header;
      setpso.threadgroup_size = {1, 1, 1};
      EncodeComputeBuffer(dst_alloc->buffer(), dst_off, 0);
      EncodeComputeBytes(hdr, 1);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatch;
      d.size = {1, 1, 1};
      allocator_->InvalidateCurrentPass();
      dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
      return;
    }

    uint64_t dst_off = 0;
    auto *dst_alloc = device_->LookupBufferByVA(dst, &dst_off);
    uint64_t back_start = dst_alloc ? dst_alloc->gpuAddress() : 0;
    uint64_t back_end = dst_alloc ? (back_start + dst_alloc->length()) : 0;

    WMT::Buffer dst_sidecar{};
    MTLD3D12AccelerationStructureRegistry::VATableWrites table_writes{};
    auto dst_rec = reg.GetOrAllocateAS(
        dst, src_rec->size, src_rec->is_tlas, src_rec->instance_count, back_start, back_end, &dst_sidecar,
        &table_writes
    );
    if (!dst_rec || !dst_rec->mtl_as)
      return;
    EncodeASTableWrites(table_writes);
    dst_rec->allow_update = src_rec->allow_update;
    dst_rec->built_geom_count = src_rec->built_geom_count;

    if (src_rec->is_tlas && src_rec->sidecar && dst_sidecar && src_rec->instance_count) {
      allocator_->InvalidateCurrentPass();
      auto blit = allocator_->AllocatePass<BlitEncoderData>();
      blit->type = EncoderType::Blit;
      blit->cmd_head.type = WMTBlitCommandNop;
      blit->cmd_head.next.set(0);
      blit->cmd_tail = (wmtcmd_base *)&blit->cmd_head;
      auto &cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cp.src = src_rec->sidecar.handle;
      allocator_->keep_alive_.emplace_back(WMT::Object(src_rec->sidecar));
      cp.src_offset = 0;
      cp.dst = dst_sidecar.handle;
      allocator_->keep_alive_.emplace_back(WMT::Object(dst_sidecar));
      cp.dst_offset = 0;
      cp.copy_length = uint64_t(src_rec->instance_count) * sizeof(uint32_t);
      allocator_->InvalidateCurrentPass();
    }

    StartASPass();
    auto &cmd = allocator_->EncodeASCommand<wmtcmd_as_copy>();
    cmd.type = (mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT)
                   ? WMTASCommandCopyAndCompact
                   : WMTASCommandCopy;
    cmd.src_as = src_rec->mtl_as.handle;
    allocator_->keep_alive_.emplace_back(WMT::Object(src_rec->mtl_as));
    cmd.dst_as = dst_rec->mtl_as.handle;
    allocator_->keep_alive_.emplace_back(WMT::Object(dst_rec->mtl_as));
    allocator_->InvalidateCurrentPass();
  }
  /* ExecuteIndirect(DISPATCH_RAYS): the signature's kernel turns each D3D12_DISPATCH_RAYS_DESC (and the root
   * argument changes before it) into RTDispatchArgs plus a threadgroup count, then every command is an indirect
   * dispatch of the state object's ray generation kernel; commands past the count dispatch zero threadgroups. */
  void
  ExecuteIndirectRays(MTLD3D12CommandSignature *sig, UINT MaxCommandCount, uint64_t ArgBufferAddress,
                      uint64_t CountBufferAddress) {
    if (!rt_state_ || !rt_state_->pso || !sig->compute_resolver || RTSkip(true))
      return;
    constexpr uint32_t kGroupX = 8, kGroupY = 8;
    FlushPendingQueries(true);

    uint64_t rootargs_offset = 0, samplers_offset = 0;
    uint32_t rootargs_stride = 0;
    if (rootsig_compute_) {
      rootargs_offset = EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_, MaxCommandCount);
      rootargs_stride = rootsig_compute_->UploadQwords;
      samplers_offset = EncodeStaticSamplers(rootsig_compute_.ptr());
    } else if (sig->UpdateRootArguments) {
      return;
    }
    auto [args_mapped, args_offset] = allocator_->AllocateGPUHeap(sizeof(RTDispatchArgs) * MaxCommandCount, 16);
    auto [tg_mapped, tg_offset] = allocator_->AllocateGPUHeap(sizeof(uint32_t) * 3 * MaxCommandCount, 16);
    (void)args_mapped;
    (void)tg_mapped;
    auto heap_va = allocator_->gpu_heap_buffer_address_;

    struct {
      uint64_t max_count;
      uint64_t max_count_buffer;
      uint64_t argument_buffer;
      uint64_t rootsig_qwords;
      uint32_t rootsig_qwords_stride;
      uint32_t predication_op;
      uint64_t predication_buffer;
      uint64_t out_args;
      uint64_t out_threadgroups;
      uint32_t group_x, group_y;
    } params{
        MaxCommandCount,
        CountBufferAddress,
        ArgBufferAddress,
        rootsig_compute_ ? heap_va + rootargs_offset : 0,
        rootargs_stride,
        (uint32_t)predication_op_,
        predication_active_ ? predication_gpu_addr_ : 0,
        heap_va + args_offset,
        heap_va + tg_offset,
        kGroupX,
        kGroupY,
    };

    /* resolve in its own pass so the ray dispatches below read finished arguments */
    allocator_->InvalidateCurrentPass();
    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    {
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = sig->compute_resolver;
      setpso.threadgroup_size = {64, 1, 1};
      EncodeComputeBytes(params, 0);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatch;
      d.size = {(MaxCommandCount + 63) / 64, 1, 1};
    }
    allocator_->InvalidateCurrentPass();
    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->label = "DXR ExecuteIndirect";

    auto &cmd_setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
    cmd_setpso.type = WMTComputeCommandSetPSO;
    cmd_setpso.pso = rt_state_->pso;
    cmd_setpso.threadgroup_size = {kGroupX, kGroupY, 1};
    if (rootsig_compute_)
      EncodeComputeBuffer(allocator_->gpu_heap_buffer_, samplers_offset, SM50_BINDING_INDEX_STATIC_SAMPLERS);
    if (device_->GetRTRegistry().IsInitialized())
      EncodeComputeBuffer(device_->GetRTRegistry().VATableBuffer(), 0, SM50_BINDING_INDEX_RT_VA_TABLE);
    auto [vft_mapped, vft_offset] = allocator_->AllocateGPUHeap(sizeof(RTFunctionTables), 16);
    *reinterpret_cast<RTFunctionTables *>(vft_mapped) = {rt_state_->vft_resource_id, rt_state_->isect_table_resource_id,
                                                         rt_state_->rt_flags, {}};
    EncodeComputeBuffer(allocator_->gpu_heap_buffer_, vft_offset, kRTDispatchVFTSlot);
    auto &cmd_use = allocator_->EncodeComputeCommand<wmtcmd_compute_useresource>();
    cmd_use.type = WMTComputeCommandUseResource;
    cmd_use.resource = rt_state_->vft;
    cmd_use.usage = WMTResourceUsageRead;
    if (rt_state_->isect_table) {
      auto &cmd_use_ift = allocator_->EncodeComputeCommand<wmtcmd_compute_useresource>();
      cmd_use_ift.type = WMTComputeCommandUseResource;
      cmd_use_ift.resource = rt_state_->isect_table;
      cmd_use_ift.usage = WMTResourceUsageRead;
    }

    for (UINT i = 0; i < MaxCommandCount; i++) {
      if (rootsig_compute_)
        EncodeComputeBuffer(allocator_->gpu_heap_buffer_,
                            rootargs_offset + uint64_t(i) * rootargs_stride * sizeof(uint64_t),
                            SM50_BINDING_INDEX_ROOT_ARGUMENTS);
      EncodeComputeBuffer(allocator_->gpu_heap_buffer_, args_offset + uint64_t(i) * sizeof(RTDispatchArgs),
                          kRTDispatchArgsSlot);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch_indirect>();
      d.type = WMTComputeCommandDispatchIndirect;
      d.indirect_args_buffer = allocator_->gpu_heap_buffer_;
      d.indirect_args_offset = tg_offset + uint64_t(i) * 3 * sizeof(uint32_t);
    }
    allocator_->InvalidateCurrentPass();

    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments,
                     DirtyState::ComputeRootSignature);
    DumpRTBindings(str::format("ExecuteIndirect rays, raygens ", rt_state_ ? rt_state_->debug_raygens : std::string()).c_str());
  }


  /* debugging: DXMT_RT_DUMP=<n> writes every 2D texture of the global root signature's descriptor tables (as they
   * are after the n-th DispatchRays, i.e. inputs and results) to C:\highball\rtdump\ as raw files named after their
   * register (t3s20 = SRV t3 space20, u0s20 = UAV u0 space20) */
  static uint32_t
  DumpBytesPerPixel(WMTPixelFormat f) {
    switch (ORIGINAL_FORMAT(f)) {
    case WMTPixelFormatR8Unorm: case WMTPixelFormatR8Uint: case WMTPixelFormatR8Snorm: case WMTPixelFormatA8Unorm: return 1;
    case WMTPixelFormatRG8Unorm: case WMTPixelFormatRG8Uint: case WMTPixelFormatR16Float: case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Uint: case WMTPixelFormatR16Sint: return 2;
    case WMTPixelFormatRGBA8Unorm: case WMTPixelFormatRGBA8Unorm_sRGB: case WMTPixelFormatBGRA8Unorm: case WMTPixelFormatBGRA8Unorm_sRGB:
    case WMTPixelFormatRGB10A2Unorm: case WMTPixelFormatRGB10A2Uint: case WMTPixelFormatRG11B10Float: case WMTPixelFormatRGB9E5Float:
    case WMTPixelFormatR32Float: case WMTPixelFormatR32Uint: case WMTPixelFormatR32Sint: case WMTPixelFormatRG16Float:
    case WMTPixelFormatRG16Unorm: case WMTPixelFormatRG16Uint: case WMTPixelFormatRGBA8Uint: case WMTPixelFormatRGBA8Snorm:
    case WMTPixelFormatDepth32Float: case WMTPixelFormatDepth32Float_Stencil8: return 4;
    case WMTPixelFormatRGBA16Float: case WMTPixelFormatRGBA16Unorm: case WMTPixelFormatRGBA16Uint: case WMTPixelFormatRG32Float:
    case WMTPixelFormatRG32Uint: return 8;
    case WMTPixelFormatRGBA32Float: case WMTPixelFormatRGBA32Uint: return 16;
    default: return 0;
    }
  }

  /* compute dispatches after a dumped ExecuteIndirect ray pass are dumped too (they filter and compose its output) */
  static std::atomic<int> &PostRTComputeDumps() {
    static std::atomic<int> n{0};
    return n;
  }

  /* debugging, raster passes: after C:\highball\dump-draw.now appears, the next draws (up to "limit", default 12000,
   * or for "ms" milliseconds, default 1500) are recorded to C:\highball\drawdump\: for every draw the value of each
   * bound render target and of the depth buffer at a few probe points (normalised u v, a 5x4 grid unless the file
   * lists "probe u v" lines) just before and just after it, its VS/PS hashes (vkd3d-proton dump names), the targets
   * and the textures of its descriptor tables. "full <ps hash>" lines also dump the whole targets and the table
   * textures after the first 4 draws of each such pixel shader. Every draw then starts a render pass of its own, so
   * the recorded frame is slow. */
  struct DrawDumpState {
    std::mutex mu;
    std::atomic<int> state{0}; /* 0 idle, 1 recording, 2 closed (writing) */
    std::atomic<uint32_t> seq{0}, slot{0};
    std::atomic<uint64_t> last_poll{0};
    uint64_t start_tick = 0;
    uint32_t limit = 12000, ms = 1500, max_slots = 0;
    std::vector<std::pair<float, float>> probes;
    std::vector<uint64_t> full_ps;
    std::vector<uint32_t> full_count, full_max;
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> bindless; /* space, indices to dump from its unbounded table */
    WMT::Reference<WMT::Buffer> buf;
    void *cpu = nullptr;
    std::vector<std::string> lines;
    std::atomic<uint32_t> rec{0};
    std::atomic<uint64_t> full_bytes{0}; /* bytes of "full" dumps in this recording */
  };
  static DrawDumpState &
  DrawDump() {
    static DrawDumpState s;
    return s;
  }
  static constexpr uint32_t kDrawDumpAttachments = 9; /* 8 colour targets and the depth buffer */

  static const char *
  DrawDumpTrigger() {
    /* DXMT_DRAWDUMP_TRIGGER renames the trigger file, so a test program does not race a running game for it */
    static std::string t = [] {
      auto e = env::getEnvVar("DXMT_DRAWDUMP_TRIGGER");
      return e.empty() ? std::string("C:\\highball\\dump-draw.now") : e;
    }();
    return t.c_str();
  }

  bool
  DrawDumpRecording() {
    auto &dd = DrawDump();
    int st = dd.state.load(std::memory_order_acquire);
    if (st == 0) {
      uint64_t now = GetTickCount64(), last = dd.last_poll.load(std::memory_order_relaxed);
      if (now - last < 250 || !dd.last_poll.compare_exchange_strong(last, now))
        return false;
      if (GetFileAttributesA(DrawDumpTrigger()) == INVALID_FILE_ATTRIBUTES)
        return false;
      std::lock_guard<std::mutex> lock(dd.mu);
      if (dd.state.load() != 0)
        return dd.state.load() == 1;
      dd.probes.clear();
      dd.full_ps.clear();
      dd.full_max.clear();
      dd.bindless.clear();
      dd.lines.clear();
      dd.limit = 12000;
      dd.ms = 1500;
      if (FILE *f = fopen(DrawDumpTrigger(), "r")) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
          float u, v;
          unsigned n;
          char hex[64];
          if (sscanf(line, "probe %f %f", &u, &v) == 2)
            dd.probes.push_back({u, v});
          else if (sscanf(line, "limit %u", &n) == 1)
            dd.limit = n;
          else if (sscanf(line, "ms %u", &n) == 1)
            dd.ms = n;
          else if (sscanf(line, "full %63s %u", hex, &n) >= 1) {
            /* "full <ps hash> [n]": the first n (default 2) draws of that pixel shader */
            if (sscanf(line, "full %63s %u", hex, &n) < 2)
              n = 2;
            dd.full_ps.push_back(strtoull(hex, nullptr, 16));
            dd.full_max.push_back(n);
          }
          else if (!strncmp(line, "bindless ", 9)) {
            /* "bindless <space> <index>...": entries of that space's unbounded table dumped with a "full" draw */
            char *q = line + 9, *e;
            uint32_t space = strtoul(q, &e, 10);
            std::vector<uint32_t> ids;
            for (q = e;; q = e) {
              unsigned long v = strtoul(q, &e, 10);
              if (e == q)
                break;
              ids.push_back(uint32_t(v));
            }
            dd.bindless.push_back({space, ids});
          }
        }
        fclose(f);
      }
      DeleteFileA(DrawDumpTrigger());
      if (dd.probes.empty()) {
        const float us[] = {0.08f, 0.29f, 0.5f, 0.71f, 0.92f}, vs[] = {0.2f, 0.5f, 0.65f, 0.85f};
        for (float v : vs)
          for (float u : us)
            dd.probes.push_back({u, v});
      }
      dd.full_count.assign(dd.full_ps.size(), 0);
      dd.max_slots = dd.limit * 2 + 64;
      WMTBufferInfo bi{};
      bi.length = uint64_t(dd.max_slots) * kDrawDumpAttachments * dd.probes.size() * 16;
      bi.options = WMTResourceStorageModeShared;
      dd.buf = device_->GetMTLDevice().newBuffer(bi);
      dd.cpu = bi.memory.get();
      if (!dd.cpu)
        return false;
      memset(dd.cpu, 0xcd, bi.length);
      dd.seq.store(0);
      dd.slot.store(0);
      dd.full_bytes.store(0);
      dd.start_tick = now;
      dd.state.store(1, std::memory_order_release);
      WARN("dump-draw: recording up to ", dd.limit, " draws / ", dd.ms, " ms, ", dd.probes.size(), " probes");
      return true;
    }
    if (st != 1)
      return false;
    if (dd.seq.load() >= dd.limit || GetTickCount64() - dd.start_tick > dd.ms) {
      int one = 1;
      if (dd.state.compare_exchange_strong(one, 2)) {
        std::thread([]() {
          auto &dd = DrawDump();
          Sleep(5000); /* the recorded command lists have long been submitted and completed */
          CreateDirectoryA("C:\\highball\\drawdump", nullptr);
          uint32_t used = std::min(dd.slot.load(), dd.max_slots);
          if (FILE *f = fopen("C:\\highball\\drawdump\\probes.bin", "wb")) {
            fwrite(dd.cpu, 1, size_t(used) * kDrawDumpAttachments * dd.probes.size() * 16, f);
            fclose(f);
          }
          std::lock_guard<std::mutex> lock(dd.mu);
          if (FILE *f = fopen("C:\\highball\\drawdump\\draws.txt", "w")) {
            fprintf(f, "probes %zu attachments %u slotbytes 16\n", dd.probes.size(), kDrawDumpAttachments);
            for (auto &p : dd.probes)
              fprintf(f, "probe %g %g\n", p.first, p.second);
            for (auto &l : dd.lines)
              fputs(l.c_str(), f);
            fclose(f);
          }
          WARN("dump-draw: wrote ", dd.lines.size(), " draws to C:\\highball\\drawdump");
          dd.buf = {};
          dd.cpu = nullptr;
          dd.state.store(0);
        }).detach();
      }
      return false;
    }
    return true;
  }

  struct DrawDumpTarget {
    Texture *tex;
    TextureViewKey view;
    uint32_t w, h, level, slice, plane, bpp;
    uint16_t options;
  };

  /* the bound colour targets (index 0..7) and the depth buffer (8) that a blit can read */
  std::vector<std::pair<uint32_t, DrawDumpTarget>>
  DrawDumpTargets() {
    std::vector<std::pair<uint32_t, DrawDumpTarget>> r;
    auto add = [&](uint32_t index, D3D12_CPU_DESCRIPTOR_HANDLE h) {
      if (!h.ptr)
        return;
      auto [Heap, Index] = GetRenderTargetHeap(device_, h);
      auto a = Heap->GetRenderTarget(Index);
      if (!a.Texture || !a.Texture->current() || a.Texture->sampleCount() > 1)
        return;
      uint32_t bpp = DumpBytesPerPixel(a.Texture->pixelFormat());
      if (!bpp)
        return;
      DrawDumpTarget t{a.Texture, a.View, a.Texture->width(a.View), a.Texture->height(a.View), uint32_t(a.View.mip_start),
                       uint32_t(a.View.array_start), a.DepthPlane, bpp,
                       uint16_t(ORIGINAL_FORMAT(a.Texture->pixelFormat()) == WMTPixelFormatDepth32Float_Stencil8
                                    ? WMTBlitOptionDepthFromDepthStencil : 0)};
      if (a.Texture->textureType() == WMTTextureType3D)
        t.slice = 0;
      r.push_back({index, t});
    };
    for (unsigned i = 0; i < num_rtvs && i < 8; i++)
      add(i, rtvs[i]);
    add(8, dsv);
    return r;
  }

  /* copies every probe point of every bound target into the next slot of the dump buffer; ~0u when full */
  uint32_t
  DrawDumpSnapshot(const std::vector<std::pair<uint32_t, DrawDumpTarget>> &targets) {
    auto &dd = DrawDump();
    uint32_t slot = dd.slot.fetch_add(1);
    if (slot >= dd.max_slots || !dd.buf)
      return ~0u;
    if (targets.empty() || !PreBlit())
      return slot;
    uint32_t np = dd.probes.size();
    for (auto &[ai, t] : targets) {
      for (uint32_t p = 0; p < np; p++) {
        uint32_t x = std::min(t.w - 1, uint32_t(dd.probes[p].first * t.w));
        uint32_t y = std::min(t.h - 1, uint32_t(dd.probes[p].second * t.h));
        auto &cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
        cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
        cp.src = t.tex->current()->texture();
        cp.slice = t.slice;
        cp.level = t.level;
        cp.options = t.options;
        cp.origin = {x, y, t.plane};
        cp.size = {1, 1, 1};
        cp.dst = dd.buf;
        cp.offset = ((uint64_t(slot) * kDrawDumpAttachments + ai) * np + p) * 16;
        cp.bytes_per_row = t.bpp;
        cp.bytes_per_image = 0;
      }
    }
    allocator_->InvalidateCurrentPass();
    return slot;
  }

  /* the textures of the graphics descriptor tables, as "t3s0=<texture>:<w>x<h>:f<format>" (bindless tables left out) */
  std::string
  DrawDumpTables(std::vector<std::pair<std::string, Texture *>> *collect = nullptr) {
    std::string r;
    if (!rootsig_graphics_ || !dbg_resource_heap_ || !cbv_srv_uav_heap_addr_)
      return r;
    auto &params = rootsig_graphics_->DebugParams;
    for (uint32_t pi = 0; pi < params.size() && pi < rootsig_graphics_->ParameterSlots; pi++) {
      if (params[pi].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        continue;
      uint64_t base = rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[pi]];
      if (base < cbv_srv_uav_heap_addr_)
        continue;
      uint32_t idx0 = uint32_t((base - cbv_srv_uav_heap_addr_) / 32), running = 0;
      for (auto &rg : params[pi].ranges) {
        uint32_t off = rg.offset == ~0u ? running : rg.offset;
        running = off + (rg.count == ~0u ? 0u : rg.count);
        if (rg.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV && rg.type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
          continue;
        std::vector<uint32_t> ks;
        if (rg.count == ~0u) {
          if (!collect)
            continue;
          for (auto &[space, ids] : DrawDump().bindless)
            if (space == rg.space)
              ks.insert(ks.end(), ids.begin(), ids.end());
        } else {
          for (uint32_t k = 0; k < std::min(rg.count, 32u); k++)
            ks.push_back(k);
        }
        for (uint32_t k : ks) {
          if (idx0 + off + k >= dbg_resource_heap_->GetDesc().NumDescriptors)
            continue;
          auto &d = dbg_resource_heap_->GetDescriptor(idx0 + off + k);
          Texture *t = d.type == ShaderVisibleDescriptorType::SRVTexture   ? d.SRVTexture.texture
                       : d.type == ShaderVisibleDescriptorType::UAVTexture ? d.UAVTexture.texture
                                                                            : nullptr;
          if (!t)
            continue;
          std::string name = str::format(rg.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : "u", rg.base_register + k, "s",
                                         rg.space);
          auto vk = d.type == ShaderVisibleDescriptorType::SRVTexture ? d.SRVTexture.view : d.UAVTexture.view;
          r += str::format(" ", name, "=", (void *)t, ":", t->width(), "x", t->height(), ":f", uint32_t(t->pixelFormat()),
                           ":ty", uint32_t(t->textureType()));
          if (collect)
            r += str::format(":vf", uint32_t(t->pixelFormat(vk)) & 0xfff, ":swz", (uint32_t(t->pixelFormat(vk)) >> 12) & 0xfff,
                             ":vty", uint32_t(t->textureType(vk)), ":mips", uint32_t(vk.mip_start), "-", uint32_t(vk.mip_end), "/",
                             t->miplevelCount(), ":sl", uint32_t(vk.array_start), "-", uint32_t(vk.array_end), ":heap",
                             idx0 + off + k);
          if (collect)
            collect->push_back({name, t});
        }
      }
    }
    return r;
  }

  static uint32_t
  DumpBlockBytes(WMTPixelFormat f) {
    switch (ORIGINAL_FORMAT(f)) {
    case WMTPixelFormatBC1_RGBA: case WMTPixelFormatBC1_RGBA_sRGB: case WMTPixelFormatBC4_RUnorm: case WMTPixelFormatBC4_RSnorm:
      return 8;
    case WMTPixelFormatBC2_RGBA: case WMTPixelFormatBC2_RGBA_sRGB: case WMTPixelFormatBC3_RGBA: case WMTPixelFormatBC3_RGBA_sRGB:
    case WMTPixelFormatBC5_RGUnorm: case WMTPixelFormatBC5_RGSnorm: case WMTPixelFormatBC6H_RGBFloat: case WMTPixelFormatBC6H_RGBUfloat:
    case WMTPixelFormatBC7_RGBAUnorm: case WMTPixelFormatBC7_RGBAUnorm_sRGB:
      return 16;
    default:
      return 0;
    }
  }

  /* everything a "full" draw reads, written to drawdump\s<seq>_*: the targets after it, every texture of its tables
     (and of the listed bindless entries) of any type -- every slice / cube face / 3D slice of one mip, block
     compressed ones as raw blocks --, its root and table constant buffers (bytes as recorded) and root constants,
     and s<seq>_info.txt describing them */
  void
  DrawDumpFull(uint32_t seq, const std::vector<std::pair<uint32_t, DrawDumpTarget>> &targets) {
    std::vector<std::pair<std::string, Texture *>> tex;
    std::string info = DrawDumpTables(&tex);
    struct Item {
      std::string name;
      WMT::Texture src;
      uint32_t w, h, d, slices, unit, block, fmt, level, slice0;
      uint16_t options;
      uint64_t bytes = 0;
      WMT::Reference<WMT::Buffer> buf;
      void *cpu = nullptr;
    };
    auto items = std::make_shared<std::vector<Item>>();
    auto blobs = std::make_shared<std::vector<std::pair<std::string, std::vector<uint8_t>>>>();
    for (auto &[ai, t] : targets)
      items->push_back({ai == 8 ? std::string("ds") : str::format("rt", ai), t.tex->current()->texture(), t.w, t.h, 1, 1,
                        t.bpp, 0, uint32_t(t.tex->pixelFormat()), t.level, t.slice, t.options});
    std::unordered_set<Texture *> seen;
    for (auto &[name, t] : tex) {
      if (!t->current() || t->sampleCount() > 1 || !seen.insert(t).second)
        continue;
      uint32_t unit = DumpBytesPerPixel(t->pixelFormat()), block = 0;
      if (!unit) {
        unit = DumpBlockBytes(t->pixelFormat());
        block = 4;
      }
      if (!unit) {
        info += str::format("\nskip ", name, " fmt ", uint32_t(t->pixelFormat()));
        continue;
      }
      auto type = t->textureType();
      bool is3d = type == WMTTextureType3D;
      uint32_t slices = is3d ? 1 : std::min(t->arrayLength(), 64u);
      /* the largest mip that keeps one texture under 24 MB */
      uint32_t level = 0;
      for (; level + 1 < t->miplevelCount(); level++) {
        uint32_t w = std::max(t->width() >> level, 1u), h = std::max(t->height() >> level, 1u);
        uint32_t d = is3d ? std::max(t->depth() >> level, 1u) : 1u;
        uint64_t bytes = block ? uint64_t((w + 3) / 4) * ((h + 3) / 4) * unit : uint64_t(w) * h * unit;
        if (bytes * d * slices <= (24u << 20))
          break;
      }
      Item it{name, t->current()->texture(), std::max(t->width() >> level, 1u), std::max(t->height() >> level, 1u),
              is3d ? std::max(t->depth() >> level, 1u) : 1u, slices, unit, block, uint32_t(t->pixelFormat()), level, 0,
              uint16_t(ORIGINAL_FORMAT(t->pixelFormat()) == WMTPixelFormatDepth32Float_Stencil8
                           ? WMTBlitOptionDepthFromDepthStencil : 0)};
      info += str::format("\ntex ", name, " ", (void *)t, " type ", uint32_t(type), " ", it.w, "x", it.h, "x", it.d,
                          " slices ", slices, " mip ", level, "/", t->miplevelCount(), " fmt ", it.fmt);
      items->push_back(std::move(it));
    }
    /* constants: root CBVs / root constants of the graphics root signature, CBV descriptors of its tables */
    auto read_va = [&](uint64_t va, uint64_t want) -> std::vector<uint8_t> {
      uint64_t off = 0;
      auto *alloc = va > 0x10000 ? device_->LookupBufferByVA(va, &off) : nullptr;
      if (!alloc || !alloc->mappedMemory(0) || off >= alloc->length())
        return {};
      uint64_t n = std::min<uint64_t>(want, alloc->length() - off);
      auto *src = reinterpret_cast<const uint8_t *>(alloc->mappedMemory(0)) + off;
      return std::vector<uint8_t>(src, src + n);
    };
    if (rootsig_graphics_) {
      auto &params = rootsig_graphics_->DebugParams;
      for (uint32_t pi = 0; pi < params.size() && pi < rootsig_graphics_->ParameterSlots; pi++) {
        auto &pr = params[pi];
        uint32_t q = rootsig_graphics_->SlotQwordOffsets[pi];
        if (pr.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
          uint32_t n = std::min<uint32_t>(64, (std::size(rootarg_graphics_staging_) - q) * 8);
          auto *b = reinterpret_cast<const uint8_t *>(&rootarg_graphics_staging_[q]);
          blobs->push_back({str::format("rc_b", pr.register_, "s", pr.space), std::vector<uint8_t>(b, b + n)});
        } else if (pr.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
          auto v = read_va(rootarg_graphics_staging_[q], 65536);
          info += str::format("\ncb root b", pr.register_, "s", pr.space, " va ", (void *)rootarg_graphics_staging_[q], " bytes ", v.size());
          blobs->push_back({str::format("cb_b", pr.register_, "s", pr.space), std::move(v)});
        } else if (pr.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && dbg_resource_heap_ && cbv_srv_uav_heap_addr_) {
          uint64_t base = rootarg_graphics_staging_[q];
          if (base < cbv_srv_uav_heap_addr_)
            continue;
          uint32_t idx0 = uint32_t((base - cbv_srv_uav_heap_addr_) / 32), running = 0;
          for (auto &rg : pr.ranges) {
            uint32_t off = rg.offset == ~0u ? running : rg.offset;
            running = off + (rg.count == ~0u ? 0u : rg.count);
            if (rg.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || rg.count == ~0u)
              continue;
            for (uint32_t k = 0; k < std::min(rg.count, 16u); k++) {
              auto &d = dbg_resource_heap_->GetDescriptor(idx0 + off + k);
              if (d.type != ShaderVisibleDescriptorType::ConstantBuffer)
                continue;
              auto v = read_va(d.ConstantBuffer.address, std::max<uint64_t>(d.ConstantBuffer.size, 256));
              info += str::format("\ncb table b", rg.base_register + k, "s", rg.space, " size ", d.ConstantBuffer.size, " bytes ", v.size());
              blobs->push_back({str::format("cb_b", rg.base_register + k, "s", rg.space), std::move(v)});
            }
          }
        }
      }
    }
    uint64_t total = 0;
    for (auto &it : *items) {
      uint64_t row = it.block ? uint64_t((it.w + 3) / 4) * it.unit : uint64_t(it.w) * it.unit;
      uint64_t img = row * (it.block ? (it.h + 3) / 4 : it.h);
      it.bytes = img * it.d * it.slices;
      total += it.bytes;
    }
    if (DrawDump().full_bytes.fetch_add(total) + total > (3ull << 30)) {
      WARN("dump-draw: full dump of draw ", seq, " skipped, over the 3 GB budget");
      return;
    }
    if (!PreBlit())
      return;
    for (auto &it : *items) {
      WMTBufferInfo bi{};
      bi.length = it.bytes;
      bi.options = WMTResourceStorageModeShared;
      it.buf = device_->GetMTLDevice().newBuffer(bi);
      it.cpu = bi.memory.get();
      if (!it.cpu)
        continue;
      uint64_t row = it.block ? uint64_t((it.w + 3) / 4) * it.unit : uint64_t(it.w) * it.unit;
      uint64_t img = row * (it.block ? (it.h + 3) / 4 : it.h);
      for (uint32_t sl = 0; sl < it.slices; sl++) {
        auto &cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
        cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
        cp.src = it.src;
        cp.slice = it.slice0 + sl;
        cp.level = it.level;
        cp.options = it.options;
        cp.origin = {0, 0, 0};
        cp.size = {it.w, it.h, it.d};
        cp.dst = it.buf;
        cp.offset = img * it.d * sl;
        cp.bytes_per_row = uint32_t(row);
        cp.bytes_per_image = it.d > 1 ? uint32_t(img) : 0;
      }
    }
    allocator_->InvalidateCurrentPass();
    std::string hdr = str::format("draw ", seq, " vs ", std::hex, pso_graphics_->debug_vs_hash, " ps ", pso_graphics_->debug_ps_hash, std::dec, "\n");
    std::thread([items, blobs, seq, info, hdr]() {
      Sleep(6000);
      CreateDirectoryA("C:\\highball\\drawdump", nullptr);
      std::string list = hdr;
      for (auto &it : *items) {
        if (!it.cpu)
          continue;
        std::string file = str::format("s", seq, "_", it.name, "_", it.w, "x", it.h, it.d > 1 ? str::format("x", it.d) : std::string(),
                                       it.slices > 1 ? str::format("_a", it.slices) : std::string(), "_", it.unit,
                                       it.block ? "bc" : "", "_f", it.fmt, it.level ? str::format("_m", it.level) : std::string(), ".raw");
        if (FILE *f = fopen(("C:\\highball\\drawdump\\" + file).c_str(), "wb")) {
          fwrite(it.cpu, 1, it.bytes, f);
          fclose(f);
        }
        list += file + "\n";
      }
      for (auto &[name, v] : *blobs) {
        std::string file = str::format("s", seq, "_", name, ".bin");
        if (FILE *f = fopen(("C:\\highball\\drawdump\\" + file).c_str(), "wb")) {
          fwrite(v.data(), 1, v.size(), f);
          fclose(f);
        }
        list += file + "\n";
      }
      if (FILE *f = fopen(str::format("C:\\highball\\drawdump\\s", seq, "_info.txt").c_str(), "w")) {
        fputs((list + info + "\n").c_str(), f);
        fclose(f);
      }
    }).detach();
  }

  /* one recorded draw: the probes before it at construction, after it at destruction */
  struct DrawProbe {
    MTLD3D12GraphicsCommandListImpl *cl;
    uint32_t seq = ~0u, before = ~0u;
    std::string line;
    std::vector<std::pair<uint32_t, DrawDumpTarget>> targets;
    DrawProbe(MTLD3D12GraphicsCommandListImpl *c, const char *kind, uint32_t a, uint32_t b, uint32_t d, int32_t e) : cl(c) {
      if (c->type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !c->pso_graphics_ || !c->DrawDumpRecording())
        return;
      auto &dd = DrawDump();
      seq = dd.seq.fetch_add(1);
      if (seq >= dd.limit) {
        seq = ~0u;
        return;
      }
      targets = c->DrawDumpTargets();
      before = c->DrawDumpSnapshot(targets);
      if (!c->dd_rec_)
        c->dd_rec_ = dd.rec.fetch_add(1) + 1;
      line = str::format("draw ", seq, " list ", c->dd_rec_, " idx ", c->dd_idx_++, " ", kind, " ", a, " ", b, " ", d, " ", e,
                         " vs ", str::format(std::hex, c->pso_graphics_->debug_vs_hash), " ps ",
                         str::format(std::hex, c->pso_graphics_->debug_ps_hash), " topo ", uint32_t(c->topology_), " vp ",
                         c->num_viewports ? c->viewports[0].Width : 0.f, "x", c->num_viewports ? c->viewports[0].Height : 0.f,
                         " bias ", c->pso_graphics_->depth_bias, " slope ", c->pso_graphics_->scole_scale, " clamp ",
                         c->pso_graphics_->depth_bias_clamp, " cull ", uint32_t(c->pso_graphics_->cull_mode), " clip ",
                         uint32_t(c->pso_graphics_->depth_clip_mode));
      for (auto &[ai, t] : targets)
        line += str::format(" ", ai == 8 ? std::string("ds") : str::format("rt", ai), "=", (void *)t.tex, ":", t.w, "x", t.h,
                            ":f", uint32_t(t.tex->pixelFormat(t.view)) & 0xfff, ":m", t.level, ":s", t.slice);
      line += " |" + c->DrawDumpTables();
    }
    ~DrawProbe() {
      if (seq == ~0u)
        return;
      auto &dd = DrawDump();
      uint32_t after = cl->DrawDumpSnapshot(targets);
      line += str::format(" | before ", int32_t(before), " after ", int32_t(after), "\n");
      bool full = false;
      {
        std::lock_guard<std::mutex> lock(dd.mu);
        dd.lines.push_back(std::move(line));
        for (size_t i = 0; i < dd.full_ps.size(); i++)
          if (dd.full_ps[i] == cl->pso_graphics_->debug_ps_hash && dd.full_count[i] < dd.full_max[i]) {
            dd.full_count[i]++;
            full = true;
          }
      }
      if (full)
        cl->DrawDumpFull(seq, targets);
      if (seq + 1 >= dd.limit)
        cl->DrawDumpRecording(); /* closes the recording and writes it out */
    }
  };

  void
  DumpRTBindings(const char *tag, bool force = false) {
    static int dump_at = atoi(env::getEnvVar("DXMT_RT_DUMP").c_str());
    static std::atomic<int> count{0};
    static std::atomic<int> pending{0}, dump_seq{0};
    int index = count.fetch_add(1);
    /* or on demand: after C:\highball\dump-rt.now appears (the file is then removed), the next 8 dispatches that
       bind textures are dumped, each with its own prefix d<k>_ */
    if (pending.load() == 0 && (index & 15) == 0 &&
        GetFileAttributesA("C:\\highball\\dump-rt.now") != INVALID_FILE_ATTRIBUTES) {
      DeleteFileA("C:\\highball\\dump-rt.now");
      pending.store(3);
    }
    bool triggered = force || pending.load() > 0;
    if ((!triggered && (dump_at <= 0 || index != dump_at)) || !rootsig_compute_ || !dbg_resource_heap_ ||
        !cbv_srv_uav_heap_addr_)
      return;
    struct Item {
      std::string name;
      WMT::Texture tex;
      uint32_t w, h, bpp, fmt, level, slice = 0;
      uint16_t options;
      WMT::Reference<WMT::Buffer> buf;
      void *cpu;
    };
    auto items = std::make_shared<std::vector<Item>>();
    std::string layout;
    auto &params = rootsig_compute_->DebugParams;
    for (uint32_t pi = 0; pi < params.size() && pi < rootsig_compute_->ParameterSlots; pi++) {
      if (params[pi].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        continue;
      uint64_t base = rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[pi]];
      if (base < cbv_srv_uav_heap_addr_)
        continue;
      uint32_t idx0 = uint32_t((base - cbv_srv_uav_heap_addr_) / 32);
      uint32_t running = 0;
      for (auto &r : params[pi].ranges) {
        uint32_t off = r.offset == ~0u ? running : r.offset;
        /* a forced (compute) dump keeps to the pass's own bindings: no bindless tables, at most 24 textures, so the
           copies stay a few hundred MB (a full dump of every pass ran the game out of GPU memory) */
        if (force && (r.count == ~0u || items->size() >= 24))
          continue;
        uint32_t n = std::min(r.count == ~0u ? 16u : r.count, 64u);
        running = off + (r.count == ~0u ? 0u : r.count);
        if (r.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV && r.type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
          continue;
        layout += str::format("param ", pi, " range type ", uint32_t(r.type), " reg ", r.base_register, " space ", r.space,
                              " count ", int32_t(r.count), " offset ", off, " table ", idx0, "\n");
        for (uint32_t k = 0; k < n; k++) {
          auto &d = dbg_resource_heap_->GetDescriptor(idx0 + off + k);
          Texture *t = nullptr;
          if (d.type == ShaderVisibleDescriptorType::SRVTexture)
            t = d.SRVTexture.texture;
          else if (d.type == ShaderVisibleDescriptorType::UAVTexture)
            t = d.UAVTexture.texture;
          if (t) {
            auto vk = d.type == ShaderVisibleDescriptorType::SRVTexture ? d.SRVTexture.view : d.UAVTexture.view;
            layout += str::format("  ", r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : "u", r.base_register + k, " heap ",
                                  idx0 + off + k, " tex ", (void *)t, " ", t->width(), "x", t->height(), " res fmt ",
                                  uint32_t(t->pixelFormat()), " view fmt ", uint32_t(t->pixelFormat(vk)) & 0xfff, " swz ",
                                  (uint32_t(t->pixelFormat(vk)) >> 12) & 0xfff, " view type ", uint32_t(t->textureType(vk)),
                                  " res type ", uint32_t(t->textureType()), "\n");
          } else {
            layout += str::format("  ", r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : "u", r.base_register + k, " heap ",
                                  idx0 + off + k, " desc type ", uint32_t(d.type), "\n");
          }
          if (!t || !t->current())
            continue;
          auto mt = t->current()->texture();
          uint32_t bpp = DumpBytesPerPixel(t->pixelFormat());
          if (!bpp)
            continue;
          auto vkey = d.type == ShaderVisibleDescriptorType::SRVTexture ? d.SRVTexture.view : d.UAVTexture.view;
          /* cube views (sky and track probes): every face of every mip of the view, named t<reg>s<space>_c<face>m<mip> */
          if (t->textureType(vkey) == WMTTextureTypeCube && t->textureType() != WMTTextureTypeCube &&
              t->textureType() != WMTTextureTypeCubeArray) {
            for (uint32_t face = 0; face < 6 && vkey.array_start + face < vkey.array_end; face++)
              for (uint32_t m = vkey.mip_start; m < vkey.mip_end && m < 16; m++) {
                Item ci;
                ci.level = m;
                ci.slice = vkey.array_start + face;
                ci.name = str::format(r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : "u", r.base_register + k, "s",
                                      r.space, "_c", face, "m", m);
                ci.tex = mt;
                ci.w = std::max(t->width() >> m, 1u);
                ci.h = std::max(t->height() >> m, 1u);
                ci.bpp = bpp;
                ci.fmt = uint32_t(t->pixelFormat());
                ci.options = 0;
                items->push_back(std::move(ci));
              }
            continue;
          }
          if (t->textureType() != WMTTextureType2D)
            continue;
          Item it;
          it.level = vkey.mip_start;
          it.name = str::format(r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : "u", r.base_register + k, "s", r.space,
                                it.level ? str::format("m", it.level) : std::string());
          it.tex = mt;
          it.w = t->width(vkey);
          it.h = t->height(vkey);
          it.bpp = bpp;
          it.fmt = uint32_t(t->pixelFormat());
          it.options = ORIGINAL_FORMAT(t->pixelFormat()) == WMTPixelFormatDepth32Float_Stencil8 ? WMTBlitOptionDepthFromDepthStencil : 0;
          items->push_back(std::move(it));
        }
      }
    }
    if (items->empty() || !PreBlit())
      return;
    if (triggered && !force) {
      pending.fetch_sub(1);
      if (!strncmp(tag, "ExecuteIndirect", 15))
        PostRTComputeDumps().store(3);
    }
    std::string prefix = "d" + std::to_string(dump_seq.fetch_add(1)) + "_";
    for (auto &it : *items) {
      WMTBufferInfo bi{};
      bi.length = uint64_t(it.w) * it.h * it.bpp;
      bi.options = WMTResourceStorageModeShared;
      it.buf = device_->GetMTLDevice().newBuffer(bi);
      it.cpu = bi.memory.get();
      auto &cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
      cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
      cp.src = it.tex;
      cp.slice = it.slice;
      cp.level = it.level;
      cp.options = it.options;
      cp.origin = {0, 0, 0};
      cp.size = {it.w, it.h, 1};
      cp.dst = it.buf;
      cp.offset = 0;
      cp.bytes_per_row = it.w * it.bpp;
      cp.bytes_per_image = 0;
    }
    allocator_->InvalidateCurrentPass();
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
    auto dev = device_;
    uint64_t after = device_->GetSubmittedCmdBufSeq() + 1;
    std::string what = tag;
    std::thread([items, dev, after, what, prefix, layout]() {
      for (int i = 0; i < 400 && dev->GetCompletedCmdBufSeq() < after; i++)
        Sleep(10);
      Sleep(200);
      CreateDirectoryA("C:\\\\highball\\\\rtdump", nullptr);
      std::string list;
      for (auto &it : *items) {
        std::string file = prefix + it.name + "_" + std::to_string(it.w) + "x" + std::to_string(it.h) + "_" + std::to_string(it.bpp) +
                           "_f" + std::to_string(it.fmt) + ".raw";
        FILE *f = fopen(("C:\\\\highball\\\\rtdump\\\\" + file).c_str(), "wb");
        if (f) {
          fwrite(it.cpu, 1, size_t(it.w) * it.h * it.bpp, f);
          fclose(f);
        }
        list += file + "\n";
      }
      FILE *f = fopen(("C:\\\\highball\\\\rtdump\\\\" + prefix + "list.txt").c_str(), "w");
      if (f) {
        fputs((what + "\n" + list + layout).c_str(), f);
        fclose(f);
      }
      WARN("DispatchRays: dumped ", items->size(), " textures to C:\\\\highball\\\\rtdump (", what, ")");
    }).detach();
  }

  /* DXR: the state object's pipeline runs the ray generation shader in a compute kernel (d3d12_state_object.cpp) */
  void STDMETHODCALLTYPE SetPipelineState1(ID3D12StateObject *state) {
    rt_state_ = state ? static_cast<MTLD3D12StateObject *>(state) : nullptr;
  }
  /* debugging: while C:\highball\rt-skip-dispatchrays (or rt-skip-indirect) exists, DispatchRays (or ExecuteIndirect
     with rays) records nothing, so its outputs keep older contents; checked every 64 calls */
  static bool RTSkip(bool indirect) {
    static std::atomic<int> calls[2];
    static std::atomic<bool> skip[2];
    if ((calls[indirect].fetch_add(1) & 63) == 0)
      skip[indirect].store(GetFileAttributesA(indirect ? "C:\\highball\\rt-skip-indirect" : "C:\\highball\\rt-skip-dispatchrays") !=
                           INVALID_FILE_ATTRIBUTES);
    return skip[indirect].load();
  }

  void STDMETHODCALLTYPE DispatchRays(const D3D12_DISPATCH_RAYS_DESC *desc) {
    if (RTSkip(false))
      return;
    if (!desc || !rt_state_ || !rt_state_->pso || !desc->Width || !desc->Height || !desc->Depth)
      return;
    if (!allocator_->encoder_current || allocator_->encoder_current->type != EncoderType::Compute) {
      FlushPendingQueries(true);
      auto compute = allocator_->AllocatePass<ComputeEncoderData>();
      compute->type = EncoderType::Compute;
      compute->cmd_head.type = WMTComputeCommandNop;
      compute->cmd_head.next.set(0);
      compute->cmd_tail = (wmtcmd_base *)&compute->cmd_head;
    }
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->label = "DXR DispatchRays";

    constexpr uint32_t kGroupX = 8, kGroupY = 8;
    auto &cmd_setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
    cmd_setpso.type = WMTComputeCommandSetPSO;
    cmd_setpso.pso = rt_state_->pso;
    cmd_setpso.threadgroup_size = {kGroupX, kGroupY, 1};

    auto set_buffer = [&](obj_handle_t buffer, uint64_t offset, uint8_t index) {
      auto &cmd = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
      cmd.type = WMTComputeCommandSetBuffer;
      cmd.buffer = buffer;
      cmd.offset = offset;
      cmd.index = index;
    };
    if (rootsig_compute_) {
      set_buffer(allocator_->gpu_heap_buffer_, EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_),
                 SM50_BINDING_INDEX_ROOT_ARGUMENTS);
      set_buffer(allocator_->gpu_heap_buffer_, EncodeStaticSamplers(rootsig_compute_.ptr()),
                 SM50_BINDING_INDEX_STATIC_SAMPLERS);
    }
    if (device_->GetRTRegistry().IsInitialized())
      set_buffer(device_->GetRTRegistry().VATableBuffer(), 0, SM50_BINDING_INDEX_RT_VA_TABLE);

    auto [args_mapped, args_offset] = allocator_->AllocateGPUHeap(sizeof(RTDispatchArgs), 16);
    auto *args = reinterpret_cast<RTDispatchArgs *>(args_mapped);
    *args = {};
    args->raygen_record_addr = desc->RayGenerationShaderRecord.StartAddress;
    args->miss_start_addr = desc->MissShaderTable.StartAddress;
    args->miss_size = desc->MissShaderTable.SizeInBytes;
    args->miss_stride = desc->MissShaderTable.StrideInBytes;
    args->hitgroup_start_addr = desc->HitGroupTable.StartAddress;
    args->hitgroup_size = desc->HitGroupTable.SizeInBytes;
    args->hitgroup_stride = desc->HitGroupTable.StrideInBytes;
    args->callable_start_addr = desc->CallableShaderTable.StartAddress;
    args->callable_size = desc->CallableShaderTable.SizeInBytes;
    args->callable_stride = desc->CallableShaderTable.StrideInBytes;
    args->width = desc->Width;
    args->height = desc->Height;
    args->depth = desc->Depth;
    set_buffer(allocator_->gpu_heap_buffer_, args_offset, kRTDispatchArgsSlot);

    /* the function table travels as an argument buffer (its resource id) so every RT function can call through it */
    auto [vft_mapped, vft_offset] = allocator_->AllocateGPUHeap(sizeof(RTFunctionTables), 16);
    *reinterpret_cast<RTFunctionTables *>(vft_mapped) = {rt_state_->vft_resource_id, rt_state_->isect_table_resource_id,
                                                         rt_state_->rt_flags, {}};
    set_buffer(allocator_->gpu_heap_buffer_, vft_offset, kRTDispatchVFTSlot);
    auto &cmd_use = allocator_->EncodeComputeCommand<wmtcmd_compute_useresource>();
    cmd_use.type = WMTComputeCommandUseResource;
    cmd_use.resource = rt_state_->vft;
    cmd_use.usage = WMTResourceUsageRead;
    if (rt_state_->isect_table) {
      auto &cmd_use_ift = allocator_->EncodeComputeCommand<wmtcmd_compute_useresource>();
      cmd_use_ift.type = WMTComputeCommandUseResource;
      cmd_use_ift.resource = rt_state_->isect_table;
      cmd_use_ift.usage = WMTResourceUsageRead;
    }

    auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    cmd_dispatch.type = WMTComputeCommandDispatch;
    cmd_dispatch.size = {(desc->Width + kGroupX - 1) / kGroupX, (desc->Height + kGroupY - 1) / kGroupY, desc->Depth};

    /* the next Dispatch restores its own pipeline and arguments */
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments,
                     DirtyState::ComputeRootSignature);
    DumpRTBindings(str::format("DispatchRays ", desc->Width, "x", desc->Height, "x", desc->Depth, " raygens ", rt_state_->debug_raygens).c_str());
  }

  /* ID3D12GraphicsCommandList5: variable rate shading is reported unsupported. */
  void STDMETHODCALLTYPE RSSetShadingRate(D3D12_SHADING_RATE rate, const D3D12_SHADING_RATE_COMBINER *combiners) {}
  void STDMETHODCALLTYPE RSSetShadingRateImage(ID3D12Resource *image) {}

  void
  EnsureMeshScratch() {
    std::lock_guard<dxmt::mutex> lock(device_->mesh_scratch_lock);
    if (device_->mesh_scratch)
      return;
    WMTBufferInfo info{};
    info.length = device_->mesh_scratch_size = 256ull << 20;
    info.options = env::getEnvVar("DXMT_MESH_DEBUG") == "1" ? WMTResourceStorageModeShared : WMTResourceStorageModePrivate;
    device_->mesh_scratch = device_->GetMTLDevice().newBuffer(info);
    device_->mesh_scratch_cpu = info.memory.ptr;
    if (device_->mesh_scratch)
      device_->RegisterResidency(device_->mesh_scratch);
  }

  /* ID3D12GraphicsCommandList6: a mesh pipeline without amplification stage. Pass 1 (a mesh pipeline without
   * rasterization) runs the groups and writes their outputs to a scratch buffer, pass 2 draws the triangles from it;
   * a dispatch bigger than the scratch buffer is done in chunks. */
  void STDMETHODCALLTYPE DispatchMesh(UINT x, UINT y, UINT z) {
    DrawProbe probe(this, "DispatchMesh", x, y, z, 0);
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;
    if (status != DrawCallStatus::Mesh) {
      ERR_ONCE("DispatchMesh: the pipeline state is not a mesh pipeline");
      return;
    }
    uint64_t groups = uint64_t(x) * y * z;
    if (!groups)
      return;
    auto *pso = pso_graphics_.ptr();
    uint64_t stride_bytes = uint64_t(pso->mesh_group_stride) * 4;
    if (!stride_bytes || !pso->mesh_max_primitives)
      return;

    EnsureMeshScratch();
    if (!device_->mesh_scratch) {
      ERR_ONCE("DispatchMesh: no scratch buffer");
      return;
    }
    uint64_t chunk = std::max<uint64_t>(1, std::min<uint64_t>(groups, device_->mesh_scratch_size / stride_bytes));
    {
      static std::atomic<uint32_t> n_logged{0}, n_total{0};
      uint32_t t = ++n_total;
      if (n_logged < 4 || (t % 90) == 0) {
        n_logged++;
        WARN("DispatchMesh #", t, ": groups ", x, "x", y, "x", z, " stride ", stride_bytes, " maxprim ",
             pso->mesh_max_primitives, " threads ", pso->mesh_threads[0], " chunk ", chunk);
        if (device_->mesh_scratch_cpu && t > 1) {
          auto *w = (const uint32_t *)device_->mesh_scratch_cpu;
          uint32_t st = pso->mesh_group_stride, nz = 0;
          for (uint64_t g = 0; g < std::min<uint64_t>(groups, 92); g++)
            nz += w[g * st] != 0;
          WARN("  scratch: groups with np!=0: ", nz, " g0: np=", w[0], " idx ", w[4], ",", w[5], " ", w[6],
               " v0=", std::hexfloat, *(float *)&w[4 + ((pso->mesh_max_primitives * 3 + 3) & ~3u)], " ",
               *(float *)&w[5 + ((pso->mesh_max_primitives * 3 + 3) & ~3u)], " ",
               *(float *)&w[6 + ((pso->mesh_max_primitives * 3 + 3) & ~3u)], " ",
               *(float *)&w[7 + ((pso->mesh_max_primitives * 3 + 3) & ~3u)]);
        }
      }
    }
    static_cast<RenderEncoderData *>(allocator_->encoder_current)->has_work = true;
    if (active_occlusion_.active && active_occlusion_.in_render_pass)
      active_occlusion_.has_draw = true;
    if (active_stats_.active && active_stats_.vis_in_render_pass)
      active_stats_.has_draw = true;

    auto barrier = [&](WMTRenderStages before, WMTRenderStages after) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_memory_barrier>();
      cmd.type = WMTRenderCommandMemoryBarrier;
      cmd.scope = WMTBarrierScopeBuffers;
      cmd.stages_before = before;
      cmd.stages_after = after;
    };
    auto set_buffer = [&](WMTRenderCommandType type, obj_handle_t buffer, uint64_t offset, uint8_t index) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd.type = type;
      cmd.buffer = buffer;
      cmd.offset = offset;
      cmd.index = index;
    };
    auto pass2_pso = pso->GetRenderPipelineVariant(topology_, pass_color_formats_);
    constexpr uint8_t kArgsSlot = 28, kScratchSlot = 29;

    for (uint64_t start = 0; start < groups; start += chunk) {
      uint64_t count = std::min(chunk, groups - start);
      auto [args_ptr, args_offset] = allocator_->AllocateGPUHeap(16, 16);
      auto *args = reinterpret_cast<uint32_t *>(args_ptr);
      args[0] = x;
      args[1] = y;
      args[2] = (uint32_t)start;
      args[3] = 0;

      auto &cmd_pso1 = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
      cmd_pso1.type = WMTRenderCommandSetPSO;
      cmd_pso1.pso = pso->pso_mesh_pass.handle;
      set_buffer(WMTRenderCommandSetObjectBuffer, allocator_->gpu_heap_buffer_, args_offset, kArgsSlot);
      set_buffer(WMTRenderCommandSetObjectBuffer, device_->mesh_scratch.handle, 0, kScratchSlot);
      auto &cmd_mesh = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd_mesh.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd_mesh.threadgroup_per_grid = {count, 1, 1};
      cmd_mesh.object_threadgroup_size = {pso->mesh_threads[0], pso->mesh_threads[1], pso->mesh_threads[2]};
      cmd_mesh.mesh_threadgroup_size = {1, 1, 1};
      barrier(WMTRenderStages(WMTRenderStageObject | WMTRenderStageMesh), WMTRenderStageVertex);

      auto &cmd_pso2 = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
      cmd_pso2.type = WMTRenderCommandSetPSO;
      cmd_pso2.pso = pass2_pso;
      set_buffer(WMTRenderCommandSetVertexBuffer, device_->mesh_scratch.handle, 0, kScratchSlot);
      auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw>();
      cmd_draw.type = WMTRenderCommandDraw;
      cmd_draw.primitive_type = WMTPrimitiveTypeTriangle;
      cmd_draw.vertex_start = 0;
      cmd_draw.vertex_count = count * pso->mesh_max_primitives * 3;
      cmd_draw.instance_count = 1;
      cmd_draw.base_instance = 0;
      barrier(WMTRenderStageVertex, WMTRenderStages(WMTRenderStageObject | WMTRenderStageMesh));
    }
  }

  /* ID3D12GraphicsCommandList7: DXMT orders all GPU work itself and ignores legacy
   * resource barriers (see ResourceBarrier), so enhanced barriers need nothing more. */
  void STDMETHODCALLTYPE Barrier(UINT32 NumBarrierGroups, const D3D12_BARRIER_GROUP *pBarrierGroups) {
    if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || !NumBarrierGroups || !pBarrierGroups)
      return;
    for (UINT32 i = 0; i < NumBarrierGroups; i++) {
      if (pBarrierGroups[i].NumBarriers) {
        EncodeComputeMemoryBarrier();
        return;
      }
    }
  }

  WMTPixelFormat pass_color_formats_[8] = {};
  std::string debug_draw_desc_;
  /* DLSS (nvngx) -> MetalFX temporal scaler */
  class Ext final : public IMTLD3D12CommandListExt {
  public:
    Ext(MTLD3D12GraphicsCommandListImpl *list) : list_(list) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) final { return list_->QueryInterface(riid, ppv); }
    ULONG STDMETHODCALLTYPE AddRef() final { return list_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() final { return list_->Release(); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(UINT Feature, void *pData, UINT DataSize) final {
      if (Feature > 2 || !pData || DataSize != sizeof(BOOL))
        return E_INVALIDARG;
      auto device = list_->device_->GetMTLDevice();
      *reinterpret_cast<BOOL *>(pData) =
          Feature == 0   ? device.supportsFXTemporalScaler()
          : Feature == 1 ? device.supportsFXFrameInterpolator()
                         : device.supportsFXTemporalDenoisedScaler();
      return S_OK;
    }
    void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D12_DESC *pDesc) final {
      list_->TemporalUpscaleImpl(pDesc);
    }
    void STDMETHODCALLTYPE FrameInterpolate(const MTL_FRAME_INTERPOLATE_D3D12_DESC *pDesc) final {
      list_->FrameInterpolateImpl(pDesc);
    }
    void STDMETHODCALLTYPE TemporalDenoisedUpscale(const MTL_TEMPORAL_DENOISED_UPSCALE_D3D12_DESC *pDesc) final {
      list_->TemporalDenoisedUpscaleImpl(pDesc);
    }
  private:
    MTLD3D12GraphicsCommandListImpl *list_;
  };
  Ext ext_{this};

  struct CachedTemporalScaler {
    WMTPixelFormat color, output, depth, motion;
    bool auto_exposure;
    uint32_t in_w, in_h, out_w, out_h;
    Rc<TemporalScaler> scaler;
    WMT::Reference<WMT::Texture> clean_color; /* see SanitizeUpscalerColor */
  };
  /* one scaler per configuration for the whole process: a MetalFX scaler holds its own history
   * (hundreds of MB), and the game evaluates DLSS from many different command lists */
  static std::vector<CachedTemporalScaler> &
  ScalerCache() {
    static std::vector<CachedTemporalScaler> cache;
    return cache;
  }
  static dxmt::mutex &
  ScalerCacheMutex() {
    static dxmt::mutex m;
    return m;
  }

  static WMTPixelFormat
  MotionVectorFormat(WMTPixelFormat format) {
    switch (ORIGINAL_FORMAT(format)) {
    case WMTPixelFormatRG16Uint: case WMTPixelFormatRG16Float: case WMTPixelFormatRG16Sint:
    case WMTPixelFormatRG16Snorm: case WMTPixelFormatRG16Unorm:
      return WMTPixelFormatRG16Float;
    case WMTPixelFormatRG32Uint: case WMTPixelFormatRG32Float: case WMTPixelFormatRG32Sint:
      return WMTPixelFormatRG32Float;
    case WMTPixelFormatRGBA16Sint: case WMTPixelFormatRGBA16Snorm: case WMTPixelFormatRGBA16Uint:
    case WMTPixelFormatRGBA16Unorm: case WMTPixelFormatRGBA16Float:
      return WMTPixelFormatRGBA16Float;
    default:
      return WMTPixelFormatInvalid;
    }
  }

  struct CachedFrameInterpolator {
    WMTFXFrameInterpolatorInfo info;
    uint32_t color_width, color_height;
    WMT::Reference<WMT::Object> interpolator;
    WMT::Reference<WMT::Fence> fence;
    /* this frame's and the previous frame's colour (and depth), swapping roles with flip */
    WMT::Reference<WMT::Texture> color_hist[2];
    WMT::Reference<WMT::Texture> fixed_motion;
    /* second interpolator (see cs_fg_own_*), allocated when it is first used */
    WMT::Reference<WMT::Texture> depth_hist[2], raw_motion, fx_output, own_output, confidence;
    WMT::Reference<WMT::Buffer> splat_keys, splat_ids;
    uint32_t flip = 0;
    bool depth_valid = false;
  };
  static std::vector<CachedFrameInterpolator> &
  InterpolatorCache() {
    static std::vector<CachedFrameInterpolator> cache;
    return cache;
  }

  struct CachedDenoisedScaler {
    WMTFXTemporalDenoisedScalerInfo info;
    WMT::Reference<WMT::Object> scaler;
    WMT::Reference<WMT::Fence> fence;
    WMT::Reference<WMT::Texture> clean_color;
  };
  static std::vector<CachedDenoisedScaler> &
  DenoisedScalerCache() {
    static std::vector<CachedDenoisedScaler> cache;
    return cache;
  }

  /* Float colour can hold infinities and NaN, which MetalFX's temporal scalers spread over the whole frame and their
     history (see cs_upscale_sanitize). Returns the texture to copy into, allocated on first use, or none when the
     format cannot hold such values or live.txt dlss_sanitize is 0. */
  WMT::Reference<WMT::Texture>
  UpscalerCleanColor(const Rc<Texture> &color, WMT::Reference<WMT::Texture> &cached) {
    auto format = color->pixelFormat();
    if ((format != WMTPixelFormatRGBA16Float && format != WMTPixelFormatRG11B10Float &&
         format != WMTPixelFormatRGBA32Float) ||
        !device_->pso_upscale_sanitize || LiveConfig::get().value("dlss_sanitize", 1.0f) == 0.0f)
      return {};
    if (!cached) {
      WMTTextureInfo tinfo{};
      tinfo.pixel_format = format;
      tinfo.width = color->width();
      tinfo.height = color->height();
      tinfo.depth = 1;
      tinfo.array_length = 1;
      tinfo.type = WMTTextureType2D;
      tinfo.mipmap_level_count = 1;
      tinfo.sample_count = 1;
      tinfo.usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite);
      tinfo.options = WMTResourceStorageModePrivate;
      cached = device_->GetMTLDevice().newTexture(tinfo);
    }
    return cached;
  }

  void
  SanitizeUpscalerColor(const Rc<Texture> &color, WMT::Texture clean, uint32_t width, uint32_t height) {
    FlushPendingQueries(true);
    allocator_->InvalidateCurrentPass();
    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
    setpso.type = WMTComputeCommandSetPSO;
    setpso.pso = device_->pso_upscale_sanitize;
    setpso.threadgroup_size = {8, 8, 1};
    auto set_tex = [&](obj_handle_t t, uint8_t index) {
      auto &c = allocator_->EncodeComputeCommand<wmtcmd_compute_settexture>();
      c.type = WMTComputeCommandSetTexture;
      c.texture = t;
      c.index = index;
    };
    set_tex(color->view(color->fullView).texture, 0);
    set_tex(clean.handle, 1);
    auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    d.type = WMTComputeCommandDispatchThreads;
    d.size = {std::min(width, uint32_t(color->width())), std::min(height, uint32_t(color->height())), 1};
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments,
                     DirtyState::ComputeRootSignature);
    allocator_->InvalidateCurrentPass();
  }

  void
  FrameInterpolateImpl(const MTL_FRAME_INTERPOLATE_D3D12_DESC *pDesc) {
    auto tex = [](ID3D12Resource *r) -> Rc<Texture> {
      return r ? static_cast<MTLD3D12Resource *>(r)->texture : Rc<Texture>();
    };
    Rc<Texture> color = tex(pDesc->Color), depth = tex(pDesc->Depth), motion = tex(pDesc->MotionVector),
                output = tex(pDesc->Output), ui = tex(pDesc->UI);
    if (!color || !depth || !motion || !output) {
      ERR("FrameInterpolate (D3D12): missing texture");
      return;
    }
    auto mv_format = MotionVectorFormat(motion->pixelFormat());
    if (mv_format == WMTPixelFormatInvalid) {
      ERR("FrameInterpolate (D3D12): invalid motion vector format ", motion->pixelFormat());
      return;
    }
    auto depth_fmt = ORIGINAL_FORMAT(depth->pixelFormat());
    bool depth_is_depth = depth_fmt == WMTPixelFormatDepth32Float || depth_fmt == WMTPixelFormatDepth16Unorm ||
                          depth_fmt == WMTPixelFormatDepth32Float_Stencil8;
    /* the second interpolator replaces MetalFX's pixels where both frames confirm it (live.txt fg_mode 0 turns it
       off). It works on whole frames, needs the camera reprojection, and takes the HUD off MetalFX's hands to put the
       real frame's HUD back afterwards, which only works when the game gives it composited (or gives none) */
    bool own = device_->pso_fg_own_clear && device_->pso_fg_own_splat_key && device_->pso_fg_own_splat_index &&
               device_->pso_fg_own_interp && device_->pso_fg_own_fuse && LiveConfig::get().value("fg_mode", 1.0f) != 0.0f &&
               pDesc->HasClipToPrevClip && color->width() == output->width() && color->height() == output->height() &&
               (!pDesc->ContentWidth || pDesc->ContentWidth == color->width()) &&
               (!pDesc->ContentHeight || pDesc->ContentHeight == color->height()) && !pDesc->OutputOffsetX &&
               !pDesc->OutputOffsetY &&
               (!ui || (pDesc->UIComposited && ui->width() == color->width() && ui->height() == color->height())) &&
               (output->usage() & WMTTextureUsageShaderWrite);
    /* motion vectors that DLSS-G marks invalid are replaced by camera motion in a compute pass (in pixels) */
    bool fix_motion = (pDesc->HasMotionVectorInvalidValue || own) &&
                      (depth_is_depth ? device_->pso_fg_fix_motion_depth : device_->pso_fg_fix_motion_color);
    own = own && fix_motion;
    WMTFXFrameInterpolatorInfo info{};
    info.color_format = color->pixelFormat();
    info.output_format = output->pixelFormat();
    info.depth_format = depth->pixelFormat();
    info.motion_format = fix_motion ? WMTPixelFormatRG32Float : mv_format;
    info.ui_format = ui && !own ? ui->pixelFormat() : WMTPixelFormatInvalid;
    info.input_width = depth->width();
    info.input_height = depth->height();
    info.output_width = output->width();
    info.output_height = output->height();

    WMT::Reference<WMT::Object> interpolator;
    WMT::Reference<WMT::Fence> fence;
    CachedFrameInterpolator frame{}; /* this call's view of the cache entry: [flip] is current, [1 - flip] previous */
    bool previous_depth = false;
    bool fresh = false;
    auto new_texture = [&](WMTPixelFormat format, uint32_t width, uint32_t height, uint32_t usage) {
      WMTTextureInfo tinfo{};
      tinfo.pixel_format = format;
      tinfo.width = width;
      tinfo.height = height;
      tinfo.depth = 1;
      tinfo.array_length = 1;
      tinfo.type = WMTTextureType2D;
      tinfo.mipmap_level_count = 1;
      tinfo.sample_count = 1;
      tinfo.usage = WMTTextureUsage(usage);
      tinfo.options = WMTResourceStorageModePrivate;
      return device_->GetMTLDevice().newTexture(tinfo);
    };
    {
      std::lock_guard<dxmt::mutex> cache_lock(ScalerCacheMutex());
      CachedFrameInterpolator *entry = nullptr;
      for (auto &e : InterpolatorCache())
        if (!memcmp(&e.info, &info, sizeof(info)) && e.color_width == color->width() &&
            e.color_height == color->height()) {
          entry = &e;
          break;
        }
      if (!entry) {
        auto mtl = device_->GetMTLDevice();
        auto created = mtl.newFrameInterpolator(info);
        if (!created) {
          ERR("FrameInterpolate (D3D12): MetalFX could not create a frame interpolator");
          return;
        }
        CachedFrameInterpolator e{};
        e.info = info;
        e.color_width = color->width();
        e.color_height = color->height();
        e.interpolator = created;
        e.fence = mtl.newFence();
        for (auto &t : e.color_hist)
          t = new_texture(color->pixelFormat(), color->width(), color->height(), WMTTextureUsageShaderRead);
        InterpolatorCache().push_back(std::move(e));
        entry = &InterpolatorCache().back();
        fresh = true;
        WARN("FrameInterpolate (D3D12): MetalFX frame interpolation ", info.input_width, "x", info.input_height,
             " -> ", info.output_width, "x", info.output_height, ui ? " with UI" : "",
             own ? ", with the second interpolator" : "");
      }
      uint32_t rw = WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
      if (fix_motion && !entry->fixed_motion) {
        entry->fixed_motion = new_texture(WMTPixelFormatRG32Float, info.input_width, info.input_height, rw);
        entry->raw_motion = new_texture(WMTPixelFormatRG32Float, info.input_width, info.input_height, rw);
        for (auto &t : entry->depth_hist)
          t = new_texture(WMTPixelFormatR32Float, info.input_width, info.input_height, rw);
      }
      if (own && !entry->confidence) {
        auto mtl = device_->GetMTLDevice();
        entry->fx_output =
            new_texture(output->pixelFormat(), info.output_width, info.output_height, rw | WMTTextureUsageRenderTarget);
        entry->own_output = new_texture(output->pixelFormat(), info.output_width, info.output_height, rw);
        entry->confidence = new_texture(WMTPixelFormatR8Unorm, info.output_width, info.output_height, rw);
        for (auto *buffer : {&entry->splat_keys, &entry->splat_ids}) {
          WMTBufferInfo binfo{};
          binfo.length = uint64_t(info.input_width) * info.input_height * 4;
          binfo.options = WMTResourceStorageModePrivate;
          *buffer = mtl.newBuffer(binfo);
        }
      }
      interpolator = entry->interpolator;
      fence = entry->fence;
      frame = *entry;
      previous_depth = entry->depth_valid;
      entry->depth_valid = fix_motion;
      entry->flip ^= 1;
    }
    WMT::Reference<WMT::Texture> fixed_motion = frame.fixed_motion;

    TextureViewDescriptor mv_desc;
    mv_desc.format = mv_format;
    mv_desc.type = WMTTextureType2D;
    mv_desc.firstMiplevel = 0;
    mv_desc.miplevelCount = 1;
    mv_desc.firstArraySlice = 0;
    mv_desc.arraySize = 1;
    TextureViewRef mv_view;
    mv_view = motion->view(motion->createView(mv_desc));
    if (fix_motion && !fixed_motion)
      fix_motion = false;
    if (fix_motion) {
      FlushPendingQueries(true);
      allocator_->InvalidateCurrentPass();
      StartInternalComputePass();
      static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = depth_is_depth ? device_->pso_fg_fix_motion_depth : device_->pso_fg_fix_motion_color;
      setpso.threadgroup_size = {8, 8, 1};
      auto set_tex = [&](obj_handle_t t, uint8_t index) {
        auto &c = allocator_->EncodeComputeCommand<wmtcmd_compute_settexture>();
        c.type = WMTComputeCommandSetTexture;
        c.texture = t;
        c.index = index;
      };
      set_tex(mv_view.texture(), 0);
      set_tex(depth->view(depth->fullView).texture, 1);
      set_tex(fixed_motion, 2);
      set_tex(frame.raw_motion, 3);
      set_tex(frame.depth_hist[frame.flip], 4);
      struct {
        float clip_to_prev_clip[16];
        float scale[2];
        float invalid_value;
        uint32_t has_matrix;
        uint32_t width, height;
        uint32_t mv_x, mv_y;
        uint32_t depth_x, depth_y;
        uint32_t pad0, pad1;
      } params{};
      if (pDesc->HasClipToPrevClip)
        memcpy(params.clip_to_prev_clip, pDesc->ClipToPrevClip, sizeof(params.clip_to_prev_clip));
      params.scale[0] = pDesc->MotionVectorScaleX;
      params.scale[1] = pDesc->MotionVectorScaleY;
      params.invalid_value = pDesc->MotionVectorInvalidValue < 0.0f ? pDesc->MotionVectorInvalidValue : -3.0e38f;
      params.has_matrix = pDesc->HasClipToPrevClip ? 1u : 0u;
      params.width = info.input_width;
      params.height = info.input_height;
      params.mv_x = pDesc->MotionOffsetX;
      params.mv_y = pDesc->MotionOffsetY;
      params.depth_x = pDesc->DepthOffsetX;
      params.depth_y = pDesc->DepthOffsetY;
      params.pad0 = pDesc->DepthReversed ? 1u : 0u;   /* disocclusion test: which way is nearer */
      /* live.txt fg_fix: 0 off, 1 one tap at the end of the vector, 2 also 2 px to each side, 3 also at 3/4 of it,
         4 (default) like 1 for foreground that stays put on screen only (the player car), see dxmt_command.metal */
      params.pad1 = uint32_t(LiveConfig::get().value("fg_fix", 4.0f)) |
                    (uint32_t(std::clamp(LiveConfig::get().value("fg_pin_ratio", 0.15f), 0.0f, 2.55f) * 100.0f + 0.5f) << 8);
      EncodeComputeBytes(params, 0);
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatchThreads;
      d.size = {info.input_width, info.input_height, 1};
      dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments,
                       DirtyState::ComputeRootSignature);
    }

    {
      LARGE_INTEGER now, freq;
      QueryPerformanceCounter(&now);
      QueryPerformanceFrequency(&freq);
      int64_t last = device_->fg_last_qpc.exchange(now.QuadPart, std::memory_order_relaxed);
      if (last) {
        double dt = double(now.QuadPart - last) / double(freq.QuadPart);
        if (dt > 0.0 && dt < 0.25) {
          double prev = device_->fg_frame_interval.load(std::memory_order_relaxed);
          device_->fg_frame_interval.store(prev > 0.0 ? prev * 0.85 + dt * 0.15 : dt, std::memory_order_relaxed);
        }
      }
    }
    /* debugging: DXMT_FG_DUMP=<n> writes the inputs of the n-th frame interpolation to C:\highball\fgdump\ */
    {
      static int dump_at = atoi(env::getEnvVar("DXMT_FG_DUMP").c_str());
      static std::atomic<int> fg_count{0};
      int index = fg_count.fetch_add(1);
      /* on demand: after C:\highball\dump-fg.now appears, 3 consecutive interpolations are dumped (f0_, f1_, f2_), so the
         interpolator can be replayed outside the game with its history */
      static std::atomic<int> fg_pending{0}, fg_seq{0};
      if (fg_pending.load() == 0 && GetFileAttributesA("C:\\highball\\dump-fg.now") != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA("C:\\highball\\dump-fg.now");
        fg_pending.store(3);
        fg_seq.store(0);
      }
      bool triggered = fg_pending.load() > 0;
      if ((triggered || (dump_at > 0 && index == dump_at)) && PreBlit()) {
        std::string fprefix = triggered ? "f" + std::to_string(fg_seq.fetch_add(1)) + "_" : std::string();
        if (triggered)
          fg_pending.fetch_sub(1);
        struct DumpItem {
          std::string name;
          WMT::Texture tex;
          uint32_t w, h, bpp;
          uint16_t options;
          WMT::Reference<WMT::Buffer> buf;
          void *cpu;
        };
        auto bpp_of = [](WMTPixelFormat f) -> uint32_t {
          switch (ORIGINAL_FORMAT(f)) {
          case WMTPixelFormatRG32Float: case WMTPixelFormatRGBA16Float: case WMTPixelFormatRGBA16Unorm: return 8;
          case WMTPixelFormatRGBA32Float: return 16;
          case WMTPixelFormatR16Float: case WMTPixelFormatR16Unorm: return 2;
          default: return 4;
          }
        };
        auto items = std::make_shared<std::vector<DumpItem>>();
        items->push_back({"color", color->view(color->fullView).texture, color->width(), color->height(), bpp_of(color->pixelFormat()), 0});
        if (ui)
          items->push_back({"ui", ui->view(ui->fullView).texture, ui->width(), ui->height(), bpp_of(ui->pixelFormat()), 0});
        items->push_back({"depth", depth->view(depth->fullView).texture, depth->width(), depth->height(), 4,
                          uint16_t(depth_fmt == WMTPixelFormatDepth32Float_Stencil8 ? WMTBlitOptionDepthFromDepthStencil : 0)});
        items->push_back({"mv", mv_view.texture(), motion->width(), motion->height(), bpp_of(mv_format), 0});
        if (fix_motion)
          items->push_back({"mvfixed", fixed_motion, info.input_width, info.input_height, 8, 0});
        for (auto &it : *items) {
          WMTBufferInfo bi{};
          bi.length = uint64_t(it.w) * it.h * it.bpp;
          bi.options = WMTResourceStorageModeShared;
          it.buf = device_->GetMTLDevice().newBuffer(bi);
          it.cpu = bi.memory.get();
          auto &cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
          cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
          cp.src = it.tex;
          cp.slice = 0;
          cp.level = 0;
          cp.options = it.options;
          cp.origin = {0, 0, 0};
          cp.size = {it.w, it.h, 1};
          cp.dst = it.buf;
          cp.offset = 0;
          cp.bytes_per_row = it.w * it.bpp;
          cp.bytes_per_image = 0;
        }
        std::string meta = str::format("mvscale ", pDesc->MotionVectorScaleX, " ", pDesc->MotionVectorScaleY, " jitter ",
                                       pDesc->JitterOffsetX, " ", pDesc->JitterOffsetY, " depthrev ", pDesc->DepthReversed,
                                       " uicomp ", pDesc->UIComposited, " invalid ", pDesc->MotionVectorInvalidValue,
                                       " mvfmt ", mv_format, " colorfmt ", color->pixelFormat(), " uifmt ",
                                       ui ? ui->pixelFormat() : 0, " content ", pDesc->ContentWidth, "x", pDesc->ContentHeight,
                                       " clip2prev");
        for (int k = 0; k < 16; k++)
          meta += str::format(" ", pDesc->ClipToPrevClip[k]);
        meta += str::format("\nnear ", pDesc->Near, " far ", pDesc->Far, " fov ", pDesc->FieldOfView, " aspect ",
                            pDesc->AspectRatio, " dt ", pDesc->DeltaTime, " reset ", pDesc->InReset, " mats ",
                            pDesc->HasCameraMatrices, "\nworld2view");
        for (int k = 0; k < 16; k++)
          meta += str::format(" ", pDesc->WorldToView[k]);
        meta += "\nview2clip";
        for (int k = 0; k < 16; k++)
          meta += str::format(" ", pDesc->ViewToClip[k]);
        meta += str::format("\nsizes color ", color->width(), "x", color->height(), " depth ", depth->width(), "x",
                            depth->height(), " mv ", motion->width(), "x", motion->height(), " depthoff ", pDesc->DepthOffsetX,
                            " ", pDesc->DepthOffsetY, " mvoff ", pDesc->MotionOffsetX, " ", pDesc->MotionOffsetY, " outoff ", pDesc->OutputOffsetX, " ", pDesc->OutputOffsetY, "\n");
        auto dev = device_;
        uint64_t after = device_->GetSubmittedCmdBufSeq() + 4;
        std::thread([items, meta, dev, after, fprefix]() {
          for (int i = 0; i < 400 && dev->GetCompletedCmdBufSeq() < after; i++)
            Sleep(10);
          Sleep(200);
          CreateDirectoryA("C:\\highball\\fgdump", nullptr);
          for (auto &it : *items) {
            std::string path = "C:\\highball\\fgdump\\" + fprefix + it.name + "_" + std::to_string(it.w) + "x" +
                               std::to_string(it.h) + "_" + std::to_string(it.bpp) + ".raw";
            FILE *f = fopen(path.c_str(), "wb");
            if (f) {
              fwrite(it.cpu, 1, size_t(it.w) * it.h * it.bpp, f);
              fclose(f);
            }
          }
          FILE *f = fopen(("C:\\highball\\fgdump\\" + fprefix + "meta.txt").c_str(), "w");
          if (f) {
            fputs(meta.c_str(), f);
            fclose(f);
          }
          WARN("FrameInterpolate: dumped frame interpolation inputs to C:\\highball\\fgdump");
        }).detach();
      }
    }

    allocator_->InvalidateCurrentPass();
    auto data = allocator_->AllocatePass<FrameInterpolateEncoderData>();
    data->type = EncoderType::FrameInterpolate;
    data->interpolator = interpolator;
    data->fence = fence;
    data->prev_color = frame.color_hist[1 - frame.flip];
    data->next_color = frame.color_hist[frame.flip];
    data->color_width = color->width();
    data->color_height = color->height();
    data->color = color->view(color->fullView);
    data->depth = depth->view(depth->fullView);
    if (fix_motion)
      data->fixed_motion = fixed_motion;
    else
      data->motion = mv_view;
    data->output = output->view(output->fullView);
    if (own)
      data->output_override = frame.fx_output; /* cs_fg_own_fuse writes the application's texture */
    if (ui && !own)
      data->ui = ui->view(ui->fullView);
    data->props = {};
    data->props.motion_vector_scale_x = fix_motion ? 1.0f : pDesc->MotionVectorScaleX;
    data->props.motion_vector_scale_y = fix_motion ? 1.0f : pDesc->MotionVectorScaleY;
    data->props.jitter_offset_x = pDesc->JitterOffsetX * LiveConfig::get().value("fg_jitter_x", 1.0f);
    data->props.jitter_offset_y = pDesc->JitterOffsetY * LiveConfig::get().value("fg_jitter_y", 1.0f);
    data->props.delta_time = pDesc->DeltaTime;
    data->props.near_plane = pDesc->Near;
    data->props.far_plane = pDesc->Far;
    data->props.field_of_view = pDesc->FieldOfView;
    data->props.aspect_ratio = pDesc->AspectRatio;
    data->props.ui_composited = pDesc->UIComposited;
    data->props.depth_reversed = pDesc->DepthReversed;
    data->props.reset = pDesc->InReset || fresh;
    data->props.content_width = pDesc->ContentWidth;
    data->props.content_height = pDesc->ContentHeight;
    data->props.depth_offset_x = pDesc->DepthOffsetX;
    data->props.depth_offset_y = pDesc->DepthOffsetY;
    data->props.motion_offset_x = fix_motion ? 0u : pDesc->MotionOffsetX;
    data->props.motion_offset_y = fix_motion ? 0u : pDesc->MotionOffsetY;
    data->props.output_offset_x = pDesc->OutputOffsetX;
    data->props.output_offset_y = pDesc->OutputOffsetY;
    /* Camera matrices go to MetalFX as before: on recorded Forza frames they slightly help (whole frame 6.92 vs 7.24
       mean error). The doubled car came from disoccluded motion vectors, fixed in cs_fg_fix_motion_* instead. */
    data->props.has_camera_matrices = pDesc->HasCameraMatrices != FALSE;
    if (data->props.has_camera_matrices) {
      memcpy(data->props.world_to_view, pDesc->WorldToView, sizeof(data->props.world_to_view));
      memcpy(data->props.view_to_clip, pDesc->ViewToClip, sizeof(data->props.view_to_clip));
    }
    bool reset = data->props.reset;
    allocator_->InvalidateCurrentPass();
    if (own)
      EncodeOwnInterpolation(pDesc, frame, color, ui, output, previous_depth && !reset);
  }

  /* The second interpolator, after MetalFX: moves every current pixel half way along its vector, rebuilds the
     in-between frame from both frames and depth buffers, and keeps MetalFX's pixels where that is not confirmed. */
  void
  EncodeOwnInterpolation(
      const MTL_FRAME_INTERPOLATE_D3D12_DESC *pDesc, const CachedFrameInterpolator &frame, const Rc<Texture> &color,
      const Rc<Texture> &ui, const Rc<Texture> &output, bool history
  ) {
    struct {
      float c2p[16];
      uint32_t mv_width, mv_height, color_width, color_height;
      uint32_t reversed;
      float diff_lo, diff_hi, occ_tol;
      float conf_lo, conf_hi, conf_one;
      uint32_t pad;
    } params{};
    memcpy(params.c2p, pDesc->ClipToPrevClip, sizeof(params.c2p));
    params.mv_width = frame.info.input_width;
    params.mv_height = frame.info.input_height;
    params.color_width = frame.color_width;
    params.color_height = frame.color_height;
    params.reversed = pDesc->DepthReversed ? 1u : 0u;
    /* tuned against real in-between frames on recorded Forza Horizon 6 inputs */
    params.diff_lo = 0.15f;
    params.diff_hi = 0.25f;
    params.occ_tol = 0.30f;
    params.conf_lo = LiveConfig::get().value("fg_conf_lo", 0.01f);
    params.conf_hi = LiveConfig::get().value("fg_conf_hi", 0.1f);
    params.conf_one = LiveConfig::get().value("fg_conf_one", 0.4f);

    StartInternalComputePass();
    static_cast<ComputeEncoderData *>(allocator_->encoder_current)->has_work = true;
    auto set_tex = [&](obj_handle_t t, uint8_t index) {
      auto &c = allocator_->EncodeComputeCommand<wmtcmd_compute_settexture>();
      c.type = WMTComputeCommandSetTexture;
      c.texture = t;
      c.index = index;
    };
    auto dispatch = [&](WMT::ComputePipelineState pso, uint32_t width, uint32_t height) {
      auto &setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      setpso.type = WMTComputeCommandSetPSO;
      setpso.pso = pso;
      setpso.threadgroup_size = {8, 8, 1};
      auto &d = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
      d.type = WMTComputeCommandDispatchThreads;
      d.size = {width, height, 1};
      EncodeComputeMemoryBarrier();
    };
    auto current = frame.flip, previous = 1 - frame.flip;
    if (history) {
      EncodeComputeBuffer(frame.splat_keys, 0, 0);
      EncodeComputeBuffer(frame.splat_ids, 0, 1);
      EncodeComputeBytes(params, 2);
      dispatch(device_->pso_fg_own_clear, params.mv_width, params.mv_height);
      set_tex(frame.raw_motion, 0);
      set_tex(frame.depth_hist[current], 1);
      dispatch(device_->pso_fg_own_splat_key, params.mv_width, params.mv_height);
      dispatch(device_->pso_fg_own_splat_index, params.mv_width, params.mv_height);
      set_tex(color->view(color->fullView).texture, 0);
      set_tex(frame.color_hist[previous], 1);
      set_tex(frame.raw_motion, 2);
      set_tex(frame.depth_hist[current], 3);
      set_tex(frame.depth_hist[previous], 4);
      set_tex(frame.own_output, 5);
      set_tex(frame.confidence, 6);
      dispatch(device_->pso_fg_own_interp, params.color_width, params.color_height);
    }
    struct {
      uint32_t paste_hud, use_own;
    } fuse{ui ? 1u : 0u, history ? 1u : 0u};
    set_tex(frame.fx_output, 0);
    set_tex(frame.own_output, 1);
    set_tex(frame.confidence, 2);
    set_tex(ui ? ui->view(ui->fullView).texture : color->view(color->fullView).texture, 3);
    set_tex(color->view(color->fullView).texture, 4);
    set_tex(output->view(output->fullView).texture, 5);
    EncodeComputeBytes(fuse, 0);
    dispatch(device_->pso_fg_own_fuse, params.color_width, params.color_height);
    allocator_->InvalidateCurrentPass();
    dirty_state_.set(DirtyState::ComputePipelineState, DirtyState::ComputeRootArguments,
                     DirtyState::ComputeRootSignature);
  }

  void
  TemporalDenoisedUpscaleImpl(const MTL_TEMPORAL_DENOISED_UPSCALE_D3D12_DESC *pDesc) {
    auto tex = [](ID3D12Resource *r) -> Rc<Texture> {
      return r ? static_cast<MTLD3D12Resource *>(r)->texture : Rc<Texture>();
    };
    Rc<Texture> color = tex(pDesc->Color), output = tex(pDesc->Output), depth = tex(pDesc->Depth),
                motion = tex(pDesc->MotionVector), diffuse = tex(pDesc->DiffuseAlbedo),
                specular = tex(pDesc->SpecularAlbedo), normal = tex(pDesc->Normal),
                roughness = tex(pDesc->Roughness), hit_dist = tex(pDesc->SpecularHitDistance),
                reactive = tex(pDesc->ReactiveMask), exposure = tex(pDesc->ExposureTexture);
    if (!color || !output || !depth || !motion || !diffuse || !specular || !normal || !roughness) {
      ERR("TemporalDenoisedUpscale (D3D12): missing required texture");
      return;
    }
    auto mv_format = MotionVectorFormat(motion->pixelFormat());
    if (mv_format == WMTPixelFormatInvalid) {
      ERR("TemporalDenoisedUpscale (D3D12): invalid motion vector format ", motion->pixelFormat());
      return;
    }
    WMTFXTemporalDenoisedScalerInfo info{};
    info.color_format = color->pixelFormat();
    info.output_format = output->pixelFormat();
    info.depth_format = depth->pixelFormat();
    info.motion_format = mv_format;
    info.diffuse_albedo_format = diffuse->pixelFormat();
    info.specular_albedo_format = specular->pixelFormat();
    info.normal_format = normal->pixelFormat();
    info.roughness_format = roughness->pixelFormat();
    info.specular_hit_distance_format = hit_dist ? hit_dist->pixelFormat() : WMTPixelFormatInvalid;
    info.reactive_mask_format = reactive ? reactive->pixelFormat() : WMTPixelFormatInvalid;
    info.input_width = color->width();
    info.input_height = color->height();
    info.output_width = output->width();
    info.output_height = output->height();
    info.input_content_properties_enabled = true;
    info.input_content_min_scale = 1.0f;
    info.input_content_max_scale = 3.0f;
    info.auto_exposure = pDesc->AutoExposure != FALSE;
    info.requires_synchronous_initialization = true;

    WMT::Reference<WMT::Object> scaler;
    WMT::Reference<WMT::Fence> fence;
    WMT::Reference<WMT::Texture> clean;
    bool fresh = false;
    {
      std::lock_guard<dxmt::mutex> cache_lock(ScalerCacheMutex());
      for (auto &e : DenoisedScalerCache()) {
        if (!memcmp(&e.info, &info, sizeof(info))) {
          scaler = e.scaler;
          fence = e.fence;
          clean = UpscalerCleanColor(color, e.clean_color);
          break;
        }
      }
      if (!scaler) {
        auto mtl = device_->GetMTLDevice();
        scaler = mtl.newTemporalDenoisedScaler(info);
        if (!scaler) {
          ERR("TemporalDenoisedUpscale (D3D12): MetalFX could not create a denoised scaler");
          return;
        }
        fence = mtl.newFence();
        DenoisedScalerCache().push_back({info, scaler, fence, {}});
        clean = UpscalerCleanColor(color, DenoisedScalerCache().back().clean_color);
        fresh = true;
        WARN("TemporalDenoisedUpscale (D3D12): MetalFX denoised scaler ", info.input_width, "x", info.input_height,
             " -> ", info.output_width, "x", info.output_height);
      }
    }

    if (clean)
      SanitizeUpscalerColor(color, clean, pDesc->InputContentWidth ? pDesc->InputContentWidth : color->width(),
                            pDesc->InputContentHeight ? pDesc->InputContentHeight : color->height());
    allocator_->InvalidateCurrentPass();
    auto data = allocator_->AllocatePass<TemporalDenoisedUpscaleEncoderData>();
    data->clean_color = clean;
    data->type = EncoderType::TemporalDenoisedUpscale;
    data->scaler = scaler;
    data->fence = fence;
    data->color = color->view(color->fullView);
    data->output = output->view(output->fullView);
    data->depth = depth->view(depth->fullView);
    TextureViewDescriptor mv_desc;
    mv_desc.format = mv_format;
    mv_desc.type = WMTTextureType2D;
    mv_desc.firstMiplevel = 0;
    mv_desc.miplevelCount = 1;
    mv_desc.firstArraySlice = 0;
    mv_desc.arraySize = 1;
    data->motion = motion->view(motion->createView(mv_desc));
    data->diffuse_albedo = diffuse->view(diffuse->fullView);
    data->specular_albedo = specular->view(specular->fullView);
    data->normal = normal->view(normal->fullView);
    data->roughness = roughness->view(roughness->fullView);
    if (hit_dist)
      data->specular_hit_distance = hit_dist->view(hit_dist->fullView);
    if (reactive)
      data->reactive_mask = reactive->view(reactive->fullView);
    if (exposure)
      data->exposure = exposure->view(exposure->fullView);
    data->props = {};
    data->props.input_content_width = pDesc->InputContentWidth ? pDesc->InputContentWidth : color->width();
    data->props.input_content_height = pDesc->InputContentHeight ? pDesc->InputContentHeight : color->height();
    data->props.reset = (pDesc->InReset != FALSE) || fresh;
    data->props.depth_reversed = pDesc->DepthReversed != FALSE;
    data->props.motion_vector_scale_x = pDesc->MotionVectorScaleX;
    data->props.motion_vector_scale_y = pDesc->MotionVectorScaleY;
    data->props.jitter_offset_x = pDesc->JitterOffsetX * LiveConfig::get().value("dlss_jitter_x", -1.0f);
    data->props.jitter_offset_y = pDesc->JitterOffsetY * LiveConfig::get().value("dlss_jitter_y", -1.0f);
    data->props.pre_exposure = pDesc->PreExposure;
    data->props.has_camera_matrices = pDesc->HasCameraMatrices != FALSE;
    if (data->props.has_camera_matrices) {
      memcpy(data->props.world_to_view, pDesc->WorldToView, sizeof(data->props.world_to_view));
      memcpy(data->props.view_to_clip, pDesc->ViewToClip, sizeof(data->props.view_to_clip));
    }
    allocator_->InvalidateCurrentPass();
  }

  void
  TemporalUpscaleImpl(const MTL_TEMPORAL_UPSCALE_D3D12_DESC *pDesc) {
    auto tex = [](ID3D12Resource *r) -> Rc<Texture> {
      return r ? static_cast<MTLD3D12Resource *>(r)->texture : Rc<Texture>();
    };
    Rc<Texture> input = tex(pDesc->Color), output = tex(pDesc->Output), depth = tex(pDesc->Depth),
                motion = tex(pDesc->MotionVector), exposure = tex(pDesc->ExposureTexture);
    if (!input || !output || !depth || !motion) {
      ERR("TemporalUpscale (D3D12): missing texture");
      return;
    }
    auto mv_format = MotionVectorFormat(motion->pixelFormat());
    if (mv_format == WMTPixelFormatInvalid) {
      ERR("TemporalUpscale (D3D12): invalid motion vector format ", motion->pixelFormat());
      return;
    }
    Rc<TemporalScaler> scaler;
    WMT::Reference<WMT::Texture> clean;
    std::lock_guard<dxmt::mutex> cache_lock(ScalerCacheMutex());
    auto &scaler_cache_ = ScalerCache();
    for (auto &e : scaler_cache_) {
      if (e.auto_exposure == bool(pDesc->AutoExposure) && e.in_w == input->width() && e.in_h == input->height() &&
          e.out_w == output->width() && e.out_h == output->height() && e.color == input->pixelFormat() &&
          e.output == output->pixelFormat() && e.depth == depth->pixelFormat() && e.motion == mv_format) {
        scaler = e.scaler;
        clean = UpscalerCleanColor(input, e.clean_color);
        break;
      }
    }
    if (!scaler) {
      WMTFXTemporalScalerInfo info;
      info.color_format = input->pixelFormat();
      info.output_format = output->pixelFormat();
      info.depth_format = depth->pixelFormat();
      info.motion_format = mv_format;
      info.auto_exposure = pDesc->AutoExposure;
      info.input_width = input->width();
      info.input_height = input->height();
      info.output_width = output->width();
      info.output_height = output->height();
      info.input_content_properties_enabled = true;
      info.input_content_min_scale = 1.0f;
      info.input_content_max_scale = 3.0f;
      info.requires_synchronous_initialization = true;
      scaler = new TemporalScaler(device_->GetMTLDevice(), info);
      scaler_cache_.push_back({info.color_format, info.output_format, info.depth_format, mv_format,
                               bool(pDesc->AutoExposure), info.input_width, info.input_height, info.output_width,
                               info.output_height, scaler, {}});
      clean = UpscalerCleanColor(input, scaler_cache_.back().clean_color);
      WARN("TemporalUpscale (D3D12): MetalFX ", info.input_width, "x", info.input_height, " -> ",
           info.output_width, "x", info.output_height);
    }

    if (clean)
      SanitizeUpscalerColor(input, clean, pDesc->InputContentWidth ? pDesc->InputContentWidth : input->width(),
                            pDesc->InputContentHeight ? pDesc->InputContentHeight : input->height());
    allocator_->InvalidateCurrentPass();
    auto data = allocator_->AllocatePass<TemporalUpscaleEncoderData>();
    data->clean_input = clean;
    data->type = EncoderType::TemporalUpscale;
    data->scaler = scaler;
    data->input = input->view(input->fullView);
    data->output = output->view(output->fullView);
    data->depth = depth->view(depth->fullView);
    TextureViewDescriptor mv_desc;
    mv_desc.format = mv_format;
    mv_desc.type = WMTTextureType2D;
    mv_desc.firstMiplevel = 0;
    mv_desc.miplevelCount = 1;
    mv_desc.firstArraySlice = 0;
    mv_desc.arraySize = 1;
    data->motion = motion->view(motion->createView(mv_desc));
    if (exposure)
      data->exposure = exposure->view(exposure->fullView);
    data->props = WMTFXTemporalScalerProps{
        pDesc->InputContentWidth ? pDesc->InputContentWidth : input->width(),
        pDesc->InputContentHeight ? pDesc->InputContentHeight : input->height(),
        (bool)pDesc->InReset,
        (bool)pDesc->DepthReversed,
        pDesc->MotionVectorScaleX,
        pDesc->MotionVectorScaleY,
        pDesc->JitterOffsetX * LiveConfig::get().value("dlss_jitter_x", -1.0f),
        pDesc->JitterOffsetY * LiveConfig::get().value("dlss_jitter_y", -1.0f),
        pDesc->PreExposure,
    };
    data->props.motion_vector_scale_x *= LiveConfig::get().value("dlss_mv_x", 1.0f);
    data->props.motion_vector_scale_y *= LiveConfig::get().value("dlss_mv_y", 1.0f);
    allocator_->InvalidateCurrentPass();
  }

  uint32_t pass_rt_width_ = 16384;
  uint32_t pass_rt_height_ = 16384;
  std::vector<D3D12_RENDER_PASS_RENDER_TARGET_DESC> pass_ending_rts_;
  D3D12_RENDER_PASS_DEPTH_STENCIL_DESC pass_ending_ds_ = {};
  bool has_pass_ending_ds_ = false;
};

HRESULT STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::CreateCommandList(
    UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
    void **ppCommandList
) {
  if (Type != type_)
    return E_INVALIDARG;

  auto cmd_list = Com(new MTLD3D12GraphicsCommandListImpl(device_, Type));
  HRESULT hr = cmd_list->Initialize(this, pInitialPipelineState);
  if (FAILED(hr))
    return hr;
  return cmd_list->QueryInterface(riid, ppCommandList);
}

HRESULT
CreateClosedCommandList(
    MTLD3D12Device *pDevice, UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, D3D12_COMMAND_LIST_FLAGS Flags, REFIID riid,
    void **ppCommandList
) {
  if (Type != D3D12_COMMAND_LIST_TYPE_DIRECT && Type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
      Type != D3D12_COMMAND_LIST_TYPE_COPY && Type != D3D12_COMMAND_LIST_TYPE_BUNDLE)
    return E_INVALIDARG;

  auto cmd_list = Com(new MTLD3D12GraphicsCommandListImpl(pDevice, Type));
  return cmd_list->QueryInterface(riid, ppCommandList);
}

}; // namespace dxmt