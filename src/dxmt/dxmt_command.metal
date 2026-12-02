/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Paweł Kołodziejski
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

#include <metal_atomic>
#include <metal_common>
#include <metal_geometric>
#include <metal_integer>
#include <metal_texture>
#include <metal_math>
#include "dxmt_command_constants.hpp"

using namespace metal;
using namespace dxmt;

[[kernel]] void clear_texture_1d_uint(
    texture1d<uint, access::read_write> tex [[texture(0)]],
    constant uint4& value [[buffer(1)]],
    ushort pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  if(width > pos) {
    tex.write(value, pos);
  }
}

[[kernel]] void clear_texture_1d_array_uint(
    texture1d_array<uint, access::read_write> tex [[texture(0)]],
    constant uint4& value [[buffer(1)]],
    ushort2 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint array_len = tex.get_array_size();
  if(width > pos.x && array_len > pos.y) {
    tex.write(value, pos.x, pos.y);
  }
}

[[kernel]] void clear_texture_2d_uint(
    texture2d<uint, access::read_write> tex [[texture(0)]],
    constant uint4& value [[buffer(1)]],
    ushort2 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint height = tex.get_height();
  if(width > pos.x && height > pos.y) {
    tex.write(value, pos);
  }
}

[[kernel]] void clear_texture_2d_array_uint(
    texture2d_array<uint, access::read_write> tex [[texture(0)]],
    constant uint4& value [[buffer(1)]],
    ushort3 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint height = tex.get_height();
  uint array_len = tex.get_array_size();
  if(width > pos.x && height > pos.y && array_len > pos.z) {
    tex.write(value, pos.xy, pos.z);
  }
}

[[kernel]] void clear_texture_3d_uint(
    texture3d<uint, access::read_write> tex [[texture(0)]],
    constant uint4& value [[buffer(1)]],
    ushort3 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint height = tex.get_height();
  uint depth = tex.get_depth();
  if(width > pos.x && height > pos.y && depth > pos.z) {
    tex.write(value, pos);
  }
}

struct DXMTClearTextureBufferUInt {
  uint4 value;
  uint offset;
  uint size;
};

[[kernel]] void clear_texture_buffer_uint(
    texture_buffer<uint, access::read_write> tex [[texture(0)]],
    constant DXMTClearTextureBufferUInt& args [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint offset = pos + args.offset;
  if (args.size > pos && width > offset) {
    tex.write(args.value, offset);
  }
}

[[kernel]] void clear_buffer_uint(
    device uint* tex [[buffer(0)]],
    constant uint& size [[buffer(2)]],
    constant uint4& value [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  if(pos < size) {
    tex[pos] = value.x;
  }
}

[[kernel]] void clear_texture_1d_float(
    texture1d<float, access::read_write> tex [[texture(0)]],
    constant float4& value [[buffer(1)]],
    ushort pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  if(width > pos) {
    tex.write(value, pos);
  }
}

[[kernel]] void clear_texture_1d_array_float(
    texture1d_array<float, access::read_write> tex [[texture(0)]],
    constant float4& value [[buffer(1)]],
    ushort2 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint array_len = tex.get_array_size();
  if(width > pos.x && array_len > pos.y) {
    tex.write(value, pos.x, pos.y);
  }
}

[[kernel]] void clear_texture_2d_float(
    texture2d<float, access::read_write> tex [[texture(0)]],
    constant float4& value [[buffer(1)]],
    ushort2 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint height = tex.get_height();
  if(width > pos.x && height > pos.y) {
    tex.write(value, pos);
  }
}

[[kernel]] void clear_texture_2d_array_float(
    texture2d_array<float, access::read_write> tex [[texture(0)]],
    constant float4& value [[buffer(1)]],
    ushort3 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint height = tex.get_height();
  uint array_len = tex.get_array_size();
  if(width > pos.x && height > pos.y && array_len > pos.z) {
    tex.write(value, pos.xy, pos.z);
  }
}

[[kernel]] void clear_texture_3d_float(
    texture3d<float, access::read_write> tex [[texture(0)]],
    constant float4& value [[buffer(1)]],
    ushort3 pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint height = tex.get_height();
  uint depth = tex.get_depth();
  if(width > pos.x && height > pos.y && depth > pos.z) {
    tex.write(value, pos);
  }
}

struct DXMTClearTextureBufferFloat {
  float4 value;
  uint offset;
  uint size;
};

[[kernel]] void clear_texture_buffer_float(
    texture_buffer<float, access::read_write> tex [[texture(0)]],
    constant DXMTClearTextureBufferFloat& args [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  uint width = tex.get_width();
  uint offset = pos + args.offset;
  if (args.size > pos && width > offset) {
    tex.write(args.value, offset);
  }
}

struct clear_data {
  float4 position [[position]];
  uint array_index [[render_target_array_index]];
};

[[vertex]] clear_data vs_clear_rt(
  ushort id [[vertex_id]],
  ushort instance_id [[instance_id]]
) {
  clear_data output;
  float2 uv = float2((id << 1) & 2, id & 2);
  output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  output.array_index = instance_id;
  return output;
}

[[fragment]] float4 fs_clear_rt_float(
  constant float4& clear_value [[buffer(kCustomBufferArgumentIndex0)]]
) {
  return clear_value;
}

[[fragment]] uint4 fs_clear_rt_uint(
  constant float4& clear_value [[buffer(kCustomBufferArgumentIndex0)]]
) {
  return (uint4)clear_value;
}

[[fragment]] int4 fs_clear_rt_sint(
  constant float4& clear_value [[buffer(kCustomBufferArgumentIndex0)]]
) {
  return (int4)clear_value;
}

struct depth_out {
  float depth [[depth(any)]];
};

[[fragment]] depth_out fs_clear_rt_depth (
  constant float4& clear_value [[buffer(kCustomBufferArgumentIndex0)]]
) {
  return {clear_value.x};
}

struct present_data {
  float4 position [[position]];
  float2 uv [[user(coord)]];
};

[[vertex]] present_data vs_present_quad(ushort id [[vertex_id]]) {
  present_data output;
  float2 uv = float2((id << 1) & 2, id & 2);
	output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  output.uv = uv;
  return output;
}

constant constexpr float PQ_M1 = 0.1593017578125;
constant constexpr float PQ_M2 = 78.84375;
constant constexpr float PQ_C1 = 0.8359375;
constant constexpr float PQ_C2 = 18.8515625;
constant constexpr float PQ_C3 = 18.6875;

float linear_to_pq(float linear) {
  linear = linear / 10000;
  return pow((PQ_C1 + PQ_C2 * pow(abs(linear), PQ_M1)) / (1.0f + PQ_C3 * pow(abs(linear), PQ_M1)), PQ_M2);
}

float3 linear_to_pq(float3 linear) {
  linear = linear / 10000;
  return pow((PQ_C1 + PQ_C2 * pow(abs(linear), PQ_M1)) / (1.0f + PQ_C3 * pow(abs(linear), PQ_M1)), PQ_M2);
}

float pq_to_linear(float norm) {
  return 10000 * pow(abs(max(pow(norm, 1.0 / PQ_M2) -PQ_C1, 0.0f) / (PQ_C2 - PQ_C3 * pow(abs(norm), 1.0f / PQ_M2))), 1.0f / PQ_M1 );
}

float3 pq_to_linear(float3 norm) {
  return 10000 * pow(abs(max(pow(norm, 1.0 / PQ_M2) -PQ_C1, 0.0f) / (PQ_C2 - PQ_C3 * pow(abs(norm), 1.0f / PQ_M2))), 1.0f / PQ_M1 );
}

// See BT.2408 Annex 5
float EETF(float E, float Lw, float Lb, float Lmax, float Lmin) {
  float pq_Lb = linear_to_pq(Lb);
  float pqdiff_LwLb = linear_to_pq(Lw) - pq_Lb;
  float min_lum = (linear_to_pq(Lmin) - pq_Lb) / pqdiff_LwLb;
  float max_lum = (linear_to_pq(Lmax) - pq_Lb) / pqdiff_LwLb;
  E = (E - pq_Lb) / pqdiff_LwLb;
  float KS = 1.5 * max_lum - 0.5;
  float b = min_lum;
  if (E >= KS) {
    float T = (E - KS) /  (1 - KS);
    float T_2 = T * T;
    float T_3 = T_2 * T;
    E = (2 * T_3 - 3 * T_2 + 1) * KS 
        + (T_3 - 2 * T_2 + T) * (1 - KS)
        + (- 2 * T_3 + 3 * T_2) * max_lum;
  }
  E = E + b * pow(1 - E, 4);
  return E * pqdiff_LwLb + pq_Lb;
}

constant bool present_backbuffer_size_matched [[function_constant(kPresentFCIndex_BackbufferSizeMatched)]];
constant bool present_backbuffer_is_srgb [[function_constant(kPresentFCIndex_BackbufferIsSRGB)]];
constant bool present_hdr_pq [[function_constant(kPresentFCIndex_HDRPQ)]];
constant bool present_with_hdr_metadata [[function_constant(kPresentFCIndex_WithHDRMetadata)]];
constant bool present_backbuffer_is_ms [[function_constant(kPresentFCIndex_BackbufferIsMS)]];
constant bool present_backbuffer_is_not_ms = !present_backbuffer_is_ms;
constant bool present_gamma_enabled [[function_constant(kPresentFCIndex_GammaEnabled)]];

constexpr sampler s(coord::normalized);
constexpr sampler gamma_sampler(coord::normalized, filter::linear, address::clamp_to_edge);

struct DXMTPresentMetadata {
  float edr_scale;
  float max_content_luminance;
  float max_display_luminance;
};

float3 to_srgb(float3 linear) {
  return select(1.055 * pow(linear, 1.0 / 2.4) - 0.055, linear * 12.92, linear < 0.0031308); 
}

[[fragment]] float4 fs_present_quad(
    present_data input [[stage_in]],
    texture2d<float, access::sample> source [[texture(0), function_constant(present_backbuffer_is_not_ms)]],
    texture2d_ms<float, access::read> source_ms [[texture(0), function_constant(present_backbuffer_is_ms)]],
    texture2d<float, access::sample> gamma_lut [[texture(1), function_constant(present_gamma_enabled)]],
    constant DXMTPresentMetadata& meta [[buffer(0)]]
) {
  float4 output = float4(0);
  if (present_backbuffer_is_ms) {
    const uint count = source_ms.get_num_samples();
    for (uint i = 0; i < count; i++) {
      output += source_ms.read(uint2(input.position.xy), i);
    }
    output /= count;
  } else {
    output = present_backbuffer_size_matched
      ? source.read(uint2(input.position.xy))
      : source.sample(s, input.uv);
  }
  float3 output_rgb = output.xyz;
  if (present_gamma_enabled && !present_hdr_pq && !present_with_hdr_metadata) {
    output_rgb = float3(
        gamma_lut.sample(gamma_sampler, float2(output_rgb.r, 0.5)).r,
        gamma_lut.sample(gamma_sampler, float2(output_rgb.g, 0.5)).g,
        gamma_lut.sample(gamma_sampler, float2(output_rgb.b, 0.5)).b);
  }
  float edr_scale = meta.edr_scale;
  if (present_backbuffer_is_srgb)
    output_rgb = to_srgb(output_rgb);
  if (present_hdr_pq)
    output_rgb = pq_to_linear(output_rgb);
  else if (present_with_hdr_metadata)
    output_rgb = output_rgb * 80; // to nits
  if (present_with_hdr_metadata) {
    // tone mapping: BT.2408 EETF + maxRGB
    float max_content_luminance = meta.max_content_luminance;
    float min_content_luminance = 1; // in case of division by 0
    float max_display_luminance = meta.max_display_luminance;
    float min_display_luminance = 0;
    float3 clamped = clamp(output_rgb, float3(min_content_luminance), float3(max_content_luminance));
    float3 clamped_pq = linear_to_pq(clamped);
    float maxRGB = max3(clamped_pq.x, clamped_pq.y, clamped_pq.z);
    float maxRGB2 = EETF(
      maxRGB, max_content_luminance, min_content_luminance, max_display_luminance, min_display_luminance
    );
    output_rgb = pq_to_linear(maxRGB2) / pq_to_linear(maxRGB) * clamped;
  }
  output_rgb *= edr_scale;
  if (present_hdr_pq)
    output_rgb = linear_to_pq(output_rgb);
  else if (present_with_hdr_metadata)
    output_rgb = output_rgb / 80;
  return float4(output_rgb, output.w);
}

struct DXMTDispatchArguments {
  uint x;
  uint y;
  uint z;
};

struct DXMTTSDispatchMarshal {
  constant uint2& draw_arguments; // (vertex|index_count, instance_count)
  device DXMTDispatchArguments& dispatch_arguments_out;
  ulong max_object_threadgroups;
  ushort control_point_count;
  ushort patch_per_group;
  uint end_of_command;
};

[[vertex]] void ts_draw_arguments_marshal(
    constant DXMTTSDispatchMarshal* tasks [[buffer(kCustomBufferArgumentIndex0)]]
) {
  uint index = 0;
  for(;;) {
    constant DXMTTSDispatchMarshal& task = tasks[index];

    device DXMTDispatchArguments& output = task.dispatch_arguments_out;

    uint patch_count_per_instance = task.draw_arguments.x / (uint)task.control_point_count;
    uint x = (patch_count_per_instance - 1) / task.patch_per_group + 1;
    if ((task.draw_arguments.x * task.draw_arguments.y) == 0 ||
        x * task.draw_arguments.y > task.max_object_threadgroups) {
      output.x = 0;
      output.y = 0;
      output.z = 0;
    } else {
      output.x = x;
      output.y = task.draw_arguments.y;
      output.z = 1;
    }

    if (task.end_of_command)
      break;
    index++;
  };
}

struct DXMTGSDispatchMarshal {
  constant uint2& draw_arguments; // (vertex|index_count, instance_count)
  device DXMTDispatchArguments& dispatch_arguments_out;
  ulong max_object_threadgroups;
  uint vertex_count_per_warp;
  uint end_of_command;
};

[[vertex]] void gs_draw_arguments_marshal(
    constant DXMTGSDispatchMarshal* tasks [[buffer(kCustomBufferArgumentIndex0)]]
) {
  uint index = 0;
  for(;;) {
    constant DXMTGSDispatchMarshal& task = tasks[index];

    device DXMTDispatchArguments& output = task.dispatch_arguments_out;

    uint x = (task.draw_arguments.x - 1) / task.vertex_count_per_warp + 1;
    if ((task.draw_arguments.x * task.draw_arguments.y) == 0 ||
        x * task.draw_arguments.y > task.max_object_threadgroups) {
      output.x = 0;
      output.y = 0;
      output.z = 0;
    } else {
      output.x = x;
      output.y = task.draw_arguments.y;
      output.z = 1;
    }

    if (task.end_of_command)
      break;
    index++;
  };
}

struct depth_stencil_out {
  float depth [[depth(any)]];
  uint stencil [[stencil]]; 
};

struct packed_d32s8x24 {
  float depth;
  uchar stencil;
  uchar unused[3];
};

struct linear_texture_desc {
  uint bytes_per_row;
  uint bytes_per_image;
};

[[fragment]] depth_stencil_out fs_copy_from_buffer_d32s8(
  present_data input [[stage_in]],
  device char* buffer [[buffer(kCustomBufferArgumentIndex0)]],
  constant linear_texture_desc& desc [[buffer(kCustomBufferArgumentIndex1)]]
) {
  depth_stencil_out result;
  uint2 pos = uint2(input.position.xy);
  uint buffer_offset = pos.x * sizeof(packed_d32s8x24) 
                        + pos.y * desc.bytes_per_row;
  packed_d32s8x24 data = *reinterpret_cast<device packed_d32s8x24 *>(buffer + buffer_offset);
  result.depth = data.depth;
  result.stencil = data.stencil;
  return result;
}

[[fragment]] depth_stencil_out fs_copy_from_buffer_d24s8(
  present_data input [[stage_in]],
  device char* buffer [[buffer(kCustomBufferArgumentIndex0)]],
  constant linear_texture_desc& desc [[buffer(kCustomBufferArgumentIndex1)]]
) {
  depth_stencil_out result;
  uint2 pos = uint2(input.position.xy);
  uint buffer_offset = pos.x * sizeof(uint) 
                        + pos.y * desc.bytes_per_row;
  uint data = *reinterpret_cast<device uint *>(buffer + buffer_offset);
  result.depth = float(data & 0xffffff) / float(0xffffff);
  result.stencil = data >> 24;
  return result;
}

[[kernel]] void cs_copy_to_buffer_d32s8(
  texture2d<float, access::read> tex_depth [[texture(0)]],
  texture2d<uint, access::read> tex_stencil [[texture(1)]],
  device char* buffer [[buffer(0)]],
  constant linear_texture_desc& desc [[buffer(1)]],
  ushort2 pos [[thread_position_in_grid]]
) {
  uint width = tex_depth.get_width();
  uint height = tex_depth.get_height();
  uint buffer_offset = pos.x * sizeof(packed_d32s8x24) 
                        + pos.y * desc.bytes_per_row;
  if (width > pos.x && height > pos.y) {
    auto dst = reinterpret_cast<device packed_d32s8x24 *>(buffer + buffer_offset);
    dst->depth = tex_depth.read(pos).x;
    dst->stencil = tex_stencil.read(pos).x;
  }
}

[[kernel]] void cs_copy_to_buffer_d24s8(
  texture2d<float, access::read> tex_depth [[texture(0)]],
  texture2d<uint, access::read> tex_stencil [[texture(1)]],
  device char* buffer [[buffer(0)]],
  constant linear_texture_desc& desc [[buffer(1)]],
  ushort2 pos [[thread_position_in_grid]]
) {
  uint width = tex_depth.get_width();
  uint height = tex_depth.get_height();
  uint buffer_offset = pos.x * sizeof(uint) 
                        + pos.y * desc.bytes_per_row;
  if (width > pos.x && height > pos.y) {
    auto dst = reinterpret_cast<device uint *>(buffer + buffer_offset);
    float depth = tex_depth.read(pos).x;
    uint stencil = tex_stencil.read(pos).x;
    *dst = (uint(0xffffff * clamp(depth, 0.0, 1.0)) & 0xffffff) | (stencil << 24);
  }
}

struct DXMTClearFloatMetadata {
  float4 value;
  uint2 offset;
  uint2 size;
};

struct DXMTClearUintMetadata {
  uint4 value;
  uint2 offset;
  uint2 size;
};

[[kernel]] void cs_clear_texture2d_float(
    texture2d<float, access::write> tex [[texture(0)]],
    constant DXMTClearFloatMetadata& meta [[buffer(1)]],
    uint2 pos [[thread_position_in_grid]]
) {
  tex.write(meta.value, meta.offset + pos);
}

[[kernel]] void cs_clear_texture2d_array_float(
    texture2d_array<float, access::write> tex [[texture(0)]],
    constant DXMTClearFloatMetadata& meta [[buffer(1)]],
    uint3 pos [[thread_position_in_grid]]
) {
  tex.write(meta.value, meta.offset + pos.xy, pos.z);
}

[[kernel]] void cs_clear_texture3d_float(
    texture3d<float, access::write> tex [[texture(0)]],
    constant DXMTClearFloatMetadata& meta [[buffer(1)]],
    uint2 pos [[thread_position_in_grid]]
) {
  auto depth = tex.get_depth();
  for (uint i = 0; i < depth; i++) {
    uint2 final_pos = meta.offset + pos;
    tex.write(meta.value, uint3(final_pos.x, final_pos.y, i));
  }
}

[[kernel]] void cs_clear_texture2d_uint(
    texture2d<uint, access::write> tex [[texture(0)]],
    constant DXMTClearUintMetadata& meta [[buffer(1)]],
    uint2 pos [[thread_position_in_grid]]
) {
  tex.write(meta.value, meta.offset + pos);
}

[[kernel]] void cs_clear_texture2d_array_uint(
    texture2d_array<uint, access::write> tex [[texture(0)]],
    constant DXMTClearUintMetadata& meta [[buffer(1)]],
    uint3 pos [[thread_position_in_grid]]
) {
  tex.write(meta.value, meta.offset + pos.xy, pos.z);
}

[[kernel]] void cs_clear_texture3d_uint(
    texture3d<uint, access::write> tex [[texture(0)]],
    constant DXMTClearUintMetadata& meta [[buffer(1)]],
    uint2 pos [[thread_position_in_grid]]
) {
  auto depth = tex.get_depth();
  for (uint i = 0; i < depth; i++) {
    uint2 final_pos = meta.offset + pos;
    tex.write(meta.value, uint3(final_pos.x, final_pos.y, i));
  }
}

[[kernel]] void cs_clear_tbuffer_float(
    texture_buffer<float, access::write> tex [[texture(0)]],
    constant DXMTClearFloatMetadata& meta [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  tex.write(meta.value, meta.offset.x + pos);
}

[[kernel]] void cs_clear_tbuffer_uint(
    texture_buffer<uint, access::write> tex [[texture(0)]],
    constant DXMTClearUintMetadata& meta [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  tex.write(meta.value, meta.offset.x + pos);
}

[[kernel]] void cs_clear_buffer_float(
    device float* buffer [[buffer(0)]],
    constant DXMTClearFloatMetadata& meta [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  buffer[meta.offset.x + pos] = meta.value.x;
}

[[kernel]] void cs_clear_buffer_uint(
    device uint* buffer [[buffer(0)]],
    constant DXMTClearUintMetadata& meta [[buffer(1)]],
    uint pos [[thread_position_in_grid]]
) {
  buffer[meta.offset.x + pos] = meta.value.x;
}

[[kernel]] void cs_downscale_dilated_mv(
  uint2 pos [[thread_position_in_grid]],
  constant float2& mv_scale [[buffer(0)]],
  texture2d<float, access::read> dilated [[texture(0)]],
  texture2d<float, access::write> downscaled [[texture(1)]]
) {
  float2 source_size = float2(dilated.get_width(), dilated.get_height());
  float2 viewport_size = float2(downscaled.get_width(), downscaled.get_height());
  float2 scale = viewport_size / source_size;
  float2 sample_uv = (float2(pos) + 0.5) / viewport_size;
  uint2 sample_pos = uint2(sample_uv * source_size);
  float2 hi_mv = dilated.read(sample_pos).xy;
  float2 hi_mv_pixel = hi_mv * mv_scale;
  float2 lo_mv_pixel = hi_mv_pixel * scale;
  downscaled.write(lo_mv_pixel.xyxy, pos); 
}

[[kernel]] void tile_barrier(ushort2 pos [[thread_position_in_threadgroup]]) {
  // empty
}

struct DXMTOcclusionAccumParams {
  uint vis_slot;
  uint dst_index;
  uint is_binary;
  uint is_first_segment;
  uint has_samples;
};

[[kernel]] void cs_accumulate_occlusion(
    device const ulong *vis_buf [[buffer(0)]],
    device ulong *dst_heap [[buffer(1)]],
    constant DXMTOcclusionAccumParams &p [[buffer(2)]]
) {
  ulong val = p.has_samples ? vis_buf[p.vis_slot] : 0ul;
  if (p.is_binary) {
    ulong b = val ? 1ul : 0ul;
    dst_heap[p.dst_index] = p.is_first_segment ? b : ((dst_heap[p.dst_index] | b) ? 1ul : 0ul);
  } else {
    dst_heap[p.dst_index] = p.is_first_segment ? val : (dst_heap[p.dst_index] + val);
  }
}

struct DXMTPipelineStatsAddParams {
  uint dst_index;
  uint vis_slot;
  uint has_vis_samples;
  uint is_first_segment;
  ulong fields[11];
};

[[kernel]] void cs_add_pipeline_stats(
    device const ulong *vis_buf [[buffer(0)]],
    device ulong *dst_heap [[buffer(1)]],
    constant DXMTPipelineStatsAddParams &p [[buffer(2)]]
) {
  uint base = p.dst_index * 11u;
  ulong ps_extra = p.has_vis_samples ? vis_buf[p.vis_slot] : 0ul;
  for (uint i = 0; i < 11u; i++) {
    ulong v = p.fields[i] + (i == 7u ? ps_extra : 0ul);
    dst_heap[base + i] = p.is_first_segment ? v : (dst_heap[base + i] + v);
  }
}

struct DXMTIndirectStatsParams {
  uint dst_index;
  uint cmd_type;
  uint max_count;
  uint arg_stride;
  uint topo_kind;
  uint cp_count;
  uint is_gs;
  uint is_tess;
  uint tg_x;
  uint tg_y;
  uint tg_z;
  uint has_count_buf;
};

[[kernel]] void cs_accumulate_indirect_stats(
    device const uchar *arg_buf [[buffer(0)]],
    device const uint *count_buf [[buffer(1)]],
    device ulong *dst_heap [[buffer(2)]],
    constant DXMTIndirectStatsParams &p [[buffer(3)]]
) {
  uint count = p.has_count_buf ? min(count_buf[0], p.max_count) : p.max_count;
  ulong ia_v = 0, ia_p = 0, vs = 0, gs = 0, gp = 0, hs = 0, ds = 0, cs = 0;
  for (uint i = 0; i < count; i++) {
    device const uint *a = reinterpret_cast<device const uint *>(arg_buf + ulong(i) * p.arg_stride);
    if (p.cmd_type == 2u) {
      cs += ulong(a[0]) * ulong(a[1]) * ulong(a[2]) * ulong(p.tg_x) * ulong(p.tg_y) * ulong(p.tg_z);
    } else {
      ulong v_per_inst = a[0];
      ulong inst = a[1];
      ulong verts = v_per_inst * inst;
      ulong prims = 0;
      if (p.topo_kind == 0u) prims = (v_per_inst / 3ul) * inst;
      else if (p.topo_kind == 1u) prims = (v_per_inst >= 2ul ? v_per_inst - 2ul : 0ul) * inst;
      else if (p.topo_kind == 2u) prims = (v_per_inst / 2ul) * inst;
      else if (p.topo_kind == 3u) prims = (v_per_inst >= 1ul ? v_per_inst - 1ul : 0ul) * inst;
      else if (p.topo_kind == 4u) prims = verts;
      else if (p.topo_kind == 5u && p.cp_count > 0u) prims = (v_per_inst / p.cp_count) * inst;
      ia_v += verts;
      ia_p += prims;
      vs += verts;
      if (p.is_gs) { gs += prims; gp += prims; }
      if (p.is_tess) { hs += prims; ds += verts; }
    }
  }
  uint base = p.dst_index * 11u;
  dst_heap[base + 0] += ia_v;
  dst_heap[base + 1] += ia_p;
  dst_heap[base + 2] += vs;
  dst_heap[base + 3] += gs;
  dst_heap[base + 4] += gp;
  dst_heap[base + 5] += ia_p;
  dst_heap[base + 6] += ia_p;
  dst_heap[base + 8] += hs;
  dst_heap[base + 9] += ds;
  dst_heap[base + 10] += cs;
}

struct DXMTPredicateDrawParams {
  uint a0, a1, a2, a3, a4;
  uint pred_op;
};

static inline bool dxmt_pred_skip(device const ulong *pred_buf, uint pred_op) {
  ulong val = pred_buf[0];
  return (pred_op == 0u) ? (val == 0ul) : (val != 0ul);
}

[[kernel]] void cs_predicate_draw(
    device const ulong *pred_buf [[buffer(0)]],
    device uint *out_args [[buffer(1)]],
    constant DXMTPredicateDrawParams &p [[buffer(2)]]
) {
  bool skip = dxmt_pred_skip(pred_buf, p.pred_op);
  out_args[0] = p.a0;
  out_args[1] = skip ? 0u : p.a1;
  out_args[2] = p.a2;
  out_args[3] = p.a3;
}

[[kernel]] void cs_predicate_draw_indexed(
    device const ulong *pred_buf [[buffer(0)]],
    device uint *out_args [[buffer(1)]],
    constant DXMTPredicateDrawParams &p [[buffer(2)]]
) {
  bool skip = dxmt_pred_skip(pred_buf, p.pred_op);
  out_args[0] = p.a0;
  out_args[1] = skip ? 0u : p.a1;
  out_args[2] = p.a2;
  out_args[3] = p.a3;
  out_args[4] = p.a4;
}

[[kernel]] void cs_predicate_dispatch(
    device const ulong *pred_buf [[buffer(0)]],
    device uint *out_args [[buffer(1)]],
    constant DXMTPredicateDrawParams &p [[buffer(2)]]
) {
  bool skip = dxmt_pred_skip(pred_buf, p.pred_op);
  out_args[0] = skip ? 0u : p.a0;
  out_args[1] = skip ? 0u : p.a1;
  out_args[2] = skip ? 0u : p.a2;
}

[[kernel]] void cs_predicate_copy_buffer(
    device const ulong *pred_buf [[buffer(0)]],
    device const uchar *src [[buffer(1)]],
    device uchar *dst [[buffer(2)]],
    constant DXMTPredicateDrawParams &p [[buffer(3)]],
    uint gid [[thread_position_in_grid]]
) {
  if (dxmt_pred_skip(pred_buf, p.pred_op))
    return;
  ulong count = ulong(p.a0) | (ulong(p.a1) << 32);
  ulong base = ulong(gid) * 16ul;
  for (uint k = 0; k < 16u && (base + k) < count; k++) {
    dst[base + k] = src[base + k];
  }
}

struct DXMTResolveMSAARegionParams {
  uint src_x, src_y, dst_x, dst_y;
  uint width, height;
  uint mode;
  uint _pad;
};

[[kernel]] void cs_resolve_msaa_float(
    texture2d_ms<float, access::read> src [[texture(0)]],
    texture2d<float, access::write> dst [[texture(1)]],
    constant DXMTResolveMSAARegionParams &p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]
) {
  if (gid.x >= p.width || gid.y >= p.height)
    return;
  uint samples = src.get_num_samples();
  uint2 sc = uint2(p.src_x + gid.x, p.src_y + gid.y);
  float4 acc = src.read(sc, 0);
  if (p.mode == 0u) {
    for (uint s = 1; s < samples; s++)
      acc += src.read(sc, s);
    acc /= float(max(samples, 1u));
  } else if (p.mode == 1u) {
    for (uint s = 1; s < samples; s++)
      acc = min(acc, src.read(sc, s));
  } else {
    for (uint s = 1; s < samples; s++)
      acc = max(acc, src.read(sc, s));
  }
  dst.write(acc, uint2(p.dst_x + gid.x, p.dst_y + gid.y));
}

[[kernel]] void cs_resolve_msaa_uint(
    texture2d_ms<uint, access::read> src [[texture(0)]],
    texture2d<uint, access::write> dst [[texture(1)]],
    constant DXMTResolveMSAARegionParams &p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]
) {
  if (gid.x >= p.width || gid.y >= p.height)
    return;
  uint samples = src.get_num_samples();
  uint2 sc = uint2(p.src_x + gid.x, p.src_y + gid.y);
  uint4 acc = src.read(sc, 0);
  if (p.mode == 1u) {
    for (uint s = 1; s < samples; s++)
      acc = min(acc, src.read(sc, s));
  } else if (p.mode == 2u) {
    for (uint s = 1; s < samples; s++)
      acc = max(acc, src.read(sc, s));
  }
  dst.write(acc, uint2(p.dst_x + gid.x, p.dst_y + gid.y));
}

[[kernel]] void cs_resolve_msaa_depth(
    depth2d_ms<float, access::read> src [[texture(0)]],
    texture2d<float, access::write> dst [[texture(1)]],
    constant DXMTResolveMSAARegionParams &p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]
) {
  if (gid.x >= p.width || gid.y >= p.height)
    return;
  uint samples = src.get_num_samples();
  uint2 sc = uint2(p.src_x + gid.x, p.src_y + gid.y);
  float acc = src.read(sc, 0);
  if (p.mode == 0u) {
    for (uint s = 1; s < samples; s++)
      acc += src.read(sc, s);
    acc /= float(max(samples, 1u));
  } else if (p.mode == 1u) {
    for (uint s = 1; s < samples; s++)
      acc = min(acc, src.read(sc, s));
  } else {
    for (uint s = 1; s < samples; s++)
      acc = max(acc, src.read(sc, s));
  }
  dst.write(float4(acc, acc, acc, acc), uint2(p.dst_x + gid.x, p.dst_y + gid.y));
}

struct DXMTPrepareEmulatedIndirectParams {
  ulong index_buf_va;
  uint cmd_index;
  uint is_indexed;
  uint divisor;
  uint is_tess;
  uint index_fmt;
  uint max_count;
  uint has_count_buf;
  uint has_pred_buf;
  uint pred_op;
};

struct DXMTDynIBArgs {
  uint vertex_or_idx_count;
  uint instance_count;
  uint start_vertex_or_idx;
  int base_vertex;
  uint start_instance;
  uint index_format;
  ulong index_buffer;
};

[[kernel]] void cs_prepare_emulated_indirect_draw(
    device const uint *in_args [[buffer(0)]],
    device const uint *count_buf [[buffer(1)]],
    device const ulong *pred_buf [[buffer(2)]],
    device DXMTDynIBArgs *out_dyn_args [[buffer(3)]],
    device uint *out_mesh_tg [[buffer(4)]],
    constant DXMTPrepareEmulatedIndirectParams &p [[buffer(5)]]
) {
  uint actual_count = p.has_count_buf ? min(count_buf[0], p.max_count) : p.max_count;
  bool skip = (p.cmd_index >= actual_count);
  if (!skip && p.has_pred_buf) {
    ulong pv = pred_buf[0];
    skip = (p.pred_op == 0u) ? (pv == 0ul) : (pv != 0ul);
  }
  uint v_count = in_args[0];
  uint inst_count = in_args[1];
  uint start_loc = in_args[2];
  int base_v = p.is_indexed ? int(in_args[3]) : 0;
  uint start_inst = p.is_indexed ? in_args[4] : in_args[3];

  out_dyn_args[0].vertex_or_idx_count = v_count;
  out_dyn_args[0].instance_count = inst_count;
  out_dyn_args[0].start_vertex_or_idx = start_loc;
  out_dyn_args[0].base_vertex = base_v;
  out_dyn_args[0].start_instance = start_inst;
  out_dyn_args[0].index_format = p.index_fmt;
  out_dyn_args[0].index_buffer = p.index_buf_va;

  if (skip || v_count == 0u || inst_count == 0u) {
    out_mesh_tg[0] = 0u;
    out_mesh_tg[1] = 0u;
    out_mesh_tg[2] = 0u;
  } else {
    uint div = max(p.divisor, 1u);
    uint gx = p.is_tess ? (((v_count / div) > 0u) ? (v_count / div) : 1u) : (((v_count - 1u) / div) + 1u);
    out_mesh_tg[0] = gx;
    out_mesh_tg[1] = inst_count;
    out_mesh_tg[2] = 1u;
  }
}

struct DXMTRTConvertInstancesParams {
  uint max_instances;
  uint is_array_of_ptrs;
  uint has_sidecar;
  uint _pad;
};

static inline ulong dxmt_va_lookup(device const ulong2 *va_table, ulong va) {
  if (va == 0ul)
    return 0ul;
  ulong h = (va >> 8) ^ (va >> 24);
  h *= 0x9E3779B97F4A7C15ul;
  uint idx = uint(h ^ (h >> 32)) & 0xFFFFu;
  for (uint step = 0; step < 256u; step++) {
    ulong2 e = va_table[(idx + step) & 0xFFFFu];
    if (e.x == va)
      return e.y;
    if (e.x == 0ul)
      return 0ul;
  }
  return 0ul;
}

[[kernel]] void cs_rt_convert_instances(
    device const uchar *src_buf [[buffer(0)]],
    device const ulong2 *va_table [[buffer(1)]],
    device uchar *dst_buf [[buffer(2)]],
    device uint *sidecar [[buffer(3)]],
    device uint *out_count [[buffer(4)]],
    constant DXMTRTConvertInstancesParams &p [[buffer(5)]],
    uint gid [[thread_position_in_grid]]
) {
  if (gid == 0u)
    out_count[0] = p.max_instances;
  if (gid >= p.max_instances)
    return;

  device const uint *src_u = nullptr;
  if (p.is_array_of_ptrs) {
    device const ulong *ptr_arr = reinterpret_cast<device const ulong *>(src_buf);
    src_u = reinterpret_cast<device const uint *>(ptr_arr[gid]);
  } else {
    src_u = reinterpret_cast<device const uint *>(src_buf + ulong(gid) * 64ul);
  }

  device uint *dst_u = reinterpret_cast<device uint *>(dst_buf + ulong(gid) * 72ul);
  if (!src_u) {
    for (uint k = 0; k < 18u; k++)
      dst_u[k] = 0u;
    if (p.has_sidecar)
      sidecar[gid] = 0u;
    return;
  }

  // Transpose D3D12 3x4 row-major transform -> Metal packed 4x3 column-major
  dst_u[0] = src_u[0]; dst_u[1]  = src_u[4]; dst_u[2]  = src_u[8];
  dst_u[3] = src_u[1]; dst_u[4]  = src_u[5]; dst_u[5]  = src_u[9];
  dst_u[6] = src_u[2]; dst_u[7]  = src_u[6]; dst_u[8]  = src_u[10];
  dst_u[9] = src_u[3]; dst_u[10] = src_u[7]; dst_u[11] = src_u[11];

  uint w12 = src_u[12];
  uint w13 = src_u[13];
  uint instance_id = w12 & 0xFFFFFFu;
  uint mask = (w12 >> 24) & 0xFFu;
  uint contrib = w13 & 0xFFFFFFu;
  uint flags = (w13 >> 24) & 0xFFu;
  ulong blas_va = ulong(src_u[14]) | (ulong(src_u[15]) << 32);
  ulong as_id = dxmt_va_lookup(va_table, blas_va);
  if (as_id == 0ul)
    mask = 0u;

  dst_u[12] = flags & 0xFu; // MTLAccelerationStructureInstanceOptions
  dst_u[13] = mask;
  dst_u[14] = 0u; // intersectionFunctionTableOffset
  dst_u[15] = instance_id;
  dst_u[16] = uint(as_id & 0xFFFFFFFFul);
  dst_u[17] = uint(as_id >> 32);

  if (p.has_sidecar)
    sidecar[gid] = contrib;
}

struct DXMTRTWriteU64Params {
  uint lo;
  uint hi;
};

[[kernel]] void cs_rt_write_u64(
    device uint *dst [[buffer(0)]],
    constant DXMTRTWriteU64Params &p [[buffer(1)]]
) {
  dst[0] = p.lo;
  dst[1] = p.hi;
}

/* Value changes of acceleration structure table keys, in the GPU's order (see VATableWrites). Probes like
 * dxmt_va_lookup; a key that is not found (the table was rebuilt on the CPU since) is left alone. */
struct DXMTRTSetVASlotsParams {
  ulong key[2];
  ulong val[2];
  uint count;
};

[[kernel]] void cs_rt_set_va_slots(
    device ulong2 *va_table [[buffer(0)]],
    constant DXMTRTSetVASlotsParams &p [[buffer(1)]]
) {
  for (uint i = 0; i < p.count && i < 2u; i++) {
    ulong va = p.key[i];
    if (va == 0ul)
      continue;
    ulong h = (va >> 8) ^ (va >> 24);
    h *= 0x9E3779B97F4A7C15ul;
    uint idx = uint(h ^ (h >> 32)) & 0xFFFFu;
    for (uint step = 0; step < 256u; step++) {
      device ulong2 &e = va_table[(idx + step) & 0xFFFFu];
      if (e.x == va) {
        e.y = p.val[i];
        break;
      }
      if (e.x == 0ul)
        break;
    }
  }
}

struct DXMTRTWriteHeaderParams {
  uint words[16]; // 64 bytes
};

[[kernel]] void cs_rt_write_header(
    device uint *dst [[buffer(0)]],
    constant DXMTRTWriteHeaderParams &p [[buffer(1)]]
) {
  for (uint i = 0; i < 16u; i++)
    dst[i] = p.words[i];
}

/* MetalFX temporal scalers pass bad input on: a single infinite pixel with auto exposure turns the whole output
 * black and the exposure takes dozens of frames to come back, NaN and negative values leave black spots. DLSS
 * tolerates them, so they are replaced (by the finite neighbours) before the scaler reads the colour. The exponent
 * bits are tested directly: fast math may assume that isfinite() is always true. */
static bool dxmt_finite3(float3 c) {
  return all((as_type<uint3>(c) & 0x7f800000u) != 0x7f800000u);
}

[[kernel]] void cs_upscale_sanitize(
    texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
    uint2 g [[thread_position_in_grid]]
) {
  float4 c = src.read(g);
  if (!dxmt_finite3(c.rgb)) {
    float3 sum = 0;
    float n = 0;
    const int2 near[4] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1)};
    for (int i = 0; i < 4; i++) {
      int2 q = clamp(int2(g) + near[i], int2(0), int2(src.get_width() - 1, src.get_height() - 1));
      float3 v = src.read(uint2(q)).rgb;
      if (dxmt_finite3(v)) {
        sum += v;
        n += 1.0f;
      }
    }
    c.rgb = n > 0.0f ? sum / n : float3(0.0f);
  }
  c.rgb = clamp(c.rgb, 0.0f, 64000.0f);
  if ((as_type<uint>(c.a) & 0x7f800000u) == 0x7f800000u)
    c.a = 1.0f;
  dst.write(c, g);
}

/* Frame generation: motion vectors for MetalFX in pixels. DLSS-G marks pixels without a motion vector with
 * DLSSG.MvecInvalidValue (-FLT_MAX, -inf once stored in a half texture); those get the camera motion that the
 * depth and DLSSG.ClipToPrevClip (row vector * matrix) give, the rest are scaled to pixels like MetalFX would. */
struct DXMTFGMotionParams {
  float4 clip_to_prev_clip[4]; // matrix rows: prev = v.x * r0 + v.y * r1 + v.z * r2 + v.w * r3 (row vector * M)
  float2 scale;
  float invalid_value;
  uint has_matrix;
  uint width, height;
  uint mv_x, mv_y;
  uint depth_x, depth_y;
  uint pad0, pad1;
};

static float2 dxmt_fg_motion(float2 mv, float depth, uint2 gid, constant DXMTFGMotionParams &p) {
  /* -FLT_MAX turns into -inf in a half texture, or into -65504 where the store saturates */
  bool invalid = !(isfinite(mv.x) && isfinite(mv.y)) || mv.x <= p.invalid_value * 0.5f ||
                 mv.y <= p.invalid_value * 0.5f || (p.invalid_value < -65000.0f && (mv.x <= -65000.0f || mv.y <= -65000.0f));
  if (!invalid)
    return mv * p.scale;
  if (p.has_matrix == 0u)
    return float2(0.0f);
  float2 ndc = float2((float(gid.x) + 0.5f) / float(p.width) * 2.0f - 1.0f,
                      1.0f - (float(gid.y) + 0.5f) / float(p.height) * 2.0f);
  float4 prev = ndc.x * p.clip_to_prev_clip[0] + ndc.y * p.clip_to_prev_clip[1] + depth * p.clip_to_prev_clip[2] +
               p.clip_to_prev_clip[3];
  if (!(abs(prev.w) > 1.0e-20f))
    return float2(0.0f);
  float2 prev_ndc = prev.xy / prev.w;
  float2 px = float2((prev_ndc.x - ndc.x) * 0.5f * float(p.width), -(prev_ndc.y - ndc.y) * 0.5f * float(p.height));
  return all(isfinite(px)) ? px : float2(0.0f);
}

/* where the motion vector of a pixel points into a place the previous frame showed something else in front of it (the
   road under a car that drives with the camera: the vector of the road below the bumper points up into the car), the
   interpolator would fetch that foreground and draw a second copy of it. Such disoccluded pixels take the motion of the
   foreground instead. "Foreground" is a surface at the target that moves unlike the static scene (its motion differs
   from what ClipToPrevClip gives) and is nearer than this pixel was in the previous frame. */
static float2 dxmt_fg_static_motion(uint2 gid, float depth, constant DXMTFGMotionParams &p, thread float &prev_depth) {
  float2 ndc = float2((float(gid.x) + 0.5f) / float(p.width) * 2.0f - 1.0f,
                      1.0f - (float(gid.y) + 0.5f) / float(p.height) * 2.0f);
  float4 prev = ndc.x * p.clip_to_prev_clip[0] + ndc.y * p.clip_to_prev_clip[1] + depth * p.clip_to_prev_clip[2] +
               p.clip_to_prev_clip[3];
  if (!(abs(prev.w) > 1.0e-20f)) { prev_depth = depth; return float2(0.0f); }
  prev_depth = prev.z / prev.w;
  float2 pn = prev.xy / prev.w;
  return float2((pn.x - ndc.x) * 0.5f * float(p.width), -(pn.y - ndc.y) * 0.5f * float(p.height));
}

struct DXMTFGReadMV {
  texture2d<float, access::read> t;
  uint2 off;
  float2 operator()(uint2 c) const { return t.read(c + off).xy; }
};
struct DXMTFGReadDepth {
  depth2d<float, access::read> t;
  uint2 off;
  float operator()(uint2 c) const { return t.read(c + off); }
};
struct DXMTFGReadDepthColor {
  texture2d<float, access::read> t;
  uint2 off;
  float operator()(uint2 c) const { return t.read(c + off).x; }
};

template <typename ReadDepth>
static float2 dxmt_fg_fixed_motion(uint2 gid, constant DXMTFGMotionParams &p, DXMTFGReadMV read_mv, ReadDepth read_depth) {
  float d = read_depth(gid);
  float2 m = dxmt_fg_motion(read_mv(gid), d, gid, p);
  if (p.has_matrix == 0u)
    return m;
  /* p.pad1 (live.txt fg_fix): 0 no disocclusion fix, 1 one tap at the end of the vector, 2 also two pixels to each
     side of it (thin foreground: mirrors, wing stays), 3 also at three quarters of the vector, 4 like 1 but only for
     foreground that stays put on screen (the player's car, which the camera follows): other traffic keeps its own
     vectors, which the interpolator handles, and the road beside it is not dragged along with it */
  uint mode = p.pad1 & 0xffu;
  /* mode 4: how far the foreground may move on screen, as a fraction of this pixel's motion (live.txt fg_pin_ratio) */
  float pin_ratio = float((p.pad1 >> 8) & 0xffu) / 100.0f;
  if (mode == 0u)
    return m;
  float prev_depth;
  dxmt_fg_static_motion(gid, d, p, prev_depth);
  bool reversed = p.pad0 != 0u;
  float best_d = prev_depth;
  float2 best_m = m;
  bool found = false;
  uint nfr = mode == 3u ? 2u : 1u, noff = (mode == 2u || mode == 3u) ? 5u : 1u;
  float m_len = metal::sqrt(m.x * m.x + m.y * m.y);
  const float fr[2] = {1.0f, 0.75f};
  const int2 off[5] = {int2(0, 0), int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2)};
  for (uint i = 0; i < nfr; i++) {
    for (uint j = 0; j < noff; j++) {
      int2 qi = int2(round(float2(gid) + m * fr[i])) + off[j];
      uint2 q = uint2(clamp(qi, int2(0), int2(int(p.width) - 1, int(p.height) - 1)));
      float dq = read_depth(q);
      bool nearer = reversed ? dq > best_d * 1.05f : dq < best_d * 0.95f;
      if (!nearer)
        continue;
      float2 mq = dxmt_fg_motion(read_mv(q), dq, q, p);
      float unused;
      float2 sq = dxmt_fg_static_motion(q, dq, p, unused);
      float2 dm = mq - sq;
      bool moving = metal::sqrt(dm.x * dm.x + dm.y * dm.y) > max(4.0f, 0.2f * metal::sqrt(sq.x * sq.x + sq.y * sq.y));
      bool pinned = mode != 4u || metal::sqrt(mq.x * mq.x + mq.y * mq.y) < max(6.0f, pin_ratio * m_len);
      if (moving && pinned && all(isfinite(mq))) {
        best_d = dq;
        best_m = mq;
        found = true;
      }
    }
  }
  return found ? best_m : m;
}

[[kernel]] void cs_fg_fix_motion_depth(
    texture2d<float, access::read> mv [[texture(0)]],
    depth2d<float, access::read> depth [[texture(1)]],
    texture2d<float, access::write> dst [[texture(2)]],
    texture2d<float, access::write> raw [[texture(3)]],
    texture2d<float, access::write> depth_copy [[texture(4)]],
    constant DXMTFGMotionParams &p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]
) {
  if (gid.x >= p.width || gid.y >= p.height)
    return;
  DXMTFGReadMV read_mv{mv, uint2(p.mv_x, p.mv_y)};
  DXMTFGReadDepth read_depth{depth, uint2(p.depth_x, p.depth_y)};
  dst.write(float4(dxmt_fg_fixed_motion(gid, p, read_mv, read_depth), 0.0f, 0.0f), gid);
  float d = read_depth(gid);
  raw.write(float4(dxmt_fg_motion(read_mv(gid), d, gid, p), 0.0f, 0.0f), gid);
  depth_copy.write(float4(d), gid);
}

[[kernel]] void cs_fg_fix_motion_color(
    texture2d<float, access::read> mv [[texture(0)]],
    texture2d<float, access::read> depth [[texture(1)]],
    texture2d<float, access::write> dst [[texture(2)]],
    texture2d<float, access::write> raw [[texture(3)]],
    texture2d<float, access::write> depth_copy [[texture(4)]],
    constant DXMTFGMotionParams &p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]
) {
  if (gid.x >= p.width || gid.y >= p.height)
    return;
  DXMTFGReadMV read_mv{mv, uint2(p.mv_x, p.mv_y)};
  DXMTFGReadDepthColor read_depth{depth, uint2(p.depth_x, p.depth_y)};
  dst.write(float4(dxmt_fg_fixed_motion(gid, p, read_mv, read_depth), 0.0f, 0.0f), gid);
  float d = read_depth(gid);
  raw.write(float4(dxmt_fg_motion(read_mv(gid), d, gid, p), 0.0f, 0.0f), gid);
  depth_copy.write(float4(d), gid);
}

/* Frame generation, second interpolator. MetalFX only sees the current depth and vectors, so where the previous frame
 * shows something else in front (behind a car, thin posts, lane markings next to them) it draws a second copy. Here
 * every current pixel is moved half a vector to the in-between frame (nearest surface wins), each output pixel tries a
 * few such vectors against both frames and both depth buffers, and the result replaces MetalFX's only where the two
 * frames confirm it (cs_fg_own_fuse). Motion textures hold pixels of their own size, current -> previous. */
struct DXMTFGOwnParams {
  float c2p[16];
  uint2 mv_size;
  uint2 color_size;
  uint reversed;
  float diff_lo, diff_hi; /* score of a surface seen in one frame only; colour disagreement that stops blending */
  float occ_tol;          /* relative depth margin for "something nearer covers this point" */
  float conf_lo, conf_hi, conf_one;
};

static float dxmt_fg_nearness(float d, uint reversed) { return reversed ? d : 1.0f - d; }

static float dxmt_fg_static_motion_depth(float2 q, float d, constant DXMTFGOwnParams &p, thread float2 &m) {
  float2 size = float2(p.mv_size);
  float2 ndc = float2((q.x + 0.5f) / size.x * 2.0f - 1.0f, 1.0f - (q.y + 0.5f) / size.y * 2.0f);
  constant float4 *r = (constant float4 *)p.c2p;
  float4 prev = ndc.x * r[0] + ndc.y * r[1] + d * r[2] + r[3];
  if (!(abs(prev.w) > 1.0e-20f)) { m = 0; return d; }
  float2 pn = prev.xy / prev.w;
  m = float2((pn.x - ndc.x) * 0.5f * size.x, -(pn.y - ndc.y) * 0.5f * size.y);
  return prev.z / prev.w;
}

/* splat key: depth in about 1.5 % steps (14 bits), then how close the moved pixel centre lands (8 bits) */
static uint dxmt_fg_splat_key(float nearness_value, float2 target, float2 mid) {
  float close = saturate(1.0f - 0.7f * length(target - mid));
  return ((as_type<uint>(max(nearness_value, 0.0f)) >> 17) << 8) + uint(254.0f * close) + 1u;
}

[[kernel]] void cs_fg_own_clear(device uint *keys [[buffer(0)]], constant DXMTFGOwnParams &p [[buffer(2)]],
                                uint2 g [[thread_position_in_grid]]) {
  keys[g.y * p.mv_size.x + g.x] = 0u;
}

template <bool WriteIndex>
static void dxmt_fg_splat(float2 m, float depth, uint2 g, device atomic_uint *keys, device atomic_uint *ids,
                          constant DXMTFGOwnParams &p) {
  if (!all(isfinite(m)))
    return;
  float2 mid = float2(g) + 0.5f * m;
  if (!all(abs(mid) < 1.0e7f))
    return;
  int2 base = int2(floor(mid));
  float n = dxmt_fg_nearness(depth, p.reversed);
  for (int y = 0; y < 2; y++)
    for (int x = 0; x < 2; x++) {
      int2 t = base + int2(x, y);
      if (any(t < 0) || any(t >= int2(p.mv_size)))
        continue;
      float2 e = abs(float2(t) - mid);
      if (max(e.x, e.y) >= 1.0f)
        continue;
      uint key = dxmt_fg_splat_key(n, float2(t), mid), at = t.y * p.mv_size.x + t.x;
      if (!WriteIndex)
        atomic_fetch_max_explicit(keys + at, key, memory_order_relaxed);
      else if (atomic_load_explicit(keys + at, memory_order_relaxed) == key)
        atomic_store_explicit(ids + at, g.y * p.mv_size.x + g.x, memory_order_relaxed);
    }
}

/* two passes instead of one 64-bit atomic (M1 has none): keys first, then whoever owns a key leaves its position */
[[kernel]] void cs_fg_own_splat_key(
    texture2d<float, access::read> mv [[texture(0)]], texture2d<float, access::read> depth [[texture(1)]],
    device atomic_uint *keys [[buffer(0)]], device atomic_uint *ids [[buffer(1)]], constant DXMTFGOwnParams &p [[buffer(2)]],
    uint2 g [[thread_position_in_grid]]) {
  dxmt_fg_splat<false>(mv.read(g).xy, depth.read(g).x, g, keys, ids, p);
}

[[kernel]] void cs_fg_own_splat_index(
    texture2d<float, access::read> mv [[texture(0)]], texture2d<float, access::read> depth [[texture(1)]],
    device atomic_uint *keys [[buffer(0)]], device atomic_uint *ids [[buffer(1)]], constant DXMTFGOwnParams &p [[buffer(2)]],
    uint2 g [[thread_position_in_grid]]) {
  dxmt_fg_splat<true>(mv.read(g).xy, depth.read(g).x, g, keys, ids, p);
}

static float3 dxmt_fg_catmull(texture2d<float, access::sample> t, float2 pos) {
  constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_edge);
  float2 c = floor(pos - 0.5f) + 0.5f, f = pos - c;
  float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f)), w1 = 1.0f + f * f * (-2.5f + 1.5f * f),
         w2 = f * (0.5f + f * (2.0f - 1.5f * f)), w3 = f * f * (-0.5f + 0.5f * f);
  float2 w12 = w1 + w2, t0 = c - 1.0f, t3 = c + 2.0f, t12 = c + w2 / w12;
  float3 r = t.sample(s, float2(t12.x, t0.y)).rgb * (w12.x * w0.y) + t.sample(s, float2(t0.x, t12.y)).rgb * (w0.x * w12.y) +
             t.sample(s, float2(t12.x, t12.y)).rgb * (w12.x * w12.y) + t.sample(s, float2(t3.x, t12.y)).rgb * (w3.x * w12.y) +
             t.sample(s, float2(t12.x, t3.y)).rgb * (w12.x * w3.y);
  float w = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  return max(r / w, 0.0f);
}

struct DXMTFGCand { float2 m; float n_cur, n_prv; float bias; };

[[kernel]] void cs_fg_own_interp(
    texture2d<float, access::sample> cur [[texture(0)]], texture2d<float, access::sample> prv [[texture(1)]],
    texture2d<float, access::read> mv [[texture(2)]], texture2d<float, access::read> dcur [[texture(3)]],
    texture2d<float, access::read> dprv [[texture(4)]], texture2d<float, access::write> out [[texture(5)]],
    texture2d<float, access::write> conf [[texture(6)]],
    device const uint *keys [[buffer(0)]], device const uint *ids [[buffer(1)]], constant DXMTFGOwnParams &p [[buffer(2)]], uint2 g [[thread_position_in_grid]]) {
  constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_edge);
  float2 mvs = float2(p.mv_size), cs = float2(p.color_size), to_color = cs / mvs;
  float2 pos = (float2(g) + 0.5f) / to_color;          // in motion texture pixels, pixel centres at .5
  int2 hi = int2(p.mv_size) - 1;
  int2 t = clamp(int2(pos), int2(0), hi);

  uint2 own_idx = uint2(t);
  auto from_pixel = [&](uint idx, float bias) {
    idx = min(idx, p.mv_size.x * p.mv_size.y - 1u);
    uint2 src = uint2(idx % p.mv_size.x, idx / p.mv_size.x);
    float2 m = mv.read(src).xy;
    if (!all(isfinite(m))) m = 0;
    float d = dcur.read(src).x;
    float2 sm;
    float expected = dxmt_fg_static_motion_depth(float2(src), d, p, sm);
    bool is_static = length(m - sm) < max(2.0f, 0.1f * length(sm));
    return DXMTFGCand{m, dxmt_fg_nearness(d, p.reversed), dxmt_fg_nearness(is_static ? expected : d, p.reversed), bias};
  };
  auto covered = [&](texture2d<float, access::read> dt, float2 at, float nn) {
    int2 base = int2(floor(at - 0.5f));
    float far_n = INFINITY;
    for (int y = 0; y < 2; y++)
      for (int x = 0; x < 2; x++)
        far_n = min(far_n, dxmt_fg_nearness(dt.read(uint2(clamp(base + int2(x, y), int2(0), hi))).x, p.reversed));
    return far_n > nn * (1.0f + p.occ_tol) + 1.0e-7f;
  };
  float2 bm = 0;
  float best = INFINITY, best_err = 1.0f;
  bool bva = false, bvb = false;
  auto consider = [&](DXMTFGCand cd, float order) {
    float2 a = pos - 0.5f * cd.m, b = pos + 0.5f * cd.m;
    bool va = all(a >= 0.0f) && all(a < mvs) && !covered(dcur, a, cd.n_cur);
    bool vb = all(b >= 0.0f) && all(b < mvs) && !covered(dprv, b, cd.n_prv);
    float score;
    if (va && vb) {
      float e = 0;
      const float2 tap[5] = {float2(0, 0), float2(3, 1), float2(-1, 3), float2(-3, -1), float2(1, -3)};
      float lum = 0;
      for (int k = 0; k < 5; k++) {
        float3 ac = cur.sample(s, a * to_color + tap[k]).rgb;
        float3 d = abs(ac - prv.sample(s, b * to_color + tap[k]).rgb);
        e += (d.x + d.y + d.z) / 3.0f;
        if (k == 0) lum = dot(ac, float3(0.3f, 0.6f, 0.1f));
      }
      score = e / 5.0f / (0.15f + lum) * 0.5f;
    } else if (va || vb) {
      score = p.diff_lo;      // seen in one frame only
    } else {
      score = 1.0f + order * 0.01f;
    }
    if (score + cd.bias < best) { best = score + cd.bias; best_err = score; bm = cd.m; bva = va; bvb = vb; }
  };

  // 1: the nearest surface that moves through this midpoint pixel
  uint at_idx = t.y * p.mv_size.x + t.x;
  uint key = keys[at_idx], key_src = key ? ids[at_idx] : 0u;
  if (key) consider(from_pixel(key_src, 0.0f), 0.0f);
  if (!(bva && bvb && best_err < p.conf_lo)) {
    // 2: the farthest surface moving through the neighbourhood (background next to an edge, or around a hole)
    uint far_at = 0;
    uint far_z = 0xffffffffu;
    const int2 dir[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
    for (int k = 0; k < 8; k++)
      for (int r = key ? 8 : 1; r <= 128; r *= 2) {
        int2 q = t + dir[k] * r;
        if (any(q < 0) || any(q > hi)) break;
        uint qi = q.y * p.mv_size.x + q.x, v = keys[qi];
        if (v == 0) continue;
        if ((v >> 8) < far_z) { far_z = v >> 8; far_at = qi; }
        if (!key || r >= 32) break;
      }
    if (far_z != 0xffffffffu && (!key || ids[far_at] != key_src)) consider(from_pixel(ids[far_at], key ? 0.06f : 0.0f), 1.0f);
    // 3: winners a few pixels away: thin geometry and ragged edges pick the vector that explains both frames
    const int2 near[4] = {int2(3, 0), int2(-3, 0), int2(0, 3), int2(0, -3)};
    for (int k = 0; k < 4; k++) {
      int2 q = clamp(t + near[k], int2(0), hi);
      uint qi = q.y * p.mv_size.x + q.x;
      if (keys[qi] != 0 && (!key || ids[qi] != key_src)) consider(from_pixel(ids[qi], 0.04f), 2.0f);
    }
    // 4: this pixel's own vector (surfaces that barely move relative to the screen)
    consider(from_pixel(own_idx.y * p.mv_size.x + own_idx.x, 0.08f), 3.0f);
    // 5: camera motion of the background depth seen here
    float2 sm;
    float d = dcur.read(own_idx).x;
    float expected = dxmt_fg_static_motion_depth(pos - 0.5f, d, p, sm);
    consider(DXMTFGCand{sm, dxmt_fg_nearness(d, p.reversed), dxmt_fg_nearness(expected, p.reversed), 0.08f}, 4.0f);
  }

  float2 m = bm;
  float2 a = pos - 0.5f * m, b = pos + 0.5f * m;
  float3 ca = dxmt_fg_catmull(cur, a * to_color), cb = dxmt_fg_catmull(prv, b * to_color);
  float wa = bva ? 1.0f : 0.0f, wb = bvb ? 1.0f : 0.0f;
  if (!bva && !bvb) {
    // seen in neither frame (leaving the screen behind something): the current frame smeared along the part of the
    // path that stays on screen, which reads as motion blur
    float2 away = -0.5f * m, room = select(pos, mvs - pos, away > 0.0f);
    float2 f = room / max(abs(away), float2(1.0e-3f));
    float k = saturate(min(f.x, f.y));
    float3 sum = 0;
    for (int i = 0; i < 5; i++)
      sum += dxmt_fg_catmull(cur, (pos + away * k * (0.35f + 0.65f * float(i) / 4.0f)) * to_color);
    out.write(float4(sum / 5.0f, 1), g);
    conf.write(float4(0), g);
    return;
  }
  float3 df = abs(ca - cb);
  float dis = smoothstep(p.diff_hi, p.diff_hi * 3.0f, max(df.x, max(df.y, df.z)));
  if (wa >= wb) wb *= 1.0f - dis; else wa *= 1.0f - dis;
  out.write(float4((ca * wa + cb * wb) / (wa + wb), 1), g);
  conf.write(float4(bva && bvb ? 1.0f - smoothstep(p.conf_lo, p.conf_hi, best_err) : p.conf_one), g);
}

/* own result where it is confirmed by both frames, MetalFX elsewhere (confidence softened over 5x5 to hide seams),
 * then the HUD of the real frame on top when the game hands it over already composited (backbuffer != HUD-less) */
[[kernel]] void cs_fg_own_fuse(
    texture2d<float, access::read> fx [[texture(0)]], texture2d<float, access::read> own [[texture(1)]],
    texture2d<float, access::read> conf [[texture(2)]], texture2d<float, access::read> backbuffer [[texture(3)]],
    texture2d<float, access::read> hudless [[texture(4)]], texture2d<float, access::write> out [[texture(5)]],
    constant uint2 &flags [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { /* paste the HUD, use own result */
  int2 hi = int2(conf.get_width(), conf.get_height()) - 1;
  float c = 0;
  if (!flags.y) { /* no history yet: MetalFX alone */
    float4 f = fx.read(g);
    if (flags.x) {
      float4 bb = backbuffer.read(g);
      float3 diff = bb.rgb - hudless.read(g).rgb;
      if (max(abs(diff.x), max(abs(diff.y), abs(diff.z))) > 0.004f)
        f.rgb = bb.rgb;
    }
    out.write(float4(f.rgb, 1.0f), g);
    return;
  }
  const int2 tap[9] = {int2(0, 0), int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2), int2(2, 2), int2(-2, 2), int2(2, -2), int2(-2, -2)};
  for (int i = 0; i < 9; i++)
    c += conf.read(uint2(clamp(int2(g) + tap[i], int2(0), hi))).x;
  c = min(c / 9.0f, conf.read(g).x + 0.25f);
  float4 r = float4(mix(fx.read(g).rgb, own.read(g).rgb, c), 1.0f);
  if (flags.x) {
    float4 bb = backbuffer.read(g);
    float3 diff = bb.rgb - hudless.read(g).rgb;
    float d = max(abs(diff.x), max(abs(diff.y), abs(diff.z)));
    if (d > 0.004f) /* translucent HUD keeps the moving scene under it, opaque HUD is copied */
      r.rgb = mix(saturate(r.rgb + diff), bb.rgb, smoothstep(0.02f, 0.15f, d));
  }
  out.write(r, g);
}
/* DXMT_FG_END */
