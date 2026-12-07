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
#include "config/config.hpp"
#include "d3d12_device.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include <cstring>
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "dxmt_format.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "sha1/sha1_util.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/DXBCUtils.h"
#include "thread.hpp"
#include "d3d12_debug_pso.hpp"
#include <array>
#include <mutex>
#include <vector>

namespace dxmt {

namespace {
/* debug: DXMT_AIR_DUMP=C:\dir\ saves every compiled graphics shader as gfx_<vs|ps>_<shader hash>.metallib */
void
DumpCompiledAIR(const char *stage, uint64_t hash, const SM50_COMPILED_BITCODE &c) {
  static std::string dir = env::getEnvVar("DXMT_AIR_DUMP");
  if (dir.empty())
    return;
  if (FILE *f = fopen(str::format(dir, "gfx_", stage, "_", std::hex, hash, ".metallib").c_str(), "wb")) {
    fwrite(c.Data, 1, c.Size, f);
    fclose(f);
  }
}
} // namespace


constexpr WMTCompareFunction kCompareFunctionMap[] = {
    WMTCompareFunctionNever, // padding 0
    WMTCompareFunctionNever, // 1 - 1
    WMTCompareFunctionLess,    WMTCompareFunctionEqual,    WMTCompareFunctionLessEqual,
    WMTCompareFunctionGreater, WMTCompareFunctionNotEqual, WMTCompareFunctionGreaterEqual,
    WMTCompareFunctionAlways // 8 - 1
};

constexpr WMTStencilOperation kStencilOperationMap[] = {
    WMTStencilOperationZero, // invalid
    WMTStencilOperationKeep,
    WMTStencilOperationZero,
    WMTStencilOperationReplace,
    // D3D11_STENCIL_OP_INCR_SAT: Increment the stencil value by 1, and clamp
    // the result.
    WMTStencilOperationIncrementClamp,
    WMTStencilOperationDecrementClamp,
    WMTStencilOperationInvert,
    // D3D11_STENCIL_OP_INCR:Increment the stencil value by 1, and wrap the
    // result if necessary.

    WMTStencilOperationIncrementWrap,
    WMTStencilOperationDecrementWrap,

};

constexpr WMTBlendOperation kBlendOpMap[] = {
    WMTBlendOperationAdd, // padding 0
    WMTBlendOperationAdd, WMTBlendOperationSubtract, WMTBlendOperationReverseSubtract,
    WMTBlendOperationMin, WMTBlendOperationMax,
};

constexpr WMTLogicOperation kLogicOpMap[] = {
    WMTLogicOperationClear,        WMTLogicOperationSet,         WMTLogicOperationCopy,
    WMTLogicOperationCopyInverted, WMTLogicOperationNoOp,        WMTLogicOperationInvert,
    WMTLogicOperationAnd,          WMTLogicOperationNand,        WMTLogicOperationOr,
    WMTLogicOperationNor,          WMTLogicOperationXor,         WMTLogicOperationEquiv,
    WMTLogicOperationAndReverse,   WMTLogicOperationAndInverted, WMTLogicOperationOrReverse,
    WMTLogicOperationOrInverted,
};

constexpr WMTBlendFactor kBlendFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendColor, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendColor,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
    WMTBlendFactorBlendAlpha,
    WMTBlendFactorOneMinusBlendAlpha,
};

constexpr WMTBlendFactor kBlendAlphaFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendAlpha, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendAlpha,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
};

constexpr WMTColorWriteMask kColorWriteMaskMap[] = {
    // 0000
    WMTColorWriteMaskNone,
    // 0001
    WMTColorWriteMaskRed,
    // 0010
    WMTColorWriteMaskGreen,
    // 0011,
    WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 0100
    WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 0110
    WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 0111
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,

    // 1000
    WMTColorWriteMaskAlpha,
    // 1001
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed,
    // 1010
    WMTColorWriteMaskAlpha | WMTColorWriteMaskGreen,
    // 1011,
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 1100
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 1110
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 1111
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
};

HRESULT
ExtractMTLInputLayoutElements(
    MTLD3D12Device *device, const void *pShaderBytecodeWithInputSignature,
    const D3D12_INPUT_ELEMENT_DESC *pInputElementDescs, uint32_t NumElements, SM50_IA_INPUT_ELEMENT *pInputLayout,
    uint32_t *pNumElementsOut
) {

  using namespace microsoft;
  uint16_t append_offset[32] = {0};
  uint32_t register_mask = 0;

  CSignatureParser parser;
  HRESULT hr = DXBCGetInputSignature(pShaderBytecodeWithInputSignature, &parser);
  if (FAILED(hr)) {
    return hr;
  }
  const D3D11_SIGNATURE_PARAMETER *pParameters;
  auto num_parameters = parser.GetParameters(&pParameters);

  UINT attribute_count = 0;
  for (UINT j = 0; j < NumElements; j++) {
    auto &desc = pInputElementDescs[j];

    MTL_DXGI_FORMAT_DESC metal_format;
    if (FAILED(MTLQueryDXGIFormat(device->GetMTLDevice(), desc.Format, metal_format))) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_FAIL;
    }

    if (!metal_format.AttributeFormat) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_INVALIDARG;
    }
    if (!metal_format.BytesPerTexel) {
      ERR("CreateInputLayout: not an ordinary or packed format: ", desc.Format);
      return E_INVALIDARG;
    }
    auto aligned_byte_offset = desc.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT
                                   ? align(append_offset[desc.InputSlot], std::min(4u, metal_format.BytesPerTexel))
                                   : desc.AlignedByteOffset;
    append_offset[desc.InputSlot] = aligned_byte_offset + metal_format.BytesPerTexel;

    auto pSig = std::find_if(pParameters, pParameters + num_parameters, [&](const D3D11_SIGNATURE_PARAMETER &inputSig) {
      return desc.SemanticIndex == inputSig.SemanticIndex && strcasecmp(desc.SemanticName, inputSig.SemanticName) == 0;
    });
    if (pSig == pParameters + num_parameters)
      continue; // shader has no such input register, so skip it
    auto &inputSig = *pSig;
    auto &attribute = pInputLayout[attribute_count++];

    attribute.format = metal_format.AttributeFormat;

    attribute.slot = desc.InputSlot;
    attribute.reg = inputSig.Register;
    attribute.aligned_byte_offset = aligned_byte_offset;
    // the layout stride is provided in IASetVertexBuffer
    attribute.step_function = desc.InputSlotClass;
    attribute.step_rate =
        desc.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? desc.InstanceDataStepRate : 1;
    register_mask |= (1 << inputSig.Register);
  }
  for (UINT i = 0; i < num_parameters; i++) {
    auto &inputSig = pParameters[i];
    if (inputSig.SystemValue != D3D10_SB_NAME_UNDEFINED)
      continue; // ignore SIV & SGV
    if (!(register_mask & (1 << inputSig.Register))) {
      WARN(
          "CreateInputLayout: Vertex shader expects ", inputSig.SemanticName, "_", inputSig.SemanticIndex,
          " but it's not in input layout element descriptors"
      );
      return E_INVALIDARG;
    }
  }
  *pNumElementsOut = attribute_count;

  return S_OK;
}

HRESULT
MTLD3D12PipelineState::InitializeShader(
    D3D12_SHADER_BYTECODE Bytecode, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl
) {
  using namespace microsoft;
  HRESULT hr;
  CDXBCParser Parser;
  if (FAILED(hr = Parser.ReadDXBC(Bytecode.pShaderBytecode, Bytecode.BytecodeLength)))
    return hr;

  SM50Error error;
  if (SM50Initialize(Bytecode.pShaderBytecode, Bytecode.BytecodeLength, ppShader, pRefl, &error)) {
    ERR("Failed to initialize shader: ", SM50GetErrorMessageString(error));
    return E_FAIL;
  }

  return S_OK;
}

bool is_strip_topology(D3D12_PRIMITIVE_TOPOLOGY topo);

class MTLD3D12GraphicsPipelineStateImpl : public MTLD3D12Pageable<MTLD3D12GraphicsPipelineState> {
protected:
  MTL_SHADER_REFLECTION ref_vs;
  MTL_SHADER_REFLECTION ref_ps;

  /* color attachment state as declared by the PSO (used to derive variants) */
  WMTColorAttachmentBlendInfo pso_colors_[8] = {};
  bool pso_dual_source_ = false;

  /* functions kept alive so attachment-format variants can be compiled later */
  WMTRenderPipelineInfo variant_info_ = {};
  WMT::Reference<WMT::Function> keep_vs_func_, keep_ps_func_;

  /* depth bounds are emulated in the pixel shader, which needs a depth attachment to read */
  template <typename PipelineInfo>
  bool
  UseDepthBounds(const PipelineInfo &info) const {
    return depth_bounds_test && info.depth_pixel_format != WMTPixelFormatInvalid;
  }

  template <typename PipelineInfo>
  obj_handle_t
  DepthBoundsFallbackFunction(
      const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, const PipelineInfo &info, WMT::Function fallback
  ) {
    if (!UseDepthBounds(info))
      return fallback.handle;
    return device_->depth_bounds_fragment_function[pDesc->SampleDesc.Count > 1 ? 1 : 0].handle;
  }

  struct AttachmentVariant {
    std::array<uint32_t, 8> formats;
    WMT::Reference<WMT::RenderPipelineState> pso[2]; // [0] non-strip, [1] strip (geometry only)
  };
  dxmt::mutex variant_mutex_;
  std::vector<AttachmentVariant> variants_;

  virtual WMT::Reference<WMT::RenderPipelineState>
  CompileAttachmentVariant(const WMTColorAttachmentBlendInfo *colors, bool strip) {
    auto info = variant_info_;
    memcpy(info.colors, colors, sizeof(info.colors));
    WMT::Reference<WMT::Error> err;
    auto variant = device_->GetMTLDevice().newRenderPipelineState(info, err);
    if (!variant)
      ERR("Failed to create PSO attachment variant: ", err ? err.description().getUTF8String() : "unknown");
    return variant;
  }

  void
  SavePSOColors(const WMTColorAttachmentBlendInfo *colors, bool dual_source) {
    memcpy(pso_colors_, colors, sizeof(pso_colors_));
    pso_dual_source_ = dual_source;
  }

  WMT::Reference<WMT::DepthStencilState> dsso;
  WMT::Reference<WMT::DepthStencilState> dsso_depth_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_stencil_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_no_stencil;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly_no_stencil;

  WMT::Reference<WMT::RenderPipelineState> pso;

public:
  MTLD3D12GraphicsPipelineStateImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12GraphicsPipelineState>(pDevice) {
    IsComputePipelineState = FALSE;
  }

  bool
  BlendFactorIsDualSource(D3D12_BLEND Blend) {
    return (Blend >= D3D12_BLEND_SRC1_COLOR) && (Blend <= D3D12_BLEND_INV_SRC1_ALPHA);
  }

  template <typename RenderPipelineInfo>
  HRESULT
  InitializePSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, RenderPipelineInfo &info, bool &dual_source_blending) {
    HRESULT hr;
    MTL_DXGI_FORMAT_DESC format_desc;
    uint32_t effective_dual_source_rtvs = 0;

    if (!pDesc->PS.pShaderBytecode) {
      ref_ps.PixelShader = {};
    }

    for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
      if (pDesc->RTVFormats[i] == DXGI_FORMAT_UNKNOWN)
        continue;
      if (i >= 2 && dual_source_blending)
        break;
      auto &rt = info.colors[i];
      auto Format = pDesc->RTVFormats[i];
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
        return hr;
      }
      rt.pixel_format = format_desc.PixelFormat;

      /* not written by the pixel shader: keep the format, so the pipeline matches a pass with this target bound and
         needs no attachment variant */
      if (!(ref_ps.PixelShader.ValidRenderTargets & (1 << i))) {
        rt.write_mask = 0;
        continue;
      }

      auto renderTarget = pDesc->BlendState.RenderTarget[pDesc->BlendState.IndependentBlendEnable ? i : 0];

      if (renderTarget.BlendEnable && renderTarget.LogicOpEnable)
        return E_INVALIDARG;

      if (pDesc->BlendState.IndependentBlendEnable && renderTarget.LogicOpEnable)
        return E_INVALIDARG;

      rt.write_mask = kColorWriteMaskMap[renderTarget.RenderTargetWriteMask];

      if (rt.pixel_format == WMTPixelFormatRGB9E5Float)
        rt.write_mask = (rt.write_mask & ~WMTColorWriteMaskAlpha) ? WMTColorWriteMaskAll : 0;

      if (renderTarget.BlendEnable && renderTarget.RenderTargetWriteMask) {
        if (!any_bit_set(device_->GetMTLPixelFormatCapability(rt.pixel_format) & FormatCapability::Blend)) {
          WARN("CreateGraphicsPipelineState: pixel format ", rt.pixel_format, " is not blendable; disabling blend");
        } else {
          if (BlendFactorIsDualSource(renderTarget.SrcBlendAlpha) || BlendFactorIsDualSource(renderTarget.SrcBlend) ||
              BlendFactorIsDualSource(renderTarget.DestBlendAlpha) || BlendFactorIsDualSource(renderTarget.DestBlend)) {
            dual_source_blending = true;
          }
          rt.alpha_blend_operation = kBlendOpMap[renderTarget.BlendOpAlpha];
          rt.rgb_blend_operation = kBlendOpMap[renderTarget.BlendOp];
          rt.blending_enabled = renderTarget.BlendEnable;
          rt.src_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.SrcBlendAlpha];
          rt.src_rgb_blend_factor = kBlendFactorMap[renderTarget.SrcBlend];
          rt.dst_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.DestBlendAlpha];
          rt.dst_rgb_blend_factor = kBlendFactorMap[renderTarget.DestBlend];
        }
      }
      if (i < 2)
        effective_dual_source_rtvs++;
    }

    if (dual_source_blending && effective_dual_source_rtvs > 1)
      return E_INVALIDARG;

    if (pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN) {
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), pDesc->DSVFormat, format_desc))) {
        return hr;
      }
      auto dsv_flags = DepthStencilPlanarFlags(format_desc.PixelFormat);
      if (dsv_flags & 1)
        info.depth_pixel_format = format_desc.PixelFormat;
      if (dsv_flags & 2)
        info.stencil_pixel_format = format_desc.PixelFormat;
    }

    if constexpr (std::is_same_v<RenderPipelineInfo, WMTRenderPipelineInfo>) {
      switch (pDesc->PrimitiveTopologyType) {
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:
        info.input_primitive_topology = WMTPrimitiveTopologyClassPoint;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:
        info.input_primitive_topology = WMTPrimitiveTopologyClassLine;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH:
        info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
        break;
      default:
        break;
      }
    }

    info.raster_sample_count = std::max<uint32_t>(1u, pDesc->SampleDesc.Count);
    info.support_indirect_command_buffers = true;

    info.alpha_to_coverage_enabled = pDesc->BlendState.AlphaToCoverageEnable && !ref_ps.PixelShader.HasCoverageOutput;

    return S_OK;
  }

  void
  InitializeDSSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    WMTDepthStencilInfo info;
    info.depth_compare_function = WMTCompareFunctionAlways;
    info.depth_write_enabled = false;
    info.front_stencil.enabled = false;
    info.back_stencil.enabled = false;
    if (pDesc->DepthStencilState.DepthEnable) {
      info.depth_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.DepthFunc];
      info.depth_write_enabled = pDesc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
    }

    if (pDesc->DepthStencilState.StencilEnable) {
      info.front_stencil.enabled = true;
      info.back_stencil.enabled = true;

      info.front_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilPassOp];
      info.front_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilFailOp];
      info.front_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilDepthFailOp];
      info.front_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.FrontFace.StencilFunc];
      info.front_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.front_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;

      info.back_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilPassOp];
      info.back_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilFailOp];
      info.back_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilDepthFailOp];
      info.back_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.BackFace.StencilFunc];
      info.back_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.back_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;
    }

    auto metal = device_->GetMTLDevice();
    dsso = metal.newDepthStencilState(info);
    {
      auto info_depth_readonly = info;
      info_depth_readonly.depth_write_enabled = false;
      dsso_depth_readonly = metal.newDepthStencilState(info_depth_readonly);
    }
    {
      auto info_stencil_readonly = info;
      info_stencil_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_stencil_readonly = metal.newDepthStencilState(info_stencil_readonly);
    }
    {
      auto info_readonly = info;
      info_readonly.depth_write_enabled = false;
      info_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_readonly = metal.newDepthStencilState(info_readonly);
    }
    {
      auto info_nostencil = info;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_no_stencil = metal.newDepthStencilState(info_nostencil);
    }
    {
      auto info_nostencil = info;
      info_nostencil.depth_write_enabled = false;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_readonly_no_stencil = metal.newDepthStencilState(info_nostencil);
    }
  }

  void
  InitializeRasterizerState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    fill_mode =
        pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_SOLID ? WMTTriangleFillModeFill : WMTTriangleFillModeLines;
    switch (pDesc->RasterizerState.CullMode) {
    case D3D12_CULL_MODE_BACK:
      cull_mode = WMTCullModeBack;
      break;
    case D3D12_CULL_MODE_FRONT:
      cull_mode = WMTCullModeFront;
      break;
    case D3D12_CULL_MODE_NONE:
      cull_mode = WMTCullModeNone;
      break;
    }
    depth_clip_mode = pDesc->RasterizerState.DepthClipEnable ? WMTDepthClipModeClip : WMTDepthClipModeClamp;
    depth_bias = pDesc->RasterizerState.DepthBias;
    scole_scale = pDesc->RasterizerState.SlopeScaledDepthBias;
    depth_bias_clamp = pDesc->RasterizerState.DepthBiasClamp;
    winding = pDesc->RasterizerState.FrontCounterClockwise ? WMTWindingCounterClockwise : WMTWindingClockwise;
    forced_sample_count = pDesc->RasterizerState.ForcedSampleCount;
  }

  bool varying_link_failed_ = false;

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    debug_vs_hash = DebugShaderHash(pDesc->VS);
    debug_ps_hash = DebugShaderHash(pDesc->PS);
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (pDesc->GS.pShaderBytecode) {
      ERR("CreatePipelineState: GS not supported");
      return E_NOTIMPL;
    }

    if (pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode) {
      ERR("CreatePipelineState: Tess not supported");
      return E_NOTIMPL;
    }

    HRESULT hr;

    SM50Shader shader_vs, shader_ps;
    SM50Error sm50_err;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vs_func, ps_func;
    std::vector<uint8_t> dbg_vs_air, dbg_ps_air;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = device_->GetShaderMetalVersion();
    common.next = nullptr;

    /* exact width varyings: both stages get the table built from the pixel shader (SM50GetVaryingLink);
       DXMT_EXACT_VARYINGS=0 keeps every varying a 4 component vector */
    static bool exact_varyings_env = env::getEnvVar("DXMT_EXACT_VARYINGS") != "0";
    bool exact_varyings = exact_varyings_env && !varying_link_failed_;
    SM50_SHADER_VARYING_LINK_DATA varying_link;
    bool use_varying_link = false;
    if (pDesc->PS.pShaderBytecode && FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
      return hr;

    if (pDesc->VS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->VS, &shader_vs, &ref_vs)))
        return hr;
      use_varying_link = exact_varyings &&
                         SM50GetVaryingLink(shader_vs, pDesc->PS.pShaderBytecode ? shader_ps : 0, &varying_link) == 0;
      /* debug: DXMT_EXACT_VARYINGS=mismatch gives the vertex shader other widths than the pixel shader reads, to
         exercise the retry below */
      static bool mismatch_test = env::getEnvVar("DXMT_EXACT_VARYINGS") == "mismatch";
      if (use_varying_link && mismatch_test)
        for (uint32_t i = 0; i < varying_link.num_varyings; i++)
          varying_link.varyings[i].width = varying_link.varyings[i].width % 4 + 1;
      SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
      data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
      data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_NONE;
      std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
      if (FAILED(
              hr = ExtractMTLInputLayoutElements(
                  device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                  pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
              )
          ))
        return hr;
      elements.resize(data_ia_layout.num_elements);
      data_ia_layout.elements = elements.data();
      slot_mask = 0;
      for (auto &element : elements) {
        slot_mask |= (1 << element.slot);
      }
      data_ia_layout.slot_mask = slot_mask;
      data_ia_layout.next = &common;

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
      } else {
        rootsig.bytecode = pDesc->VS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->VS.BytecodeLength;
      }
      rootsig.next = &data_ia_layout;
      if (use_varying_link) {
        varying_link.next = data_ia_layout.next;
        data_ia_layout.next = &varying_link;
      }

      SM50ShaderBitcode vs_bitcode;

      if (SM50Compile(
              shader_vs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, "vs_main", &vs_bitcode, &sm50_err
          )) {
        ERR("Failed to compile vs shader: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }

      SM50_COMPILED_BITCODE vs_bitcode_compiled;
      SM50GetCompiledBitcode(vs_bitcode, &vs_bitcode_compiled);
      DumpCompiledAIR("vs", debug_vs_hash, vs_bitcode_compiled);
      dbg_vs_air.assign((const uint8_t *)vs_bitcode_compiled.Data, (const uint8_t *)vs_bitcode_compiled.Data + vs_bitcode_compiled.Size);
      auto vs_data = WMT::MakeDispatchData(vs_bitcode_compiled.Data, vs_bitcode_compiled.Size);
      auto vs_lib = metal.newLibrary(vs_data, err);
      if (!vs_lib) {
        ERR("Failed to create vs library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      vs_func = vs_lib.newFunction("vs_main");
      if (!vs_func) {
        ERR("Failed to get vs_main function");
        return E_FAIL;
      }
    } else {
      ERR("no vertex shader");
      return E_INVALIDARG;
    }

    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);

    bool dual_source_blending = false;

    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = (info.depth_pixel_format == WMTPixelFormatInvalid);
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;
      if (use_varying_link) {
        varying_link.next = data_ps.next;
        data_ps.next = &varying_link;
      }
      SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS_DATA data_db;
      if (UseDepthBounds(info)) {
        data_db.next = data_ps.next;
        data_db.type = SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS;
        data_db.depth_texture_index = kDepthBoundsTextureSlot;
        data_db.bounds_buffer_index = kDepthBoundsBufferSlot;
        data_db.sample_count = std::max(1u, pDesc->SampleDesc.Count);
        data_ps.next = &data_db;
      }

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);
      }

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
      } else {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
      }
      rootsig.next = &data_ps;

      SM50ShaderBitcode ps_bitcode;
      if (SM50Compile(
              shader_ps, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, ps_name.c_str(), &ps_bitcode, &sm50_err
          )) {
        ERR("Failed to compile ps shader: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE ps_bitcode_compiled;
      SM50GetCompiledBitcode(ps_bitcode, &ps_bitcode_compiled);
      DumpCompiledAIR("ps", debug_ps_hash, ps_bitcode_compiled);
      dbg_ps_air.assign((const uint8_t *)ps_bitcode_compiled.Data, (const uint8_t *)ps_bitcode_compiled.Data + ps_bitcode_compiled.Size);
      auto ps_data = WMT::MakeDispatchData(ps_bitcode_compiled.Data, ps_bitcode_compiled.Size);
      auto ps_lib = metal.newLibrary(ps_data, err);
      if (!ps_lib) {
        ERR("Failed to create ps library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    // PSO
    {
      info.vertex_function = vs_func.handle;
      info.fragment_function = ps_func ? ps_func.handle : DepthBoundsFallbackFunction(pDesc, info, {});

      pso = metal.newRenderPipelineState(info, err);

      if (!pso && info.support_indirect_command_buffers && err &&
          std::string_view(err.description().getUTF8String()).find("indirect command buffers") != std::string_view::npos) {
        WARN_ONCE("CreatePipelineState: ", err.description().getUTF8String(),
                  "; pipelines like this are created without indirect command buffer support");
        info.support_indirect_command_buffers = false;
        no_indirect_commands = true;
        err = {};
        pso = metal.newRenderPipelineState(info, err);
      }

      if (!pso && use_varying_link) {
        /* the exact width varyings of the two stages did not match: build it again with full vectors */
        WARN("CreatePipelineState: exact width varyings failed (", err.description().getUTF8String(),
             "), retrying with 4 component varyings");
        varying_link_failed_ = true;
        return Initialize(pDesc);
      }
      if (!pso) {
        ERR("Failed to create PSO: vs ", std::hex, debug_vs_hash, " ps ", debug_ps_hash, std::dec, ": ", err.description().getUTF8String());
        {
          /* debug: DXMT_FAIL_DUMP=C:\dir\ keeps the two stages' AIR of a pipeline Metal would not make */
          static std::string fdir = env::getEnvVar("DXMT_FAIL_DUMP");
          if (!fdir.empty()) {
            auto put = [&](const char *st, uint64_t h, const std::vector<uint8_t> &d) {
              if (d.empty()) return;
              if (FILE *f = fopen(str::format(fdir, "fail_", st, "_", std::hex, h, ".metallib").c_str(), "wb")) {
                fwrite(d.data(), 1, d.size(), f);
                fclose(f);
              }
            };
            put("vs", debug_vs_hash, dbg_vs_air);
            put("ps", debug_ps_hash, dbg_ps_air);
          }
        }
        return E_FAIL;
      }

      SavePSOColors(info.colors, dual_source_blending);
      variant_info_ = info;
      keep_vs_func_ = std::move(vs_func);
      keep_ps_func_ = std::move(ps_func);
    }

    // DSSO
    InitializeDSSO(pDesc);

    InitializeRasterizerState(pDesc);

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12PipelineState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12PipelineState), riid)) {
      WARN("D3D12GraphicsPipelineState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  /* A cached PSO blob identifies this pipeline (DXMT magic + this object's creation number). Metal keeps the
   * compiled pipeline in its own shader cache, so creating a pipeline with CachedPSO recompiles quickly; the blob
   * is accepted back as is. */
  virtual HRESULT STDMETHODCALLTYPE
  GetCachedBlob(ID3DBlob **blob) {
    if (!blob)
      return E_POINTER;
    *blob = nullptr;
    static std::atomic<uint64_t> next_id{1};
    if (!cached_blob_id_)
      cached_blob_id_ = next_id.fetch_add(1);
    ID3D10Blob *b = nullptr;
    HRESULT hr = CreateBlobFromMalloc(16, &b);
    if (FAILED(hr))
      return hr;
    auto p = static_cast<uint8_t *>(b->GetBufferPointer());
    memcpy(p, "DXMTPSO1", 8);
    memcpy(p + 8, &cached_blob_id_, 8);
    *blob = b;
    return S_OK;
  }
  uint64_t cached_blob_id_ = 0;

  virtual WMT::DepthStencilState
  GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) {
    if (!DSVPlanar)
      return device_->default_depth_stencil_state;

    if (DSVPlanar == 1) {
      if (DSVReadonlyFlags & 1)
        return dsso_readonly_no_stencil;
      else
        return dsso_no_stencil;
    }

    assert(DSVPlanar == 3);

    switch (DSVReadonlyFlags) {
    case 3:
      return dsso_readonly;
    case 2:
      return dsso_stencil_readonly;
    case 1:
      return dsso_depth_readonly;
    default:
      return dsso;
    }
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    return pso;
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology, const WMTPixelFormat *AttachmentFormats) {
    if (!AttachmentFormats || DebugPsoFilter::get().flag(DebugPsoFilter::kNoVariants))
      return GetRenderPipelineVariant(Topology);

    std::array<uint32_t, 8> key;
    bool differs = false;
    for (unsigned i = 0; i < 8; i++) {
      uint32_t p = ORIGINAL_FORMAT(pso_colors_[i].pixel_format);
      uint32_t a = ORIGINAL_FORMAT(AttachmentFormats[i]);
      uint32_t k;
      if (pso_dual_source_ && i >= 1)
        k = p; // dual-source blending: leave the PSO layout alone
      else if (a == WMTPixelFormatInvalid)
        k = WMTPixelFormatInvalid; // null RTV: drop the slot
      else if (p == WMTPixelFormatInvalid)
        k = a; // RTV bound but PSO has no format: write-masked slot
      else if (IsIntegerFormat((WMTPixelFormat)p) != IsIntegerFormat((WMTPixelFormat)a))
        k = p; // incompatible shader output type, keep PSO format
      else
        k = a; // e.g. RGBA8Unorm PSO + RGBA8Snorm RTV: storage follows the RTV
      key[i] = k;
      differs |= (k != p);
    }
    if (!differs)
      return GetRenderPipelineVariant(Topology);

    bool strip = is_geometry && is_strip_topology(Topology);

    std::lock_guard<dxmt::mutex> lock(variant_mutex_);
    for (auto &v : variants_) {
      if (v.formats == key)
        return v.pso[strip] ? WMT::RenderPipelineState(v.pso[strip]) : GetRenderPipelineVariant(Topology);
    }

    WMTColorAttachmentBlendInfo colors[8];
    memcpy(colors, pso_colors_, sizeof(colors));
    for (unsigned i = 0; i < 8; i++) {
      auto &rt = colors[i];
      uint32_t p = ORIGINAL_FORMAT(pso_colors_[i].pixel_format);
      if (key[i] == p)
        continue;
      if (key[i] == WMTPixelFormatInvalid) {
        rt = {};
        rt.pixel_format = WMTPixelFormatInvalid;
        continue;
      }
      rt.pixel_format = (WMTPixelFormat)key[i];
      if (p == WMTPixelFormatInvalid) {
        rt.write_mask = 0;
        rt.blending_enabled = false;
        continue;
      }
      if (rt.blending_enabled &&
          !any_bit_set(device_->GetMTLPixelFormatCapability(rt.pixel_format) & FormatCapability::Blend))
        rt.blending_enabled = false;
    }

    AttachmentVariant v;
    dbgstats::pso_variants++;
    v.formats = key;
    v.pso[0] = CompileAttachmentVariant(colors, false);
    if (is_geometry)
      v.pso[1] = CompileAttachmentVariant(colors, true);
    auto &added = variants_.emplace_back(std::move(v));
    return added.pso[strip] ? WMT::RenderPipelineState(added.pso[strip]) : GetRenderPipelineVariant(Topology);
  }
};

bool
is_strip_topology(D3D12_PRIMITIVE_TOPOLOGY topo) {
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return true;
  default:
    break;
  }
  return false;
}

class MTLD3D12GeometryGraphicsPipelineStateImpl : public MTLD3D12GraphicsPipelineStateImpl {
protected:
  MTL_SHADER_REFLECTION ref_gs;

  WMT::Reference<WMT::RenderPipelineState> pso_gs_strip;

  WMTMeshRenderPipelineInfo mesh_variant_info_ = {};
  WMT::Reference<WMT::Function> keep_vsgs_[2], keep_gs_[2];

  virtual WMT::Reference<WMT::RenderPipelineState>
  CompileAttachmentVariant(const WMTColorAttachmentBlendInfo *colors, bool strip) {
    auto info = mesh_variant_info_;
    memcpy(info.colors, colors, sizeof(info.colors));
    info.object_function = keep_vsgs_[strip].handle;
    info.mesh_function = keep_gs_[strip].handle;
    WMT::Reference<WMT::Error> err;
    auto variant = device_->GetMTLDevice().newRenderPipelineState(info, err);
    if (!variant)
      ERR("Failed to create mesh PSO attachment variant: ", err ? err.description().getUTF8String() : "unknown");
    return variant;
  }

public:
  using MTLD3D12GraphicsPipelineStateImpl::GetRenderPipelineVariant;
  MTLD3D12GeometryGraphicsPipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12GraphicsPipelineStateImpl(pDevice) {}

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    debug_vs_hash = DebugShaderHash(pDesc->VS);
    debug_ps_hash = DebugShaderHash(pDesc->PS);
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode) {
      ERR("CreatePipelineState: Geo-Tess not supported");
      return E_NOTIMPL;
    }

    if (!pDesc->VS.pShaderBytecode) {
      return E_INVALIDARG;
    }

    HRESULT hr;
    SM50Shader shader_vs, shader_ps, shader_gs;
    SM50Error sm50_err;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vsgs_func_strip, vsgs_func_nonstrip, gs_func_strip, gs_func_nonstrip, ps_func;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = device_->GetShaderMetalVersion();
    common.next = nullptr;

    bool conservative =
        (pDesc->RasterizerState.ConservativeRaster == D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON) &&
        !pDesc->GS.pShaderBytecode;

    if (pDesc->VS.pShaderBytecode && (pDesc->GS.pShaderBytecode || conservative)) {
      if (FAILED(hr = InitializeShader(pDesc->VS, &shader_vs, &ref_vs)))
        return hr;
      if (!conservative && FAILED(hr = InitializeShader(pDesc->GS, &shader_gs, &ref_gs)))
        return hr;

      {
        SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
        data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
        data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_DYNAMIC;
        std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
        if (FAILED(
                hr = ExtractMTLInputLayoutElements(
                    device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                    pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
                )
            ))
          return hr;
        elements.resize(data_ia_layout.num_elements);
        data_ia_layout.elements = elements.data();
        slot_mask = 0;
        for (auto &element : elements) {
          slot_mask |= (1 << element.slot);
        }
        data_ia_layout.slot_mask = slot_mask;
        data_ia_layout.next = &common;

        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
        if (pDesc->pRootSignature) {
          rootsig.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        } else {
          rootsig.bytecode = pDesc->VS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->VS.BytecodeLength;
        }
        rootsig.next = &data_ia_layout;

        SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry;
        geometry.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
        geometry.next = &rootsig;

        auto compile_vs = [&](bool strip) -> WMT::Reference<WMT::Function> {
          geometry.strip_topology = strip;
          SM50ShaderBitcode vsgs_bitcode;

          if (SM50CompileGeometryPipelineVertex(
                  shader_vs, conservative ? nullptr : shader_gs,
                  (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&geometry, "vsgs_main", &vsgs_bitcode, &sm50_err
              )) {
            ERR("Failed to compile shader: ", SM50GetErrorMessageString(sm50_err));
            return {};
          }

          SM50_COMPILED_BITCODE vsgs_bitcode_compiled;
          SM50GetCompiledBitcode(vsgs_bitcode, &vsgs_bitcode_compiled);
          auto vsgs_data = WMT::MakeDispatchData(vsgs_bitcode_compiled.Data, vsgs_bitcode_compiled.Size);
          auto vsgs_lib = metal.newLibrary(vsgs_data, err);
          if (!vsgs_lib) {
            ERR("Failed to create vsgs library: ", err ? err.description().getUTF8String() : "unknown");
            return {};
          }
          return vsgs_lib.newFunction("vsgs_main");
        };

        vsgs_func_nonstrip = compile_vs(false);
        vsgs_func_strip = compile_vs(true);
      }
      {
        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
        if (pDesc->pRootSignature) {
          rootsig.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
        } else if (!conservative) {
          rootsig.bytecode = pDesc->GS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->GS.BytecodeLength;
        } else {
          rootsig.bytecode = pDesc->VS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->VS.BytecodeLength;
        }
        rootsig.next = &common;

        SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry;
        geometry.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
        geometry.next = &rootsig;

        auto compile_gs = [&](bool strip) -> WMT::Reference<WMT::Function> {
          geometry.strip_topology = strip;

          SM50ShaderBitcode gs_bitcode;

          if (SM50CompileGeometryPipelineGeometry(
                  shader_vs, conservative ? nullptr : shader_gs,
                  (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&geometry, "gs_main", &gs_bitcode, &sm50_err
              )) {
            ERR("Failed to compile shader: ", SM50GetErrorMessageString(sm50_err));
            return {};
          }

          SM50_COMPILED_BITCODE gs_bitcode_compiled;
          SM50GetCompiledBitcode(gs_bitcode, &gs_bitcode_compiled);
          auto gs_data = WMT::MakeDispatchData(gs_bitcode_compiled.Data, gs_bitcode_compiled.Size);
          auto gs_lib = metal.newLibrary(gs_data, err);
          if (!gs_lib) {
            ERR("Failed to create gs library: ", err ? err.description().getUTF8String() : "unknown");
            return {};
          }
          return gs_lib.newFunction("gs_main");
        };

        gs_func_nonstrip = compile_gs(false);
        gs_func_strip = compile_gs(true);
      }
    } else {
      ERR("no vertex/geometry shader");
      return E_INVALIDARG;
    }

    WMTMeshRenderPipelineInfo info;
    WMT::InitializeMeshRenderPipelineInfo(info);

    if (pDesc->PS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
        return hr;
    }

    bool dual_source_blending = false;

    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = (info.depth_pixel_format == WMTPixelFormatInvalid);
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;
      SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS_DATA data_db;
      if (UseDepthBounds(info)) {
        data_db.next = data_ps.next;
        data_db.type = SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS;
        data_db.depth_texture_index = kDepthBoundsTextureSlot;
        data_db.bounds_buffer_index = kDepthBoundsBufferSlot;
        data_db.sample_count = std::max(1u, pDesc->SampleDesc.Count);
        data_ps.next = &data_db;
      }

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);
      }

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
      } else {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
      }
      rootsig.next = &data_ps;

      SM50ShaderBitcode ps_bitcode;
      if (SM50Compile(
              shader_ps, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, ps_name.c_str(), &ps_bitcode, &sm50_err
          )) {
        ERR("Failed to compile ps shader: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE ps_bitcode_compiled;
      SM50GetCompiledBitcode(ps_bitcode, &ps_bitcode_compiled);
      DumpCompiledAIR("ps", debug_ps_hash, ps_bitcode_compiled);
      auto ps_data = WMT::MakeDispatchData(ps_bitcode_compiled.Data, ps_bitcode_compiled.Size);
      auto ps_lib = metal.newLibrary(ps_data, err);
      if (!ps_lib) {
        ERR("Failed to create ps library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    // PSO
    auto compile_pso = [&](WMT::Function vsgs_func, WMT::Function gs_func) -> WMT::Reference<WMT::RenderPipelineState> {
      if (!vsgs_func || !gs_func)
        return {};
      info.object_function = vsgs_func.handle;
      info.mesh_function = gs_func.handle;
      info.fragment_function =
          ps_func ? ps_func.handle : DepthBoundsFallbackFunction(pDesc, info, device_->empty_fragment_function);

      auto pso = metal.newRenderPipelineState(info, err);

      if (!pso) {
        ERR("Failed to create mesh PSO: ", err.description().getUTF8String());
        return {};
      }
      return pso;
    };

    if (pso = compile_pso(vsgs_func_nonstrip, gs_func_nonstrip); !pso)
      return E_FAIL;
    if (pso_gs_strip = compile_pso(vsgs_func_strip, gs_func_strip); !pso_gs_strip)
      return E_FAIL;

    SavePSOColors(info.colors, dual_source_blending);
    mesh_variant_info_ = info;
    mesh_variant_info_.fragment_function = ps_func ? ps_func.handle
                                                   : DepthBoundsFallbackFunction(pDesc, mesh_variant_info_,
                                                                                 device_->empty_fragment_function);
    keep_vsgs_[0] = std::move(vsgs_func_nonstrip);
    keep_vsgs_[1] = std::move(vsgs_func_strip);
    keep_gs_[0] = std::move(gs_func_nonstrip);
    keep_gs_[1] = std::move(gs_func_strip);
    keep_ps_func_ = std::move(ps_func);

    InitializeDSSO(pDesc);

    InitializeRasterizerState(pDesc);

    is_geometry = 1;
    is_conservative = conservative;

    return S_OK;
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    return is_strip_topology(Topology) ? pso_gs_strip : pso;
  }
};


/* D3D12 mesh shader pipeline (no amplification stage). Metal's mesh outputs are limited to 32 KB, D3D12's are not,
   so the pipeline is two Metal pipelines: pass 1 is a mesh pipeline without rasterization whose object function
   runs the shader and writes the outputs to a scratch buffer; pass 2 is an ordinary vertex + pixel pipeline whose
   vertex function reads the triangles back (see DispatchMesh). */
class MTLD3D12MeshGraphicsPipelineStateImpl : public MTLD3D12GraphicsPipelineStateImpl {
public:
  D3D12_SHADER_BYTECODE ms_bytecode = {};

  MTLD3D12MeshGraphicsPipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12GraphicsPipelineStateImpl(pDevice) {}

  HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) override {
    debug_vs_hash = DebugShaderHash(ms_bytecode);
    debug_ps_hash = DebugShaderHash(pDesc->PS);
    if (pDesc->VS.pShaderBytecode || pDesc->GS.pShaderBytecode || pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode ||
        pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: mesh pipeline with other geometry stages");
      return E_INVALIDARG;
    }

    HRESULT hr;
    SM50Shader shader_ms, shader_ps;
    SM50Error sm50_err;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> object_func, mesh_func, vs_func, ps_func;
    MTL_SHADER_REFLECTION ref_ms;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = device_->GetShaderMetalVersion();
    common.next = nullptr;

    if (pDesc->PS.pShaderBytecode && FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
      return hr;
    if (FAILED(hr = InitializeShader(ms_bytecode, &shader_ms, &ref_ms)))
      return hr;
    mesh_threads[0] = ref_ms.ThreadgroupSize[0];
    mesh_threads[1] = ref_ms.ThreadgroupSize[1];
    mesh_threads[2] = ref_ms.ThreadgroupSize[2];
    mesh_group_stride = ref_ms.MeshGroupStride;
    mesh_max_primitives = ref_ms.MeshMaxPrimitives;

    /* user attributes as wide as the pixel shader reads them: pass 2 and the pixel shader get the table */
    SM50_SHADER_VARYING_LINK_DATA vs_link, ps_link;
    bool use_link = SM50GetVaryingLink(shader_ms, pDesc->PS.pShaderBytecode ? shader_ps : 0, &vs_link) == 0;
    if (use_link)
      ps_link = vs_link;

    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig_ms;
    rootsig_ms.type = SM50_SHADER_ROOT_SIGNATURE;
    if (pDesc->pRootSignature) {
      rootsig_ms.bytecode_length = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig_ms.bytecode);
    } else {
      rootsig_ms.bytecode = ms_bytecode.pShaderBytecode;
      rootsig_ms.bytecode_length = ms_bytecode.BytecodeLength;
    }
    rootsig_ms.next = &common;

    {
      /* pass 1: object function + the mesh function a mesh pipeline needs */
      SM50ShaderBitcode bitcode;
      if (SM50CompileGeometryPipelineGeometry(
              nullptr, shader_ms, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig_ms, "ms_main", &bitcode, &sm50_err
          )) {
        ERR("Failed to compile mesh shader: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE compiled;
      SM50GetCompiledBitcode(bitcode, &compiled);
      DumpCompiledAIR("ms", debug_vs_hash, compiled);
      auto data = WMT::MakeDispatchData(compiled.Data, compiled.Size);
      auto lib = metal.newLibrary(data, err);
      if (!lib) {
        ERR("Failed to create ms library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      object_func = lib.newFunction("ms_main");
    }
    {
      SM50ShaderBitcode bitcode;
      if (SM50CompileGeometryPipelineGeometry(
              nullptr, shader_ms, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig_ms, "ms_main_mesh", &bitcode,
              &sm50_err
          )) {
        ERR("Failed to compile mesh shader dummy mesh: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE compiled;
      SM50GetCompiledBitcode(bitcode, &compiled);
      auto data = WMT::MakeDispatchData(compiled.Data, compiled.Size);
      auto lib = metal.newLibrary(data, err);
      if (!lib) {
        ERR("Failed to create ms mesh library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      mesh_func = lib.newFunction("ms_main_mesh");
    }
    {
      /* pass 2: the vertex function */
      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig = rootsig_ms;
      if (use_link) {
        vs_link.next = &common;
        rootsig.next = &vs_link;
      }
      SM50ShaderBitcode bitcode;
      if (SM50CompileGeometryPipelineVertex(
              nullptr, shader_ms, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, "ms_vs_main", &bitcode, &sm50_err
          )) {
        ERR("Failed to compile mesh shader vertex pass: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE compiled;
      SM50GetCompiledBitcode(bitcode, &compiled);
      DumpCompiledAIR("msv", debug_vs_hash, compiled);
      auto data = WMT::MakeDispatchData(compiled.Data, compiled.Size);
      auto lib = metal.newLibrary(data, err);
      if (!lib) {
        ERR("Failed to create ms vertex library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      vs_func = lib.newFunction("ms_vs_main");
    }

    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);
    bool dual_source_blending = false;
    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);
      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = (info.depth_pixel_format == WMTPixelFormatInvalid);
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;
      if (use_link) {
        ps_link.next = data_ps.next;
        data_ps.next = &ps_link;
      }
      SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS_DATA data_db;
      if (UseDepthBounds(info)) {
        data_db.next = data_ps.next;
        data_db.type = SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS;
        data_db.depth_texture_index = kDepthBoundsTextureSlot;
        data_db.bounds_buffer_index = kDepthBoundsBufferSlot;
        data_db.sample_count = std::max(1u, pDesc->SampleDesc.Count);
        data_ps.next = &data_db;
      }

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++)
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
      } else {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
      }
      rootsig.next = &data_ps;

      SM50ShaderBitcode ps_bitcode;
      if (SM50Compile(
              shader_ps, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, ps_name.c_str(), &ps_bitcode, &sm50_err
          )) {
        ERR("Failed to compile ps shader: ", SM50GetErrorMessageString(sm50_err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE ps_bitcode_compiled;
      SM50GetCompiledBitcode(ps_bitcode, &ps_bitcode_compiled);
      DumpCompiledAIR("ps", debug_ps_hash, ps_bitcode_compiled);
      auto ps_data = WMT::MakeDispatchData(ps_bitcode_compiled.Data, ps_bitcode_compiled.Size);
      auto ps_lib = metal.newLibrary(ps_data, err);
      if (!ps_lib) {
        ERR("Failed to create ps library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    info.vertex_function = vs_func.handle;
    info.fragment_function = ps_func ? ps_func.handle : DepthBoundsFallbackFunction(pDesc, info, {});
    pso = metal.newRenderPipelineState(info, err);
    if (!pso) {
      ERR("Failed to create mesh vertex PSO: ms ", std::hex, debug_vs_hash, " ps ", debug_ps_hash, std::dec, ": ",
          err ? err.description().getUTF8String() : "unknown");
      return E_FAIL;
    }

    {
      /* pass 1: a mesh pipeline without rasterization */
      WMTMeshRenderPipelineInfo mesh_info;
      WMT::InitializeMeshRenderPipelineInfo(mesh_info);
      bool unused = false;
      if (FAILED(hr = InitializePSO(pDesc, mesh_info, unused)))
        return hr;
      mesh_info.rasterization_enabled = false;
      mesh_info.object_function = object_func.handle;
      mesh_info.mesh_function = mesh_func.handle;
      mesh_info.fragment_function = NULL_OBJECT_HANDLE;
      mesh_info.payload_memory_length = 16;
      pso_mesh_pass = metal.newRenderPipelineState(mesh_info, err);
      if (!pso_mesh_pass) {
        ERR("Failed to create mesh pass PSO: ms ", std::hex, debug_vs_hash, std::dec, ": ",
            err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
    }

    SavePSOColors(info.colors, dual_source_blending);
    variant_info_ = info;
    keep_vs_func_ = std::move(vs_func);
    keep_ps_func_ = std::move(ps_func);
    keep_object_func_ = std::move(object_func);
    keep_mesh_func_ = std::move(mesh_func);

    InitializeDSSO(pDesc);
    InitializeRasterizerState(pDesc);

    is_mesh = 1;
    return S_OK;
  }

  WMT::Reference<WMT::Function> keep_object_func_, keep_mesh_func_;
};

class MTLD3D12TessellationGraphicsPipelineStateImpl : public MTLD3D12GraphicsPipelineStateImpl {
protected:
  MTL_SHADER_REFLECTION ref_hs;
  MTL_SHADER_REFLECTION ref_ds;

  WMTMeshRenderPipelineInfo mesh_variant_info_ = {};
  WMT::Reference<WMT::Function> keep_vshs_, keep_ds_;

  virtual WMT::Reference<WMT::RenderPipelineState>
  CompileAttachmentVariant(const WMTColorAttachmentBlendInfo *colors, bool strip) {
    auto info = mesh_variant_info_;
    memcpy(info.colors, colors, sizeof(info.colors));
    WMT::Reference<WMT::Error> err;
    auto variant = device_->GetMTLDevice().newRenderPipelineState(info, err);
    if (!variant)
      ERR("Failed to create tess PSO attachment variant: ", err ? err.description().getUTF8String() : "unknown");
    return variant;
  }

public:
  using MTLD3D12GraphicsPipelineStateImpl::GetRenderPipelineVariant;
  MTLD3D12TessellationGraphicsPipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12GraphicsPipelineStateImpl(pDevice) {}

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    debug_vs_hash = DebugShaderHash(pDesc->VS);
    debug_ps_hash = DebugShaderHash(pDesc->PS);
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (!pDesc->VS.pShaderBytecode || !pDesc->HS.pShaderBytecode || !pDesc->DS.pShaderBytecode) {
      return E_INVALIDARG;
    }

    HRESULT hr;
    SM50Shader shader_vs, shader_ps, shader_hs, shader_ds;
    SM50Error sm50_err;
    auto metal = device_->GetMTLDevice();
    WMT::Reference<WMT::Error> err;
    WMT::Reference<WMT::Function> vshs_func, ds_func, ps_func;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = device_->GetShaderMetalVersion();
    common.next = nullptr;

    if (pDesc->VS.pShaderBytecode && pDesc->HS.pShaderBytecode && pDesc->DS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->VS, &shader_vs, &ref_vs)))
        return hr;
      if (FAILED(hr = InitializeShader(pDesc->HS, &shader_hs, &ref_hs)))
        return hr;
      if (FAILED(hr = InitializeShader(pDesc->DS, &shader_ds, &ref_ds)))
        return hr;

      {
        SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
        data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
        data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_DYNAMIC;
        std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
        if (FAILED(
                hr = ExtractMTLInputLayoutElements(
                    device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                    pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
                )
            ))
          return hr;
        elements.resize(data_ia_layout.num_elements);
        data_ia_layout.elements = elements.data();
        slot_mask = 0;
        for (auto &element : elements) {
          slot_mask |= (1 << element.slot);
        }
        data_ia_layout.slot_mask = slot_mask;
        data_ia_layout.next = &common;

        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig, rootsig_vs;
        rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
        rootsig_vs.type = SM50_SHADER_ROOT_SIGNATURE2;
        if (pDesc->pRootSignature) {
          rootsig.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
          rootsig_vs.bytecode_length =
              static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig_vs.bytecode);
        } else {
          rootsig.bytecode = pDesc->HS.pShaderBytecode;
          rootsig.bytecode_length = pDesc->HS.BytecodeLength;
          rootsig_vs.bytecode = pDesc->VS.pShaderBytecode;
          rootsig_vs.bytecode_length = pDesc->VS.BytecodeLength;
        }
        rootsig_vs.next = &data_ia_layout;
        rootsig.next = &rootsig_vs;

        uint32_t max_potential_factor = ref_ds.PostTessellator.MaxPotentialTessFactor;
        if (!device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple9)) {
          // indeed this value might be too conservative
          max_potential_factor = std::min(8u, max_potential_factor);
        }
        auto expected_tess_factor = ref_hs.Tessellator.MaxFactor;
        if (uint32_t tess_factor_config = Config::getInstance().getOption<int32_t>("d3d12.maxTessFactor", 0u);
            tess_factor_config >= 4 && tess_factor_config <= 64) {
          expected_tess_factor = tess_factor_config;
          max_potential_factor = std::min(tess_factor_config, max_potential_factor);
        }
        if ((float)max_potential_factor < expected_tess_factor) {
          WARN(
              "maxtessfactor(", expected_tess_factor, ") is too large for a mesh pipeline. Clamping to ",
              max_potential_factor
          );
        }

        SM50_SHADER_PSO_TESSELLATOR_DATA pso_tess;
        pso_tess.type = SM50_SHADER_PSO_TESSELLATOR;
        pso_tess.next = &rootsig;
        pso_tess.max_potential_tess_factor = max_potential_factor;

        {
          SM50ShaderBitcode vshs_bitcode;

          if (SM50CompileTessellationPipelineHull(
                  shader_vs, shader_hs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&pso_tess, "vshs_main", &vshs_bitcode,
                  &sm50_err
              )) {
            ERR("Failed to compile shader: ", SM50GetErrorMessageString(sm50_err));
            return E_FAIL;
          }

          SM50_COMPILED_BITCODE vshs_bitcode_compiled;
          SM50GetCompiledBitcode(vshs_bitcode, &vshs_bitcode_compiled);
          auto vshs_data = WMT::MakeDispatchData(vshs_bitcode_compiled.Data, vshs_bitcode_compiled.Size);
          auto vshs_lib = metal.newLibrary(vshs_data, err);
          if (!vshs_lib) {
            ERR("Failed to create vshs library: ", err ? err.description().getUTF8String() : "unknown");
            return E_FAIL;
          }
          vshs_func = vshs_lib.newFunction("vshs_main");
        }

        {
          SM50ShaderBitcode ds_bitcode;
          if (SM50CompileTessellationPipelineDomain(
                  shader_hs, shader_ds, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&pso_tess, "ds_main", &ds_bitcode,
                  &sm50_err
              )) {
            ERR("Failed to compile shader: ", SM50GetErrorMessageString(sm50_err));
            return E_FAIL;
            ;
          }

          SM50_COMPILED_BITCODE ds_bitcode_compiled;
          SM50GetCompiledBitcode(ds_bitcode, &ds_bitcode_compiled);
          auto ds_data = WMT::MakeDispatchData(ds_bitcode_compiled.Data, ds_bitcode_compiled.Size);
          auto ds_lib = metal.newLibrary(ds_data, err);
          if (!ds_lib) {
            ERR("Failed to create ds library: ", err ? err.description().getUTF8String() : "unknown");
            return E_FAIL;
          }
          ds_func = ds_lib.newFunction("ds_main");
        }
      }
    } else {
      ERR("no vertex/hull/domain shader");
      return E_INVALIDARG;
    }

    WMTMeshRenderPipelineInfo info;
    WMT::InitializeMeshRenderPipelineInfo(info);

    if (pDesc->PS.pShaderBytecode) {
      if (FAILED(hr = InitializeShader(pDesc->PS, &shader_ps, &ref_ps)))
        return hr;
    }

    bool dual_source_blending = false;

    if (FAILED(hr = InitializePSO(pDesc, info, dual_source_blending)))
      return hr;

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = Sha1HashState::compute(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output = (info.depth_pixel_format == WMTPixelFormatInvalid);
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = pDesc->SampleMask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;
      SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS_DATA data_db;
      if (UseDepthBounds(info)) {
        data_db.next = data_ps.next;
        data_db.type = SM50_SHADER_PSO_PIXEL_DEPTH_BOUNDS;
        data_db.depth_texture_index = kDepthBoundsTextureSlot;
        data_db.bounds_buffer_index = kDepthBoundsBufferSlot;
        data_db.sample_count = std::max(1u, pDesc->SampleDesc.Count);
        data_ps.next = &data_db;
      }

      memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
        data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info.colors[i].pixel_format);
      }

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
      if (pDesc->pRootSignature) {
        rootsig.bytecode_length =
            static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
      } else {
        rootsig.bytecode = pDesc->PS.pShaderBytecode;
        rootsig.bytecode_length = pDesc->PS.BytecodeLength;
      }
      rootsig.next = &data_ps;

      SM50ShaderBitcode ps_bitcode;
      if (SM50Compile(
              shader_ps, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, ps_name.c_str(), &ps_bitcode, &sm50_err
          )) {
        ERR("Failed to compile ps shader");
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE ps_bitcode_compiled;
      SM50GetCompiledBitcode(ps_bitcode, &ps_bitcode_compiled);
      DumpCompiledAIR("ps", debug_ps_hash, ps_bitcode_compiled);
      auto ps_data = WMT::MakeDispatchData(ps_bitcode_compiled.Data, ps_bitcode_compiled.Size);
      auto ps_lib = metal.newLibrary(ps_data, err);
      if (!ps_lib) {
        ERR("Failed to create ps library: ", err ? err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      ps_func = ps_lib.newFunction(ps_name.c_str());
    }

    // PSO
    if (!vshs_func || !ds_func) {
      ERR("Failed to get vshs_main or ds_main function");
      return E_FAIL;
    }
    info.object_function = vshs_func.handle;
    info.mesh_function = ds_func.handle;
    info.fragment_function =
        ps_func ? ps_func.handle : DepthBoundsFallbackFunction(pDesc, info, device_->empty_fragment_function);

    pso = metal.newRenderPipelineState(info, err);

    if (!pso) {
      ERR("Failed to create mesh PSO: ", err.description().getUTF8String());
      return E_FAIL;
    }

    SavePSOColors(info.colors, dual_source_blending);
    mesh_variant_info_ = info;
    keep_vshs_ = std::move(vshs_func);
    keep_ds_ = std::move(ds_func);
    keep_ps_func_ = std::move(ps_func);

    InitializeDSSO(pDesc);

    InitializeRasterizerState(pDesc);

    is_tess = 1;
    tess_threads_per_patch = ref_hs.ThreadsPerPatch;

    return S_OK;
  }

  virtual WMT::RenderPipelineState
  GetRenderPipelineVariant(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    return pso;
  }

};

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState,
    bool DepthBoundsTestEnable, const D3D12_SHADER_BYTECODE *pMS
) {
  InitReturnPtr(ppPipelineState);
  Com<MTLD3D12GraphicsPipelineStateImpl> pso;
  if (pMS && pMS->pShaderBytecode) {
    auto mesh = new MTLD3D12MeshGraphicsPipelineStateImpl(pDevice);
    mesh->ms_bytecode = *pMS;
    pso = Com<MTLD3D12GraphicsPipelineStateImpl>(mesh);
  } else if (pDesc->GS.pShaderBytecode ||
      (pDesc->RasterizerState.ConservativeRaster == D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON &&
       !pDesc->HS.pShaderBytecode))
    pso = Com<MTLD3D12GraphicsPipelineStateImpl>(new MTLD3D12GeometryGraphicsPipelineStateImpl(pDevice));
  else if (pDesc->HS.pShaderBytecode)
    pso = Com<MTLD3D12GraphicsPipelineStateImpl>(new MTLD3D12TessellationGraphicsPipelineStateImpl(pDevice));
  else
    pso = Com(new MTLD3D12GraphicsPipelineStateImpl(pDevice));
  pso->depth_bounds_test = DepthBoundsTestEnable;
  pso->writes_depth =
      pDesc->DepthStencilState.DepthEnable && pDesc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
  HRESULT hr = pso->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  auto &filter = DebugPsoFilter::get();
  if (filter.enabled()) {
    uint32_t id = filter.nextId();
    pso->debug_id = id;
    auto digest = [](const D3D12_SHADER_BYTECODE &bc) -> std::string {
      if (!bc.pShaderBytecode || bc.BytecodeLength < 20)
        return "-";
      char buf[17];
      auto *p = (const uint8_t *)bc.pShaderBytecode + 4; /* DXBC container hash */
      for (int i = 0; i < 8; i++)
        snprintf(buf + i * 2, 3, "%02x", p[i]);
      return buf;
    };
    std::string rts;
    for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
      auto &b = pDesc->BlendState.RenderTarget[pDesc->BlendState.IndependentBlendEnable ? i : 0];
      rts += str::format(" rt", i, "=", pDesc->RTVFormats[i]);
      if (b.BlendEnable)
        rts += str::format("[", b.SrcBlend, ",", b.DestBlend, ",", b.BlendOp, "/", b.SrcBlendAlpha, ",",
                           b.DestBlendAlpha, ",", b.BlendOpAlpha, "]");
      if (b.RenderTargetWriteMask != 0xf)
        rts += str::format("m", (unsigned)b.RenderTargetWriteMask);
    }
    WARN("PSO#", id, " vs=", digest(pDesc->VS), " ps=", digest(pDesc->PS), pDesc->GS.pShaderBytecode ? " gs" : "",
         pDesc->HS.pShaderBytecode ? " tess" : "", rts, " dsv=", pDesc->DSVFormat, " ms=", pDesc->SampleDesc.Count,
         " a2c=", pDesc->BlendState.AlphaToCoverageEnable, " z=", pDesc->DepthStencilState.DepthEnable, "/",
         (unsigned)pDesc->DepthStencilState.DepthWriteMask, "/", (unsigned)pDesc->DepthStencilState.DepthFunc,
         " st=", pDesc->DepthStencilState.StencilEnable, " cull=", (unsigned)pDesc->RasterizerState.CullMode,
         " il=", pDesc->InputLayout.NumElements, " topo=", (unsigned)pDesc->PrimitiveTopologyType);
    if (!filter.dumpDir().empty()) {
      auto dump = [&](const char *stage, const D3D12_SHADER_BYTECODE &bc) {
        if (!bc.pShaderBytecode)
          return;
        auto path = str::format(filter.dumpDir(), "pso", id, "_", stage, ".bin");
        if (FILE *f = fopen(path.c_str(), "wb")) {
          fwrite(bc.pShaderBytecode, 1, bc.BytecodeLength, f);
          fclose(f);
        }
      };
      dump("vs", pDesc->VS);
      dump("ps", pDesc->PS);
    }
  }
  return pso->QueryInterface(riid, ppPipelineState);
};

} // namespace dxmt