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
#include "d3d12_command_allocator.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"

namespace dxmt {

constexpr auto kSharedHeader = R"(
#include <metal_stdlib>

using namespace metal;

struct dxmt_compute_command_data {
  command_buffer cmd_buf;
  ulong max_count;
  device uint * max_count_buffer;
  device char * argument_buffer;
  device ulong * static_samplers;
  device ulong * rootsig_qwords;
  uint rootsig_qwords_stride;
  packed_uint3 tgsize;
  device const ulong * predication_buffer;
  uint predication_op;
  uint predication_pad;
};

struct d3d12_draw_arguments {
  uint vertex_count_per_instance;
  uint instance_count;
  uint start_vertex_location;
  uint start_instance_location;
};

struct d3d12_draw_indexed_arguments {
  uint index_count_per_instance;
  uint instance_count;
  uint start_index_location;
  int base_vertex_location;
  uint start_instance_location;
};

struct d3d12_vertex_buffer_view {
  device void * buffer;
  uint size_in_bytes;
  uint stride_in_bytes;
};

struct d3d12_index_buffer_view {
  device void * buffer;
  uint size_in_bytes;
  uint format;
};

struct d3d12_dispatch_rays_desc {
  ulong raygen_start, raygen_size;
  ulong miss_start, miss_size, miss_stride;
  ulong hitgroup_start, hitgroup_size, hitgroup_stride;
  ulong callable_start, callable_size, callable_stride;
  uint width, height, depth;
};

/* must match RTDispatchArgs (d3d12_state_object.hpp) */
struct dxmt_rt_dispatch_args {
  ulong raygen_record_addr;
  ulong miss_start_addr, miss_size, miss_stride;
  ulong hitgroup_start_addr, hitgroup_size, hitgroup_stride;
  ulong callable_start_addr, callable_size, callable_stride;
  uint width, height, depth, pad;
};

/* ExecuteIndirect(DISPATCH_RAYS): one thread per command writes the dispatch arguments and the threadgroup count
 * that the command list then feeds to the ray generation kernel with an indirect dispatch */
struct dxmt_rays_command_data {
  ulong max_count;
  device uint * max_count_buffer;
  device char * argument_buffer;
  device ulong * rootsig_qwords;
  uint rootsig_qwords_stride;
  uint predication_op;
  device const ulong * predication_buffer;
  device dxmt_rt_dispatch_args * out_args;
  device uint * out_threadgroups;
  uint group_x, group_y;
};

struct dxmt_vertex_buffer {
  device void * buffer;
  uint stride;
  uint length;
};

struct dxmt_dynamic_ib_arguments {
  uint vertex_per_instance;
  uint instance_count;
  uint start_vertex;
  uint base_vertex;
  uint start_instance;
  uint index_format;
  device void * index_buffer;
};

/* a geometry or tessellation draw is a mesh dispatch: how many object threadgroups it takes */
static packed_uint3 mesh_draw_size(bool is_geometry, uint arg1, uint arg2, uint vertex_count, uint instance_count) {
  uint groups;
  if (is_geometry) {
    groups = vertex_count ? (vertex_count - 1) / arg2 + 1 : 0;
  } else {
    uint patches = vertex_count / arg1;
    uint patch_per_group = 32 / arg2;
    groups = patches ? (patches - 1) / patch_per_group + 1 : 0;
  }
  return groups && instance_count ? packed_uint3(groups, instance_count, 1) : packed_uint3(0);
}

struct dxmt_render_command_data {
  command_buffer cmd_buf;
  ulong max_count;
  device uint * max_count_buffer;
  device char * argument_buffer;
  device ulong * static_samplers;
  device ulong * rootsig_qwords;
  uint rootsig_qwords_stride;
  uint primitive_type;
  device char * vertex_buffer;
  device void * index_buffer;
  uint index_buffer_format;
  uint vertex_argbuf_stride;
  device const ulong * predication_buffer;
  uint predication_op;
  uint flags;
  device dxmt_dynamic_ib_arguments * dyn_ib_args;
  device packed_uint3 * mesh_draw_args;
  uint mesh_arg1;
  uint mesh_arg2;
};

)";

class MTLD3D12CommandSignatureImpl : public MTLD3D12Pageable<MTLD3D12CommandSignature> {

public:
  MTLD3D12CommandSignatureImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12CommandSignature>(pDevice) {}

  HRESULT
  Initialize(const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature) {
    std::stringstream source;
    D3D12_INDIRECT_ARGUMENT_TYPE side_effect = ~(D3D12_INDIRECT_ARGUMENT_TYPE){};
    UpdateRootArguments = false;
    UpdateVertexBuffers = false;
    ByteStride = pDesc->ByteStride;
    NumArgumentDescs = pDesc->NumArgumentDescs;
    uint32_t ib_index = ~-0u;

    source << kSharedHeader;

    source << "struct __attribute__ ((packed)) d3d12_arguments {\n";

    for (unsigned i = 0; i < pDesc->NumArgumentDescs; i++) {
      if (~side_effect != 0u)
        return E_INVALIDARG;
      auto &arg = pDesc->pArgumentDescs[i];
      switch (arg.Type) {
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
        side_effect = arg.Type;
        source << "packed_uint3 dispatch;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: {
        side_effect = arg.Type;
        source << "d3d12_draw_arguments draw;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
        side_effect = arg.Type;
        source << "d3d12_draw_indexed_arguments draw_indexed;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: {
        UpdateVertexBuffers = true;
        source << "d3d12_vertex_buffer_view vb_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: {
        if (ib_index != ~0u)
          return E_INVALIDARG;
        ib_index = i;
        source << "d3d12_index_buffer_view ib;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
        UpdateRootArguments = true;
        for (unsigned j = 0; j < arg.Constant.Num32BitValuesToSet; j++) {
          source << "uint constant_" << i << "_" << j << ";\n";
        }
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: {
        UpdateRootArguments = true;
        source << "ulong cb_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: {
        UpdateRootArguments = true;
        source << "ulong srv_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
        UpdateRootArguments = true;
        source << "ulong uav_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: {
        side_effect = arg.Type;
        source << "d3d12_dispatch_rays_desc rays;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: {
        side_effect = arg.Type;
        source << "packed_uint3 dispatch_mesh;\n";
        break;
      }
      default:
        return E_INVALIDARG;
      }
    }
    source << "};\n\n";

    if (~side_effect == 0)
      return E_INVALIDARG;
    bool is_rays = side_effect == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
    bool is_compute = side_effect == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || is_rays;
    CommandType = side_effect;
    UpdateIndexBuffer = ib_index != ~0u;

    if (is_rays) {
      source << "[[kernel]] void resolve_indirect_commands([[thread_position_in_grid]] uint i, "
                "constant dxmt_rays_command_data &command_data [[buffer(0)]]) {\n"
                "if (i >= command_data.max_count) return;\n"
                "uint count = command_data.max_count_buffer ? "
                "min(command_data.max_count_buffer[0], (uint)command_data.max_count) : (uint)command_data.max_count;\n"
                "if (command_data.predication_buffer) {\n"
                "  ulong pv = command_data.predication_buffer[0];\n"
                "  if ((command_data.predication_op == 0u && pv == 0ul) ||\n"
                "      (command_data.predication_op != 0u && pv != 0ul)) {\n"
                "    count = 0u;\n"
                "  }\n"
                "}\n"
                "device uint * tg = command_data.out_threadgroups + i * 3;\n"
                "if (i >= count) { tg[0] = 0; tg[1] = 0; tg[2] = 0; return; }\n"
                "{\n";
      source << "device d3d12_arguments& arg = reinterpret_cast<device d3d12_arguments *>("
                "command_data.argument_buffer + i * "
             << pDesc->ByteStride << ")[0];\n";
      source << "device ulong * rootsig_qwords = command_data.rootsig_qwords + "
                "(i * command_data.rootsig_qwords_stride);\n";
    } else {

    source << "[[kernel]] void resolve_indirect_commands([[thread_position_in_grid]] uint i, constant dxmt_"
           << (is_compute ? "compute" : "render") << "_command_data &command_data [[buffer(30)]]) {\n";

    source << "uint count = command_data.max_count_buffer ? "
              "command_data.max_count_buffer[0] : command_data.max_count;\n";
    source << "if (command_data.predication_buffer) {\n"
              "  ulong pv = command_data.predication_buffer[0];\n"
              "  if ((command_data.predication_op == 0u && pv == 0ul) ||\n"
              "      (command_data.predication_op != 0u && pv != 0ul)) {\n"
              "    count = 0u;\n"
              "  }\n"
              "}\n";
    source << "device d3d12_arguments& arg = reinterpret_cast<device d3d12_arguments *>("
              "command_data.argument_buffer + i * "
           << pDesc->ByteStride << ")[0];\n";
    if (is_compute) {
      source << "compute_command cmd(command_data.cmd_buf, i);\n";
      source << "cmd.reset();\n";
    } else {
      source << "bool is_geometry = command_data.flags & " << kIndirectRenderCommandFlagIsGeometry << ";\n";
      source << "bool is_mesh_emulated = command_data.flags & "
             << (kIndirectRenderCommandFlagIsGeometry | kIndirectRenderCommandFlagIsTessellation |
                 kIndirectRenderCommandFlagIsMeshShader)
             << ";\n";
      source << "render_command cmd(command_data.cmd_buf, i);\n";
      source << "if (is_mesh_emulated) {\n"
                "command_data.mesh_draw_args[i] = packed_uint3(0);\n"
                "reinterpret_cast<device uint *>(command_data.dyn_ib_args + i)[0] = 0;\n"
                "} else cmd.reset();\n";
    }
    source << "if (i >= count) return;\n";
    source << "device ulong * rootsig_qwords = command_data.rootsig_qwords + "
              "(i * command_data.rootsig_qwords_stride);\n";
    if (!is_compute)
      source << "device dxmt_vertex_buffer * vertex_buffer = "
                "reinterpret_cast<device dxmt_vertex_buffer *>(command_data.vertex_buffer + "
                "(i * command_data.vertex_argbuf_stride));\n";

    if (UpdateRootArguments || UpdateVertexBuffers || UpdateIndexBuffer) {
      if (!is_compute) {
        source << "if (!is_mesh_emulated) {\n";
        source << "cmd.set_vertex_buffer(vertex_buffer," << SM50_BINDING_INDEX_VERTEX_BUFFER << ");\n";
        source << "cmd.set_vertex_buffer(rootsig_qwords," << SM50_BINDING_INDEX_ROOT_ARGUMENTS << ");\n";
        source << "cmd.set_vertex_buffer(command_data.static_samplers," << SM50_BINDING_INDEX_STATIC_SAMPLERS << ");\n";
        source << "cmd.set_fragment_buffer(rootsig_qwords," << SM50_BINDING_INDEX_ROOT_ARGUMENTS << ");\n";
        source << "cmd.set_fragment_buffer(command_data.static_samplers," << SM50_BINDING_INDEX_STATIC_SAMPLERS
               << ");\n";
        source << "}\n";
      } else {
        source << "cmd.set_kernel_buffer(rootsig_qwords, " << SM50_BINDING_INDEX_ROOT_ARGUMENTS << ");\n";
        source << "cmd.set_kernel_buffer(command_data.static_samplers," << SM50_BINDING_INDEX_STATIC_SAMPLERS << ");\n";
      }
    }

    }

    for (unsigned i = 0; i < pDesc->NumArgumentDescs; i++) {
      auto &arg = pDesc->pArgumentDescs[i];
      switch (arg.Type) {
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: {
        source << "if (is_mesh_emulated) {\n"
                  "command_data.dyn_ib_args[i] = {arg.draw.vertex_count_per_instance, arg.draw.instance_count, "
                  "arg.draw.start_vertex_location, 0, arg.draw.start_instance_location, 0, nullptr};\n"
                  "command_data.mesh_draw_args[i] = mesh_draw_size(is_geometry, command_data.mesh_arg1, "
                  "command_data.mesh_arg2, arg.draw.vertex_count_per_instance, arg.draw.instance_count);\n"
                  "} else\n";
        source << "cmd.draw_primitives((primitive_type)command_data.primitive_type, "
                  "arg.draw.start_vertex_location, "
                  "arg.draw.vertex_count_per_instance, arg.draw.instance_count, "
                  "arg.draw.start_instance_location);\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: {
        if (ib_index == ~0u) {
          source << "bool ib32bit = command_data.index_buffer_format == 42;\n";
          source << "device void* ib = command_data.index_buffer;\n";
        }
        source << "if (is_mesh_emulated) {\n"
                  "command_data.dyn_ib_args[i] = {arg.draw_indexed.index_count_per_instance, "
                  "arg.draw_indexed.instance_count, arg.draw_indexed.start_index_location, "
                  "uint(arg.draw_indexed.base_vertex_location), arg.draw_indexed.start_instance_location, "
                  "ib32bit ? 42u : 57u, ib};\n"
                  "command_data.mesh_draw_args[i] = mesh_draw_size(is_geometry, command_data.mesh_arg1, "
                  "command_data.mesh_arg2, arg.draw_indexed.index_count_per_instance, "
                  "arg.draw_indexed.instance_count);\n"
                  "} else ";
        source << "if (ib32bit) {\n";
        source << "cmd.draw_indexed_primitives((primitive_type)command_data.primitive_type, "
                  "arg.draw_indexed.index_count_per_instance, "
                  "reinterpret_cast<device uint *>(ib) + arg.draw_indexed.start_index_location, "
                  "arg.draw_indexed.instance_count, arg.draw_indexed.base_vertex_location, "
                  "arg.draw_indexed.start_instance_location);\n";
        source << "} else {\n";
        source << "cmd.draw_indexed_primitives((primitive_type)command_data.primitive_type, "
                  "arg.draw_indexed.index_count_per_instance, "
                  "reinterpret_cast<device ushort *>(ib) + arg.draw_indexed.start_index_location, "
                  "arg.draw_indexed.instance_count, arg.draw_indexed.base_vertex_location, "
                  "arg.draw_indexed.start_instance_location);\n";
        source << "}\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: {
        /* a mesh shader dispatch runs as two passes (see DispatchMesh); the first is a mesh dispatch of
           min(groups, capacity of the scratch buffer) groups, the second draws their triangles. The slot of
           dyn_ib_args holds the arguments of the second draw and the object function's {x, y, first, 0}. */
        source << "device uint * mo = reinterpret_cast<device uint *>(command_data.dyn_ib_args + i);\n"
                  "uint mesh_groups = min(arg.dispatch_mesh.x * arg.dispatch_mesh.y * arg.dispatch_mesh.z, "
                  "command_data.mesh_arg2);\n"
                  "mo[0] = mesh_groups * command_data.mesh_arg1; mo[1] = 1u; mo[2] = 0u; mo[3] = 0u;\n"
                  "mo[4] = arg.dispatch_mesh.x; mo[5] = arg.dispatch_mesh.y; mo[6] = 0u; mo[7] = 0u;\n"
                  "command_data.mesh_draw_args[i] = packed_uint3(mesh_groups, mesh_groups ? 1u : 0u, "
                  "mesh_groups ? 1u : 0u);\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: {
        source << "cmd.concurrent_dispatch_threadgroups(arg.dispatch, command_data.tgsize);\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: {
        /* written after the root argument updates (the arguments come first in a valid signature anyway) */
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: {
        auto slot = arg.VertexBuffer.Slot;
        source << "vertex_buffer[" << slot << "] = {arg.vb_" << i << ".buffer,arg.vb_" << i
               << ".stride_in_bytes,arg.vb_" << i << ".size_in_bytes};\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: {
        source << "bool ib32bit = arg.ib.format == 42;\n";
        source << "device void* ib = arg.ib.buffer;\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
        auto parameter_index = arg.Constant.RootParameterIndex;
        if (!pRootSignature)
          return E_INVALIDARG;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        if (parameter_index >= rootsig->ParameterSlots)
          return E_INVALIDARG;
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        for (unsigned j = 0; j < arg.Constant.Num32BitValuesToSet; j++) {
          source << "reinterpret_cast<device uint *>(rootsig_qwords + " << offset << ")["
                 << (j + arg.Constant.DestOffsetIn32BitValues) << "] = arg.constant_" << i << "_" << j << ";\n";
        }
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: {
        auto parameter_index = arg.ConstantBufferView.RootParameterIndex;
        if (!pRootSignature)
          return E_INVALIDARG;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        if (parameter_index >= rootsig->ParameterSlots)
          return E_INVALIDARG;
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        source << "rootsig_qwords[" << offset << "] = arg.cb_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: {
        auto parameter_index = arg.ShaderResourceView.RootParameterIndex;
        if (!pRootSignature)
          return E_INVALIDARG;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        if (parameter_index >= rootsig->ParameterSlots)
          return E_INVALIDARG;
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        source << "rootsig_qwords[" << offset << "] = arg.srv_" << i << ";\n";
        break;
      }
      case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
        auto parameter_index = arg.UnorderedAccessView.RootParameterIndex;
        if (!pRootSignature)
          return E_INVALIDARG;
        auto rootsig = static_cast<MTLD3D12RootSignature *>(pRootSignature);
        if (parameter_index >= rootsig->ParameterSlots)
          return E_INVALIDARG;
        auto offset = rootsig->SlotQwordOffsets[parameter_index];
        source << "rootsig_qwords[" << offset << "] = arg.uav_" << i << ";\n";
        break;
      }
      default:
        return E_INVALIDARG;
      }
    }

    if (is_rays) {
      source << "device dxmt_rt_dispatch_args & out = command_data.out_args[i];\n"
                "out.raygen_record_addr = arg.rays.raygen_start;\n"
                "out.miss_start_addr = arg.rays.miss_start;\n"
                "out.miss_size = arg.rays.miss_size;\n"
                "out.miss_stride = arg.rays.miss_stride;\n"
                "out.hitgroup_start_addr = arg.rays.hitgroup_start;\n"
                "out.hitgroup_size = arg.rays.hitgroup_size;\n"
                "out.hitgroup_stride = arg.rays.hitgroup_stride;\n"
                "out.callable_start_addr = arg.rays.callable_start;\n"
                "out.callable_size = arg.rays.callable_size;\n"
                "out.callable_stride = arg.rays.callable_stride;\n"
                "out.width = arg.rays.width;\n"
                "out.height = arg.rays.height;\n"
                "out.depth = arg.rays.depth;\n"
                "out.pad = 0;\n"
                "bool empty = arg.rays.width == 0 || arg.rays.height == 0 || arg.rays.depth == 0;\n"
                "tg[0] = empty ? 0 : (arg.rays.width + command_data.group_x - 1) / command_data.group_x;\n"
                "tg[1] = empty ? 0 : (arg.rays.height + command_data.group_y - 1) / command_data.group_y;\n"
                "tg[2] = empty ? 0 : arg.rays.depth;\n";
    }
    if (is_rays)
      source << "}\n";
    source << "}\n";

    WMT::Reference<WMT::Error> err;
    auto lib = device_->GetMTLDevice().newLibraryWithSource(source.view(), err);

    if (!lib) {
      ERR("Failed to compile command signature resolve shader: ", err.description().getUTF8String());
      return E_FAIL;
    }

    auto function = lib.newFunction("resolve_indirect_commands");

    if (!function) {
      ERR("Failed to create command signature resolve shader");
      return E_FAIL;
    }

    compute_resolver = device_->GetMTLDevice().newComputePipelineState(function, err);

    if (err) {
      ERR("Failed to compile command signature resolve pso: ", err.description().getUTF8String());
      return E_FAIL;
    }

    return S_OK;
  };

  ~MTLD3D12CommandSignatureImpl() {}

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12CommandSignature)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12Resource), riid)) {
      WARN("D3D12CommandSignature: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }
};

HRESULT
CreateCommandSignature(
    MTLD3D12Device *pDevice, const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature,
    REFIID riid, void **ppCommandSignature
) {
  auto sig = Com(new MTLD3D12CommandSignatureImpl(pDevice));
  HRESULT hr = sig->Initialize(pDesc, pRootSignature);
  if (FAILED(hr))
    return hr;
  return sig->QueryInterface(riid, ppCommandSignature);
}

} // namespace dxmt