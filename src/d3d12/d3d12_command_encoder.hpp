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

#include "dxmt_texture.hpp"
#include "dxmt_scaler.hpp"
#include <cstdint>

namespace dxmt {

class MTLD3D12QueryHeap;

enum class EncoderType {
  Null,
  Clear,
  Render,
  Blit,
  Compute,
  Resolve,
  TemporalUpscale,
  FrameInterpolate,
  TemporalDenoisedUpscale,
  SampleTimestamp,
  ResolveTimestamps,
  AccelerationStructure,
};

struct EncoderData {
  EncoderType type;
  EncoderData *next = nullptr;
  uint64_t id;
  const char *label = nullptr; /* the application's PIX event (BeginEvent) or a DXMT pass name, for captures/traces */
};

struct ClearEncoderData : EncoderData {
  union {
    WMTClearColor color;
    std::pair<float, uint8_t> depth_stencil;
  };
  TextureViewRef attachment;
  unsigned clear_dsv;
  unsigned array_length;
  unsigned width;
  unsigned height;
  unsigned depth_plane;

  ClearEncoderData() {}
};

struct RenderEncoderColorAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  struct WMTClearColor clear_color;
  TextureViewRef resolve_attachment;
  uint16_t resolve_level;
  uint16_t resolve_slice;
  uint32_t resolve_depth_plane;
};

struct RenderEncoderDepthAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  float clear_depth;
};

struct RenderEncoderStencilAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  uint8_t clear_stencil;
};

/* no constructor: AllocatePass value initializes the pass data, which zeroes the members without an initializer */
struct RenderEncoderData : EncoderData {
  std::array<RenderEncoderColorAttachmentData, 8> colors;
  RenderEncoderDepthAttachmentData depth;
  RenderEncoderStencilAttachmentData stencil;
  uint8_t default_raster_sample_count;
  uint16_t render_target_array_length;
  uint32_t render_target_height;
  uint32_t render_target_width;
  wmtcmd_render_nop cmd_head;
  wmtcmd_base *cmd_tail;
  uint8_t dsv_planar_flags;
  uint8_t dsv_readonly_flags;
  uint8_t render_target_count;
  /* compute commands encoded right before the pass: they fill the indirect command buffers it executes */
  wmtcmd_compute_nop cmd_prepass_head;
  wmtcmd_base *cmd_prepass_tail;
  bool use_visibility_result = 0;
  bool use_tessellation = 0;
  bool use_geometry = 0;
  /* programmable sample positions (SetSamplePositions), applied when the pass sample count matches */
  uint8_t pass_sample_count = 1;
  bool depth_written = false; /* a draw in this pass wrote depth: the depth bounds emulation reads stale memory */
  uint8_t num_sample_positions = 0;
  WMTSamplePosition sample_positions[16];
  bool has_work = false;
  MTLD3D12QueryHeap *end_timestamp_heap = nullptr;
  uint32_t end_timestamp_index = 0;
  WMT::Buffer visibility_buffer = {};
};

struct BlitEncoderData : EncoderData {
  wmtcmd_blit_nop cmd_head;
  wmtcmd_base *cmd_tail;
  MTLD3D12QueryHeap *end_timestamp_heap = nullptr;
  uint32_t end_timestamp_index = 0;
};

struct ComputeEncoderData : EncoderData {
  wmtcmd_compute_nop cmd_head;
  wmtcmd_base *cmd_tail;
  bool has_work = false;
  MTLD3D12QueryHeap *end_timestamp_heap = nullptr;
  uint32_t end_timestamp_index = 0;
};
struct ResolveEncoderData : EncoderData {
  TextureViewRef src;
  TextureViewRef dst;
  bool depth = false;
};

struct SampleTimestampEncoderData : EncoderData {
  MTLD3D12QueryHeap *heap; // the app keeps the heap alive until the list has executed
  uint32_t index;
};

struct ResolveTimestampsEncoderData : EncoderData {
  MTLD3D12QueryHeap *heap;
  uint32_t start, count;
  obj_handle_t dst_buffer;
  uint64_t dst_offset;
  /* readback destination: the queue's completion thread resolves on the CPU and writes here */
  uint64_t *cpu_dst = nullptr;
};

struct FrameInterpolateEncoderData : EncoderData {
  WMT::Reference<WMT::Object> interpolator;
  WMT::Reference<WMT::Fence> fence;
  WMT::Reference<WMT::Texture> prev_color;
  WMT::Reference<WMT::Texture> next_color;      /* where this frame's colour is kept for the next interpolation */
  WMT::Reference<WMT::Texture> output_override; /* when set, MetalFX writes here instead of output */
  WMT::Reference<WMT::Texture> fixed_motion; /* when set, used instead of motion */
  uint32_t color_width = 0;
  uint32_t color_height = 0;
  TextureViewRef color, depth, motion, output, ui;
  WMTFXFrameInterpolatorProps props; /* texture handles filled in when encoded */
};

struct TemporalDenoisedUpscaleEncoderData : EncoderData {
  WMT::Reference<WMT::Object> scaler;
  WMT::Reference<WMT::Fence> fence;
  TextureViewRef color, output, depth, motion, exposure;
  WMT::Reference<WMT::Texture> clean_color; /* when set, used instead of color: non-finite values replaced */
  TextureViewRef diffuse_albedo, specular_albedo, normal, roughness, specular_hit_distance, reactive_mask;
  WMTFXTemporalDenoisedScalerProps props;
};

struct TemporalUpscaleEncoderData : EncoderData {
  Rc<TemporalScaler> scaler;
  TextureViewRef input, output, depth, motion, exposure;
  WMT::Reference<WMT::Texture> clean_input; /* when set, used instead of input: non-finite values replaced */
  WMTFXTemporalScalerProps props;
};

struct AccelerationStructureEncoderData : EncoderData {
  wmtcmd_as_nop cmd_head;
  wmtcmd_base *cmd_tail;
};

}; // namespace dxmt
