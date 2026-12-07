#include "air_signature.hpp"
#include "airconv_error.hpp"
#include "dxbc_converter.hpp"
#include "dxil_converter.hpp"
#include "nt/air_builder.hpp"
#include "llvm/IR/Constants.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdint>
#include <format>
#include <utility>

namespace dxmt::dxbc {

using namespace microsoft;

std::tuple<uint32_t, uint32_t, uint32_t>
get_vertex_primitive_count_in_warp(D3D10_SB_PRIMITIVE primitive, bool strip) {
  switch (primitive) {
  case D3D10_SB_PRIMITIVE_POINT:
    return {32, 32, 1};
  case D3D10_SB_PRIMITIVE_LINE:
    if (strip)
      return {31, 31, 2};
    return {32, 16, 2};
  case D3D10_SB_PRIMITIVE_TRIANGLE:
    if (strip)
      return {30, 30, 3};
    return {30, 10, 3};
  case D3D10_SB_PRIMITIVE_LINE_ADJ:
    if (strip)
      return {29, 29, 4};
    return {32, 8, 4};
  case D3D10_SB_PRIMITIVE_TRIANGLE_ADJ:
    if (strip)
      return {28, 14, 6};
    return {30, 5, 6};
  case D3D11_SB_PRIMITIVE_1_CONTROL_POINT_PATCH:
    return {32, 32, 1};
  case D3D11_SB_PRIMITIVE_2_CONTROL_POINT_PATCH:
    return {32, 16, 2};
  case D3D11_SB_PRIMITIVE_3_CONTROL_POINT_PATCH:
    return {30, 10, 3};
  case D3D11_SB_PRIMITIVE_4_CONTROL_POINT_PATCH:
    return {32, 8, 4};
  case D3D11_SB_PRIMITIVE_5_CONTROL_POINT_PATCH:
    return {30, 6, 5};
  case D3D11_SB_PRIMITIVE_6_CONTROL_POINT_PATCH:
    return {30, 5, 6};
  case D3D11_SB_PRIMITIVE_7_CONTROL_POINT_PATCH:
    return {28, 4, 7};
  case D3D11_SB_PRIMITIVE_8_CONTROL_POINT_PATCH:
    return {32, 4, 8};
  case D3D11_SB_PRIMITIVE_9_CONTROL_POINT_PATCH:
    return {27, 3, 9};
  case D3D11_SB_PRIMITIVE_10_CONTROL_POINT_PATCH:
    return {30, 3, 10};
  case D3D11_SB_PRIMITIVE_11_CONTROL_POINT_PATCH:
    return {22, 2, 11};
  case D3D11_SB_PRIMITIVE_12_CONTROL_POINT_PATCH:
    return {24, 2, 12};
  case D3D11_SB_PRIMITIVE_13_CONTROL_POINT_PATCH:
    return {26, 2, 13};
  case D3D11_SB_PRIMITIVE_14_CONTROL_POINT_PATCH:
    return {28, 2, 14};
  case D3D11_SB_PRIMITIVE_15_CONTROL_POINT_PATCH:
    return {30, 2, 15};
  case D3D11_SB_PRIMITIVE_16_CONTROL_POINT_PATCH:
    return {32, 2, 16};
  case D3D11_SB_PRIMITIVE_17_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_18_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_19_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_20_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_21_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_22_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_23_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_24_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_25_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_26_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_27_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_28_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_29_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_30_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_31_CONTROL_POINT_PATCH:
  case D3D11_SB_PRIMITIVE_32_CONTROL_POINT_PATCH:
    return {
        uint32_t(primitive) - uint32_t(D3D11_SB_PRIMITIVE_1_CONTROL_POINT_PATCH) + 1, 1,
        uint32_t(primitive) - uint32_t(D3D11_SB_PRIMITIVE_1_CONTROL_POINT_PATCH) + 1
    };
  default:
    break;
  }

  return {0, 0, 0};
}

llvm::Error
convert_dxbc_geometry_shader(
    SM50ShaderInternal *pShaderInternal, const char *name, SM50ShaderInternal *pVertexStage, llvm::LLVMContext &context,
    llvm::Module &module, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  bool is_strip = false;

  uint32_t max_output_register = pShaderInternal->max_output_register;
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  if (args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data)) {
    is_strip = pso_data->strip_topology;
  }
  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_FLAG shader_flags = {};
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common)) {
    metal_version = sm50_common->metal_version;
    shader_flags = sm50_common->flags;
  }
  SM50_SHADER_ROOT_SIGNATURE_DATA *rootsig = nullptr;
  args_get_data<SM50_SHADER_ROOT_SIGNATURE, SM50_SHADER_ROOT_SIGNATURE_DATA>(pArgs, &rootsig);

  Prologues prologue;
  Epilogues epilogue;

  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }
  }
  auto& gs_output_handlers = pShaderInternal->mesh_output_handlers;

  auto binding_map = rootsig ? setup_binding_rootsig(
                                   shader_info, func_signature, module, D3D10_SB_GEOMETRY_SHADER, rootsig->bytecode,
                                   rootsig->bytecode_length
                               )
                             : setup_binding_table2(shader_info, func_signature, module);

  auto gs_output_topology = pShaderInternal->gs_output_topology;
  int32_t max_vertex_out = pShaderInternal->gs_max_vertex_output;
  air::MeshOutputTopology topology = air::MeshOutputTopology::Point;
  switch (gs_output_topology) {
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    topology = air::MeshOutputTopology::Triangle;
    break;
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP:
    topology = air::MeshOutputTopology::Line;
    break;
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_POINTLIST:
    func_signature.DefineMeshVertexOutput(air::OutputPointSize{});
    break;
  default:
    return llvm::make_error<UnsupportedFeature>("unsupported geometry shader output topology");
  }

  uint32_t payload_idx = func_signature.DefineInput(air::InputPayload{.size = 16256});
  // it's intended to declare a bit more max primitive count
  auto mesh_idx = func_signature.DefineInput(air::InputMesh{(uint32_t)max_vertex_out, (uint32_t)max_vertex_out, topology});
  uint32_t tg_in_grid_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});

  if (pShaderInternal->clip_distance_scalars.size() > 0) {
    func_signature.DefineMeshVertexOutput(
        air::OutputClipDistance{.count = pShaderInternal->clip_distance_scalars.size()}
    );
  }

  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto active_ = llvm::BasicBlock::Create(context, "active", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(
      {
          .sampleNaNToZero = bool(shader_flags & SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO),
          .defuseFma = bool(shader_flags & SM50_SHADER_FLAG_DEFUSE_FMA),
      },
      builder, nulldbg
  );
  setup_metal_version(module, metal_version);

  auto [warp_vertex_count, warp_primitive_count, vertex_per_primitive] =
      get_vertex_primitive_count_in_warp(pShaderInternal->gs_input_primitive, is_strip);
  auto tg_position_in_grid = function->getArg(tg_in_grid_idx);
  auto primitive_id_in_warp = builder.CreateExtractElement(tg_position_in_grid, (uint32_t)0);
  resource_map.gs_instance_id = builder.CreateExtractElement(tg_position_in_grid, (uint32_t)1);

  auto const zero_const = builder.getInt32(0);
  auto const one_const = builder.getInt32(1);
  auto const two_const = builder.getInt32(2);
  auto next_write_vertex = builder.CreateAlloca(types._int, nullptr, "next_write_vertex");
  builder.CreateStore(zero_const, next_write_vertex);
  auto vertex_offset = builder.CreateAlloca(types._int, nullptr, "vertex_offset");
  builder.CreateStore(zero_const, vertex_offset);
  auto primitive_count = builder.CreateAlloca(types._int, nullptr, "primitive_count");
  builder.CreateStore(zero_const, primitive_count);

  auto mesh_ptr = function->getArg(mesh_idx);

  resource_map.mesh = mesh_ptr;

  auto emit_clip_distances = [&](llvm::Value *vertex) {
    for (auto x : llvm::enumerate(pShaderInternal->clip_distance_scalars)) {
      if (x.value().reg >= max_output_register)
        continue;
      auto src_ptr = builder.CreateGEP(
          llvm::ArrayType::get(types._float4, max_output_register), resource_map.output.ptr_float4,
          {builder.getInt32(0), builder.getInt32(x.value().reg), builder.getInt32(x.value().component)}
      );
      air.CreateSetMeshClipDistance(vertex, builder.getInt32(x.index()), builder.CreateLoad(types._float, src_ptr));
    }
  };

  IOHelper io(air, function, types, resource_map);

  if (topology == air::MeshOutputTopology::Triangle) {
    resource_map.call_emit = [&]() {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      auto current_vertex_offset = builder.CreateLoad(types._int, vertex_offset);
      auto current_vertex_with_offset = builder.CreateAdd(current_vertex_offset, current_write_vertex);

      auto current_primitive_count = builder.CreateLoad(types._int, primitive_count);
      auto current_primitive_idx = builder.CreateAdd(current_primitive_count, current_write_vertex);

      auto even_winding = builder.CreateZExt(
          builder.CreateICmpEQ(zero_const, builder.CreateAnd(current_write_vertex, one_const)), types._int
      );

      MeshOutputContext gs_out_ctx{current_vertex_with_offset, current_primitive_idx};
      for (auto &h : gs_output_handlers) {
        h(gs_out_ctx, io);
      }
      emit_clip_distances(current_vertex_with_offset);

      auto triple_primitive_idx = builder.CreateMul(current_primitive_idx, builder.getInt32(3));
      air.CreateSetMeshIndex(
          builder.CreateAdd(triple_primitive_idx, zero_const), current_vertex_with_offset
      );
      air.CreateSetMeshIndex(
          builder.CreateAdd(triple_primitive_idx, one_const),
          builder.CreateSub(builder.CreateAdd(current_vertex_with_offset, two_const), even_winding)
      );
      air.CreateSetMeshIndex(
          builder.CreateAdd(triple_primitive_idx, two_const),
          builder.CreateAdd(builder.CreateAdd(current_vertex_with_offset, one_const), even_winding)
      );

      builder.CreateStore(builder.CreateAdd(one_const, current_write_vertex), next_write_vertex);
    };
    resource_map.call_cut = [&]() {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(zero_const, next_write_vertex);

      auto has_valid_primitive = builder.CreateICmpUGT(current_write_vertex, builder.getInt32(2));
      auto add_primitive_count = builder.CreateSelect(
          has_valid_primitive, builder.CreateSub(current_write_vertex, builder.getInt32(2)), zero_const
      );
      auto add_vertex_count = builder.CreateSelect(has_valid_primitive, current_write_vertex, zero_const);
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, vertex_offset), add_vertex_count), vertex_offset
      );
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, primitive_count), add_primitive_count), primitive_count
      );
    };
  } else if (topology == air::MeshOutputTopology::Line) {
    resource_map.call_emit = [&]() {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(builder.CreateAdd(one_const, current_write_vertex), next_write_vertex);

      auto current_vertex_offset = builder.CreateLoad(types._int, vertex_offset);
      auto current_vertex_with_offset = builder.CreateAdd(current_vertex_offset, current_write_vertex);

      auto current_primitive_count = builder.CreateLoad(types._int, primitive_count);
      auto current_primitive_idx = builder.CreateAdd(current_primitive_count, current_write_vertex);

      MeshOutputContext gs_out_ctx{current_vertex_with_offset, current_primitive_idx};
      for (auto &h : gs_output_handlers) {
        h(gs_out_ctx, io);
      }
      emit_clip_distances(current_vertex_with_offset);

      auto double_primitive_idx = builder.CreateMul(current_primitive_idx, builder.getInt32(2));
      air.CreateSetMeshIndex(
          builder.CreateAdd(double_primitive_idx, zero_const), current_vertex_with_offset
      );
      air.CreateSetMeshIndex(
          builder.CreateAdd(double_primitive_idx, one_const),
          builder.CreateAdd(current_vertex_with_offset, one_const)
      );
    };
    resource_map.call_cut = [&]() {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(zero_const, next_write_vertex);

      auto has_valid_primitive = builder.CreateICmpUGT(current_write_vertex, builder.getInt32(1));
      auto add_primitive_count = builder.CreateSelect(
          has_valid_primitive, builder.CreateSub(current_write_vertex, builder.getInt32(1)), zero_const
      );
      auto add_vertex_count = builder.CreateSelect(has_valid_primitive, current_write_vertex, zero_const);
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, vertex_offset), add_vertex_count), vertex_offset
      );
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, primitive_count), add_primitive_count), primitive_count
      );
    };
  } else {
    resource_map.call_emit = [&]() {
      // only one accumulator to maintain, simple one ~
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(builder.CreateAdd(one_const, current_write_vertex), next_write_vertex);

      MeshOutputContext gs_out_ctx{current_write_vertex, current_write_vertex};
      for (auto &h : gs_output_handlers) {
        h(gs_out_ctx, io);
      }
      emit_clip_distances(current_write_vertex);
      air.CreateSetMeshPointSize(current_write_vertex, air.getFloat(1.0));
      air.CreateSetMeshIndex(current_write_vertex, current_write_vertex);
    };
    resource_map.call_cut = []() {
      // there is nothing to cut!
    };
  }

  auto payload = function->getArg(payload_idx);
  auto valid_primitive_mask =
      builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, 1));
  auto warp_id =
      builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, 2));

  resource_map.patch_id = builder.CreateAdd(builder.CreateMul(warp_id, builder.getInt32(warp_primitive_count)), primitive_id_in_warp);

  auto input_per_vertex_type = llvm::ArrayType::get(types._int4, pVertexStage->max_output_register);
  auto input_per_vertex_type_float = llvm::ArrayType::get(types._float4, pVertexStage->max_output_register);

  auto input_ptr_int4_type = llvm::ArrayType::get(input_per_vertex_type,  vertex_per_primitive);
  resource_map.input.ptr_int4 = builder.CreateAlloca(input_ptr_int4_type);
  resource_map.input.ptr_float4 = builder.CreateBitCast(
      resource_map.input.ptr_int4,
      llvm::ArrayType::get(input_per_vertex_type_float, vertex_per_primitive)->getPointerTo()
  );
  resource_map.input_element_count = pVertexStage->max_output_register;

  resource_map.output.ptr_int4 = builder.CreateAlloca(llvm::ArrayType::get(types._int4, max_output_register));
  resource_map.output.ptr_float4 = builder.CreateBitCast(
      resource_map.output.ptr_int4, llvm::ArrayType::get(types._float4, max_output_register)->getPointerTo()
  );
  resource_map.output_element_count = max_output_register;

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, types, module, builder);

  builder.CreateCondBr(
      builder.CreateICmpNE(
          builder.CreateAnd(valid_primitive_mask, builder.CreateShl(one_const, primitive_id_in_warp)), zero_const
      ),
      active_, epilogue_bb
  );
  builder.SetInsertPoint(active_);

  auto vertices_ptr = builder.CreateBitCast(
      builder.CreateConstInBoundsGEP1_32(types._int, function->getArg(payload_idx), 4),
      types._int4->getPointerTo((uint32_t)air::AddressSpace::object_data)
  );

  auto load_vertex = [&](pvalue vertex_index, uint32_t vid) {
    for (unsigned reg = 0; reg < pVertexStage->max_output_register; reg++) {
      builder.CreateStore(
          builder.CreateLoad(
              types._int4, builder.CreateGEP(
                               types._int4, vertices_ptr,
                               {builder.CreateAdd(
                                   builder.CreateMul(vertex_index, builder.getInt32(pVertexStage->max_output_register)),
                                   builder.getInt32(reg)
                               )}
                           )
          ),
          builder.CreateGEP(
              input_ptr_int4_type, resource_map.input.ptr_int4,
              {zero_const, builder.getInt32(vid), builder.getInt32(reg)}
          )
      );
    }
  };

  if (is_strip && pShaderInternal->gs_input_primitive != D3D10_SB_PRIMITIVE_POINT) {
    auto leading_vertex_index = primitive_id_in_warp;
    switch (pShaderInternal->gs_input_primitive) {
    case microsoft::D3D10_SB_PRIMITIVE_TRIANGLE: {
      /*
      primitive 0: {0, 1, 2}
      primitive 1: {1, 3, 2}
      ...
      primitive n: {n, n + 1 + (n & 1), n + 2 - (n & 1)}

      I know primitive restart can be broken! just assume the 1st triangle of the thunk is at correct winding
      */
      auto odd_bit = builder.CreateAnd(leading_vertex_index, builder.getInt32(1));
      load_vertex(leading_vertex_index, 0);
      load_vertex(builder.CreateAdd(builder.CreateAdd(leading_vertex_index, builder.getInt32(1)), odd_bit), 1);
      load_vertex(builder.CreateSub(builder.CreateAdd(leading_vertex_index, builder.getInt32(2)), odd_bit), 2);
      break;
    }
    case microsoft::D3D10_SB_PRIMITIVE_LINE: {
      /*
      primitive 0: {0, 1}
      primitive 1: {1, 2}
      ...
      primitive n: {n, n+1}
      */
      load_vertex(leading_vertex_index, 0);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(1)), 1);
      break;
    }
    case microsoft::D3D10_SB_PRIMITIVE_LINE_ADJ: {
      /*
      primitive 0: {0, 1, 2, 3}
      primitive 1: {1, 2, 3, 4}
      ...
      primitive n: {n, n+1, n+2, n+3}
      */
      load_vertex(leading_vertex_index, 0);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(1)), 1);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(2)), 2);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(3)), 3);
      break;
    }
    case microsoft::D3D10_SB_PRIMITIVE_TRIANGLE_ADJ: {
      /*
      assume 16 vertices for 6 primitives:
      primitive 0: {0, (-2), 2, 6, 4, 3}
      primitive 1: {2, 5, 6, 8, 4, 0}
      primitive 2: {4, 2, 6,10, 8, 7}
      primitive 3: {6, 9,10,12, 8, 4}
      primitive 4: {8, 6, 10,14,12,11}
      primitive 5: {10,13,14,(16),12,8}
      ...
      primitive n (inter): {2n, -, 2(n + 1 + (n & 1)), -, 2(n + 2 - (n & 1)), -}
      primitive n (outer1): {-, is_even(n) ? 2n - 2 :2n + 3 : , -, -, -, -} mod 17 (-2 mapped to 15)
      primitive n (outer2): {-, -, -, 6 + 2n, -, -} mod 15 (16 mapped to 1)
      primitive n (outer3): {-, -, -, -, -, is_even(n) ? 2n + 3: 2n - 2}
      */
      auto double_ = [&](pvalue val) { return builder.CreateMul(two_const, val);};
      auto odd_bit = builder.CreateAnd(leading_vertex_index, one_const);
      auto _2n = double_(leading_vertex_index);
      load_vertex(_2n, 0);
      load_vertex(double_(builder.CreateAdd(builder.CreateAdd(leading_vertex_index, one_const), odd_bit)), 2);
      load_vertex(double_(builder.CreateSub(builder.CreateAdd(leading_vertex_index, two_const), odd_bit)), 4);
      auto _2np3 = builder.CreateAdd(_2n, builder.getInt32(3));
      auto _2nm2 = builder.CreateSub(_2n, two_const);
      auto is_odd = builder.CreateICmpEQ(odd_bit, one_const);
      load_vertex(builder.CreateURem(builder.CreateSelect(is_odd, _2np3, _2nm2), builder.getInt32(33)), 1);
      load_vertex(builder.CreateURem(builder.CreateAdd(_2n, builder.getInt32(6)), builder.getInt32(31)), 3);
      load_vertex(builder.CreateSelect(is_odd, _2nm2, _2np3), 5);
      break;
    }
    default:
      return llvm::make_error<UnsupportedFeature>(std::format(
          "unhandled geometry shader input primitive strip: {}", (uint32_t)pShaderInternal->gs_input_primitive
      ));
    }
  } else {
    auto leading_vertex_index = builder.CreateMul(builder.getInt32(vertex_per_primitive), primitive_id_in_warp);
    for (uint32_t vid = 0; vid < vertex_per_primitive; vid++) {
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(vid)), vid);
    }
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
      .shader_type = pShaderInternal->shader_type,
      .metal_version = metal_version,
  };

  if (auto err = prologue.Run(io)) {
    return err;
  }

  llvm::Expected<llvm::BasicBlock *> real_entry =
      pShaderInternal->dxil ? dxil::convert_basicblocks(pShaderInternal->dxil_entry,  ctx, epilogue_bb)
                            : convert_basicblocks(pShaderInternal->entry(), ctx, epilogue_bb);
  if (auto err = real_entry.takeError()) {
    return err;
  }
  builder.CreateBr(real_entry.get());
  builder.SetInsertPoint(epilogue_bb);

  auto epilogue_result = epilogue.Run(function->getReturnType(), io);
  if (auto err = epilogue_result.takeError()) {
    return err;
  }
  resource_map.call_cut();
  if (topology == air::MeshOutputTopology::Point)
    air.CreateSetMeshPrimitiveCount(builder.CreateLoad(types._int, next_write_vertex));
  else
    air.CreateSetMeshPrimitiveCount(builder.CreateLoad(types._int, primitive_count));

  builder.CreateRetVoid();
  module.getOrInsertNamedMetadata("air.mesh")->addOperand(function_metadata);

  return llvm::Error::success();
}

llvm::Error
convert_dxbc_vertex_for_geometry_shader(
    const SM50ShaderInternal *pShaderInternal, const char *name, const SM50ShaderInternal *pGeometryStage,
    llvm::LLVMContext &context, llvm::Module &module, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  bool is_strip = false;

  uint32_t max_input_register = pShaderInternal->max_input_register;
  uint32_t max_output_register = pShaderInternal->max_output_register;
  SM50_SHADER_IA_INPUT_LAYOUT_DATA *ia_layout = nullptr;
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  args_get_data<SM50_SHADER_IA_INPUT_LAYOUT, SM50_SHADER_IA_INPUT_LAYOUT_DATA>(pArgs, &ia_layout);
  if (args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data)) {
    is_strip = pso_data->strip_topology;
  }
  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_FLAG shader_flags = {};
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common)) {
    metal_version = sm50_common->metal_version;
    shader_flags = sm50_common->flags;
  }
  SM50_SHADER_ROOT_SIGNATURE_DATA *rootsig = nullptr;
  args_get_data<SM50_SHADER_ROOT_SIGNATURE, SM50_SHADER_ROOT_SIGNATURE_DATA>(pArgs, &rootsig);

  auto gs_input_primitive = pGeometryStage ? pGeometryStage->gs_input_primitive : microsoft::D3D10_SB_PRIMITIVE_TRIANGLE;
  uint32_t gs_instance_count = pGeometryStage ? pGeometryStage->gs_instance_count : 1u;

  bool is_triadj_strip = is_strip && gs_input_primitive == D3D10_SB_PRIMITIVE_TRIANGLE_ADJ;
  bool is_indexed_draw = ia_layout && ia_layout->index_buffer_format > 0;
  bool is_dyanmic_ib = is_indexed_draw && ia_layout->index_buffer_format == SM50_INDEX_BUFFER_FORMAT_DYNAMIC;

  Prologues prologue;
  Epilogues epilogue;

  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    sig_ctx.ia_layout = ia_layout;
    sig_ctx.skip_vertex_output = true;
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }
  }

  auto binding_map = rootsig ? setup_binding_rootsig(
                                   shader_info, func_signature, module, D3D10_SB_VERTEX_SHADER, rootsig->bytecode,
                                   rootsig->bytecode_length
                               )
                             : setup_binding_table2(shader_info, func_signature, module);

  uint32_t payload_idx = func_signature.DefineInput(air::InputPayload{.size = 16256});
  // (warp_size, 1, 1)
  uint32_t thread_id_idx = func_signature.DefineInput(air::InputThreadPositionInThreadgroup{});
  // (warp_count, instance_count, 1)
  // warp_count = ceil(index_count / warp_size)
  uint32_t tg_id_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});
  func_signature.DefineInput(air::InputMeshGridProperties{});
  uint32_t draw_argument_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = SM50_BINDING_INDEX_DRAW_ARGUMENTS,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = is_indexed_draw //
          ? is_dyanmic_ib
              ? air::MSLWhateverStruct{"draw_indexed_dynamic_arguments", types._dxmt_draw_dyn_ib_arguments}
              : air::MSLWhateverStruct{"draw_indexed_arguments", types._dxmt_draw_indexed_arguments}
          : air::MSLWhateverStruct{"draw_arguments", types._dxmt_draw_arguments},
      .arg_name = "draw_arguments",
      .raster_order_group = {}
  });

  uint32_t index_buffer_idx = ~0u;
  if (is_indexed_draw && !is_dyanmic_ib) {
    index_buffer_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = {},
        .location_index = SM50_BINDING_INDEX_INDEX_BUFFER,
        .array_size = 0,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::device,
        .type = ia_layout->index_buffer_format == 1 ? air::MSLRepresentableType(air::MSLUshort{})
                                                    : air::MSLRepresentableType(air::MSLUint{}),
        .raster_order_group = {}
    });
  }

  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, true);

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(
      {
          .sampleNaNToZero = bool(shader_flags & SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO),
          .defuseFma = bool(shader_flags & SM50_SHADER_FLAG_DEFUSE_FMA),
      },
      builder, nulldbg
  );

  setup_metal_version(module, metal_version);

  auto index_check = llvm::BasicBlock::Create(context, "index_check", function);
  auto active = llvm::BasicBlock::Create(context, "active", function);
  auto will_dispatch = llvm::BasicBlock::Create(context, "will_dispatch", function);
  auto dispatch = llvm::BasicBlock::Create(context, "dispatch", function);
  auto return_ = llvm::BasicBlock::Create(context, "return", function);

  auto payload = function->getArg(payload_idx);
  auto thread_position_in_group = function->getArg(thread_id_idx);
  auto warp_vertex_id = builder.CreateExtractElement(thread_position_in_group, (uint32_t)0);

  auto threadgroup_position_in_grid = function->getArg(tg_id_idx);
  auto warp_id = builder.CreateExtractElement(threadgroup_position_in_grid, (uint32_t)0);
  auto instance_id = builder.CreateExtractElement(threadgroup_position_in_grid, (uint32_t)1);

  auto draw_arguments = builder.CreateLoad(
    is_indexed_draw ? is_dyanmic_ib ? types._dxmt_draw_dyn_ib_arguments : types._dxmt_draw_indexed_arguments
                    : types._dxmt_draw_arguments,
    function->getArg(draw_argument_idx)
  );

  auto vertex_count = builder.CreateExtractValue(draw_arguments, 0);

  resource_map.input.ptr_int4 = builder.CreateAlloca(llvm::ArrayType::get(types._int4, max_input_register));
  resource_map.input.ptr_float4 = builder.CreateBitCast(
      resource_map.input.ptr_int4, llvm::ArrayType::get(types._float4, max_input_register)->getPointerTo()
  );
  resource_map.input_element_count = max_input_register;

  auto [warp_vertex_count, warp_primitive_count, vertex_per_primitive] =
      get_vertex_primitive_count_in_warp(gs_input_primitive, is_strip);

  auto payload_output_ptr = builder.CreateConstInBoundsGEP1_32(
      types._int, payload, 4
  );

  resource_map.output.ptr_int4 = builder.CreateBitCast(
      payload_output_ptr,
      llvm::ArrayType::get(types._int4, max_output_register)->getPointerTo((uint32_t)air::AddressSpace::object_data)
  );
  resource_map.output.ptr_int4 = builder.CreateGEP(
      resource_map.output.ptr_int4->getType()->getNonOpaquePointerElementType(), resource_map.output.ptr_int4,
      {warp_vertex_id}
  );
  resource_map.output.ptr_float4 = builder.CreateBitCast(
      payload_output_ptr,
      llvm::ArrayType::get(types._float4, max_output_register)->getPointerTo((uint32_t)air::AddressSpace::object_data)
  );
  resource_map.output.ptr_float4 = builder.CreateGEP(
      resource_map.output.ptr_float4->getType()->getNonOpaquePointerElementType(), resource_map.output.ptr_float4,
      {warp_vertex_id}
  );

  resource_map.output_element_count = max_output_register;

  llvm::GlobalVariable *valid_vertex_mask = new llvm::GlobalVariable(
      module, types._int, false, llvm::GlobalValue::InternalLinkage, llvm::Constant::getNullValue(types._int),
      "valid_vertex_mask", nullptr, llvm::GlobalValue::NotThreadLocal, (uint32_t)air::AddressSpace::threadgroup
  );

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, types, module, builder);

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
      .shader_type = pShaderInternal->shader_type,
      .metal_version = metal_version,
  };

  auto global_index_id =
      builder.CreateAdd(builder.CreateMul(warp_id, builder.getInt32(warp_vertex_count)), warp_vertex_id);

  if (is_triadj_strip) {
    // 2nd and 32th vertex are not read but 33th and -2th (or 1st) are.
    auto const one_const = builder.getInt32(1);
    auto signed_max = [&](pvalue a, pvalue b) {
      return builder.CreateSelect(builder.CreateICmpSLT(a, b), b, a);
    };
    auto signed_min = [&](pvalue a, pvalue b) {
      return builder.CreateSelect(builder.CreateICmpSLT(a, b), a, b);
    };

    auto is_second_thread = builder.CreateICmpEQ(warp_vertex_id, one_const);
    global_index_id = builder.CreateSelect(
      is_second_thread,
      builder.CreateAdd(global_index_id, builder.getInt32(31)), global_index_id
    );
    auto is_last_thread = builder.CreateICmpEQ(warp_vertex_id, builder.getInt32(31));
    global_index_id = builder.CreateSelect(
      is_last_thread,
      signed_max(one_const, builder.CreateSub(global_index_id, builder.getInt32(33))),
      signed_min(global_index_id, builder.CreateSub(vertex_count, one_const)) // may degenerate
    );
  }

  // explicit initialization
  air.CreateAtomicRMW(llvm::AtomicRMWInst::BinOp::And, valid_vertex_mask, builder.getInt32(0));

  builder.CreateCondBr(
      builder.CreateICmp(llvm::CmpInst::ICMP_ULT, global_index_id, vertex_count), index_check, will_dispatch
  );
  builder.SetInsertPoint(index_check);

  if (is_dyanmic_ib) {
    auto start_index = builder.CreateExtractValue(draw_arguments, 2);
    auto index_format = builder.CreateExtractValue(draw_arguments, 5);
    auto index_buffer = builder.CreateExtractValue(draw_arguments, 6);

    auto no_index = llvm::BasicBlock::Create(context, "no_index", function);
    auto r16_index = llvm::BasicBlock::Create(context, "r16_index", function);
    auto r32_index = llvm::BasicBlock::Create(context, "r32_index", function);
    auto finalize_index = llvm::BasicBlock::Create(context, "finalize_index", function);

    auto switch_ = builder.CreateSwitch(index_format, no_index, 2);
    switch_->addCase(air.getInt(42), r32_index);
    switch_->addCase(air.getInt(57), r16_index);

    builder.SetInsertPoint(finalize_index);
    auto vertex_id = builder.CreatePHI(air.getIntTy(), 3);
    resource_map.vertex_id = vertex_id;
    builder.CreateCondBr(
        builder.CreateICmp(llvm::CmpInst::ICMP_NE, builder.getInt32(-1), vertex_id), active, will_dispatch
    );
    {
      builder.SetInsertPoint(no_index);
      builder.CreateBr(finalize_index);
      vertex_id->addIncoming(global_index_id, no_index);
    }
    {
      builder.SetInsertPoint(r32_index);
      auto loaded_r32 = builder.CreateLoad(
          builder.getInt32Ty(),
          builder.CreateGEP(
              builder.getInt32Ty(),
              builder.CreatePointerCast(
                  index_buffer, builder.getInt32Ty()->getPointerTo((unsigned)air::AddressSpace::device)
              ),
              {builder.CreateAdd(start_index, global_index_id)}
          )
      );
      vertex_id->addIncoming(loaded_r32, r32_index);
      builder.CreateBr(finalize_index);
    }
    {
      builder.SetInsertPoint(r16_index);
      auto loaded_r16 = builder.CreateLoad(
          builder.getInt16Ty(),
          builder.CreateGEP(
              builder.getInt16Ty(),
              builder.CreatePointerCast(
                  index_buffer, builder.getInt16Ty()->getPointerTo((unsigned)air::AddressSpace::device)
              ),
              {builder.CreateAdd(start_index, global_index_id)}
          )
      );
      vertex_id->addIncoming(
          builder.CreateSub(
              builder.CreateZExt(builder.CreateAdd(loaded_r16, builder.getInt16(1)), types._int), air.getInt(1)
          ),
          r16_index
      );
      builder.CreateBr(finalize_index);
    }

  } else if (index_buffer_idx != ~0u) {
    auto start_index = builder.CreateExtractValue(draw_arguments, 2);
    auto index_buffer = function->getArg(index_buffer_idx);
    auto index_buffer_element_type = index_buffer->getType()->getNonOpaquePointerElementType();
    auto vertex_id = builder.CreateLoad(
        index_buffer_element_type,
        builder.CreateGEP(index_buffer_element_type, index_buffer, {builder.CreateAdd(start_index, global_index_id)})
    );
    // so 0xFFFF is mapped to 0xFFFFFFFF, other values are zero-extended
    resource_map.vertex_id = builder.CreateSub(
      builder.CreateZExt(
        builder.CreateAdd(
          vertex_id, llvm::ConstantInt::get(index_buffer_element_type, 1)
        ),
        types._int
      ),
      llvm::ConstantInt::get(types._int, 1)
    );

    builder.CreateCondBr(
        builder.CreateICmp(llvm::CmpInst::ICMP_NE, builder.getInt32(-1), resource_map.vertex_id), active, will_dispatch
    );
  } else {
    resource_map.vertex_id = global_index_id;
    builder.CreateBr(active);
  }

  builder.SetInsertPoint(active);

  air.CreateAtomicRMW(
      llvm::AtomicRMWInst::BinOp::Or, valid_vertex_mask, builder.CreateShl(builder.getInt32(1), warp_vertex_id)
  );

  resource_map.base_vertex_id = builder.CreateExtractValue(draw_arguments, is_indexed_draw ? 3 : 2);
  resource_map.instance_id = instance_id;
  resource_map.vertex_id_with_base = builder.CreateAdd(resource_map.vertex_id, resource_map.base_vertex_id);
  resource_map.base_instance_id = builder.CreateExtractValue(draw_arguments, is_indexed_draw ? 4 : 3);
  resource_map.instance_id_with_base = builder.CreateAdd(resource_map.instance_id, resource_map.base_instance_id);

  IOHelper io(air, function, types, resource_map);

  if (auto err = prologue.Run(io)) {
    return err;
  }

  llvm::Expected<llvm::BasicBlock *> real_entry =
      pShaderInternal->dxil ? dxil::convert_basicblocks(pShaderInternal->dxil_entry, ctx, epilogue_bb)
                            : convert_basicblocks(pShaderInternal->entry(), ctx, epilogue_bb);
  if (auto err = real_entry.takeError()) {
    return err;
  }
  builder.CreateBr(real_entry.get());

  builder.SetInsertPoint(epilogue_bb);
  auto epilogue_result = epilogue.Run(function->getReturnType(), io);
  if (auto err = epilogue_result.takeError()) {
    return err;
  }

  builder.CreateBr(will_dispatch);

  builder.SetInsertPoint(will_dispatch);

  air.CreateBarrier(llvm::air::MemFlags::Threadgroup);

  builder.CreateCondBr(
      builder.CreateICmp(llvm::CmpInst::ICMP_EQ, warp_vertex_id, builder.getInt32(0)), dispatch, return_
  );
  builder.SetInsertPoint(dispatch);

  // TODO: dispatch phase

  /*
   * calculate valid primitive mask
   * calculate primitive indices
   * pass instance id
   * pass primitive_id_base
   */

  pvalue valid_primitive_mask = builder.getInt32(0);
  auto valid_vertex_result = builder.CreateLoad(types._int, valid_vertex_mask);

  for (unsigned primitive_id = 0; primitive_id < warp_primitive_count; primitive_id++) {
    pvalue primitive_valid_result = builder.getInt1(1);
    uint32_t primitive_vertices_mask = 0;
    // TODO: check primitive is valid
    if (is_strip && gs_input_primitive != D3D10_SB_PRIMITIVE_POINT) {
      switch (gs_input_primitive) {
      case microsoft::D3D10_SB_PRIMITIVE_TRIANGLE: {
        primitive_vertices_mask = 0b111 << primitive_id;
        break;
      }
      case microsoft::D3D10_SB_PRIMITIVE_LINE: {
        primitive_vertices_mask = 0b11 << primitive_id;
        break;
      }
      case microsoft::D3D10_SB_PRIMITIVE_LINE_ADJ: {
        primitive_vertices_mask = 0b1111 << primitive_id;
        break;
      }
      case microsoft::D3D10_SB_PRIMITIVE_TRIANGLE_ADJ: {
        auto odd_primitive = primitive_id & 1;
        auto _2n = primitive_id << 1;
        primitive_vertices_mask |= 1 << 2 * primitive_id;
        primitive_vertices_mask |= 1 << 2 * (primitive_id + 1 + odd_primitive);
        primitive_vertices_mask |= 1 << 2 * (primitive_id + 2 - odd_primitive);
        primitive_vertices_mask |= 1 << ((odd_primitive ? _2n + 3 : _2n - 2) % 33);
        primitive_vertices_mask |= 1 << ((6 + 2 * primitive_id) % 31);
        primitive_vertices_mask |= 1 << (odd_primitive ? _2n - 2 : _2n + 3);
        break;
      }
      default:
        return llvm::make_error<UnsupportedFeature>(std::format(
            "unhandled geometry shader input primitive strip: {}", (uint32_t)gs_input_primitive
        ));
      }
    } else {
      // primitive is valid if all vertex is valid
      for (unsigned vid_in_prim = 0; vid_in_prim < vertex_per_primitive; vid_in_prim++) {
        primitive_vertices_mask |= (1 << (vid_in_prim + vertex_per_primitive * primitive_id));
      }
    }
    primitive_valid_result = builder.CreateICmpEQ(
        builder.CreateAnd(builder.getInt32(primitive_vertices_mask), valid_vertex_result),
        builder.getInt32(primitive_vertices_mask)
    );

    valid_primitive_mask = builder.CreateOr(
        valid_primitive_mask,
        builder.CreateShl(builder.CreateZExt(primitive_valid_result, ctx.types._int), builder.getInt32(primitive_id))
    );
  }

  builder.CreateStore(instance_id, builder.CreateConstInBoundsGEP1_32(types._int, payload, 0));

  builder.CreateStore(valid_primitive_mask, builder.CreateConstInBoundsGEP1_32(types._int, payload, 1));

  builder.CreateStore(warp_id, builder.CreateConstInBoundsGEP1_32(types._int, payload, 2));

  air.CreateSetMeshProperties(air.getInt3(warp_primitive_count, gs_instance_count, 1));

  builder.CreateBr(return_);

  builder.SetInsertPoint(return_);

  builder.CreateRetVoid();

  module.getOrInsertNamedMetadata("air.object")->addOperand(function_metadata);
  return llvm::Error::success();
};

llvm::Error
convert_conservative_mesh_shader(
    const SM50ShaderInternal *pVertexStage, const char *name, llvm::LLVMContext &context, llvm::Module &module,
    SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  bool is_strip = false;
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  if (args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data)) {
    is_strip = pso_data->strip_topology;
  }
  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_FLAG shader_flags = {};
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common)) {
    metal_version = sm50_common->metal_version;
    shader_flags = sm50_common->flags;
  }

  air::FunctionSignatureBuilder func_signature;
  air::AirType types(context);

  uint32_t payload_idx = func_signature.DefineInput(air::InputPayload{.size = 16256});
  uint32_t mesh_idx = func_signature.DefineInput(air::InputMesh{3, 1, air::MeshOutputTopology::Triangle});
  uint32_t tg_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});
  uint32_t vp_buf_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = 16,
      .location_index = 28,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = air::msl_float4,
      .arg_name = "vp_info",
      .raster_order_group = {}
  });

  struct OutAttr {
    uint32_t reg;
    uint32_t data_idx;
    air::MSLScalerOrVectorType type;
  };
  std::vector<OutAttr> attrs;
  uint32_t pos_reg = ~0u;
  uint32_t rt_array_reg = ~0u;
  uint32_t vp_array_reg = ~0u;
  uint32_t next_data_idx = 0;

  auto to_type = [](RegisterComponentType t) -> air::MSLScalerOrVectorType {
    switch (t) {
    case RegisterComponentType::Uint: return air::msl_uint4;
    case RegisterComponentType::Int:  return air::msl_int4;
    default:                          return air::msl_float4;
    }
  };

  if (pVertexStage->dxil) {
    for (const auto &element : pVertexStage->dxil_entry.outputs) {
      if (element.start_row < 0 || element.start_col < 0)
        continue;
      uint32_t reg = (uint32_t)element.start_row;
      switch (element.semantic_kind) {
      case dxil::SemanticKind::Position:
        pos_reg = reg;
        func_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
        break;
      case dxil::SemanticKind::Arbitrary: {
        air::MSLScalerOrVectorType ty = air::msl_float4;
        switch (element.component_type) {
        case dxil::ComponentType::I32: ty = air::msl_int4; break;
        case dxil::ComponentType::U32: ty = air::msl_uint4; break;
        case dxil::ComponentType::F16: ty = air::msl_half4; break;
        case dxil::ComponentType::I16: ty = air::msl_short4; break;
        case dxil::ComponentType::U16: ty = air::msl_ushort4; break;
        default: ty = air::msl_float4; break;
        }
        for (unsigned row = 0; row < element.rows; row++) {
          if (row >= element.semantic_indices.size())
            continue;
          std::string uname = element.name + std::to_string(element.semantic_indices[row]);
          uint32_t didx = next_data_idx++;
          func_signature.DefineMeshVertexOutput(air::OutputMeshData{.user = uname, .type = ty, .index = didx});
          attrs.push_back({reg + row, didx, ty});
        }
        break;
      }
      case dxil::SemanticKind::RenderTargetArrayIndex:
        rt_array_reg = reg;
        func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
        break;
      case dxil::SemanticKind::ViewPortArrayIndex:
        vp_array_reg = reg;
        func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
        break;
      default:
        break;
      }
    }
  } else {
    for (const auto &sig : pVertexStage->output_signature) {
      if (sig.mask() == 0)
        continue;
      switch (sig.systemValue()) {
      case D3D10_SB_NAME_POSITION:
        pos_reg = sig.reg();
        func_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
        break;
      case D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX:
        rt_array_reg = sig.reg();
        func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
        break;
      case D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX:
        vp_array_reg = sig.reg();
        func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
        break;
      case D3D10_SB_NAME_CLIP_DISTANCE:
      case D3D10_SB_NAME_CULL_DISTANCE:
        break;
      default: {
        auto ty = to_type(sig.componentType());
        uint32_t didx = next_data_idx++;
        func_signature.DefineMeshVertexOutput(
            air::OutputMeshData{.user = sig.consistentAttributeName(), .type = ty, .index = didx}
        );
        attrs.push_back({sig.reg(), didx, ty});
        break;
      }
      }
    }
  }

  if (!pVertexStage->clip_distance_scalars.empty()) {
    func_signature.DefineMeshVertexOutput(air::OutputClipDistance{.count = pVertexStage->clip_distance_scalars.size()});
  }

  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);

  auto *entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto *empty_bb = llvm::BasicBlock::Create(context, "empty", function);
  auto *emit_bb = llvm::BasicBlock::Create(context, "emit", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(
      {.sampleNaNToZero = bool(shader_flags & SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO),
       .defuseFma = bool(shader_flags & SM50_SHADER_FLAG_DEFUSE_FMA)},
      builder, nulldbg
  );
  setup_metal_version(module, metal_version);

  auto *mesh_ptr = function->getArg(mesh_idx);
  (void)mesh_ptr;
  auto *payload = function->getArg(payload_idx);
  auto *tg_id = function->getArg(tg_idx);
  auto *prim_id = builder.CreateExtractElement(tg_id, (uint64_t)0);

  auto *valid_mask = builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, 1));
  auto *prim_bit = builder.CreateAnd(builder.CreateLShr(valid_mask, prim_id), builder.getInt32(1));
  builder.CreateCondBr(builder.CreateICmpNE(prim_bit, builder.getInt32(0)), emit_bb, empty_bb);

  builder.SetInsertPoint(empty_bb);
  air.CreateSetMeshPrimitiveCount(builder.getInt32(0));
  builder.CreateRetVoid();

  builder.SetInsertPoint(emit_bb);
  uint32_t max_reg = std::max(1u, pVertexStage->max_output_register);
  auto *payload_verts_base = builder.CreateConstInBoundsGEP1_32(types._int, payload, 4);
  auto *verts_arr_f4_ty = llvm::ArrayType::get(types._float4, max_reg);
  auto *verts_arr_i4_ty = llvm::ArrayType::get(types._int4, max_reg);
  auto *verts_f4 = builder.CreateBitCast(
      payload_verts_base, verts_arr_f4_ty->getPointerTo((uint32_t)air::AddressSpace::object_data)
  );
  auto *verts_i4 = builder.CreateBitCast(
      payload_verts_base, verts_arr_i4_ty->getPointerTo((uint32_t)air::AddressSpace::object_data)
  );

  llvm::Value *vidx[3];
  if (is_strip) {
    auto *odd = builder.CreateAnd(prim_id, builder.getInt32(1));
    vidx[0] = prim_id;
    vidx[1] = builder.CreateAdd(prim_id, builder.CreateAdd(builder.getInt32(1), odd));
    vidx[2] = builder.CreateAdd(prim_id, builder.CreateSub(builder.getInt32(2), odd));
  } else {
    auto *base = builder.CreateMul(prim_id, builder.getInt32(3));
    vidx[0] = base;
    vidx[1] = builder.CreateAdd(base, builder.getInt32(1));
    vidx[2] = builder.CreateAdd(base, builder.getInt32(2));
  }

  auto load_f4 = [&](llvm::Value *v, uint32_t r) {
    return builder.CreateLoad(types._float4, builder.CreateGEP(verts_arr_f4_ty, verts_f4, {v, builder.getInt32(r)}));
  };
  auto load_i4 = [&](llvm::Value *v, uint32_t r) {
    return builder.CreateLoad(types._int4, builder.CreateGEP(verts_arr_i4_ty, verts_i4, {v, builder.getInt32(r)}));
  };

  llvm::Value *p[3] = {nullptr, nullptr, nullptr};
  if (pos_reg != ~0u) {
    for (unsigned k = 0; k < 3; k++)
      p[k] = load_f4(vidx[k], pos_reg);
  }
  auto *vp_info = builder.CreateLoad(types._float4, function->getArg(vp_buf_idx));
  auto *half_pixel = builder.CreateShuffleVector(vp_info, llvm::ArrayRef<int>{0, 1});
  auto fn_dilate = module.getOrInsertFunction(
      "dxmt.conservative_dilate",
      llvm::FunctionType::get(types._float4, {types._float4, types._float4, types._float4, types._float2, types._int}, false)
  );

  for (unsigned k = 0; k < 3; k++) {
    llvm::Value *vk = builder.getInt32(k);
    if (pos_reg != ~0u) {
      auto *dilated_pos = builder.CreateCall(fn_dilate, {p[0], p[1], p[2], half_pixel, vk});
      air.CreateSetMeshPosition(vk, dilated_pos);
    }
    for (const auto &a : attrs) {
      llvm::Type *dst_ty = air::get_llvm_type(a.type, context);
      llvm::Value *raw_i4 = load_i4(vidx[k], a.reg);
      llvm::Value *val = raw_i4;
      if (dst_ty == types._float4) {
        val = builder.CreateBitCast(raw_i4, types._float4);
      } else if (dst_ty == types._half4) {
        val = builder.CreateFPTrunc(builder.CreateBitCast(raw_i4, types._float4), types._half4);
      } else if (dst_ty != types._int4) {
        val = builder.CreateBitCast(raw_i4, dst_ty);
      }
      air.CreateSetMeshVertexData(vk, a.data_idx, val);
    }
    for (auto x : llvm::enumerate(pVertexStage->clip_distance_scalars)) {
      if (x.value().reg >= max_reg)
        continue;
      auto *f4 = load_f4(vidx[k], x.value().reg);
      auto *c = builder.CreateExtractElement(f4, x.value().component);
      air.CreateSetMeshClipDistance(vk, builder.getInt32(x.index()), c);
    }
  }
  if (rt_array_reg != ~0u) {
    auto *v = builder.CreateExtractElement(load_i4(vidx[0], rt_array_reg), (uint64_t)0);
    air.CreateSetMeshRenderTargetArrayIndex(builder.getInt32(0), v);
  }
  if (vp_array_reg != ~0u) {
    auto *v = builder.CreateExtractElement(load_i4(vidx[0], vp_array_reg), (uint64_t)0);
    air.CreateSetMeshViewportArrayIndex(builder.getInt32(0), v);
  }

  air.CreateSetMeshIndex(builder.getInt32(0), builder.getInt32(0));
  air.CreateSetMeshIndex(builder.getInt32(1), builder.getInt32(1));
  air.CreateSetMeshIndex(builder.getInt32(2), builder.getInt32(2));
  air.CreateSetMeshPrimitiveCount(builder.getInt32(1));

  builder.CreateRetVoid();
  module.getOrInsertNamedMetadata("air.mesh")->addOperand(function_metadata);
  return llvm::Error::success();
}


void setup_tgsm(
  const ShaderInfo *shader_info, io_binding_map &resource_map, air::AirType &types, llvm::Module &module
);

/* D3D12 mesh shader (DXIL "ms", no amplification stage), pass 1: an object function runs the shader and writes
   its outputs to a scratch buffer (no limit on the size of the outputs, unlike Metal's mesh outputs); the mesh
   function that goes with it only exists because a mesh pipeline needs one and never runs. Pass 2
   (convert_dxil_mesh_vertex) draws the triangles from the scratch buffer. */
constexpr uint32_t kMeshArgsSlot = 28;    // constant uint[]: {groups x, groups y, first group of the chunk}
constexpr uint32_t kMeshScratchSlot = 29; // device uint*: one record per group (mesh_group_stride)

llvm::Error
convert_dxil_mesh_shader(
    SM50ShaderInternal *pShaderInternal, const char *name, llvm::LLVMContext &context, llvm::Module &module,
    SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);
  uint32_t regs = pShaderInternal->max_output_register;

  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_FLAG shader_flags = {};
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common)) {
    metal_version = sm50_common->metal_version;
    shader_flags = sm50_common->flags;
  }
  SM50_SHADER_ROOT_SIGNATURE_DATA *rootsig = nullptr;
  args_get_data<SM50_SHADER_ROOT_SIGNATURE, SM50_SHADER_ROOT_SIGNATURE_DATA>(pArgs, &rootsig);

  std::string_view fn_name(name);
  if (fn_name.size() > 5 && fn_name.substr(fn_name.size() - 5) == "_mesh") {
    // the mesh function of the pipeline: it never runs (library of its own, one function each)
    llvm::raw_null_ostream nulldbg{};
    air::FunctionSignatureBuilder mesh_signature;
    mesh_signature.DefineInput(air::InputPayload{.size = 16});
    mesh_signature.DefineInput(air::InputMesh{1, 1, air::MeshOutputTopology::Triangle});
    mesh_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
    auto [mesh_function, mesh_metadata] = mesh_signature.CreateFunction(name, context, module, 0, false);
    auto bb = llvm::BasicBlock::Create(context, "entry", mesh_function);
    llvm::IRBuilder<> mesh_builder(bb);
    llvm::air::AIRBuilder mesh_air({}, mesh_builder, nulldbg);
    setup_metal_version(module, metal_version);
    mesh_air.CreateSetMeshPrimitiveCount(mesh_builder.getInt32(0));
    mesh_builder.CreateRetVoid();
    module.getOrInsertNamedMetadata("air.mesh")->addOperand(mesh_metadata);
    return llvm::Error::success();
  }

  if (pShaderInternal->ms_output_topology != 2)
    return llvm::make_error<UnsupportedFeature>("mesh shader: only triangle output is supported");

  io_binding_map resource_map;
  air::AirType types(context);

  auto binding_map = rootsig ? setup_binding_rootsig(
                                   shader_info, func_signature, module, kMeshShaderType, rootsig->bytecode,
                                   rootsig->bytecode_length
                               )
                             : setup_binding_table2(shader_info, func_signature, module);
  setup_tgsm(shader_info, resource_map, types, module);

  func_signature.DefineInput(air::InputPayload{.size = 16});
  auto tg_in_grid_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});
  auto thread_in_tg_idx = func_signature.DefineInput(air::InputThreadPositionInThreadgroup{});
  auto thread_index_idx = func_signature.DefineInput(air::InputThreadIndexInThreadgroup{});
  func_signature.DefineInput(air::InputMeshGridProperties{});
  auto args_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = kMeshArgsSlot,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = air::msl_uint,
      .arg_name = "mesh_args",
      .raster_order_group = {}
  });
  auto scratch_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = kMeshScratchSlot,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read_write,
      .address_space = air::AddressSpace::device,
      .type = air::msl_uint,
      .arg_name = "mesh_scratch",
      .raster_order_group = {}
  });

  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(
      {
          .sampleNaNToZero = bool(shader_flags & SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO),
          .defuseFma = bool(shader_flags & SM50_SHADER_FLAG_DEFUSE_FMA),
      },
      builder, nulldbg
  );
  setup_metal_version(module, metal_version);

  // the chunk's group k is group (first + k) of the dispatch
  auto tg = function->getArg(tg_in_grid_idx);
  auto args = function->getArg(args_idx);
  auto load_arg = [&](uint32_t i) {
    return builder.CreateLoad(types._int, builder.CreateConstGEP1_32(types._int, args, i));
  };
  auto k = builder.CreateExtractElement(tg, (uint32_t)0);
  auto linear = builder.CreateAdd(load_arg(2), k);
  auto gx_count = load_arg(0);
  auto gy_count = load_arg(1);
  llvm::Value *group_id = llvm::UndefValue::get(types._int3);
  group_id = builder.CreateInsertElement(group_id, builder.CreateURem(linear, gx_count), (uint32_t)0);
  group_id = builder.CreateInsertElement(
      group_id, builder.CreateURem(builder.CreateUDiv(linear, gx_count), gy_count), (uint32_t)1
  );
  group_id = builder.CreateInsertElement(
      group_id, builder.CreateUDiv(linear, builder.CreateMul(gx_count, gy_count)), (uint32_t)2
  );
  resource_map.ms_group_id = group_id;
  resource_map.ms_local_id = function->getArg(thread_in_tg_idx);
  resource_map.ms_local_linear_id = function->getArg(thread_index_idx);

  uint32_t stride = mesh_group_stride(pShaderInternal);
  resource_map.ms_index_base = 4;
  resource_map.ms_vertex_base = 4 + ((pShaderInternal->ms_max_primitive_count * 3 + 3) & ~3u);
  resource_map.ms_regs = regs;
  auto scratch_base = builder.CreateMul(k, builder.getInt32(stride));
  resource_map.ms_scratch =
      builder.CreateGEP(types._int, function->getArg(scratch_idx), {scratch_base}, "group_record");

  auto const none = builder.getInt32(~0u);
  resource_map.ms_vertex_slot = builder.CreateAlloca(types._int, nullptr, "ms_vertex");
  builder.CreateStore(none, resource_map.ms_vertex_slot);

  resource_map.output.ptr_int4 = builder.CreateAlloca(llvm::ArrayType::get(types._int4, regs));
  builder.CreateStore(llvm::ConstantAggregateZero::get(llvm::ArrayType::get(types._int4, regs)), resource_map.output.ptr_int4);
  resource_map.output.ptr_float4 = builder.CreateBitCast(
      resource_map.output.ptr_int4, llvm::ArrayType::get(types._float4, regs)->getPointerTo()
  );
  resource_map.output_element_count = regs;

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, types, module, builder);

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
      .shader_type = pShaderInternal->shader_type,
      .metal_version = metal_version,
  };

  llvm::Expected<llvm::BasicBlock *> real_entry = dxil::convert_basicblocks(pShaderInternal->dxil_entry, ctx, epilogue_bb);
  if (auto err = real_entry.takeError()) {
    return err;
  }
  builder.CreateBr(real_entry.get());

  // epilogue: the thread's vertex goes to the scratch buffer
  builder.SetInsertPoint(epilogue_bb);
  auto write_bb = llvm::BasicBlock::Create(context, "write_vertex", function);
  auto done_bb = llvm::BasicBlock::Create(context, "done", function);
  auto vertex = builder.CreateLoad(types._int, resource_map.ms_vertex_slot);
  builder.CreateCondBr(builder.CreateICmpNE(vertex, none), write_bb, done_bb);
  builder.SetInsertPoint(write_bb);
  auto record = builder.CreateBitCast(
      builder.CreateGEP(types._int, resource_map.ms_scratch, {builder.getInt32(resource_map.ms_vertex_base)}),
      types._int4->getPointerTo((uint32_t)air::AddressSpace::device)
  );
  for (uint32_t r = 0; r < regs; r++) {
    auto value = builder.CreateLoad(
        types._int4, builder.CreateGEP(
                         llvm::ArrayType::get(types._int4, regs), resource_map.output.ptr_int4,
                         {builder.getInt32(0), builder.getInt32(r)}
                     )
    );
    builder.CreateStore(
        value, builder.CreateGEP(
                   types._int4, record, {builder.CreateAdd(builder.CreateMul(vertex, builder.getInt32(regs)), builder.getInt32(r))}
               )
    );
  }
  builder.CreateBr(done_bb);
  builder.SetInsertPoint(done_bb);
  air.CreateSetMeshProperties(air.getInt3(0, 0, 0)); // no mesh threadgroups
  builder.CreateRetVoid();
  module.getOrInsertNamedMetadata("air.object")->addOperand(function_metadata);

  return llvm::Error::success();
}

/* pass 2: a vertex function; vertex n of the draw is vertex (n % 3) of triangle ((n / 3) % primitives) of the
   group (n / (3 * primitives)) of the chunk. A triangle the group did not emit is degenerate. */
llvm::Error
convert_dxil_mesh_vertex(
    SM50ShaderInternal *pShaderInternal, const char *name, llvm::LLVMContext &context, llvm::Module &module,
    SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  auto func_signature = pShaderInternal->func_signature; // copy
  uint32_t regs = pShaderInternal->max_output_register;

  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common))
    metal_version = sm50_common->metal_version;

  Prologues prologue;
  Epilogues epilogue;
  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    SM50_SHADER_VARYING_LINK_DATA *varying_link = nullptr;
    if (args_get_data<SM50_SHADER_VARYING_LINK, SM50_SHADER_VARYING_LINK_DATA>(pArgs, &varying_link))
      sig_ctx.varying_link = varying_link;
    for (auto &p : pShaderInternal->signature_handlers)
      p(sig_ctx);
  }

  uint32_t vertex_idx = func_signature.DefineInput(air::InputVertexID{});
  uint32_t scratch_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = kMeshScratchSlot,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::device,
      .type = air::msl_uint,
      .arg_name = "mesh_scratch",
      .raster_order_group = {}
  });
  uint32_t clip_distance_out_idx = ~0u;
  if (pShaderInternal->clip_distance_scalars.size())
    clip_distance_out_idx =
        func_signature.DefineOutput(air::OutputClipDistance{pShaderInternal->clip_distance_scalars.size()});

  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);
  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air({}, builder, nulldbg);
  setup_metal_version(module, metal_version);

  resource_map.output.ptr_int4 = builder.CreateAlloca(llvm::ArrayType::get(types._int4, regs));
  resource_map.output.ptr_float4 = builder.CreateBitCast(
      resource_map.output.ptr_int4, llvm::ArrayType::get(types._float4, regs)->getPointerTo()
  );
  resource_map.output_element_count = regs;

  uint32_t max_prims = pShaderInternal->ms_max_primitive_count;
  uint32_t stride = mesh_group_stride(pShaderInternal);
  uint32_t index_base = 4;
  uint32_t vertex_base = 4 + ((max_prims * 3 + 3) & ~3u);
  auto scratch = function->getArg(scratch_idx);
  auto vid = function->getArg(vertex_idx);
  auto per_group = builder.getInt32(max_prims * 3);
  auto group = builder.CreateUDiv(vid, per_group);
  auto local = builder.CreateURem(vid, per_group);
  auto record = builder.CreateGEP(types._int, scratch, {builder.CreateMul(group, builder.getInt32(stride))});
  auto count = builder.CreateLoad(types._int, record);
  auto valid = builder.CreateICmpULT(builder.CreateUDiv(local, builder.getInt32(3)), count);
  auto index = builder.CreateSelect(
      valid,
      builder.CreateLoad(
          types._int, builder.CreateGEP(types._int, record, {builder.CreateAdd(local, builder.getInt32(index_base))})
      ),
      builder.getInt32(0)
  );
  auto vertices = builder.CreateBitCast(
      builder.CreateGEP(types._int, record, {builder.getInt32(vertex_base)}),
      types._int4->getPointerTo((uint32_t)air::AddressSpace::device)
  );
  for (uint32_t r = 0; r < regs; r++) {
    auto value = builder.CreateLoad(
        types._int4,
        builder.CreateGEP(types._int4, vertices, {builder.CreateAdd(builder.CreateMul(index, builder.getInt32(regs)), builder.getInt32(r))})
    );
    // a triangle that does not exist: zeros, a position with w = 0 is clipped away
    builder.CreateStore(
        builder.CreateSelect(valid, value, llvm::ConstantAggregateZero::get(types._int4)),
        builder.CreateGEP(
            llvm::ArrayType::get(types._int4, regs), resource_map.output.ptr_int4, {builder.getInt32(0), builder.getInt32(r)}
        )
    );
  }

  IOHelper io(air, function, types, resource_map);
  auto epilogue_result = epilogue.Run(function->getReturnType(), io);
  if (auto err = epilogue_result.takeError())
    return err;
  auto value = epilogue_result.get();
  if (pShaderInternal->clip_distance_scalars.size()) {
    auto clip_distance_ty = llvm::ArrayType::get(types._float, pShaderInternal->clip_distance_scalars.size());
    llvm::Value *clip_distance_array = llvm::ConstantAggregateZero::get(clip_distance_ty);
    unsigned clip_distance_idx = 0;
    for (auto &scalar : pShaderInternal->clip_distance_scalars) {
      auto src_ptr = builder.CreateGEP(
          llvm::ArrayType::get(types._float4, regs), resource_map.output.ptr_float4,
          {builder.getInt32(0), builder.getInt32(scalar.reg), builder.getInt32(scalar.component)}
      );
      clip_distance_array =
          builder.CreateInsertValue(clip_distance_array, builder.CreateLoad(types._float, src_ptr), {clip_distance_idx++});
    }
    value = builder.CreateInsertValue(value, clip_distance_array, {clip_distance_out_idx});
  }
  builder.CreateRet(value);
  module.getOrInsertNamedMetadata("air.vertex")->addOperand(function_metadata);
  return llvm::Error::success();
}

} // namespace dxmt::dxbc
