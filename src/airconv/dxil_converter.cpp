#include "llvm/ADT/SmallPtrSet.h"
#include <array>
#include "dxil_converter.hpp"
#include "dxbc_converter.hpp"
#include "dxil_metadata.hpp"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include "airconv_error.hpp"
#include "nt/dxil_constants.hpp"
#include "nt/dxil_converter_base.hpp"

#include <memory>
#include <string>
#include <utility>

using namespace llvm;

namespace dxmt::dxil {

std::optional<dxmt::shader::common::ScalerDataType>
to_shader_scaler(ComponentType type) {
  using dxmt::shader::common::ScalerDataType;
  switch (type) {
  case ComponentType::I32:
    return ScalerDataType::Int;
  case ComponentType::U32:
  case ComponentType::I1:
    return ScalerDataType::Uint;
  case ComponentType::F32:
  case ComponentType::SNormF32:
  case ComponentType::UNormF32:
    return ScalerDataType::Float;
  case ComponentType::I16:
    return ScalerDataType::Short;
  case ComponentType::U16:
    return ScalerDataType::UShort;
  case ComponentType::U64:
    return ScalerDataType::ULong;
  case ComponentType::F16:
  case ComponentType::SNormF16:
  case ComponentType::UNormF16:
    return ScalerDataType::Half;
  default:
    return std::nullopt;
  }
}

std::optional<dxmt::shader::common::ResourceType>
to_shader_resource_type(ResourceKind kind) {
  using dxmt::shader::common::ResourceType;
  switch (kind) {
  case ResourceKind::Texture1D:
    return ResourceType::Texture1D;
  case ResourceKind::Texture1DArray:
    return ResourceType::Texture1DArray;
  case ResourceKind::Texture2D:
    return ResourceType::Texture2D;
  case ResourceKind::Texture2DArray:
    return ResourceType::Texture2DArray;
  case ResourceKind::Texture2DMS:
    return ResourceType::Texture2DMultisampled;
  case ResourceKind::Texture2DMSArray:
    return ResourceType::Texture2DMultisampledArray;
  case ResourceKind::Texture3D:
    return ResourceType::Texture3D;
  case ResourceKind::TextureCube:
    return ResourceType::TextureCube;
  case ResourceKind::TextureCubeArray:
    return ResourceType::TextureCubeArray;
  case ResourceKind::TypedBuffer:
    return ResourceType::TextureBuffer;
  case ResourceKind::RawBuffer:
  case ResourceKind::StructuredBuffer:
  case ResourceKind::RTAccelerationStructure:
    return ResourceType::NonApplicable;
  default:
    return std::nullopt;
  }
}

// defined in `nt/dxil_converter_base.hpp`
std::optional<uint32_t> asU32(llvm::Value *value);

std::optional<ResBindInfo>
parse_res_bind(const llvm::Value *value) {
  if (!value)
    return std::nullopt;
  if (isa<ConstantAggregateZero>(value))
    return ResBindInfo{0, 0, 0, ResourceClass::SRV};
  if (auto *agg = dyn_cast<ConstantAggregate>(value)) {
    if (agg->getNumOperands() != 4)
      return std::nullopt;
    auto lo = asU32(agg->getOperand(0));
    auto hi = asU32(agg->getOperand(1));
    auto space = asU32(agg->getOperand(2));
    auto cls = asU32(agg->getOperand(3));
    if (!lo || !hi || !space || !cls || *cls > 3)
      return std::nullopt;
    return ResBindInfo{*lo, *hi, *space, static_cast<ResourceClass>(*cls)};
  }
  return std::nullopt;
}

std::optional<uint32_t>
find_resource_range_id(const EntryPoint &entry, const ResBindInfo &bind) {
  for (const auto &res : entry.resources) {
    if (res.resource_class != bind.resource_class || res.space != bind.space_id || res.range_size == 0)
      continue;
    if (res.lower_bound == bind.lower_id) {
      uint64_t hi = res.range_size == UINT32_MAX ? UINT64_MAX : (uint64_t)res.lower_bound + res.range_size - 1;
      if ((uint64_t)bind.upper_id == hi || (res.range_size == UINT32_MAX && bind.upper_id == UINT32_MAX))
        return res.id;
    }
  }
  for (const auto &res : entry.resources) {
    if (res.resource_class != bind.resource_class || res.space != bind.space_id || res.range_size == 0)
      continue;
    uint64_t lo = res.lower_bound;
    uint64_t hi = res.range_size == UINT32_MAX ? UINT64_MAX : (uint64_t)res.lower_bound + (uint64_t)res.range_size - 1;
    if ((uint64_t)bind.lower_id >= lo && (uint64_t)bind.upper_id <= hi)
      return res.id;
  }
  return std::nullopt;
}

static std::optional<std::pair<uint32_t, uint32_t>>
parse_resource_properties(const llvm::Value *value) {
  if (!value)
    return std::nullopt;
  if (isa<ConstantAggregateZero>(value))
    return std::make_pair(0u, 0u);
  if (auto *agg = dyn_cast<ConstantAggregate>(value)) {
    if (agg->getNumOperands() != 2)
      return std::nullopt;
    auto tag = asU32(agg->getOperand(0));
    auto param = asU32(agg->getOperand(1));
    if (!tag || !param)
      return std::nullopt;
    return std::make_pair(*tag, *param);
  }
  return std::nullopt;
}

/* DXIL libraries: the resource is loaded from its global variable (or an element of a global array) and
   passed to dx.op.createHandleForLib. Returns (class, range id) and the array element index value, if any. */
llvm::Expected<std::pair<std::pair<uint8_t, uint32_t>, const llvm::Value *>>
resolve_create_handle_for_lib(const llvm::Value *resource_val, const EntryPoint &entry) {
  const llvm::Value *ptr = nullptr;
  if (auto *load = dyn_cast<LoadInst>(resource_val))
    ptr = load->getPointerOperand();
  else
    return unsupported("dxil: createHandleForLib operand is not a load of a resource");
  const llvm::Value *index = nullptr;
  ptr = ptr->stripPointerCasts();
  if (auto *gep = dyn_cast<GEPOperator>(ptr)) {
    /* gep %array, 0, %i */
    if (gep->getNumIndices() >= 2)
      index = gep->getOperand(gep->getNumOperands() - 1);
    ptr = gep->getPointerOperand()->stripPointerCasts();
  }
  for (auto &res : entry.resources) {
    if (res.symbol && res.symbol->stripPointerCasts() == ptr) {
      if (index)
        if (auto *ci = dyn_cast<ConstantInt>(index); ci && ci->isZero())
          index = nullptr;
      return std::make_pair(std::make_pair((uint8_t)res.resource_class, res.id), index);
    }
  }
  return unsupported("dxil: createHandleForLib resource not found in the library resource list");
}

static llvm::Expected<std::pair<uint8_t, uint32_t>>
resolve_handle_impl(
    const llvm::Value *handle, const EntryPoint &entry, llvm::SmallPtrSetImpl<const llvm::Value *> &visited
) {
  if (!handle || !visited.insert(handle).second)
    return unsupported("dxil: cyclic resource handle");
  if (auto *ci = dyn_cast<CallInst>(handle)) {
    if (auto *callee = ci->getCalledFunction()) {
      StringRef name = callee->getName();
      if (name == "dx.op.createHandle") {
        auto res_class = asU32(ci->getArgOperand(1));
        auto range = asU32(ci->getArgOperand(2));
        if (!res_class || !range)
          return unsupported("dxil: non-constant createHandle arguments");
        return std::make_pair((uint8_t)*res_class, *range);
      }
      if (name == "dx.op.createHandleFromBinding") {
        auto bind = parse_res_bind(ci->getArgOperand(1));
        if (!bind)
          return unsupported("dxil: non-constant createHandleFromBinding arguments");
        auto range_id = find_resource_range_id(entry, *bind);
        if (!range_id)
          return unsupported("dxil: unmapped createHandleFromBinding resource");
        return std::make_pair((uint8_t)bind->resource_class, *range_id);
      }
      if (name.startswith("dx.op.createHandleForLib")) {
        auto resolved = resolve_create_handle_for_lib(ci->getArgOperand(1), entry);
        if (!resolved)
          return resolved.takeError();
        return resolved->first;
      }
      if (name == "dx.op.annotateHandle") {
        auto it = entry.direct_heap_handles.find(handle);
        if (it != entry.direct_heap_handles.end())
          return std::make_pair((uint8_t)it->second.resource_class, it->second.range_id);
        return resolve_handle_impl(ci->getArgOperand(1), entry, visited);
      }
      return unsupported("dxil: unsupported resource handle operation " + name.str());
    }
  }
  if (auto *si = dyn_cast<SelectInst>(handle)) {
    if (isa<UndefValue>(si->getTrueValue()))
      return resolve_handle_impl(si->getFalseValue(), entry, visited);
    if (isa<UndefValue>(si->getFalseValue()))
      return resolve_handle_impl(si->getTrueValue(), entry, visited);
    auto lhs = resolve_handle_impl(si->getTrueValue(), entry, visited);
    if (!lhs)
      return lhs.takeError();
    auto rhs = resolve_handle_impl(si->getFalseValue(), entry, visited);
    if (!rhs)
      return rhs.takeError();
    if (*lhs != *rhs)
      return unsupported("dxil: select between different resource handles");
    return *lhs;
  }
  if (auto *phi = dyn_cast<PHINode>(handle)) {
    std::optional<std::pair<uint8_t, uint32_t>> resolved;
    for (const llvm::Value *inVal : phi->incoming_values()) {
      if (isa<UndefValue>(inVal) || visited.count(inVal))
        continue;
      auto candidate = resolve_handle_impl(inVal, entry, visited);
      if (!candidate)
        return candidate.takeError();
      if (!resolved)
        resolved = *candidate;
      else if (*resolved != *candidate)
        return unsupported("dxil: phi between different resource handles");
    }
    if (resolved)
      return *resolved;
  }
  return unsupported("dxil: unresolvable resource handle");
}

llvm::Expected<std::pair<uint8_t, uint32_t>>
resolve_handle(const llvm::Value *handle, const EntryPoint &entry) {
  llvm::SmallPtrSet<const llvm::Value *, 8> visited;
  return resolve_handle_impl(handle, entry, visited);
}

using dxmt::air::Interpolation;

std::optional<air::MSLScalerOrVectorType>
to_signature_msl_type(ComponentType type) {
  switch (type) {
  case ComponentType::I32:
    return air::msl_int4;
  case ComponentType::U32:
    return air::msl_uint4;
  case ComponentType::F32:
    return air::msl_float4;
  case ComponentType::F16:
    return air::msl_half4;
  case ComponentType::I16:
    return air::msl_short4;
  case ComponentType::U16:
    return air::msl_ushort4;
  /* a bool crosses stages as a 32-bit integer; unorm and snorm only say which range a float has */
  case ComponentType::I1:
    return air::msl_uint4;
  case ComponentType::UNormF32:
  case ComponentType::SNormF32:
    return air::msl_float4;
  case ComponentType::UNormF16:
  case ComponentType::SNormF16:
    return air::msl_half4;
  default:
    return std::nullopt;
  }
}

bool
is_16bit_component(ComponentType type) {
  switch (type) {
  case ComponentType::I16:
  case ComponentType::U16:
  case ComponentType::F16:
  case ComponentType::SNormF16:
  case ComponentType::UNormF16:
    return true;
  default:
    return false;
  }
}

std::optional<air::MSLScalerOrVectorType>
to_signature_msl_type_with_format(ComponentType type, air::MTLPixelFormat format) {
  bool output_reg_is_16bit = is_16bit_component(type);
  switch (format) {
  case air::MTLPixelFormat::RGB10A2Uint:
  case air::MTLPixelFormat::R8Uint:
  case air::MTLPixelFormat::R16Uint:
  case air::MTLPixelFormat::RG8Uint:
  case air::MTLPixelFormat::RG16Uint:
  case air::MTLPixelFormat::R32Uint:
  case air::MTLPixelFormat::RGBA8Uint:
  case air::MTLPixelFormat::RG32Uint:
  case air::MTLPixelFormat::RGBA16Uint:
  case air::MTLPixelFormat::RGBA32Uint:
    return output_reg_is_16bit ? air::msl_ushort4 : air::msl_uint4;
  case air::MTLPixelFormat::R8Sint:
  case air::MTLPixelFormat::R16Sint:
  case air::MTLPixelFormat::RG8Sint:
  case air::MTLPixelFormat::RG16Sint:
  case air::MTLPixelFormat::R32Sint:
  case air::MTLPixelFormat::RGBA8Sint:
  case air::MTLPixelFormat::RG32Sint:
  case air::MTLPixelFormat::RGBA16Sint:
  case air::MTLPixelFormat::RGBA32Sint:
    return output_reg_is_16bit ? air::msl_short4 : air::msl_int4;
  case air::MTLPixelFormat::A8Unorm:
  case air::MTLPixelFormat::R8Unorm:
  case air::MTLPixelFormat::R8Unorm_sRGB:
  case air::MTLPixelFormat::R8Snorm:
  case air::MTLPixelFormat::R16Unorm:
  case air::MTLPixelFormat::R16Snorm:
  case air::MTLPixelFormat::RG8Unorm:
  case air::MTLPixelFormat::RG8Unorm_sRGB:
  case air::MTLPixelFormat::RG8Snorm:
  case air::MTLPixelFormat::B5G6R5Unorm:
  case air::MTLPixelFormat::A1BGR5Unorm:
  case air::MTLPixelFormat::ABGR4Unorm:
  case air::MTLPixelFormat::BGR5A1Unorm:
  case air::MTLPixelFormat::RG16Unorm:
  case air::MTLPixelFormat::RG16Snorm:
  case air::MTLPixelFormat::RGBA8Unorm:
  case air::MTLPixelFormat::RGBA8Unorm_sRGB:
  case air::MTLPixelFormat::RGBA8Snorm:
  case air::MTLPixelFormat::BGRA8Unorm:
  case air::MTLPixelFormat::BGRA8Unorm_sRGB:
  case air::MTLPixelFormat::RGB10A2Unorm:
  case air::MTLPixelFormat::BGR10A2Unorm:
  case air::MTLPixelFormat::RGBA16Unorm:
  case air::MTLPixelFormat::RGBA16Snorm:
  case air::MTLPixelFormat::RGB9E5Float:
  case air::MTLPixelFormat::RG11B10Float:
  case air::MTLPixelFormat::R16Float:
  case air::MTLPixelFormat::RG16Float:
  case air::MTLPixelFormat::RG32Float:
  case air::MTLPixelFormat::R32Float:
  case air::MTLPixelFormat::RGBA16Float:
  case air::MTLPixelFormat::BGR10_XR:
  case air::MTLPixelFormat::BGR10_XR_sRGB:
  case air::MTLPixelFormat::BGRA10_XR:
  case air::MTLPixelFormat::BGRA10_XR_sRGB:
  case air::MTLPixelFormat::RGBA32Float:
    return output_reg_is_16bit ? air::msl_half4 : air::msl_float4;
  default:
    return to_signature_msl_type(type);
  }
}

uint32_t
element_usage_mask(const SignatureElement &element) {
  return element.usage_mask != 0 ? element.usage_mask : ((1u << element.cols) - 1u);
}

uint32_t
element_register_mask(const SignatureElement &element) {
  return element_usage_mask(element) << element.start_col;
}


/* exact width varyings (SM50_SHADER_VARYING_LINK) */
uint32_t
linked_varying_width(const SM50_SHADER_VARYING_LINK_DATA *link, const std::string &user) {
  for (uint32_t i = 0; i < link->num_varyings && i < SM50_MAX_LINKED_VARYINGS; i++)
    if (user == link->varyings[i].user)
      return link->varyings[i].width;
  return 0;
}

air::MSLScalerOrVectorType
narrow_varying_type(air::MSLScalerOrVectorType type, uint32_t width) {
  if (auto *v = std::get_if<air::MSLVector>(&type))
    return air::MSLVector{width, v->scaler};
  return type;
}

/* the pixel shader input width: its highest used component + 1 (register relative, as the vertex shader writes it),
   or the whole vector when it pulls interpolants (EvaluateAttribute*) from it */
uint32_t
pixel_input_width(uint32_t register_mask, bool pull_mode) {
  if (pull_mode || !register_mask)
    return 4;
  return 32 - __builtin_clz(register_mask & 0xfu);
}

llvm::Expected<std::string>
element_attribute_name(const SignatureElement &element, unsigned row) {
  if (row >= element.semantic_indices.size())
    return unsupported("dxil: signature row out of range");
  return element.name + std::to_string(element.semantic_indices[row]);
}

llvm::Error
initialize_vertex_signature(dxmt::dxbc::SM50ShaderInternal *shader) {
  using namespace dxmt::dxbc;

  const EntryPoint &entry = shader->dxil_entry;
  uint32_t input_count = (uint32_t)entry.inputs.size();
  uint32_t max_input_register = 0;
  for (uint32_t i = 0; i < input_count; ++i) {
    const auto &element = entry.inputs[i];
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported vertex shader input layout");
    uint32_t reg = element.start_row;
    uint32_t mask = element_register_mask(element);
    max_input_register = std::max(max_input_register, reg + element.rows);

    switch (element.semantic_kind) {
    case SemanticKind::VertexID:
    case SemanticKind::InstanceID: {
      bool instance = element.semantic_kind == SemanticKind::InstanceID;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
          return instance ? io.InitializeInstanceIDInput(reg, mask) : io.InitializeVertexIDInput(reg, mask);
        });
      });
      break;
    }
    case SemanticKind::Arbitrary: {
      auto msl_type = to_signature_msl_type(element.component_type);
      if (!msl_type)
        return unsupported("dxil: unsupported vertex shader input component type");
      for (unsigned row = 0; row < element.rows; row++) {
        auto name = element_attribute_name(element, row);
        if (auto err = name.takeError())
          return err;
        shader->signature_handlers.push_back([=, name = *name, reg = reg + row](SignatureContext &ctx) {
          if (ctx.ia_layout) {
            for (unsigned j = 0; j < ctx.ia_layout->num_elements; ++j) {
              if (ctx.ia_layout->elements[j].reg != reg)
                continue;
              auto element_info = ctx.ia_layout->elements[j];
              auto slot_mask = ctx.ia_layout->slot_mask;
              auto vbuf_table = ctx.func_signature.DefineInput(
                  air::ArgumentBindingBuffer{
                      .buffer_size = {},
                      .location_index = SM50_BINDING_INDEX_VERTEX_BUFFER,
                      .array_size = 0,
                      .memory_access = air::MemoryAccess::read,
                      .address_space = air::AddressSpace::constant,
                      .type = air::msl_uint,
                      .arg_name = "vertex_buffers",
                      .raster_order_group = {},
                  }
              );
              bool store_as_half = element.component_type == ComponentType::F16 ||
                                   element.component_type == ComponentType::UNormF16 ||
                                   element.component_type == ComponentType::SNormF16;
              ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
                return io.PullVertexInput(vbuf_table, reg, mask, element_info, slot_mask, store_as_half);
              });
              return;
            }
          }
          uint32_t arg = ctx.func_signature.DefineInput(
              air::InputVertexStageIn{.attribute = reg, .type = *msl_type, .name = name}
          );
          ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask); });
        });
      }
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported vertex shader input semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_input_register = max_input_register;

  uint32_t output_count = (uint32_t)entry.outputs.size();
  uint32_t max_output_register = 0;
  for (uint32_t i = 0; i < output_count; ++i) {
    const auto &element = entry.outputs[i];
    if (element.semantic_kind == SemanticKind::ShadingRate)
      continue;
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported vertex shader output layout");
    uint32_t reg = element.start_row;
    uint32_t mask = element_register_mask(element);
    max_output_register = std::max(max_output_register, reg + element.rows);
    switch (element.semantic_kind) {
    case SemanticKind::Position: {
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t out = ctx.func_signature.DefineOutput(air::OutputPosition{.type = air::msl_float4});
        if (ctx.skip_vertex_output)
          return;
        ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
          return io.PopulateOutputSanitizePosition(reg, mask, ret, out);
        });
      });
      break;
    }
    case SemanticKind::Arbitrary: {
      auto msl_type = to_signature_msl_type(element.component_type);
      if (!msl_type)
        return unsupported("dxil: unsupported vertex shader output component type");
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        shader->signature_handlers.push_back([=, user = *user, reg = reg + row](SignatureContext &ctx) {
          auto type = *msl_type;
          uint32_t out_mask = mask;
          if (ctx.varying_link) {
            uint32_t width = linked_varying_width(ctx.varying_link, user);
            if (!width)
              return; /* the pixel shader does not read it */
            type = narrow_varying_type(type, width);
            out_mask = mask & ((1u << width) - 1u);
            if (!out_mask)
              out_mask = 1u; /* read but never written: undefined in D3D */
          }
          uint32_t out = ctx.func_signature.DefineOutput(air::OutputVertex{.user = user, .type = type});
          if (ctx.skip_vertex_output)
            return;
          ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
            return io.PopulateOutput(reg, out_mask, ret, out);
          });
        });
      }
      break;
    }
    case SemanticKind::RenderTargetArrayIndex:
    case SemanticKind::ViewPortArrayIndex: {
      bool render_target = element.semantic_kind == SemanticKind::RenderTargetArrayIndex;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t out = ctx.func_signature.DefineOutput(
            render_target ? air::FunctionOutput(air::OutputRenderTargetArrayIndex{})
                          : air::FunctionOutput(air::OutputViewportArrayIndex{})
        );
        if (ctx.skip_vertex_output)
          return;
        ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
          return io.PopulateOutput(reg, mask, ret, out);
        });
      });
      break;
    }
    case SemanticKind::ClipDistance:
    case SemanticKind::CullDistance: {
      bool clip = element.semantic_kind == SemanticKind::ClipDistance;
      auto &scalars = clip ? shader->clip_distance_scalars : shader->cull_distance_scalars;
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        for (uint32_t component = 0; component < element.cols; component++) {
          scalars.push_back({(uint8_t)(element.start_col + component), (uint8_t)(reg + row)});
        }
        shader->signature_handlers.push_back([=, user = *user, reg = reg + row](SignatureContext &ctx) {
          uint32_t out = ctx.func_signature.DefineOutput(air::OutputVertex{.user = user, .type = air::msl_float4});
          if (ctx.skip_vertex_output)
            return;
          ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
            return io.PopulateOutput(reg, mask, ret, out);
          });
        });
      }
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported vertex shader output semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_output_register = max_output_register;
  return llvm::Error::success();
}

std::optional<Interpolation>
to_air_interpolation(InterpolationMode mode) {
  switch (mode) {
  case InterpolationMode::Constant:
    return Interpolation::flat;
  case InterpolationMode::Linear:
    return Interpolation::center_perspective;
  case InterpolationMode::LinearCentroid:
    return Interpolation::centroid_perspective;
  case InterpolationMode::LinearNoperspective:
    return Interpolation::center_no_perspective;
  case InterpolationMode::LinearNoperspectiveCentroid:
    return Interpolation::centroid_no_perspective;
  case InterpolationMode::LinearSample:
    return Interpolation::sample_perspective;
  case InterpolationMode::LinearNoperspectiveSample:
    return Interpolation::sample_no_perspective;
  default:
    return std::nullopt;
  }
}

llvm::Error
initialize_pixel_signature(dxmt::dxbc::SM50ShaderInternal *shader) {
  using namespace dxmt::dxbc;

  const EntryPoint &entry = shader->dxil_entry;
  uint32_t input_count = (uint32_t)entry.inputs.size();
  uint32_t max_input_register = 0;
  for (uint32_t i = 0; i < input_count; ++i) {
    const auto &element = entry.inputs[i];

    if (element.semantic_kind == SemanticKind::SampleIndex) {
      using namespace shader::common;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t arg = ctx.func_signature.DefineInput(air::InputSampleIndex{});
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
          return io.InitializeInputAttribute(InputAttribute::SampleIndex, arg);
        });
      });
      continue;
    }

    if (element.semantic_kind == SemanticKind::ShadingRate) {
      continue;
    }

    if (element.semantic_kind == SemanticKind::Barycentrics) {
      // SV_Barycentrics has no register: the shader reads its three weights
      // from the hardware barycentric coordinate (perspective-correct unless
      // the signature asks for noperspective).
      using namespace shader::common;
      auto interpolation = to_air_interpolation(element.interpolation);
      if (!interpolation || *interpolation == air::Interpolation::flat)
        interpolation = air::Interpolation::center_perspective;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t arg = ctx.func_signature.DefineInput(air::InputBarycentricCoord{.interpolation = *interpolation});
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
          return io.InitializeInputAttribute(InputAttribute::BarycentricCoord, arg);
        });
      });
      continue;
    }

    if (element.start_row < 0 || element.start_col < 0)
      return unsupported(
          "dxil: unsupported pixel shader input layout (" + element.name + ", semantic kind " +
          std::to_string((uint32_t)element.semantic_kind) + ", row " + std::to_string(element.start_row) +
          ", col " + std::to_string(element.start_col) + ")"
      );
    uint32_t reg = (uint32_t)element.start_row;
    uint32_t mask = element_register_mask(element);
    max_input_register = std::max(max_input_register, reg + element.rows);

    switch (element.semantic_kind) {
    case SemanticKind::Position: {
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t arg = ctx.func_signature.DefineInput(
            air::InputPosition{.interpolation = air::Interpolation::center_no_perspective}
        );
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask, true); });
      });
      break;
    }
    case SemanticKind::Arbitrary: {
      auto msl_type = to_signature_msl_type(element.component_type);
      auto interpolation = to_air_interpolation(element.interpolation);
      if (!msl_type)
        return unsupported(
            "dxil: unsupported pixel shader input component type " + std::to_string(unsigned(element.component_type))
        );
      if (!interpolation)
        return unsupported("dxil: unsupported interpolation mode");
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        shader->signature_handlers.push_back([=, user = *user, reg = reg + row,
                                              interpolation = *interpolation](SignatureContext &ctx) {
          bool vertex_value = bool(ctx.vertex_value_reg_mask & (1 << i));
          bool pull_mode =
              !vertex_value && bool(ctx.pull_mode_reg_mask & (1 << i)) && interpolation != air::Interpolation::flat;
          auto type = *msl_type;
          if (ctx.varying_link)
            type = narrow_varying_type(type, pixel_input_width(mask, pull_mode || vertex_value));
          uint32_t arg = ctx.func_signature.DefineInput(
              air::InputFragmentStageIn{
                  .user = user, .type = type, .interpolation = interpolation, .pull_mode = pull_mode,
                  .vertex_value = vertex_value
              }
          );
          if (vertex_value) {
            // A per-vertex attribute (nointerpolation): plain reads take the
            // leading vertex, as D3D's flat attributes do.
            std::string type_name = air::get_name(type);
            ctx.resource.vertex_value_map[reg] = {arg, type_name};
            ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
              return io.InitializeVertexValueInput(arg, reg, mask, type_name);
            });
          } else if (pull_mode) {
            ctx.resource.interpolant_map[reg] = interpolant_descriptor{
                arg, (interpolation == air::Interpolation::sample_perspective ||
                      interpolation == air::Interpolation::center_perspective ||
                      interpolation == air::Interpolation::centroid_perspective)
            };
            uint32_t sampleidx_at = ~0u;
            switch (interpolation) {
            case Interpolation::sample_perspective:
            case Interpolation::sample_no_perspective:
              sampleidx_at = ctx.func_signature.DefineInput(air::InputSampleIndex{});
              break;
            default:
              break;
            }
            ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
              return io.InitializeInterpolatedInput(arg, reg, mask, interpolation, sampleidx_at);
            });
          } else {
            ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask); });
          }
        });
      }
      break;
    }
    case SemanticKind::IsFrontFace: {
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t arg = ctx.func_signature.DefineInput(air::InputFrontFacing{});
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask); });
      });
      break;
    }
    case SemanticKind::RenderTargetArrayIndex:
    case SemanticKind::ViewPortArrayIndex: {
      bool render_target = element.semantic_kind == SemanticKind::RenderTargetArrayIndex;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t arg = ctx.func_signature.DefineInput(
            render_target ? air::FunctionInput(air::InputRenderTargetArrayIndex{})
                          : air::FunctionInput(air::InputViewportArrayIndex{})
        );
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask); });
      });
      break;
    }
    case SemanticKind::ClipDistance:
    case SemanticKind::CullDistance: {
      auto interpolation = to_air_interpolation(element.interpolation);
      if (!interpolation)
        return unsupported("dxil: unsupported interpolation mode");
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        shader->signature_handlers.push_back([=, user = *user, reg = reg + row](SignatureContext &ctx) {
          uint32_t arg = ctx.func_signature.DefineInput(
              air::InputFragmentStageIn{
                  .user = user, .type = air::msl_float4, .interpolation = *interpolation, .pull_mode = false
              }
          );
          ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask); });
        });
      }
      break;
    }
    case SemanticKind::PrimitiveID: {
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t arg = ctx.func_signature.DefineInput(air::FunctionInput(air::InputPrimitiveID{}));
        ctx.prologue.Add([=](IOHelper &io) -> llvm::Error { return io.InitializeInput(arg, reg, mask); });
      });
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported pixel shader input semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_input_register = max_input_register;

  uint32_t output_count = (uint32_t)entry.outputs.size();
  uint32_t max_output_register = 0;
  for (uint32_t i = 0; i < output_count; ++i) {
    const auto &element = entry.outputs[i];
    if (element.rows != 1)
      return unsupported("dxil: unsupported pixel shader output layout");
    uint32_t reg = (uint32_t)element.start_row;
    uint32_t mask = element_register_mask(element);
    switch (element.semantic_kind) {
    case SemanticKind::Target: {
      if (element.start_row < 0 || element.start_col < 0 || reg >= 8)
        return unsupported("dxil: unsupported pixel shader output layout");
      auto msl_type = to_signature_msl_type(element.component_type);
      if (!msl_type)
        return unsupported("dxil: unsupported pixel shader output component type");
      max_output_register = std::max(max_output_register, reg + 1);
      shader->pso_valid_output_reg_mask |= (1u << reg);
      shader->signature_handlers.push_back([=, component_type = element.component_type](SignatureContext &ctx) {
        auto inferred_type =
            to_signature_msl_type_with_format(component_type, ctx.pixel_formats[ctx.dual_source_blending ? 0 : reg]);
        if (!inferred_type)
          inferred_type = msl_type;
        if (ctx.dual_source_blending && reg > 1)
          return;
        uint32_t out = ctx.func_signature.DefineOutput(
            air::OutputRenderTarget{.dual_source_blending = ctx.dual_source_blending, .index = reg, .type = *inferred_type}
        );
        std::array<float, 4> clamp_max = {0, 0, 0, 0};
        switch (ctx.pixel_formats[ctx.dual_source_blending ? 0 : reg]) {
        case air::MTLPixelFormat::R16Float:
        case air::MTLPixelFormat::RG16Float:
        case air::MTLPixelFormat::RGBA16Float:
          clamp_max = {65504.0f, 65504.0f, 65504.0f, 65504.0f};
          break;
        case air::MTLPixelFormat::RG11B10Float:
          clamp_max = {65024.0f, 65024.0f, 64512.0f, 65024.0f};
          break;
        case air::MTLPixelFormat::RGB9E5Float:
          clamp_max = {65408.0f, 65408.0f, 65408.0f, 65408.0f};
          break;
        default:
          break;
        }
        bool float_output = std::visit([](auto t) { return t.get_name(); }, *inferred_type) == "float4";
        const bool float32 = component_type == ComponentType::F32 || component_type == ComponentType::UNormF32 ||
                             component_type == ComponentType::SNormF32;
        if (float32 && (ctx.unorm_output_reg_mask & (1u << reg)))
          ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
            return io.PopulateOutputFixUnorm(reg, mask, ret, out);
          });
        else if (float32 && float_output && clamp_max[0] != 0)
          ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
            return io.PopulateOutputClampFloat(reg, mask, ret, out, clamp_max.data());
          });
        else
          ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
            return io.PopulateOutput(reg, mask, ret, out);
          });
      });
      break;
    }
    case SemanticKind::Depth:
    case SemanticKind::DepthLessEqual:
    case SemanticKind::DepthGreaterEqual: {
      air::DepthArgument depth_argument =
          element.semantic_kind == SemanticKind::DepthLessEqual      ? air::DepthArgument::less
          : element.semantic_kind == SemanticKind::DepthGreaterEqual ? air::DepthArgument::greater
                                                                     : air::DepthArgument::any;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.prologue.Add([](IOHelper &io) -> llvm::Error { return io.CreateDepthOutputRegister(); });
      });
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        if (ctx.disable_depth_output)
          return;
        uint32_t out = ctx.func_signature.DefineOutput(air::OutputDepth{.depth_argument = depth_argument});
        ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
          return io.PopulateOutputDepth(ret, out);
        });
      });
      break;
    }
    case SemanticKind::Coverage: {
      shader->signature_handlers.push_back([](SignatureContext &ctx) {
        ctx.prologue.Add([](IOHelper &io) -> llvm::Error { return io.CreateCoverageMaskOutputRegister(); });
        auto out = ctx.func_signature.DefineOutput(air::OutputCoverageMask{});
        ctx.epilogue.Add(
            [=, sample_mask = ctx.pso_sample_mask](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
              return io.PopulateOutputCoverageMask(ret, out, sample_mask);
            }
        );
      });
      shader->ps_has_coverage_output = 1;
      break;
    }
    case SemanticKind::StencilRef: {
      shader->signature_handlers.push_back([](SignatureContext &ctx) {
        ctx.prologue.Add([](IOHelper &io) -> llvm::Error { return io.CreateStencilRefOutputRegister(); });
        auto out = ctx.func_signature.DefineOutput(air::OutputStencilRef{});
        ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
          return io.PopulateOutputStencilRef(ret, out);
        });
      });
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported pixel shader output semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_output_register = max_output_register;
  return llvm::Error::success();
}

llvm::Error
initialize_geometry_signature(dxmt::dxbc::SM50ShaderInternal *shader) {
  using namespace dxmt::dxbc;

  const EntryPoint &entry = shader->dxil_entry;
  auto &mesh_output_handlers = shader->mesh_output_handlers;
  uint32_t &num_mesh_vertex_data = shader->num_mesh_vertex_data;

  uint32_t input_count = (uint32_t)entry.inputs.size();
  uint32_t max_input_register = 0;
  for (uint32_t i = 0; i < input_count; ++i) {
    const auto &element = entry.inputs[i];

    if (element.semantic_kind == SemanticKind::PrimitiveID)
      continue; // it has special dx.op.primitiveID instrinsic

    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported geometry shader input layout");
    uint32_t reg = element.start_row;
    max_input_register = std::max(max_input_register, reg + element.rows);
  }
  shader->max_input_register = max_input_register;

  uint32_t output_count = (uint32_t)entry.outputs.size();
  uint32_t max_output_register = 0;
  for (uint32_t i = 0; i < output_count; ++i) {
    const auto &element = entry.outputs[i];
    if (element.semantic_kind == SemanticKind::ShadingRate)
      continue;
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported geometry shader output layout");
    uint32_t reg = element.start_row;
    uint32_t mask = element_register_mask(element);
    max_output_register = std::max(max_output_register, reg + element.rows);
    switch (element.semantic_kind) {
    case SemanticKind::Position: {
      shader->func_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputPosition(reg, mask, output.vertex_id);
      });
      break;
    }
    case SemanticKind::Arbitrary: {
      auto msl_type = to_signature_msl_type(element.component_type);
      if (!msl_type)
        return unsupported("dxil: unsupported vertex shader output component type");
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        auto const mesh_vertex_data_index = num_mesh_vertex_data++;
        shader->func_signature.DefineMeshVertexOutput(
            air::OutputMeshData{.user = *user, .type = *msl_type, .index = mesh_vertex_data_index}
        );
        mesh_output_handlers.push_back([=, type = *msl_type](MeshOutputContext &output, IOHelper &io) {
          io.PopulateMeshOutputVertexData(reg, mask, mesh_vertex_data_index, output.vertex_id, type);
        });
      }
      break;
    }
    case SemanticKind::RenderTargetArrayIndex: {
      shader->func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputRenderTargetArrayIndex(reg, mask, output.primitive_id);
      });
      break;
    }
    case SemanticKind::ViewPortArrayIndex: {
      shader->func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputViewportArrayIndex(reg, mask, output.primitive_id);
      });
      break;
    }
    case SemanticKind::ClipDistance:
    case SemanticKind::CullDistance: {
      bool clip = element.semantic_kind == SemanticKind::ClipDistance;
      auto &scalars = clip ? shader->clip_distance_scalars : shader->cull_distance_scalars;
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        for (uint32_t component = 0; component < element.cols; component++) {
          scalars.push_back({(uint8_t)(element.start_col + component), (uint8_t)(reg + row)});
        }
        auto const mesh_vertex_data_index = num_mesh_vertex_data++;
        shader->func_signature.DefineMeshVertexOutput(
            air::OutputMeshData{.user = *user, .type = air::msl_float4, .index = mesh_vertex_data_index}
        );
        mesh_output_handlers.push_back([=, reg = reg + row](MeshOutputContext &output, IOHelper &io) {
          io.PopulateMeshOutputVertexData(reg, mask, mesh_vertex_data_index, output.vertex_id, air::msl_float4);
        });
      }
      break;
    }
    case SemanticKind::PrimitiveID: {
      shader->func_signature.DefineMeshPrimitiveOutput(air::OutputPrimitiveID{});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputPrimitiveID(reg, mask, output.primitive_id);
      });
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported geometry shader output semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_output_register = max_output_register;
  return llvm::Error::success();
}

/* D3D12 mesh shader. It runs as an object function that writes its outputs to a scratch buffer and a vertex
   function reads them back, so its output signature is the one of a vertex shader (signature_handlers). */
llvm::Error
initialize_mesh_signature(dxmt::dxbc::SM50ShaderInternal *shader) {
  using namespace dxmt::dxbc;

  const EntryPoint &entry = shader->dxil_entry;
  if (!entry.patch_constants.empty())
    return unsupported("dxil: mesh shader primitive outputs are not supported");
  shader->max_input_register = 0;

  uint32_t output_count = (uint32_t)entry.outputs.size();
  uint32_t max_output_register = 0;
  for (uint32_t i = 0; i < output_count; ++i) {
    const auto &element = entry.outputs[i];
    if (element.semantic_kind == SemanticKind::ShadingRate)
      continue;
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported mesh shader output layout");
    uint32_t reg = element.start_row;
    uint32_t mask = element_register_mask(element);
    max_output_register = std::max(max_output_register, reg + element.rows);
    switch (element.semantic_kind) {
    case SemanticKind::Position: {
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t out = ctx.func_signature.DefineOutput(air::OutputPosition{.type = air::msl_float4});
        ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
          return io.PopulateOutputSanitizePosition(reg, mask, ret, out);
        });
      });
      break;
    }
    case SemanticKind::Arbitrary: {
      auto msl_type = to_signature_msl_type(element.component_type);
      if (!msl_type)
        return unsupported("dxil: unsupported mesh shader output component type");
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        shader->signature_handlers.push_back([=, user = *user, reg = reg + row](SignatureContext &ctx) {
          auto type = *msl_type;
          uint32_t out_mask = mask;
          if (ctx.varying_link) {
            uint32_t width = linked_varying_width(ctx.varying_link, user);
            if (!width)
              return; /* the pixel shader does not read it */
            type = narrow_varying_type(type, width);
            out_mask = mask & ((1u << width) - 1u);
            if (!out_mask)
              out_mask = 1u; /* read but never written: undefined in D3D */
          }
          uint32_t out = ctx.func_signature.DefineOutput(air::OutputVertex{.user = user, .type = type});
          ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
            return io.PopulateOutput(reg, out_mask, ret, out);
          });
        });
      }
      break;
    }
    case SemanticKind::RenderTargetArrayIndex:
    case SemanticKind::ViewPortArrayIndex: {
      bool render_target = element.semantic_kind == SemanticKind::RenderTargetArrayIndex;
      shader->signature_handlers.push_back([=](SignatureContext &ctx) {
        uint32_t out = ctx.func_signature.DefineOutput(
            render_target ? air::FunctionOutput(air::OutputRenderTargetArrayIndex{})
                          : air::FunctionOutput(air::OutputViewportArrayIndex{})
        );
        ctx.epilogue.Add([=](llvm::Value *ret, IOHelper &io) -> llvm::Expected<llvm::Value *> {
          return io.PopulateOutput(reg, mask, ret, out);
        });
      });
      break;
    }
    case SemanticKind::ClipDistance:
    case SemanticKind::CullDistance: {
      bool clip = element.semantic_kind == SemanticKind::ClipDistance;
      auto &scalars = clip ? shader->clip_distance_scalars : shader->cull_distance_scalars;
      for (unsigned row = 0; row < element.rows; row++)
        for (uint32_t component = 0; component < element.cols; component++)
          scalars.push_back({(uint8_t)(element.start_col + component), (uint8_t)(reg + row)});
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported mesh shader output semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_output_register = max_output_register;
  return llvm::Error::success();
}

llvm::Error
initialize_hull_signature(dxmt::dxbc::SM50ShaderInternal *shader) {
  using namespace dxmt::dxbc;

  const EntryPoint &entry = shader->dxil_entry;
  uint32_t max_input_register = 0;
  for (const auto &element : entry.inputs) {
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported hull shader input layout");
    uint32_t reg = element.start_row;
    max_input_register = std::max(max_input_register, reg + element.rows);
  }
  shader->max_input_register = max_input_register;

  uint32_t max_output_register = 0;
  for (const auto &element : entry.outputs) {
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported hull shader output layout");
    uint32_t reg = element.start_row;
    max_output_register = std::max(max_output_register, reg + element.rows);
  }
  shader->max_output_register = max_output_register;

  uint32_t max_patch_constant_output_register = 0;
  for (const auto &element : entry.patch_constants) {
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported hull shader output layout");
    uint32_t reg = element.start_row;
    max_patch_constant_output_register = std::max(max_patch_constant_output_register, reg + element.rows);
    switch (element.semantic_kind) {
    case SemanticKind::TessFactor:
    case SemanticKind::InsideTessFactor: {
      for (unsigned row = 0; row < element.rows; row++) {
        auto tess_factor_index = element.semantic_indices[row];
        if (element.semantic_kind == SemanticKind::InsideTessFactor) {
          tess_factor_index += element.semantic_indices.size() == 1 ? 3 : 4;
        }
        shader->patch_constant_scalars.push_back(
            {.component = static_cast<uint8_t>(element.start_col),
             .reg = static_cast<uint8_t>(row + element.start_row),
             .tess_factor_index = static_cast<int8_t>(tess_factor_index)}
        );
      }
      break;
    }
    case SemanticKind::Arbitrary: {
      for (unsigned row = 0; row < element.rows; row++) {
        for (unsigned col = 0; col < element.cols; col++) {
          shader->patch_constant_scalars.push_back(
              {.component = static_cast<uint8_t>(col + element.start_col),
               .reg = static_cast<uint8_t>(row + element.start_row),
               .tess_factor_index = -1}
          );
        }
      }
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported hull shader patch constant semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_patch_constant_output_register = max_patch_constant_output_register;

  return llvm::Error::success();
}

llvm::Error
initialize_domain_signature(dxmt::dxbc::SM50ShaderInternal *shader) {
  using namespace dxmt::dxbc;

  const EntryPoint &entry = shader->dxil_entry;
  auto &mesh_output_handlers = shader->mesh_output_handlers;
  uint32_t &num_mesh_vertex_data = shader->num_mesh_vertex_data;

  for (const auto &element : entry.inputs) {
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported domain shader input layout");
  }

  uint32_t max_pc_input_register = 0;
  for (const auto &element : entry.patch_constants) {
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported domain shader input layout");
    uint32_t reg = element.start_row;
    max_pc_input_register = std::max(max_pc_input_register, reg + element.rows);
  }
  shader->max_input_register = max_pc_input_register;

  uint32_t max_output_register = 0;
  for (const auto &element : entry.outputs) {
    if (element.semantic_kind == SemanticKind::ShadingRate)
      continue;
    if (element.start_row < 0 || element.start_col < 0)
      return unsupported("dxil: unsupported domain shader output layout");
    uint32_t reg = element.start_row;
    uint32_t mask = element_register_mask(element);
    max_output_register = std::max(max_output_register, reg + element.rows);

    switch (element.semantic_kind) {
    case SemanticKind::Position: {
      shader->func_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputPosition(reg, mask, output.vertex_id);
      });
      break;
    }
    case SemanticKind::Arbitrary: {
      auto msl_type = to_signature_msl_type(element.component_type);
      if (!msl_type)
        return unsupported("dxil: unsupported domain shader output component type");
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        auto const mesh_vertex_data_index = num_mesh_vertex_data++;
        shader->func_signature.DefineMeshVertexOutput(
            air::OutputMeshData{.user = *user, .type = *msl_type, .index = mesh_vertex_data_index}
        );
        mesh_output_handlers.push_back([=, type = *msl_type](MeshOutputContext &output, IOHelper &io) {
          io.PopulateMeshOutputVertexData(reg, mask, mesh_vertex_data_index, output.vertex_id, type);
        });
      }
      break;
    }
    case SemanticKind::RenderTargetArrayIndex: {
      shader->func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputRenderTargetArrayIndex(reg, mask, output.primitive_id);
      });
      break;
    }
    case SemanticKind::ViewPortArrayIndex: {
      shader->func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
      mesh_output_handlers.push_back([=](MeshOutputContext &output, IOHelper &io) {
        io.PopulateMeshOutputViewportArrayIndex(reg, mask, output.primitive_id);
      });
      break;
    }
    case SemanticKind::ClipDistance:
    case SemanticKind::CullDistance: {
      bool clip = element.semantic_kind == SemanticKind::ClipDistance;
      auto &scalars = clip ? shader->clip_distance_scalars : shader->cull_distance_scalars;
      for (unsigned row = 0; row < element.rows; row++) {
        auto user = element_attribute_name(element, row);
        if (auto err = user.takeError())
          return err;
        for (uint32_t component = 0; component < element.cols; component++) {
          scalars.push_back({(uint8_t)(element.start_col + component), (uint8_t)(reg + row)});
        }
        auto const mesh_vertex_data_index = num_mesh_vertex_data++;
        shader->func_signature.DefineMeshVertexOutput(
            air::OutputMeshData{.user = *user, .type = air::msl_float4, .index = mesh_vertex_data_index}
        );
        mesh_output_handlers.push_back([=, reg = reg + row](MeshOutputContext &output, IOHelper &io) {
          io.PopulateMeshOutputVertexData(reg, mask, mesh_vertex_data_index, output.vertex_id, air::msl_float4);
        });
      }
      break;
    }
    default:
      return unsupported(
          "dxil: unsupported domain shader output semantic " + std::to_string((uint32_t)element.semantic_kind)
      );
    }
  }
  shader->max_output_register = max_output_register;
  return llvm::Error::success();
}

llvm::Error
initialize_shader(dxmt::dxbc::SM50ShaderInternal *shader, const Info &info) {
  using namespace microsoft;

  if (info.entry_points.size() != 1)
    return llvm::make_error<UnsupportedFeature>("dxil: only a single entry point is supported");
  const EntryPoint &entry = info.entry_points.front();

  shader->dxil_entry = entry;

  const char *stage = info.shader_model.stage.c_str();
  if (info.shader_model.stage == "cs") {
    shader->shader_type = microsoft::D3D11_SB_COMPUTE_SHADER;
  } else if (info.shader_model.stage == "vs") {
    shader->shader_type = microsoft::D3D10_SB_VERTEX_SHADER;
    if (auto err = initialize_vertex_signature(shader))
      return err;
  } else if (info.shader_model.stage == "ps") {
    shader->shader_type = microsoft::D3D10_SB_PIXEL_SHADER;
    if (auto err = initialize_pixel_signature(shader))
      return err;
  } else if (info.shader_model.stage == "gs") {
    shader->shader_type = microsoft::D3D10_SB_GEOMETRY_SHADER;
    if (auto err = initialize_geometry_signature(shader))
      return err;
  } else if (info.shader_model.stage == "ms") {
    shader->shader_type = dxmt::dxbc::kMeshShaderType;
    if (auto err = initialize_mesh_signature(shader))
      return err;
  } else if (info.shader_model.stage == "hs") {
    shader->shader_type = microsoft::D3D11_SB_HULL_SHADER;
    if (auto err = initialize_hull_signature(shader))
      return err;
  } else if (info.shader_model.stage == "ds") {
    shader->shader_type = microsoft::D3D11_SB_DOMAIN_SHADER;
    if (auto err = initialize_domain_signature(shader))
      return err;
  } else {
    return llvm::make_error<UnsupportedFeature>("dxil: unsupported shader stage " + std::string(stage));
  }

  llvm::SmallVector<const llvm::Function *, 2> functions;
  if (entry.function)
    functions.push_back(entry.function);
  else if (shader->shader_type != microsoft::D3D11_SB_HULL_SHADER)
    return llvm::make_error<UnsupportedFeature>("dxil: entry point is null for stage " + std::string(stage));

  auto &func_signature = shader->func_signature;
  for (auto &property : entry.properties) {
    switch (property.tag) {
    case EntryPropertyTag::ShaderFlags: {
      if (property.shader_flags & kShaderFlagForceEarlyDepthStencilTest)
        func_signature.UseEarlyFragmentTests();
      break;
    }
    case EntryPropertyTag::NumThreads: {
      auto n = property.num_threads;
      shader->threadgroup_size[0] = n.x;
      shader->threadgroup_size[1] = n.y;
      shader->threadgroup_size[2] = n.z;
      func_signature.UseMaxWorkgroupSize(n.x * n.y * n.z);
      break;
    }
    case EntryPropertyTag::MSState: {
      auto n = property.ms_state.num_threads;
      shader->threadgroup_size[0] = n.x;
      shader->threadgroup_size[1] = n.y;
      shader->threadgroup_size[2] = n.z;
      shader->ms_max_vertex_count = property.ms_state.max_vertex_count;
      shader->ms_max_primitive_count = property.ms_state.max_primitive_count;
      shader->ms_output_topology = property.ms_state.output_topology;
      if (property.ms_state.payload_size)
        return llvm::make_error<UnsupportedFeature>("dxil: mesh shader payload (amplification) is not supported");
      break;
    }
    case EntryPropertyTag::GSState: {
      shader->gs_input_primitive = (microsoft::D3D10_SB_PRIMITIVE)property.gs_state.input_primitive;
      shader->gs_output_topology = (microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY)property.gs_state.output_topology;
      shader->gs_instance_count = property.gs_state.instance_count;
      shader->gs_max_vertex_output = property.gs_state.max_vertex_count;
      break;
    }
    case EntryPropertyTag::HSState: {
      shader->tessellation_domain = (microsoft::D3D11_SB_TESSELLATOR_DOMAIN)property.hs_state.domain;
      shader->max_tesselation_factor = std::clamp(property.hs_state.max_tessellation_factor, 1.0f, 64.0f);
      shader->input_control_point_count = property.hs_state.input_control_point_count;
      shader->output_control_point_count = property.hs_state.output_control_point_count;
      shader->hull_maximum_threads_per_patch =
          std::max(shader->input_control_point_count, shader->output_control_point_count);
      shader->tessellation_partition = (microsoft::D3D11_SB_TESSELLATOR_PARTITIONING)property.hs_state.partitioning;
      shader->tessellator_output_primitive =
          (microsoft::D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE)property.hs_state.output_primitive;
      functions.push_back(property.hs_state.patch_constant_function);
      shader->shader_info.no_control_point_phase_passthrough = !!entry.function;
      break;
    }
    case EntryPropertyTag::DSState: {
      shader->tessellation_domain = (microsoft::D3D11_SB_TESSELLATOR_DOMAIN)property.ds_state.domain;
      // shader->input_control_point_count = property.ds_state.input_control_point_count; // not used
      break;
    }
    default:
      break;
    }
  }

  auto &shader_info = shader->shader_info;
  for (auto &resource : entry.resources) {
    dxbc::ResourceRange range{resource.id, resource.lower_bound, resource.range_size, resource.space};

    switch (resource.resource_class) {
    case ResourceClass::Sampler: {
      dxbc::SamplerInfo sampler{};
      sampler.range = range;
      shader_info.samplerMap[resource.id] = sampler;
      break;
    }
    case ResourceClass::CBV: {
      dxbc::ConstantBufferInfo cbuffer{};
      cbuffer.range = range;
      cbuffer.size_in_vec4 = (resource.cbuffer_size + 15) / 16;
      shader_info.cbufferMap[resource.id] = cbuffer;
      break;
    }
    case ResourceClass::SRV: {
      auto type = to_shader_resource_type(resource.kind);
      if (!type)
        return unsupported("dxil: unsupported shader resource kind");
      auto scaler = resource.kind == ResourceKind::StructuredBuffer || resource.kind == ResourceKind::RawBuffer ||
                          resource.kind == ResourceKind::RTAccelerationStructure
                        ? std::optional(dxmt::shader::common::ScalerDataType::Uint)
                        : to_shader_scaler((ComponentType)resource.element_type);
      if (!scaler)
        return unsupported("dxil: unsupported shader resource component type");
      dxbc::ShaderResourceViewInfo srv{};
      srv.range = range;
      srv.scaler_type = *scaler;
      srv.resource_type = *type;
      srv.structure_stride = resource.element_stride;
      shader_info.srvMap[resource.id] = srv;
      break;
    }
    case ResourceClass::UAV: {
      auto type = to_shader_resource_type(resource.kind);
      if (!type)
        return unsupported("dxil: unsupported unordered access resource kind");
      auto scaler = resource.kind == ResourceKind::StructuredBuffer || resource.kind == ResourceKind::RawBuffer ||
                          resource.kind == ResourceKind::RTAccelerationStructure
                        ? std::optional(dxmt::shader::common::ScalerDataType::Uint)
                        : to_shader_scaler((ComponentType)resource.element_type);
      if (!scaler)
        return unsupported("dxil: unsupported shader resource component type");
      dxbc::UnorderedAccessViewInfo uav{};
      uav.range = range;
      uav.scaler_type = *scaler;
      uav.resource_type = *type;
      uav.global_coherent = resource.globally_coherent;
      uav.rasterizer_order = resource.rasterizer_ordered;
      uav.with_counter = resource.has_counter;
      uav.structure_stride = resource.element_stride;
      shader_info.uavMap[resource.id] = uav;
      break;
    }
    default:
      break;
    }
  }

  uint32_t next_direct_heap_id = 0;
  for (auto func : functions) {
    for (auto &bb : *func) {
      for (auto &inst : bb) {
        auto *ci = dyn_cast<CallInst>(&inst);
        if (!ci)
          continue;
        auto *callee = ci->getCalledFunction();
        if (!callee || !callee->getName().startswith("dx.op."))
          continue;
        auto opcode = asU32(ci->getArgOperand(0));
        if (!opcode || *opcode != kOpAnnotateHandle)
          continue;
        auto *src = dyn_cast<CallInst>(ci->getArgOperand(1));
        if (!src || !src->getCalledFunction() || !src->getCalledFunction()->getName().startswith("dx.op."))
          continue;
        auto src_op = asU32(src->getArgOperand(0));
        if (!src_op || *src_op != kOpCreateHandleFromHeap)
          continue;
        auto props = parse_resource_properties(ci->getArgOperand(2));
        if (!props)
          return unsupported("dxil: non-constant annotateHandle resource properties");
        uint32_t tag = props->first;
        uint32_t param = props->second;
        ResourceKind kind = static_cast<ResourceKind>(tag & 0xff);
        bool is_uav = (tag & (1u << 12)) != 0;
        bool is_rov = (tag & (1u << 13)) != 0;
        bool is_coherent = (tag & (1u << 14)) != 0;
        bool has_counter = (tag & (1u << 15)) != 0;
        uint32_t range_id = 0x80000000u + next_direct_heap_id++;
        dxbc::ResourceRange range{range_id, 0, ~0u, ~0u, true};
        ResourceClass res_class = ResourceClass::SRV;

        if (kind == ResourceKind::CBuffer) {
          res_class = ResourceClass::CBV;
          dxbc::ConstantBufferInfo cbuffer{};
          cbuffer.range = range;
          cbuffer.size_in_vec4 = (param + 15) / 16;
          shader_info.cbufferMap[range_id] = cbuffer;
        } else if (kind == ResourceKind::Sampler) {
          res_class = ResourceClass::Sampler;
          dxbc::SamplerInfo sampler{};
          sampler.range = range;
          shader_info.samplerMap[range_id] = sampler;
        } else {
          res_class = is_uav ? ResourceClass::UAV : ResourceClass::SRV;
          auto type = to_shader_resource_type(kind);
          if (!type)
            return unsupported("dxil: unsupported direct heap resource kind");
          auto scaler = kind == ResourceKind::StructuredBuffer || kind == ResourceKind::RawBuffer ||
                                kind == ResourceKind::RTAccelerationStructure
                            ? std::optional(dxmt::shader::common::ScalerDataType::Uint)
                            : to_shader_scaler(static_cast<ComponentType>(param & 0xff));
          if (!scaler)
            return unsupported(
                "dxil: unsupported direct heap resource component type " + std::to_string(param & 0xff) + " (kind " +
                std::to_string((uint32_t)kind) + (is_uav ? ", uav)" : ", srv)")
            );
          uint32_t stride = kind == ResourceKind::StructuredBuffer ? param : 0;
          if (is_uav) {
            dxbc::UnorderedAccessViewInfo uav{};
            uav.range = range;
            uav.scaler_type = *scaler;
            uav.resource_type = *type;
            uav.global_coherent = is_coherent;
            uav.rasterizer_order = is_rov;
            uav.with_counter = has_counter;
            uav.structure_stride = stride;
            shader_info.uavMap[range_id] = uav;
          } else {
            dxbc::ShaderResourceViewInfo srv{};
            srv.range = range;
            srv.scaler_type = *scaler;
            srv.resource_type = *type;
            srv.structure_stride = stride;
            shader_info.srvMap[range_id] = srv;
          }
        }
        shader->dxil_entry.direct_heap_handles[ci] = {res_class, range_id};
      }
    }
  }

  // clang-format off
  for (auto func : functions) { for (auto &bb : *func) {
    for (auto &inst : bb) {
      auto *ci = dyn_cast<CallInst>(&inst);
      if (!ci)
        continue;
      auto *callee = ci->getCalledFunction();
      if (!callee || !callee->getName().startswith("dx.op."))
        continue;
      auto opcode = asU32(ci->getArgOperand(0));
      if (!opcode)
        continue;

      auto record_usage = [&](bool read, bool written, bool sampled, bool compared) -> llvm::Error {
        auto key = resolve_handle(ci->getArgOperand(1), shader->dxil_entry);
        if (!key)
          return key.takeError();
        switch ((ResourceClass)key->first) {
        case ResourceClass::SRV: {
          auto found = shader_info.srvMap.find(key->second);
          if (found != shader_info.srvMap.end()) {
            found->second.read |= read;
            found->second.sampled |= sampled;
            found->second.compared |= compared;
          }
          break;
        }
        case ResourceClass::UAV: {
          auto found = shader_info.uavMap.find(key->second);
          if (found != shader_info.uavMap.end()) {
            found->second.read |= read;
            found->second.written |= written;
          }
          break;
        }
        default:
          break;
        }
        return llvm::Error::success();
      };

      switch (*opcode) {
      case kOpCreateHandle:
      case kOpCreateHandleFromBinding:
      case kOpAnnotateHandle: {
        auto key = resolve_handle(ci, shader->dxil_entry);
        if (!key)
          return key.takeError();
        break;
      }
      case kOpTextureLoad:
      case kOpBufferLoad:
      case kOpRawBufferLoad:
        if (auto err = record_usage(true, false, false, false))
          return err;
        break;
      case kOpTextureStore:
      case kOpTextureStoreSample:
      case kOpBufferStore:
      case kOpRawBufferStore:
        if (auto err = record_usage(false, true, false, false))
          return err;
        break;
      case kOpAtomicBinOp:
      case kOpAtomicCmpXchg:
        if (auto err = record_usage(true, true, false, false))
          return err;
        break;
      case kOpSample:
      case kOpSampleBias:
      case kOpSampleLevel:
      case kOpSampleGrad:
      case kOpTextureGather:
      case kOpTextureGatherRaw:
        if (auto err = record_usage(false, false, true, false))
          return err;
        break;
      case kOpSampleCmp:
      case kOpSampleCmpLevelZero:
      case kOpSampleCmpLevel:
      case kOpTextureGatherCmp:
        if (auto err = record_usage(false, false, true, true))
          return err;
        break;
      case kOpTexture2DMSGetSamplePosition:
      case kOpRenderTargetGetSamplePosition:
        shader_info.use_samplepos = true;
        break;
      case kOpCoverage: {
        using namespace dxmt::dxbc;
        using namespace shader::common;
        shader->signature_handlers.push_back([=](SignatureContext &ctx) {
          uint32_t arg = ctx.func_signature.DefineInput(air::InputInputCoverage{});
          ctx.prologue.Add([=](IOHelper &io) -> llvm::Error {
            return io.InitializeInputAttribute(InputAttribute::CoverageMask, arg);
          });
        });
        break;
      }
      case kOpLoadOutputControlPoint:
        shader_info.output_control_point_read = true;
        break;
      case kOpEvalSnapped:
      case kOpEvalCentroid:
      case kOpEvalSampleIndex: {
        auto reg_index = asU32(ci->getArgOperand(1));
        if (!reg_index)
          return unsupported("dxil: non-constant eval index");
        if (reg_index.value() > 31)
          return unsupported("dxil: eval index larger than 31");
        shader_info.pull_mode_reg_mask |= (1 << reg_index.value());
        break;
      }
      case kOpAttributeAtVertex: {
        auto reg_index = asU32(ci->getArgOperand(1));
        if (!reg_index)
          return unsupported("dxil: non-constant attributeAtVertex index");
        if (reg_index.value() > 31)
          return unsupported("dxil: attributeAtVertex index larger than 31");
        shader_info.vertex_value_reg_mask |= (1 << reg_index.value());
        break;
      }
      case kOpMsad:
        shader_info.use_msad = true;
        break;
      case kOpAllocateRayQuery:
      case kOpTraceRay: {
        if (!shader_info.use_raytracing) {
          shader_info.use_raytracing = true;
          shader->signature_handlers.push_back([=](dxmt::dxbc::SignatureContext &ctx) {
            uint32_t arg = ctx.func_signature.DefineInput(air::ArgumentBindingBuffer{
                .buffer_size = {},
                .location_index = SM50_BINDING_INDEX_RT_VA_TABLE,
                .array_size = 0,
                .memory_access = air::MemoryAccess::read,
                .address_space = air::AddressSpace::device,
                .type = air::msl_ulong,
                .arg_name = "rt_va_table",
                .raster_order_group = {},
            });
            ctx.prologue.Add([=](dxmt::dxbc::IOHelper &io) -> llvm::Error {
              io.SetRaytracingVATableArg(arg);
              return llvm::Error::success();
            });
          });
        }
        break;
      }
      default:
        break;
      }
    }
  }}
  // clang-format on

  return llvm::Error::success();
}

uint32_t
next_pow2(uint32_t x) {
  return x == 1 ? 1 : 1 << (32 - __builtin_clz(x - 1));
}

bool
fill_varying_link(dxmt::dxbc::SM50ShaderInternal *shader, SM50_SHADER_VARYING_LINK_DATA *out) {
  using namespace dxmt::dxbc;
  const EntryPoint &entry = shader->dxil_entry;
  if (shader->shader_type != microsoft::D3D10_SB_PIXEL_SHADER)
    return false;
  uint32_t n = 0;
  for (uint32_t i = 0; i < (uint32_t)entry.inputs.size(); ++i) {
    const auto &element = entry.inputs[i];
    if (element.semantic_kind != SemanticKind::Arbitrary)
      continue;
    if (element.start_row < 0 || element.start_col < 0)
      return false;
    auto interpolation = to_air_interpolation(element.interpolation);
    if (!interpolation)
      return false;
    bool pull_mode = bool(shader->shader_info.pull_mode_reg_mask & (1 << i)) && *interpolation != air::Interpolation::flat;
    pull_mode = pull_mode || bool(shader->shader_info.vertex_value_reg_mask & (1 << i));
    uint32_t width = pixel_input_width(element_register_mask(element), pull_mode);
    for (unsigned row = 0; row < element.rows; row++) {
      auto user = element_attribute_name(element, row);
      if (!user) {
        llvm::consumeError(user.takeError());
        return false;
      }
      if (n >= SM50_MAX_LINKED_VARYINGS || user->size() >= sizeof(out->varyings[0].user))
        return false;
      strcpy(out->varyings[n].user, user->c_str());
      out->varyings[n].width = width;
      n++;
    }
  }
  out->num_varyings = n;
  return true;
}

int
initialize(
    const void *pDxilBlob, size_t DxilBlobSize, sm50_shader_t *ppShader, MTL_SHADER_REFLECTION *pRefl,
    sm50_error_t *ppError
) {
  auto errorObj = std::make_unique<dxmt::dxbc::SM50ErrorInternal>();
  llvm::raw_svector_ostream errorOut(errorObj->buf);

  auto parsed = parse_dxil_blob(llvm::StringRef((const char *)pDxilBlob, DxilBlobSize));
  if (!parsed) {
    errorOut << llvm::toString(parsed.takeError());
    SM50_RETURN_ERROR(errorObj, ppError, 1);
  }
  auto shader = std::make_unique<dxmt::dxbc::SM50ShaderInternal>();
  shader->dxil_context = std::move(parsed->context);
  shader->dxil = std::move(parsed->module);

  if (auto err = initialize_shader(shader.get(), parsed->info)) {
    errorOut << llvm::toString(std::move(err));
    SM50_RETURN_ERROR(errorObj, ppError, 1);
  }

  if (pRefl) {
    *pRefl = {};
    pRefl->ConstanttBufferTableBindIndex = ~0u;
    pRefl->ArgumentBufferBindIndex = ~0u;
    pRefl->NumOutputElement = shader->max_output_register;
    switch (shader->shader_type) {
    case microsoft::D3D11_SB_COMPUTE_SHADER:
      pRefl->ThreadgroupSize[0] = shader->threadgroup_size[0];
      pRefl->ThreadgroupSize[1] = shader->threadgroup_size[1];
      pRefl->ThreadgroupSize[2] = shader->threadgroup_size[2];
      /* DXC only declares the dx.op functions the shader calls */
      for (auto &F : shader->dxil->functions()) {
        auto Name = F.getName();
        if (Name.startswith("dx.op.atomic") || Name.startswith("dx.op.rawBufferStore") ||
            Name.startswith("dx.op.bufferStore") || Name.startswith("dx.op.textureStore")) {
          pRefl->WritesUAV = 1;
          break;
        }
      }
      break;
    case microsoft::D3D10_SB_PIXEL_SHADER:
      pRefl->PixelShader.ValidRenderTargets = shader->pso_valid_output_reg_mask;
      pRefl->PixelShader.HasCoverageOutput = shader->ps_has_coverage_output;
      break;
    case dxmt::dxbc::kMeshShaderType:
      pRefl->MeshMaxPrimitives = shader->ms_max_primitive_count;
      pRefl->MeshGroupStride = mesh_group_stride(shader.get());
      pRefl->ThreadgroupSize[0] = shader->threadgroup_size[0];
      pRefl->ThreadgroupSize[1] = shader->threadgroup_size[1];
      pRefl->ThreadgroupSize[2] = shader->threadgroup_size[2];
      break;
    case microsoft::D3D10_SB_GEOMETRY_SHADER:
      pRefl->GeometryShader.GSPassThrough = ~0u;
      pRefl->GeometryShader.Primitive = shader->gs_input_primitive;
      break;
    case microsoft::D3D11_SB_HULL_SHADER: {
      auto threads_per_patch = next_pow2(shader->hull_maximum_threads_per_patch);
      if (threads_per_patch > 32) {
        errorOut << "Threadgroup size of tessellation pipeline is too large.";
        SM50_RETURN_ERROR(errorObj, ppError, 1);
      }
      auto patch_per_group = 32 / threads_per_patch;
      float max_tesselation_factor = shader->max_tesselation_factor;

      while (estimate_payload_size(shader.get(), max_tesselation_factor, patch_per_group) > 16384) {
        if (patch_per_group == 1) {
          if (max_tesselation_factor > 1.0f) {
            max_tesselation_factor = std::max(max_tesselation_factor - 2.0f, 1.0f);
          } else {
            errorOut << "Payload size of tessellation pipeline is too large.";
            SM50_RETURN_ERROR(errorObj, ppError, 1);
          }
        } else {
          patch_per_group = patch_per_group >> 1;
        }
      }
      shader->hull_maximum_threads_per_patch = 32 / patch_per_group;
      shader->max_tesselation_factor = max_tesselation_factor;
      pRefl->ThreadsPerPatch = shader->hull_maximum_threads_per_patch;
      pRefl->Tessellator = {
          .Partition = shader->tessellation_partition,
          .MaxFactor = shader->max_tesselation_factor,
          .OutputPrimitive = (MTL_TESSELLATOR_OUTPUT_PRIMITIVE)shader->tessellator_output_primitive,
      };
      break;
    }
    case microsoft::D3D11_SB_DOMAIN_SHADER: {
      uint32_t max_potential_tess_factor = 1;

      for (int tess_factor = 1; tess_factor <= 64; tess_factor++) {
        auto x = estimate_mesh_size(shader.get(), tess_factor);
        if (x > 32768)
          break;
        max_potential_tess_factor = tess_factor;
      }

      pRefl->PostTessellator = {.MaxPotentialTessFactor = max_potential_tess_factor};
      break;
    }
    default:
      break;
    }
  }

  *ppShader = (sm50_shader_t)shader.release();
  return 0;
}


/* "\01?RayGen@@YAXXZ" -> "RayGen"; unmangled names are returned as is */
static std::string
demangle_export_name(llvm::StringRef name) {
  if (name.startswith("\x01"))
    name = name.drop_front(1);
  if (name.startswith("?")) {
    auto end = name.find("@@");
    return name.substr(1, end == llvm::StringRef::npos ? llvm::StringRef::npos : end - 1).str();
  }
  return name.str();
}

/* Whether running an any hit shader changes nothing, so a hit group is the same without it (accepting the hit is
   what happens then too). Allowed: no instruction with an effect, except storing back into an argument (the payload)
   the value just loaded from the very same pointer -- memory then never changes. No calls at all: IgnoreHit,
   AcceptHitAndEndSearch, resource writes and helper functions are calls. */
static bool
is_noop_any_hit(const llvm::Function &fn) {
  for (auto &bb : fn)
    for (auto &inst : bb) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        auto *load = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
        if (!store->isSimple() || !load || !load->isSimple() || load->getPointerOperand() != store->getPointerOperand())
          return false;
        const llvm::Value *base = store->getPointerOperand();
        while (true) {
          if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(base))
            base = gep->getPointerOperand();
          else if (auto *cast = llvm::dyn_cast<llvm::BitCastOperator>(base))
            base = cast->getOperand(0);
          else
            break;
        }
        /* only the shader's own memory: writing back into shared memory could undo another thread's write */
        if (!llvm::isa<llvm::Argument>(base))
          return false;
      } else if (llvm::isa<llvm::CallBase>(inst) || inst.mayHaveSideEffects()) {
        return false;
      }
    }
  return true;
}

llvm::Error
inspect_raytracing_library(
    const void *pDxilBlob, size_t DxilBlobSize, SM50_RT_EXPORT_INFO *pExportsOut, uint32_t *pExportCountInOut
) {
  auto parsed = parse_dxil_blob(llvm::StringRef((const char *)pDxilBlob, DxilBlobSize));
  if (!parsed)
    return parsed.takeError();
  uint32_t capacity = pExportsOut ? *pExportCountInOut : 0;
  uint32_t count = 0;
  for (auto &ep : parsed->info.entry_points) {
    if (!ep.function || ep.shader_kind < 7 || ep.shader_kind > 12)
      continue;
    if (count < capacity) {
      auto &out = pExportsOut[count];
      memset(&out, 0, sizeof(out));
      auto name = demangle_export_name(ep.name.empty() ? ep.function->getName() : llvm::StringRef(ep.name));
      strncpy(out.name, name.c_str(), sizeof(out.name) - 1);
      out.kind = ep.shader_kind;
      out.payload_size = ep.payload_size;
      out.attrib_size = ep.attrib_size;
      /* which hit state the export (and the library functions it calls) reads */
      uint32_t uses = 0;
      llvm::SmallPtrSet<llvm::Function *, 16> seen;
      llvm::SmallVector<llvm::Function *, 16> work;
      work.push_back(const_cast<llvm::Function *>(ep.function));
      while (!work.empty()) {
        llvm::Function *fn = work.pop_back_val();
        if (!seen.insert(fn).second || fn->isDeclaration())
          continue;
        for (auto &bb : *fn)
          for (auto &inst : bb) {
            auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
            if (!call || !call->getCalledFunction())
              continue;
            llvm::Function *callee = call->getCalledFunction();
            if (!callee->getName().startswith("dx.op.")) {
              if (callee->isDeclaration())
                uses |= SM50_RT_USES_ALL | SM50_RT_CALLS_SHADERS; /* unknown external: assume everything */
              else
                work.push_back(callee);
              continue;
            }
            auto *op = call->arg_size() ? llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0)) : nullptr;
            if (!op)
              continue;
            switch (op->getZExtValue()) {
            case 149: /* ObjectRayOrigin */
            case 150: /* ObjectRayDirection */
              uses |= SM50_RT_USES_OBJECT_RAY;
              break;
            case 151: /* ObjectToWorld */
            case 152: /* WorldToObject */
              uses |= SM50_RT_USES_OBJECT_TRANSFORMS;
              break;
            case 161: uses |= SM50_RT_USES_PRIMITIVE_INDEX; break;
            case 213: uses |= SM50_RT_USES_GEOMETRY_INDEX; break;
            case 142: uses |= SM50_RT_USES_INSTANCE_INDEX; break;
            case 141: uses |= SM50_RT_USES_INSTANCE_ID; break;
            case 143: uses |= SM50_RT_USES_HIT_KIND; break;
            case 157: /* TraceRay */
            case 159: /* CallShader */
              uses |= SM50_RT_CALLS_SHADERS;
              break;
            default:
              break;
            }
          }
      }
      /* an any hit shader that touches its payload: the intersector path copies the payload only for those */
      if (ep.shader_kind == 9 && ep.function->arg_size() && !ep.function->arg_begin()->use_empty())
        uses |= SM50_RT_USES_PAYLOAD;
      if (ep.shader_kind == 9 && !ep.function->isDeclaration() && is_noop_any_hit(*ep.function))
        uses |= SM50_RT_ANY_HIT_NOOP;
      out.uses = uses;
    }
    count++;
  }
  *pExportCountInOut = count;
  return llvm::Error::success();
}

llvm::Error
compile_raytracing_export(
    const void *pDxilBlob, size_t DxilBlobSize, const SM50_SHADER_RT_EXPORT_DATA *pArgs, const char *FunctionName,
    llvm::LLVMContext &context, llvm::Module &module, bool &uses_ray_query
) {
  using namespace dxmt::dxbc;

  auto parsed = parse_dxil_blob(llvm::StringRef((const char *)pDxilBlob, DxilBlobSize));
  if (!parsed)
    return parsed.takeError();

  const EntryPoint *global = nullptr, *exp = nullptr;
  for (auto &ep : parsed->info.entry_points) {
    if (!ep.function) {
      global = &ep;
      continue;
    }
    auto name = demangle_export_name(ep.name.empty() ? ep.function->getName() : llvm::StringRef(ep.name));
    if (name == pArgs->export_name || ep.name == pArgs->export_name || ep.function->getName() == pArgs->export_name)
      exp = &ep;
  }
  if (!exp)
    return unsupported(std::string("dxil: library has no export named ") + pArgs->export_name);

  /* compile the export as a compute-like function: the library's resources are module-wide */
  Info info;
  info.shader_model = parsed->info.shader_model;
  info.shader_model.stage = "cs";
  EntryPoint merged = *exp;
  if (global) {
    for (const auto &gr : global->resources) {
      bool exists = false;
      for (const auto &er : merged.resources) {
        if (er.resource_class == gr.resource_class && er.id == gr.id) {
          exists = true;
          break;
        }
      }
      if (!exists)
        merged.resources.push_back(gr);
    }
  }
  merged.properties.clear();
  /* inline any internal DXIL helper calls inside the export before scanning/lowering */
  if (auto *exp_fn = const_cast<llvm::Function *>(merged.function)) {
    for (unsigned pass = 0; pass < 32; pass++) {
      llvm::SmallVector<llvm::CallBase *, 16> calls;
      for (auto &bb : *exp_fn) {
        for (auto &inst : bb) {
          if (auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
            if (auto *callee = cb->getCalledFunction()) {
              if (!callee->isDeclaration())
                calls.push_back(cb);
            }
          }
        }
      }
      if (calls.empty())
        break;
      for (auto *cb : calls) {
        llvm::InlineFunctionInfo ifi;
        llvm::InlineFunction(*cb, ifi);
      }
    }
  }
  info.entry_points.push_back(std::move(merged));

  auto shader = std::make_unique<SM50ShaderInternal>();
  shader->dxil_context = std::move(parsed->context);
  shader->dxil = std::move(parsed->module);
  if (auto err = initialize_shader(shader.get(), info))
    return err;
  const uint32_t kind = exp->shader_kind;
  auto *shader_info = &shader->shader_info;

  auto *void_ty = llvm::Type::getVoidTy(context);
  auto *st_ty = llvm::Type::getInt8PtrTy(context, 0);
  auto *grs_ty = llvm::Type::getInt8PtrTy(context, 2);
  auto *ss_ty = llvm::Type::getInt64PtrTy(context, 2);
  auto *va_ty = llvm::Type::getInt64PtrTy(context, 1);
  auto *vft_ty = llvm::Type::getInt8PtrTy(context, 2);
  auto *fty = llvm::FunctionType::get(void_ty, {st_ty, grs_ty, ss_ty, va_ty, vft_ty}, false);
  auto *function = llvm::Function::Create(fty, llvm::GlobalValue::ExternalLinkage, FunctionName, module);

  io_binding_map resource_map;
  air::AirType types(context);
  auto binding_map = setup_binding_rt_rootsig(
      shader_info, module, pArgs->global_rootsig_bytecode, pArgs->global_rootsig_size, pArgs->local_rootsig_bytecode,
      pArgs->local_rootsig_size, 0, 1, 2
  );
  if (!binding_map)
    return unsupported("dxil: invalid ray tracing root signature");

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air({.sampleNaNToZero = false, .defuseFma = false}, builder, nulldbg);

  SM50_SHADER_METAL_VERSION metal_version =
      pArgs->metal_version ? pArgs->metal_version : SM50_SHADER_METAL_310;
  setup_metal_version(module, metal_version);
  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, types, module, builder);

  resource_map.rt_state = function->getArg(0);
  resource_map.rt_global_rootsig = function->getArg(1);
  resource_map.rt_static_samplers = function->getArg(2);
  resource_map.rt_va_table = function->getArg(3);
  resource_map.rt_vft_wrap = function->getArg(4);
  resource_map.rt_nested_trace = kind != 7; /* only a ray generation shader is never inside a trace */

  /* payload (closest hit, any hit, miss), attributes (closest/any hit), parameter (callable) */
  auto rt_fn = [&](const char *name) {
    auto *f = module.getFunction(name);
    if (!f) {
      f = llvm::Function::Create(llvm::FunctionType::get(st_ty, {st_ty}, false), llvm::GlobalValue::ExternalLinkage,
                                 name, module);
      f->addFnAttr(llvm::Attribute::AlwaysInline);
    }
    return f;
  };
  const llvm::Function *src = shader->dxil_entry.function;
  for (unsigned i = 0; i < src->arg_size(); i++) {
    llvm::Value *v = nullptr;
    if (i == 0 && (kind == 9 || kind == 10 || kind == 11 || kind == 12))
      v = builder.CreateCall(rt_fn("dxmt.rt.get_payload_ptr"), {function->getArg(0)});
    else if (i == 1 && (kind == 9 || kind == 10))
      v = builder.CreateCall(rt_fn("dxmt.rt.get_attrib_ptr"), {function->getArg(0)});
    resource_map.rt_entry_args.push_back(v);
  }

  struct context ctx{
      .builder = builder,
      .air = air,
      .binding = *binding_map,
      .llvm = context,
      .module = module,
      .function = function,
      .resource = resource_map,
      .types = types,
      .pso_sample_mask = 0xffffffff,
      .shader_type = microsoft::D3D11_SB_COMPUTE_SHADER,
      .metal_version = metal_version,
  };

  auto real_entry = convert_basicblocks(shader->dxil_entry, ctx, epilogue_bb);
  if (!real_entry)
    return real_entry.takeError();
  builder.CreateBr(*real_entry);
  builder.SetInsertPoint(epilogue_bb);
  builder.CreateRetVoid();

  /* [[visible]] function metadata, as the Metal compiler emits it */
  auto md_str = [&](const char *s) { return llvm::MDString::get(context, s); };
  auto md_i32 = [&](uint32_t v) {
    return llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), v));
  };
  const char *arg_types[5] = {"uchar", "void", "ulong", "ulong", "void"};
  const char *arg_names[5] = {"rt_state", "global_rootsig", "static_samplers", "va_table", "vft_wrap"};
  llvm::SmallVector<llvm::Metadata *, 5> arg_md;
  for (unsigned i = 0; i < 5; i++)
    arg_md.push_back(llvm::MDNode::get(
        context, {md_i32(i), md_str("air.visible_input"), md_str("air.arg_type_name"), md_str(arg_types[i]),
                  md_str("air.arg_name"), md_str(arg_names[i])}
    ));
  auto *fn_md = llvm::MDNode::get(
      context, {llvm::ConstantAsMetadata::get(function), llvm::MDNode::get(context, {}), llvm::MDNode::get(context, arg_md)}
  );
  module.getOrInsertNamedMetadata("air.visible")->addOperand(fn_md);

  uses_ray_query = shader_info->use_raytracing;
  return llvm::Error::success();
}

llvm::Expected<llvm::BasicBlock *>
convert_basicblocks(const EntryPoint &entry, dxmt::dxbc::context &ctx, llvm::BasicBlock *return_bb) {
  auto saved_block = ctx.builder.GetInsertBlock();
  Converter converter(entry, ctx);
  auto result = converter.Run(return_bb);
  if (result)
    converter.FinalizeRayQueries(return_bb);
  ctx.builder.SetInsertPoint(saved_block);
  return result;
}

} // namespace dxmt::dxil
