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

#include "air_signature.hpp"
#include "dxbc_converter.hpp"
#include "dxbc_root_signature.hpp"
#include "shader_common.hpp"
#include "llvm/IR/DerivedTypes.h"
#include <cassert>

namespace dxmt::dxbc {

using namespace llvm::air;

class RootSignatureBindingMap : public BindingMap {
public:
  virtual llvm::Value *
  GetArgument(llvm::air::AIRBuilder &AIR, uint32_t TableIndex, uint32_t Index) {
    auto &B = AIR.builder;
    auto Fn = B.GetInsertBlock()->getParent();
    auto Arg = Fn->getArg(TableIndex);
    auto TyArg = llvm::cast<llvm::PointerType>(Arg->getType())->getNonOpaquePointerElementType();
    auto TyStruct = llvm::cast<llvm::StructType>(TyArg);
    return B.CreateLoad(TyStruct->getElementType(Index), B.CreateStructGEP(TyStruct, Arg, Index));
  };

  std::pair<llvm::Value *, llvm::Value *>
  GetBufferDescriptor(
      llvm::air::AIRBuilder &AIR, llvm::Value *IntPtr, llvm::Value *Index, llvm::Type *HandleType, RangeId RangeId,
      uint32_t DescriptorOffset
  ) {
    auto TyBufferDescriptor = llvm::StructType::get(
        AIR.getContext(), {HandleType, llvm::Type::getInt64Ty(AIR.getContext()),
                           llvm::Type::getInt64Ty(AIR.getContext()), llvm::Type::getInt64Ty(AIR.getContext())}
    );
    auto &B = AIR.builder;
    auto TyI64 = llvm::Type::getInt64Ty(AIR.getContext());
    auto IdxDescriptor = B.CreateAdd(B.CreateSub(Index, AIR.getInt(RangeId)), AIR.getInt(DescriptorOffset));
    auto *DescPtr = B.CreatePointerCast(IntPtr, TyBufferDescriptor->getPointerTo(2));
    auto *Pointer = B.CreateLoad(HandleType, B.CreateGEP(TyBufferDescriptor, DescPtr, {IdxDescriptor, AIR.getInt(0)}));
    auto *Metadata = B.CreateLoad(TyI64, B.CreateGEP(TyBufferDescriptor, DescPtr, {IdxDescriptor, AIR.getInt(1)}));
    /* A raw (byte address) access can hit a descriptor that was created as a typed buffer view (the title picks the
     * view kind per shader). A typed descriptor is {resource_id, count<<32 | first, buffer address, format}: reading
     * resource_id as a pointer makes raw atomics / stores silently drop. Detect it (element count in the high half
     * of metadata plus a buffer address in field 2) and rebuild a plain device pointer + byte size for 32-bit elements. */
    auto *Field2 = B.CreateLoad(TyI64, B.CreateGEP(TyBufferDescriptor, DescPtr, {IdxDescriptor, AIR.getInt(2)}));
    auto *Count = B.CreateLShr(Metadata, llvm::ConstantInt::get(TyI64, 32));
    auto *IsTyped = B.CreateAnd(
        B.CreateICmpNE(Count, llvm::ConstantInt::get(TyI64, 0)), B.CreateICmpNE(Field2, llvm::ConstantInt::get(TyI64, 0))
    );
    auto *First = B.CreateAnd(Metadata, llvm::ConstantInt::get(TyI64, 0xffffffffull));
    auto *TypedAddr = B.CreateAdd(Field2, B.CreateShl(First, llvm::ConstantInt::get(TyI64, 2)));
    auto *TypedPtr = B.CreateIntToPtr(TypedAddr, HandleType);
    auto *TypedSize = B.CreateShl(Count, llvm::ConstantInt::get(TyI64, 2));
    return {B.CreateSelect(IsTyped, TypedPtr, Pointer), B.CreateSelect(IsTyped, TypedSize, Metadata)};
  }

  llvm::Value *
  GetUAVCounterDescriptor(
      llvm::air::AIRBuilder &AIR, llvm::Value *IntPtr, llvm::Value *Index, RangeId RangeId, uint32_t DescriptorOffset
  ) {
    auto TyCounter = AIR.getIntTy()->getPointerTo(1);
    auto TyBufferDescriptor = llvm::StructType::get(
        AIR.getContext(), {llvm::Type::getInt64Ty(AIR.getContext()), llvm::Type::getInt64Ty(AIR.getContext()),
                           TyCounter, llvm::Type::getInt64Ty(AIR.getContext())}
    );
    auto &B = AIR.builder;
    auto IdxDescriptor = B.CreateAdd(B.CreateSub(Index, AIR.getInt(RangeId)), AIR.getInt(DescriptorOffset));
    return B.CreateLoad(
        TyCounter, B.CreateGEP(
                       TyBufferDescriptor, B.CreatePointerCast(IntPtr, TyBufferDescriptor->getPointerTo(2)),
                       {IdxDescriptor, AIR.getInt(2) /* metadata */}
                   )
    );
  }

  virtual llvm::Value *
  GetRootConstantPointer(llvm::air::AIRBuilder &AIR, uint32_t TableIndex, uint32_t Index) {
    auto &B = AIR.builder;
    auto Fn = B.GetInsertBlock()->getParent();
    auto Arg = Fn->getArg(TableIndex);
    auto TyArg = llvm::cast<llvm::PointerType>(Arg->getType())->getNonOpaquePointerElementType();
    auto TyStruct = llvm::cast<llvm::StructType>(TyArg);
    return B.CreatePointerCast(B.CreateStructGEP(TyStruct, Arg, Index), AIR.getIntTy(4)->getPointerTo(2));
  };

  virtual llvm::Optional<ConstantBufferDescriptor>
  GetConstantBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    if (~RootSignatureArgumentIndex == 0)
      return {};
    auto Iter = ConstantBuffers.find(Range);
    if (Iter == ConstantBuffers.end())
      return {};
    auto &CBuf = Iter->second.first;
    auto DescriptorOffset = Iter->second.second;
    if (DescriptorOffset == ~0u - 1) {
      auto Pointer = GetRootConstantPointer(Builder, RootSignatureArgumentIndex, CBuf.arg_index);
      return ConstantBufferDescriptor{Pointer, nullptr};
    }
    if (DescriptorOffset == ~0u) {
      auto Pointer = GetArgument(Builder, RootSignatureArgumentIndex, CBuf.arg_index);
      return ConstantBufferDescriptor{Pointer, nullptr};
    }
    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, CBuf.arg_index);
    auto [Pointer, Metadata] = GetBufferDescriptor(
        Builder, HeapPointer, Index, Builder.getIntTy(4)->getPointerTo(2), CBuf.range.lower_bound, DescriptorOffset
    );
    return ConstantBufferDescriptor{Pointer, Metadata};
  }

  std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>
  GetSamplerDescriptor(
      llvm::air::AIRBuilder &AIR, llvm::Value *IntPtr, llvm::Value *Index, RangeId RangeId, uint32_t DescriptorOffset
  ) {
    auto TySampleHandler = AIR.getSamplerHandleType();
    auto TySamplerDescriptor = llvm::StructType::get(
        AIR.getContext(), {TySampleHandler, TySampleHandler, llvm::Type::getInt64Ty(AIR.getContext()),
                           llvm::Type::getInt64Ty(AIR.getContext())}
    );
    auto &B = AIR.builder;
    auto IdxDescriptor = B.CreateAdd(B.CreateSub(Index, AIR.getInt(RangeId)), AIR.getInt(DescriptorOffset));
    return {
        B.CreateLoad(
            TySampleHandler, //
            B.CreateGEP(
                TySamplerDescriptor, B.CreatePointerCast(IntPtr, TySamplerDescriptor->getPointerTo(2)),
                {IdxDescriptor, AIR.getInt(0) /*sampler*/}
            )
        ),
        B.CreateLoad(
            TySampleHandler, //
            B.CreateGEP(
                TySamplerDescriptor, B.CreatePointerCast(IntPtr, TySamplerDescriptor->getPointerTo(2)),
                {IdxDescriptor, AIR.getInt(1) /* cube_sampler */}
            )
        ),
        B.CreateLoad(
            llvm::Type::getInt64Ty(AIR.getContext()),
            B.CreateGEP(
                TySamplerDescriptor, B.CreatePointerCast(IntPtr, TySamplerDescriptor->getPointerTo(2)),
                {IdxDescriptor, AIR.getInt(2) /* metadata*/}
            )
        )
    };
  }

  virtual llvm::Optional<SamplerDescriptor>
  GetSampler(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    auto Iter = Samplers.find(Range);
    if (Iter == Samplers.end()) {
      return {};
    }
    auto &Sampler = Iter->second.first;
    auto DescriptorOffset = Iter->second.second;
    if (DescriptorOffset == ~0u) {
      if (~StaticSamplerArgumentIndex == 0)
        return {};
      auto [SamplerH, CubeSampler, Metadata] = GetSamplerDescriptor(
          Builder, Builder.builder.GetInsertBlock()->getParent()->getArg(StaticSamplerArgumentIndex), Index,
          Sampler.range.lower_bound, Sampler.arg_index
      );
      return SamplerDescriptor{SamplerH, CubeSampler, Metadata};
    }
    if (~RootSignatureArgumentIndex == 0)
      return {};

    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, Sampler.arg_index);
    auto [SamplerH, CubeSampler, Metadata] =
        GetSamplerDescriptor(Builder, HeapPointer, Index, Sampler.range.lower_bound, DescriptorOffset);
    return SamplerDescriptor{SamplerH, CubeSampler, Metadata};
  }

  std::tuple<llvm::Value *, llvm::Value *, llvm::Value *, llvm::Value *>
  GetTextureDescriptorWithFallback(
      llvm::air::AIRBuilder &AIR, llvm::Value *IntPtr, llvm::Value *Index, Texture::ResourceKind Kind, RangeId RangeId,
      uint32_t DescriptorOffset, bool load_fallback
  ) {
    auto TyTextureHandle = AIR.getTextureHandleType(Kind);
    auto TyI64 = llvm::Type::getInt64Ty(AIR.getContext());
    auto TyTextureDescriptor = llvm::StructType::get(AIR.getContext(), {TyTextureHandle, TyI64, TyI64, TyI64});
    auto &B = AIR.builder;
    auto Ptr = B.CreatePointerCast(IntPtr, TyTextureDescriptor->getPointerTo(2));
    auto IdxDescriptor = B.CreateAdd(B.CreateSub(Index, AIR.getInt(RangeId)), AIR.getInt(DescriptorOffset));
    auto *Handle = B.CreateLoad(TyTextureHandle, B.CreateGEP(TyTextureDescriptor, Ptr, {IdxDescriptor, AIR.getInt(0)}));
    auto *Meta = B.CreateLoad(TyI64, B.CreateGEP(TyTextureDescriptor, Ptr, {IdxDescriptor, AIR.getInt(1)}));
    llvm::Value *FallbackPtr = nullptr;
    llvm::Value *FallbackFmt = nullptr;
    if (load_fallback) {
      FallbackPtr = B.CreateLoad(TyI64, B.CreateGEP(TyTextureDescriptor, Ptr, {IdxDescriptor, AIR.getInt(2)}));
      FallbackFmt = B.CreateLoad(TyI64, B.CreateGEP(TyTextureDescriptor, Ptr, {IdxDescriptor, AIR.getInt(3)}));
    }
    return {Handle, Meta, FallbackPtr, FallbackFmt};
  }

  virtual llvm::Optional<TextureDescirptor>
  GetSRVTexture(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    if (~RootSignatureArgumentIndex == 0)
      return {};
    auto Iter = SRVs.find(Range);
    if (Iter == SRVs.end())
      return {};
    auto &SRV = Iter->second.first;
    if (SRV.resource_type == shader::common::ResourceType::NonApplicable)
      return {};
    auto DescriptorOffset = Iter->second.second;
    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, SRV.arg_index);
    if (DescriptorOffset == ~0u)
      return {}; // root descriptor can only be a buffer
    auto ResourceKindLogical = air::to_air_resource_type(SRV.resource_type, SRV.compared);
    auto ResourceKind = air::lowering_texture_1d_to_2d(ResourceKindLogical);
    auto SampleType = air::to_air_sample_type(SRV.scaler_type, SRV.compared);
    auto MemoryAccess = SRV.sampled ? Texture::MemoryAccess::access_sample : Texture::MemoryAccess::access_read;

    bool is_texbuf = (ResourceKindLogical == Texture::texture_buffer);
    auto [Handle, Metadata, FallbackPtr, FallbackFmt] = GetTextureDescriptorWithFallback(
        Builder, HeapPointer, Index, ResourceKind, SRV.range.lower_bound, DescriptorOffset, is_texbuf
    );
    return TextureDescirptor{
        Handle, Metadata, false, ResourceKind, ResourceKindLogical, MemoryAccess, SampleType, FallbackPtr, FallbackFmt
    };
  }

  virtual llvm::Optional<TextureDescirptor>
  GetUAVTexture(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    if (~RootSignatureArgumentIndex == 0)
      return {};
    auto Iter = UAVs.find(Range);
    if (Iter == UAVs.end())
      return {};
    auto &UAV = Iter->second.first;
    if (UAV.resource_type == shader::common::ResourceType::NonApplicable)
      return {};
    auto DescriptorOffset = Iter->second.second;
    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, UAV.arg_index);
    if (DescriptorOffset == ~0u)
      return {}; // root descriptor can only be a buffer
    auto ResourceKindLogical = air::to_air_resource_type(UAV.resource_type);
    auto ResourceKind = air::lowering_texture_1d_to_2d(ResourceKindLogical);
    auto SampleType = air::to_air_sample_type(UAV.scaler_type);
    auto MemoryAccess = UAV.written
                            ? (UAV.read ? Texture::MemoryAccess::acesss_readwrite : Texture::MemoryAccess::access_write)
                            : Texture::MemoryAccess::access_read;
    bool is_texbuf = (ResourceKindLogical == Texture::texture_buffer);
    auto [Handle, Metadata, FallbackPtr, FallbackFmt] = GetTextureDescriptorWithFallback(
        Builder, HeapPointer, Index, ResourceKind, UAV.range.lower_bound, DescriptorOffset, is_texbuf
    );
    return TextureDescirptor{
        Handle, Metadata, UAV.global_coherent, ResourceKind, ResourceKindLogical, MemoryAccess, SampleType,
        FallbackPtr, FallbackFmt
    };
  }

  virtual llvm::Optional<BufferDescriptor>
  GetSRVBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    if (~RootSignatureArgumentIndex == 0)
      return {};
    auto Iter = SRVs.find(Range);
    if (Iter == SRVs.end())
      return {};
    auto &SRV = Iter->second.first;
    if (SRV.resource_type != shader::common::ResourceType::NonApplicable)
      return {};
    auto DescriptorOffset = Iter->second.second;
    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, SRV.arg_index);
    if (DescriptorOffset == ~0u) {
      return BufferDescriptor{HeapPointer, Builder.builder.getInt64(0xffffffff), SRV.structure_stride, false};
    }
    auto [Pointer, Metadata] = GetBufferDescriptor(
        Builder, HeapPointer, Index, Builder.getIntTy()->getPointerTo(1), SRV.range.lower_bound, DescriptorOffset
    );

    return BufferDescriptor{Pointer, Metadata, SRV.structure_stride, false};
  }

  virtual llvm::Optional<BufferDescriptor>
  GetUAVBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    if (~RootSignatureArgumentIndex == 0)
      return {};
    auto Iter = UAVs.find(Range);
    if (Iter == UAVs.end())
      return {};
    auto &UAV = Iter->second.first;
    if (UAV.resource_type != shader::common::ResourceType::NonApplicable)
      return {};
    auto DescriptorOffset = Iter->second.second;
    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, UAV.arg_index);
    if (DescriptorOffset == ~0u) {
      return BufferDescriptor{
          HeapPointer, Builder.builder.getInt64(0xffffffff), UAV.structure_stride, UAV.global_coherent
      };
    }
    auto [Pointer, Metadata] = GetBufferDescriptor(
        Builder, HeapPointer, Index, Builder.getIntTy()->getPointerTo(1), UAV.range.lower_bound, DescriptorOffset
    );

    return BufferDescriptor{Pointer, Metadata, UAV.structure_stride, UAV.global_coherent};
  }

  virtual llvm::Optional<CounterDescriptor>
  GetUAVCounter(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) {
    if (~RootSignatureArgumentIndex == 0)
      return {};
    auto Iter = UAVs.find(Range);
    if (Iter == UAVs.end())
      return {};
    auto &UAV = Iter->second.first;
    if (UAV.resource_type != shader::common::ResourceType::NonApplicable)
      return {};
    auto DescriptorOffset = Iter->second.second;
    auto HeapPointer = GetArgument(Builder, RootSignatureArgumentIndex, UAV.arg_index);
    if (DescriptorOffset == ~0u)
      return {}; // root descriptor can not have counters associated
    auto Pointer = GetUAVCounterDescriptor(Builder, HeapPointer, Index, UAV.range.lower_bound, DescriptorOffset);

    return CounterDescriptor{Pointer};
  }

  uint32_t RootSignatureArgumentIndex = ~0u;
  uint32_t StaticSamplerArgumentIndex = ~0u;

  std::map<RangeId, std::pair<ConstantBufferInfo, uint64_t>> ConstantBuffers;
  std::map<RangeId, std::pair<SamplerInfo, uint64_t>> Samplers;
  std::map<RangeId, std::pair<ShaderResourceViewInfo, uint64_t>> SRVs;
  std::map<RangeId, std::pair<UnorderedAccessViewInfo, uint64_t>> UAVs;
};

std::unique_ptr<BindingMap>
setup_binding_rootsig(
    const ShaderInfo *shader_info, air::FunctionSignatureBuilder &func_signature, llvm::Module &module,
    microsoft::D3D10_SB_TOKENIZED_PROGRAM_TYPE shader_type, const void *bytecode, size_t bytecode_length,
    uint32_t root_sig_slot, uint32_t static_sampler_slot
) {
  using namespace microsoft;
  using namespace dxmt::dxbc;
  using namespace dxmt::air;
  using namespace dxmt::shader::common;

  auto binding_map = std::make_unique<RootSignatureBindingMap>();

  const void *pRawRootSig;
  UINT RawRootSigSize;
  HRESULT hr = microsoft::DXBCGetRootSignature(bytecode, &pRawRootSig, &RawRootSigSize);
  if (FAILED(hr)) {
    assert(0 && "invalid root signature blob");
    return {};
  }

  RootSignatureDeserializer deserializer;
  hr = deserializer.Deserialize(pRawRootSig, RawRootSigSize);
  if (FAILED(hr)) {
    assert(0 && "invalid root signature");
    return {};
  }

  auto &root_sig = deserializer.desc_1_1_.Desc_1_1;

  air::ArgumentBufferBuilder builder;
  unsigned inc_attribute_index = 0;

  auto check_visibility = [=](D3D12_SHADER_VISIBILITY visibility) -> bool {
    if (visibility == D3D12_SHADER_VISIBILITY_ALL)
      return true;
    switch (visibility) {
    case D3D12_SHADER_VISIBILITY_VERTEX:
      if (shader_type == D3D10_SB_VERTEX_SHADER)
        return true;
      break;
    case D3D12_SHADER_VISIBILITY_HULL:
      if (shader_type == D3D11_SB_HULL_SHADER)
        return true;
      break;
    case D3D12_SHADER_VISIBILITY_DOMAIN:
      if (shader_type == D3D11_SB_DOMAIN_SHADER)
        return true;
      break;
    case D3D12_SHADER_VISIBILITY_GEOMETRY:
      if (shader_type == D3D10_SB_GEOMETRY_SHADER)
        return true;
      break;
    case D3D12_SHADER_VISIBILITY_PIXEL:
      if (shader_type == D3D10_SB_PIXEL_SHADER)
        return true;
      break;
    case D3D12_SHADER_VISIBILITY_MESH:
      if (shader_type == dxmt::dxbc::kMeshShaderType)
        return true;
      break;
    default:
      break;
    }
    return false;
  };

  auto range_contained = [=](const ResourceRange &range, const D3D12_DESCRIPTOR_RANGE1 &range_rootsig) -> bool {
    if (range.lower_bound < range_rootsig.BaseShaderRegister)
      return false;
    if (range_rootsig.NumDescriptors == ~0u)
      return true;
    if (range.size == ~0u)
      return true;
    if (range.lower_bound + range.size <= range_rootsig.BaseShaderRegister + range_rootsig.NumDescriptors)
      return true;
    return false;
  };

  for (unsigned i = 0; i < root_sig.NumParameters; i++) {
    auto &Parameter = root_sig.pParameters[i];

    switch (Parameter.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
      auto &table = Parameter.DescriptorTable;
      unsigned descriptor_offset = 0;
      auto table_index = builder.DefineBuffer(
          "table" + std::to_string(i), AddressSpace::constant, MemoryAccess::read, msl_int, inc_attribute_index++
      );
      if (!check_visibility(Parameter.ShaderVisibility))
        break;
      for (unsigned i = 0; i < table.NumDescriptorRanges; i++) {
        auto &range = table.pDescriptorRanges[i];
        auto calculated_descriptor_offset = range.OffsetInDescriptorsFromTableStart == ~0u
                                                ? descriptor_offset
                                                : range.OffsetInDescriptorsFromTableStart;
        descriptor_offset = calculated_descriptor_offset + range.NumDescriptors;
        switch (range.RangeType) {
        case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: {
          for (auto &[_, srv] : shader_info->srvMap) {
            if (srv.range.direct_heap)
              continue;
            if (srv.range.space != range.RegisterSpace)
              continue;
            if (range_contained(srv.range, range)) {
              auto range_id = srv.range.range_id;
              binding_map->SRVs[range_id] = {
                  srv, calculated_descriptor_offset + (srv.range.lower_bound - range.BaseShaderRegister)
              };
              binding_map->SRVs[range_id].first.arg_index = table_index;
            }
          }
          break;
        }
        case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
          for (auto &[_, uav] : shader_info->uavMap) {
            if (uav.range.direct_heap)
              continue;
            if (uav.range.space != range.RegisterSpace)
              continue;
            if (range_contained(uav.range, range)) {
              auto range_id = uav.range.range_id;
              binding_map->UAVs[range_id] = {
                  uav, calculated_descriptor_offset + (uav.range.lower_bound - range.BaseShaderRegister)
              };
              binding_map->UAVs[range_id].first.arg_index = table_index;
            }
          }
          break;
        case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:
          for (auto &[_, cbuf] : shader_info->cbufferMap) {
            if (cbuf.range.direct_heap)
              continue;
            if (cbuf.range.space != range.RegisterSpace)
              continue;
            if (range_contained(cbuf.range, range)) {
              auto range_id = cbuf.range.range_id;
              binding_map->ConstantBuffers[range_id] = {
                  cbuf, calculated_descriptor_offset + (cbuf.range.lower_bound - range.BaseShaderRegister)
              };
              binding_map->ConstantBuffers[range_id].first.arg_index = table_index;
            }
          }
          break;
        case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER:
          for (auto &[_, sampler] : shader_info->samplerMap) {
            if (sampler.range.direct_heap)
              continue;
            if (sampler.range.space != range.RegisterSpace)
              continue;
            if (range_contained(sampler.range, range)) {
              auto range_id = sampler.range.range_id;
              binding_map->Samplers[range_id] = {
                  sampler, calculated_descriptor_offset + (sampler.range.lower_bound - range.BaseShaderRegister)
              };
              binding_map->Samplers[range_id].first.arg_index = table_index;
            }
          }
          break;
        default:
          assert(0 && "unknown range type");
          return {};
        }
      }
      break;
    }
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
      auto &constants = Parameter.Constants;
      auto qwords = (constants.Num32BitValues >> 1) + (constants.Num32BitValues & 1);
      auto first = builder.DefineInteger64("root_constant" + std::to_string(i), inc_attribute_index++);
      for (unsigned x = 1; x < qwords; x++) {
        builder.DefineInteger64("root_constant" + std::to_string(i) + "_" + std::to_string(x), inc_attribute_index++);
      }
      if (!check_visibility(Parameter.ShaderVisibility))
        break;
      for (auto &[_, cbuf] : shader_info->cbufferMap) {
        if (cbuf.range.direct_heap)
          continue;
        if (cbuf.range.lower_bound == constants.ShaderRegister && cbuf.range.space == constants.RegisterSpace) {
          auto range_id = cbuf.range.range_id;
          binding_map->ConstantBuffers[range_id] = {cbuf, (~0u - 1)};
          binding_map->ConstantBuffers[range_id].first.arg_index = first;
        }
      }
      break;
    }
    case D3D12_ROOT_PARAMETER_TYPE_CBV: {
      auto &descriptor = Parameter.Descriptor;
      auto descriptor_index = builder.DefineBuffer(
          "cb" + std::to_string(i), AddressSpace::constant, MemoryAccess::read, msl_uint4, inc_attribute_index++
      );
      if (!check_visibility(Parameter.ShaderVisibility))
        break;
      for (auto &[_, cbuf] : shader_info->cbufferMap) {
        if (cbuf.range.direct_heap)
          continue;
        if (cbuf.range.lower_bound == descriptor.ShaderRegister && cbuf.range.space == descriptor.RegisterSpace) {
          auto range_id = cbuf.range.range_id;
          binding_map->ConstantBuffers[range_id] = {cbuf, ~0u};
          binding_map->ConstantBuffers[range_id].first.arg_index = descriptor_index;
        }
      }
      break;
    }
    case D3D12_ROOT_PARAMETER_TYPE_SRV: {
      auto &descriptor = Parameter.Descriptor;
      auto descriptor_index = builder.DefineBuffer(
          "t" + std::to_string(i), AddressSpace::device, MemoryAccess::read, msl_uint, inc_attribute_index++
      );
      if (!check_visibility(Parameter.ShaderVisibility))
        break;
      for (auto &[_, srv] : shader_info->srvMap) {
        if (srv.range.direct_heap)
          continue;
        if (srv.range.lower_bound == descriptor.ShaderRegister && srv.range.space == descriptor.RegisterSpace) {
          assert(srv.resource_type == shader::common::ResourceType::NonApplicable);
          auto range_id = srv.range.range_id;
          binding_map->SRVs[range_id] = {srv, ~0u};
          binding_map->SRVs[range_id].first.arg_index = descriptor_index;
        }
      }
      break;
    }
    case D3D12_ROOT_PARAMETER_TYPE_UAV: {
      auto &descriptor = Parameter.Descriptor;
      auto descriptor_index = builder.DefineBuffer(
          "u" + std::to_string(i), AddressSpace::device, MemoryAccess::read_write /* FIXME */, msl_uint,
          inc_attribute_index++, std::nullopt /* FIXME: */
      );
      if (!check_visibility(Parameter.ShaderVisibility))
        break;
      for (auto &[_, uav] : shader_info->uavMap) {
        if (uav.range.direct_heap)
          continue;
        if (uav.range.lower_bound == descriptor.ShaderRegister && uav.range.space == descriptor.RegisterSpace) {
          assert(uav.resource_type == shader::common::ResourceType::NonApplicable);
          auto range_id = uav.range.range_id;
          binding_map->UAVs[range_id] = {uav, ~0u};
          binding_map->UAVs[range_id].first.arg_index = descriptor_index;
        }
      }
      break;
    }
    }
  }

  if (root_sig.Flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) {
    auto direct_res_index = builder.DefineBuffer(
        "direct_resource_heap", AddressSpace::constant, MemoryAccess::read, msl_int, inc_attribute_index++
    );
    for (auto &[_, srv] : shader_info->srvMap) {
      if (!srv.range.direct_heap)
        continue;
      binding_map->SRVs[srv.range.range_id] = {srv, 0};
      binding_map->SRVs[srv.range.range_id].first.arg_index = direct_res_index;
    }
    for (auto &[_, uav] : shader_info->uavMap) {
      if (!uav.range.direct_heap)
        continue;
      binding_map->UAVs[uav.range.range_id] = {uav, 0};
      binding_map->UAVs[uav.range.range_id].first.arg_index = direct_res_index;
    }
    for (auto &[_, cbuf] : shader_info->cbufferMap) {
      if (!cbuf.range.direct_heap)
        continue;
      binding_map->ConstantBuffers[cbuf.range.range_id] = {cbuf, 0};
      binding_map->ConstantBuffers[cbuf.range.range_id].first.arg_index = direct_res_index;
    }
  }

  if (root_sig.Flags & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) {
    auto direct_samp_index = builder.DefineBuffer(
        "direct_sampler_heap", AddressSpace::constant, MemoryAccess::read, msl_int, inc_attribute_index++
    );
    for (auto &[_, sampler] : shader_info->samplerMap) {
      if (!sampler.range.direct_heap)
        continue;
      binding_map->Samplers[sampler.range.range_id] = {sampler, 0};
      binding_map->Samplers[sampler.range.range_id].first.arg_index = direct_samp_index;
    }
  }

  auto [type, metadata] = builder.Build(module.getContext(), module.getDataLayout());

  binding_map->RootSignatureArgumentIndex = func_signature.DefineInput(air::ArgumentBindingIndirectBuffer{
      .location_index = root_sig_slot, // SM50_BINDING_INDEX_ROOT_ARGUMENTS
      .array_size = 1,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .struct_type = type,
      .struct_type_info = metadata,
      .arg_name = "rootsig",
  });

  if (root_sig.NumStaticSamplers == 0)
    return binding_map;

  for (unsigned i = 0; i < root_sig.NumStaticSamplers; i++) {
    auto &State = root_sig.pStaticSamplers[i];

    for (auto &[_, sampler] : shader_info->samplerMap) {
      if (sampler.range.direct_heap)
        continue;
      if (sampler.range.space != State.RegisterSpace)
        continue;
      if (sampler.range.lower_bound != State.ShaderRegister)
        continue;
      if (!check_visibility(State.ShaderVisibility))
        break;
      auto range_id = sampler.range.range_id;
      binding_map->Samplers[range_id] = {sampler, ~0u};
      binding_map->Samplers[range_id].first.arg_index = i;
    }
  }

  binding_map->StaticSamplerArgumentIndex = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = static_sampler_slot, // SM50_BINDING_INDEX_STATIC_SAMPLERS
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = air::msl_ulong,
      .arg_name = "static_samplers",
      .raster_order_group = {},
  });

  return binding_map;
}

class RTRootSignatureBindingMap : public RootSignatureBindingMap {
public:
  static constexpr uint32_t kLocalArgFlag = 0x40000000u;

  struct LocalParamInfo {
    uint32_t byte_offset = 0;
    llvm::Type *elem_type = nullptr;
    uint32_t elem_addrspace = 1;
  };

  llvm::StructType *GlobalStructType = nullptr;
  uint32_t RTStateArgIdx = 0;
  std::vector<LocalParamInfo> LocalParams;

  llvm::Value *
  EmitGetRecordPtr(llvm::air::AIRBuilder &AIR) {
    auto &B = AIR.builder;
    auto Fn = B.GetInsertBlock()->getParent();
    auto *Mod = Fn->getParent();
    auto *i64_ty = B.getInt64Ty();
    auto *i8_ptr = B.getInt8PtrTy(0);
    auto *rec_fn = Mod->getFunction("dxmt.rt.get_record_ptr");
    if (!rec_fn) {
      auto *fty = llvm::FunctionType::get(i64_ty, {i8_ptr}, false);
      rec_fn = llvm::Function::Create(fty, llvm::GlobalValue::ExternalLinkage, "dxmt.rt.get_record_ptr", Mod);
      rec_fn->addFnAttr(llvm::Attribute::AlwaysInline);
    }
    return B.CreateCall(rec_fn, {Fn->getArg(RTStateArgIdx)});
  }

  llvm::Value *
  GetArgument(llvm::air::AIRBuilder &AIR, uint32_t TableIndex, uint32_t Index) override {
    auto &B = AIR.builder;
    auto Fn = B.GetInsertBlock()->getParent();
    if (Index & kLocalArgFlag) {
      uint32_t li = Index & ~kLocalArgFlag;
      const auto &lp = LocalParams[li];
      llvm::Value *rec_va = EmitGetRecordPtr(AIR);
      llvm::Value *field_va = lp.byte_offset ? B.CreateAdd(rec_va, B.getInt64(lp.byte_offset)) : rec_va;
      llvm::Value *va_ptr = B.CreateIntToPtr(field_va, B.getInt64Ty()->getPointerTo(1));
      llvm::Value *loaded_va = B.CreateLoad(B.getInt64Ty(), va_ptr);
      return B.CreateIntToPtr(loaded_va, lp.elem_type);
    }
    auto *Arg = B.CreatePointerCast(Fn->getArg(TableIndex), GlobalStructType->getPointerTo(2));
    return B.CreateLoad(GlobalStructType->getElementType(Index), B.CreateStructGEP(GlobalStructType, Arg, Index));
  }

  llvm::Value *
  GetRootConstantPointer(llvm::air::AIRBuilder &AIR, uint32_t TableIndex, uint32_t Index) override {
    auto &B = AIR.builder;
    auto Fn = B.GetInsertBlock()->getParent();
    if (Index & kLocalArgFlag) {
      uint32_t li = Index & ~kLocalArgFlag;
      const auto &lp = LocalParams[li];
      llvm::Value *rec_va = EmitGetRecordPtr(AIR);
      llvm::Value *field_va = lp.byte_offset ? B.CreateAdd(rec_va, B.getInt64(lp.byte_offset)) : rec_va;
      return B.CreateIntToPtr(field_va, AIR.getIntTy(4)->getPointerTo(1));
    }
    auto *Arg = B.CreatePointerCast(Fn->getArg(TableIndex), GlobalStructType->getPointerTo(2));
    return B.CreatePointerCast(B.CreateStructGEP(GlobalStructType, Arg, Index), AIR.getIntTy(4)->getPointerTo(2));
  }
};

std::unique_ptr<BindingMap>
setup_binding_rt_rootsig(
    const ShaderInfo *shader_info, llvm::Module &module,
    const void *global_rs_bytecode, size_t global_rs_length,
    const void *local_rs_bytecode, size_t local_rs_length,
    uint32_t rt_state_arg_idx, uint32_t global_rs_arg_idx, uint32_t static_sampler_arg_idx
) {
  using namespace microsoft;
  using namespace dxmt::dxbc;
  using namespace dxmt::air;
  using namespace dxmt::shader::common;

  auto binding_map = std::make_unique<RTRootSignatureBindingMap>();
  binding_map->RTStateArgIdx = rt_state_arg_idx;
  binding_map->RootSignatureArgumentIndex = global_rs_arg_idx;
  binding_map->StaticSamplerArgumentIndex = static_sampler_arg_idx;

  auto range_contained = [](const ResourceRange &range, const D3D12_DESCRIPTOR_RANGE1 &range_rootsig) -> bool {
    if (range.lower_bound < range_rootsig.BaseShaderRegister)
      return false;
    if (range_rootsig.NumDescriptors == ~0u)
      return true;
    uint64_t rs_end = uint64_t(range_rootsig.BaseShaderRegister) + range_rootsig.NumDescriptors;
    if (range.lower_bound >= rs_end)
      return false;
    if (range.size == ~0u)
      return true;
    return uint64_t(range.lower_bound) + range.size <= rs_end;
  };

  auto parse_rs = [](const void *bc, RootSignatureDeserializer &deser) -> bool {
    if (!bc)
      return false;
    const void *pRaw = nullptr;
    UINT rawSz = 0;
    if (FAILED(microsoft::DXBCGetRootSignature(bc, &pRaw, &rawSz)))
      return false;
    return SUCCEEDED(deser.Deserialize(pRaw, rawSz));
  };

  air::ArgumentBufferBuilder global_builder;
  unsigned inc_attr = 0;

  RootSignatureDeserializer global_deser;
  if (parse_rs(global_rs_bytecode, global_deser)) {
    const auto &rs = global_deser.desc_1_1_.Desc_1_1;
    for (unsigned i = 0; i < rs.NumParameters; i++) {
      const auto &Parameter = rs.pParameters[i];
      switch (Parameter.ParameterType) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        auto &table = Parameter.DescriptorTable;
        unsigned descriptor_offset = 0;
        auto table_index = global_builder.DefineBuffer(
            "gtable" + std::to_string(i), AddressSpace::constant, MemoryAccess::read, msl_int, inc_attr++
        );
        for (unsigned j = 0; j < table.NumDescriptorRanges; j++) {
          auto &range = table.pDescriptorRanges[j];
          auto calc_off = range.OffsetInDescriptorsFromTableStart == ~0u
                              ? descriptor_offset
                              : range.OffsetInDescriptorsFromTableStart;
          descriptor_offset = calc_off + range.NumDescriptors;
          if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
            for (auto &[_, srv] : shader_info->srvMap) {
              if (!srv.range.direct_heap && srv.range.space == range.RegisterSpace && range_contained(srv.range, range)) {
                binding_map->SRVs[srv.range.range_id] = {srv, calc_off + (srv.range.lower_bound - range.BaseShaderRegister)};
                binding_map->SRVs[srv.range.range_id].first.arg_index = table_index;
              }
            }
          } else if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
            for (auto &[_, uav] : shader_info->uavMap) {
              if (!uav.range.direct_heap && uav.range.space == range.RegisterSpace && range_contained(uav.range, range)) {
                binding_map->UAVs[uav.range.range_id] = {uav, calc_off + (uav.range.lower_bound - range.BaseShaderRegister)};
                binding_map->UAVs[uav.range.range_id].first.arg_index = table_index;
              }
            }
          } else if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
            for (auto &[_, cb] : shader_info->cbufferMap) {
              if (!cb.range.direct_heap && cb.range.space == range.RegisterSpace && range_contained(cb.range, range)) {
                binding_map->ConstantBuffers[cb.range.range_id] = {cb, calc_off + (cb.range.lower_bound - range.BaseShaderRegister)};
                binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = table_index;
              }
            }
          } else if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
            for (auto &[_, s] : shader_info->samplerMap) {
              if (!s.range.direct_heap && s.range.space == range.RegisterSpace && range_contained(s.range, range)) {
                binding_map->Samplers[s.range.range_id] = {s, calc_off + (s.range.lower_bound - range.BaseShaderRegister)};
                binding_map->Samplers[s.range.range_id].first.arg_index = table_index;
              }
            }
          }
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
        auto &constants = Parameter.Constants;
        auto qwords = (constants.Num32BitValues >> 1) + (constants.Num32BitValues & 1);
        auto first = global_builder.DefineInteger64("gconst" + std::to_string(i), inc_attr++);
        for (unsigned x = 1; x < qwords; x++)
          global_builder.DefineInteger64("gconst" + std::to_string(i) + "_" + std::to_string(x), inc_attr++);
        for (auto &[_, cb] : shader_info->cbufferMap) {
          if (!cb.range.direct_heap && cb.range.lower_bound == constants.ShaderRegister &&
              cb.range.space == constants.RegisterSpace) {
            binding_map->ConstantBuffers[cb.range.range_id] = {cb, (~0u - 1)};
            binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = first;
          }
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_CBV: {
        auto &descriptor = Parameter.Descriptor;
        auto idx = global_builder.DefineBuffer("gcb" + std::to_string(i), AddressSpace::constant, MemoryAccess::read, msl_uint4, inc_attr++);
        for (auto &[_, cb] : shader_info->cbufferMap) {
          if (!cb.range.direct_heap && cb.range.lower_bound == descriptor.ShaderRegister &&
              cb.range.space == descriptor.RegisterSpace) {
            binding_map->ConstantBuffers[cb.range.range_id] = {cb, ~0u};
            binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = idx;
          }
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_SRV: {
        auto &descriptor = Parameter.Descriptor;
        auto idx = global_builder.DefineBuffer("gt" + std::to_string(i), AddressSpace::device, MemoryAccess::read, msl_uint, inc_attr++);
        for (auto &[_, srv] : shader_info->srvMap) {
          if (!srv.range.direct_heap && srv.range.lower_bound == descriptor.ShaderRegister &&
              srv.range.space == descriptor.RegisterSpace) {
            binding_map->SRVs[srv.range.range_id] = {srv, ~0u};
            binding_map->SRVs[srv.range.range_id].first.arg_index = idx;
          }
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_UAV: {
        auto &descriptor = Parameter.Descriptor;
        auto idx = global_builder.DefineBuffer("gu" + std::to_string(i), AddressSpace::device, MemoryAccess::read_write, msl_uint, inc_attr++);
        for (auto &[_, uav] : shader_info->uavMap) {
          if (!uav.range.direct_heap && uav.range.lower_bound == descriptor.ShaderRegister &&
              uav.range.space == descriptor.RegisterSpace) {
            binding_map->UAVs[uav.range.range_id] = {uav, ~0u};
            binding_map->UAVs[uav.range.range_id].first.arg_index = idx;
          }
        }
        break;
      }
      }
    }
    if (rs.Flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) {
      auto dh = global_builder.DefineBuffer("gdirect_res", AddressSpace::constant, MemoryAccess::read, msl_int, inc_attr++);
      for (auto &[_, srv] : shader_info->srvMap)
        if (srv.range.direct_heap) { binding_map->SRVs[srv.range.range_id] = {srv, 0}; binding_map->SRVs[srv.range.range_id].first.arg_index = dh; }
      for (auto &[_, uav] : shader_info->uavMap)
        if (uav.range.direct_heap) { binding_map->UAVs[uav.range.range_id] = {uav, 0}; binding_map->UAVs[uav.range.range_id].first.arg_index = dh; }
      for (auto &[_, cb] : shader_info->cbufferMap)
        if (cb.range.direct_heap) { binding_map->ConstantBuffers[cb.range.range_id] = {cb, 0}; binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = dh; }
    }
    if (rs.Flags & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) {
      auto ds = global_builder.DefineBuffer("gdirect_samp", AddressSpace::constant, MemoryAccess::read, msl_int, inc_attr++);
      for (auto &[_, s] : shader_info->samplerMap)
        if (s.range.direct_heap) { binding_map->Samplers[s.range.range_id] = {s, 0}; binding_map->Samplers[s.range.range_id].first.arg_index = ds; }
    }
    for (unsigned i = 0; i < rs.NumStaticSamplers; i++) {
      const auto &State = rs.pStaticSamplers[i];
      for (auto &[_, s] : shader_info->samplerMap) {
        if (!s.range.direct_heap && s.range.space == State.RegisterSpace &&
            State.ShaderRegister >= s.range.lower_bound &&
            (s.range.size == ~0u || State.ShaderRegister < s.range.lower_bound + s.range.size)) {
          binding_map->Samplers[s.range.range_id] = {s, ~0u};
          binding_map->Samplers[s.range.range_id].first.arg_index = i;
        }
      }
    }
  }
  auto [gtype, _meta] = global_builder.Build(module.getContext(), module.getDataLayout());
  binding_map->GlobalStructType = gtype;

  RootSignatureDeserializer local_deser;
  if (parse_rs(local_rs_bytecode, local_deser)) {
    const auto &lrs = local_deser.desc_1_1_.Desc_1_1;
    uint32_t sbt_off = 0;
    auto *i32_ty = llvm::Type::getInt32Ty(module.getContext());
    auto *i32_v4 = llvm::FixedVectorType::get(i32_ty, 4);
    for (unsigned i = 0; i < lrs.NumParameters; i++) {
      const auto &Parameter = lrs.pParameters[i];
      switch (Parameter.ParameterType) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        sbt_off = (sbt_off + 7u) & ~7u;
        uint32_t li = static_cast<uint32_t>(binding_map->LocalParams.size()) | RTRootSignatureBindingMap::kLocalArgFlag;
        binding_map->LocalParams.push_back({sbt_off, i32_ty->getPointerTo(2), 2});
        sbt_off += 8u;
        auto &table = Parameter.DescriptorTable;
        unsigned descriptor_offset = 0;
        for (unsigned j = 0; j < table.NumDescriptorRanges; j++) {
          auto &range = table.pDescriptorRanges[j];
          auto calc_off = range.OffsetInDescriptorsFromTableStart == ~0u ? descriptor_offset : range.OffsetInDescriptorsFromTableStart;
          descriptor_offset = calc_off + range.NumDescriptors;
          if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
            for (auto &[_, srv] : shader_info->srvMap)
              if (!srv.range.direct_heap && srv.range.space == range.RegisterSpace && range_contained(srv.range, range)) {
                binding_map->SRVs[srv.range.range_id] = {srv, calc_off + (srv.range.lower_bound - range.BaseShaderRegister)};
                binding_map->SRVs[srv.range.range_id].first.arg_index = li;
              }
          } else if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
            for (auto &[_, uav] : shader_info->uavMap)
              if (!uav.range.direct_heap && uav.range.space == range.RegisterSpace && range_contained(uav.range, range)) {
                binding_map->UAVs[uav.range.range_id] = {uav, calc_off + (uav.range.lower_bound - range.BaseShaderRegister)};
                binding_map->UAVs[uav.range.range_id].first.arg_index = li;
              }
          } else if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
            for (auto &[_, cb] : shader_info->cbufferMap)
              if (!cb.range.direct_heap && cb.range.space == range.RegisterSpace && range_contained(cb.range, range)) {
                binding_map->ConstantBuffers[cb.range.range_id] = {cb, calc_off + (cb.range.lower_bound - range.BaseShaderRegister)};
                binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = li;
              }
          } else if (range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
            for (auto &[_, s] : shader_info->samplerMap)
              if (!s.range.direct_heap && s.range.space == range.RegisterSpace && range_contained(s.range, range)) {
                binding_map->Samplers[s.range.range_id] = {s, calc_off + (s.range.lower_bound - range.BaseShaderRegister)};
                binding_map->Samplers[s.range.range_id].first.arg_index = li;
              }
          }
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
        uint32_t li = static_cast<uint32_t>(binding_map->LocalParams.size()) | RTRootSignatureBindingMap::kLocalArgFlag;
        binding_map->LocalParams.push_back({sbt_off, i32_v4->getPointerTo(1), 1});
        sbt_off += Parameter.Constants.Num32BitValues * 4u;
        for (auto &[_, cb] : shader_info->cbufferMap) {
          if (!cb.range.direct_heap && cb.range.lower_bound == Parameter.Constants.ShaderRegister &&
              cb.range.space == Parameter.Constants.RegisterSpace) {
            binding_map->ConstantBuffers[cb.range.range_id] = {cb, (~0u - 1)};
            binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = li;
          }
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_CBV: {
        sbt_off = (sbt_off + 7u) & ~7u;
        uint32_t li = static_cast<uint32_t>(binding_map->LocalParams.size()) | RTRootSignatureBindingMap::kLocalArgFlag;
        binding_map->LocalParams.push_back({sbt_off, i32_v4->getPointerTo(2), 2});
        sbt_off += 8u;
        for (auto &[_, cb] : shader_info->cbufferMap)
          if (!cb.range.direct_heap && cb.range.lower_bound == Parameter.Descriptor.ShaderRegister &&
              cb.range.space == Parameter.Descriptor.RegisterSpace) {
            binding_map->ConstantBuffers[cb.range.range_id] = {cb, ~0u};
            binding_map->ConstantBuffers[cb.range.range_id].first.arg_index = li;
          }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_SRV: {
        sbt_off = (sbt_off + 7u) & ~7u;
        uint32_t li = static_cast<uint32_t>(binding_map->LocalParams.size()) | RTRootSignatureBindingMap::kLocalArgFlag;
        binding_map->LocalParams.push_back({sbt_off, i32_ty->getPointerTo(1), 1});
        sbt_off += 8u;
        for (auto &[_, srv] : shader_info->srvMap)
          if (!srv.range.direct_heap && srv.range.lower_bound == Parameter.Descriptor.ShaderRegister &&
              srv.range.space == Parameter.Descriptor.RegisterSpace) {
            binding_map->SRVs[srv.range.range_id] = {srv, ~0u};
            binding_map->SRVs[srv.range.range_id].first.arg_index = li;
          }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_UAV: {
        sbt_off = (sbt_off + 7u) & ~7u;
        uint32_t li = static_cast<uint32_t>(binding_map->LocalParams.size()) | RTRootSignatureBindingMap::kLocalArgFlag;
        binding_map->LocalParams.push_back({sbt_off, i32_ty->getPointerTo(1), 1});
        sbt_off += 8u;
        for (auto &[_, uav] : shader_info->uavMap)
          if (!uav.range.direct_heap && uav.range.lower_bound == Parameter.Descriptor.ShaderRegister &&
              uav.range.space == Parameter.Descriptor.RegisterSpace) {
            binding_map->UAVs[uav.range.range_id] = {uav, ~0u};
            binding_map->UAVs[uav.range.range_id].first.arg_index = li;
          }
        break;
      }
      }
    }
  }

  return binding_map;
}

} // namespace dxmt::dxbc