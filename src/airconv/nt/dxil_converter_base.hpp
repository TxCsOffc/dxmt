#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/Support/Error.h"

#include "../dxil_metadata.hpp"
#include "air_builder.hpp"
#include "dxbc_binding_map.hpp"

namespace dxmt::dxbc {
struct context;
} // namespace dxmt::dxbc

namespace dxmt::dxil {

struct HandleInfo {
  ResourceClass resource_class;
  uint32_t range_id = 0;
  llvm::Value *index = nullptr;
  bool is_heap_handle = false;
};

struct ResBindInfo {
  uint32_t lower_id;
  uint32_t upper_id;
  uint32_t space_id;
  ResourceClass resource_class;
};

std::optional<ResBindInfo> parse_res_bind(const llvm::Value *value);
std::optional<uint32_t> find_resource_range_id(const EntryPoint &entry, const ResBindInfo &bind);
llvm::Expected<std::pair<uint8_t, uint32_t>> resolve_handle(const llvm::Value *handle, const EntryPoint &entry);
llvm::Expected<std::pair<std::pair<uint8_t, uint32_t>, const llvm::Value *>>
resolve_create_handle_for_lib(const llvm::Value *resource_val, const EntryPoint &entry);

enum class ThreadBuiltin : uint32_t {
  kGlobalId = 0,
  kGroupId = 1,
  kLocalId = 2,
  kLocalLinearId = 3,
};

llvm::Error unsupported(llvm::StringRef what);

class Converter {
public:
  Converter(const EntryPoint &entry, dxmt::dxbc::context &ctx);
  llvm::Expected<llvm::BasicBlock *> Run(llvm::BasicBlock *ReturnBB);

private:
  dxmt::dxbc::context &ctx;
  llvm::IRBuilder<> &ir;
  llvm::air::AIRBuilder &air;
  const EntryPoint &entry;

  const llvm::Function *pcf_ = nullptr;
  /* -1 unknown, else whether the module declares a globallycoherent UAV (see ShaderHasGloballyCoherentUAV) */
  int8_t has_coherent_uav_ = -1;
  bool ShaderHasGloballyCoherentUAV(const llvm::Module &M);
  void EmitCoherentAtomicFence();
  uint32_t output_control_point_count_ = 0;
  llvm::DenseMap<const llvm::Value *, llvm::Value *> value_map_;
  llvm::DenseMap<const llvm::BasicBlock *, llvm::BasicBlock *> block_map_;
  llvm::DenseMap<const llvm::BasicBlock *, llvm::BasicBlock *> exit_block_map_;
  llvm::DenseMap<const llvm::PHINode *, llvm::PHINode *> handle_phi_map_;
  llvm::DenseMap<llvm::Type *, llvm::Type *> type_map_;
  llvm::DenseMap<llvm::Constant *, llvm::Constant *> constant_map_;
  llvm::DenseMap<llvm::GlobalVariable *, llvm::GlobalVariable *> global_map_;
  llvm::DenseMap<const llvm::GlobalVariable *, llvm::Value *> private_global_map_;
  llvm::DenseMap<const llvm::Value *, HandleInfo> handles_;

  struct RayQuerySlot {
    llvm::AllocaInst *iq = nullptr;
    llvm::AllocaInst *const_flags = nullptr;
    llvm::AllocaInst *eff_flags = nullptr;
    llvm::AllocaInst *sidecar = nullptr;
  };
  std::vector<RayQuerySlot> rq_slots_;
  std::vector<llvm::Value *> rq_handles_; /* air.allocate_intersection_query results, freed before returns */

public:
  /* free the intersection queries allocated by this function before each return */
  void FinalizeRayQueries(llvm::BasicBlock *return_bb);
  bool IsLibraryResourcePointer(const llvm::Value *Ptr) const;
  /* Metal has no 64-bit float arithmetic (Apple's backend crashes on `fadd double`): a double travels as its bits,
     and the arithmetic the title's shaders use on it (add, sub, mul, div, compare, conversions, wave sum/min/max)
     is done in 32-bit float: the value narrowed (round to nearest, denormals flushed), widened back exactly. */
  llvm::Value *F64ToF32(llvm::Value *D);
  llvm::Value *F32ToF64(llvm::Value *F);
  llvm::Value *Split64(llvm::Value *V);
  llvm::Value *Join64(llvm::Value *V, llvm::Type *Orig);
  llvm::Value *EmitWaveArith64(llvm::Value *V, uint32_t Op, bool Signed, bool Prefix);

private:
  llvm::DenseMap<const llvm::Value *, uint32_t> rq_value_map_;

  llvm::StructType *GetRayQueryType();
  RayQuerySlot *ResolveRayQuerySlot(llvm::Value *HandleOperand);
  llvm::Function *GetOrDeclareRQFn(llvm::StringRef Name, llvm::Type *RetTy, llvm::ArrayRef<llvm::Type *> ArgTys);
  llvm::Expected<llvm::Value *> EmitRayQuery(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitRaytracingOp(const llvm::CallInst &Call, uint32_t OpId);

  llvm::Type *MapType(llvm::Type *Type);
  llvm::Expected<llvm::Constant *> MapConstantExpr(llvm::ConstantExpr *Expr);
  llvm::Expected<llvm::Constant *> MapConstant(llvm::Constant *Constant);
  llvm::Expected<llvm::GlobalVariable *> MapGlobal(llvm::GlobalVariable *Constant);
  llvm::Expected<llvm::Value *> Get(llvm::Value *Value);
  bool IsPrivateGlobal(const llvm::GlobalVariable *Global);
  bool ReferencesPrivateGlobal(const llvm::Constant *Constant);
  llvm::Expected<llvm::Value *> GetPrivateGlobal(llvm::GlobalVariable *Global);
  llvm::Expected<llvm::Value *> MapConstantExprValue(llvm::ConstantExpr *Expr);
  llvm::Expected<HandleInfo> ResolveHandleOperand(llvm::Value *Operand);
  llvm::Optional<dxmt::dxbc::TextureDescirptor> GetTextureDescriptor(const HandleInfo &Handle);
  void UseColorTexture(dxmt::dxbc::TextureDescirptor &Descriptor);
  bool force_color_ = false; /* the read being emitted goes through the colour type (EmitDepthOrColorRead) */
  template <typename F> llvm::Expected<llvm::Value *> EmitDepthOrColorRead(const llvm::Value *HandleOperand, F &&Emit);
  llvm::Optional<dxmt::dxbc::BufferDescriptor> GetBufferDescriptor(const HandleInfo &Handle);
  llvm::Expected<dxmt::dxbc::SamplerDescriptor> GetSamplerDescriptor(const HandleInfo &Handle);
  bool SupportsMemoryCoherency() const;
  bool SupportsNonExecutionBarrier() const;
  static llvm::air::Texture MakeTexture(const dxmt::dxbc::TextureDescirptor &Descriptor);
  llvm::Value *BitcastIfNeeded(llvm::Value *Value, llvm::Type *Type);
  llvm::Value *BuildResRet(const llvm::CallInst &Call, llvm::Value *VecOrScalar, llvm::Value *Residency);
  llvm::Value *MakeVec(llvm::ArrayRef<llvm::Value *> Components);
  llvm::Value *AddOffsetIfNeeded(llvm::Value *Coord, int32_t Offset);
  llvm::Expected<std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>> BuildRwAddress(
      llvm::air::Texture::ResourceKind LogicalKind, llvm::Value *C0, llvm::Value *C1, llvm::Value *C2,
      llvm::Value *MipOrSampleIndex, int32_t Off0, int32_t Off1, int32_t Off2
  );
  llvm::Type *GetTextureSampleType(llvm::air::Texture::SampleType SampleType);
  llvm::Value *GetSamplePos(llvm::Value *SampleCount, llvm::Value *Index);
  llvm::Value *CreateGEPInt32WithBoundCheck(dxbc::BufferDescriptor &Buffer, llvm::Value *Index);

  llvm::Error TranslateFunction(const llvm::Function *Fn, llvm::BasicBlock *ReturnBB);
  llvm::Error TranslateTerminator(llvm::Instruction *Inst, llvm::BasicBlock *ReturnBB);
  llvm::Expected<llvm::Value *> TranslateInstruction(llvm::Instruction *Inst);
  llvm::Expected<llvm::Value *> TranslateCall(llvm::CallInst &Call);

  llvm::Expected<llvm::Value *> EmitDxilOp(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCreateHandle(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCreateHandleFromBinding(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCreateHandleFromHeap(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCreateHandleForLib(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitAnnotateHandle(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCbufferLoadLegacy(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitThreadId(llvm::CallInst &Call, ThreadBuiltin Kind);
  llvm::Expected<llvm::Value *> EmitBufferStore(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitBufferLoad(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitTextureStore(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitTextureLoad(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitTextureLoadImpl(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitBufferUpdateCounter(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitGetDimensions(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitRawBufferStore(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitRawBufferLoad(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitLegacyF16ToF32(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitLegacyF32ToF16(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitUnaryBits(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitBarrier(llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitLoadInput(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitStoreOutput(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitSample(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitSampleImpl(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitGather(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitGatherImpl(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitUnary(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitBinary(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitTertiary(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitDotProduct(const llvm::CallInst &Call, unsigned Dimension);
  llvm::Expected<llvm::Value *> EmitIsSpecialFloat(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitAtomicRMW(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitAtomicCmpXchg(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitDiscard(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCalculateLOD(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitGetTextureSamplePos(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitReadLaneAt(const llvm::CallInst &Call, bool Quad);
  llvm::Expected<llvm::Value *> EmitQuadOp(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitBinaryWithTwoOutputs(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitStorePatchConstant(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitLoadOutputControlPoint(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitLoadPatchConstant(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitEval(const llvm::CallInst &Call, uint32_t OpId);
  llvm::Expected<llvm::Value *> EmitAttributeAtVertex(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitWaveActiveAllEqual(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitMSAD(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitBitfieldInsert(const llvm::CallInst &Call);
  llvm::Expected<llvm::Value *> EmitCbufferLoad(const llvm::CallInst &Call);
};

} // namespace dxmt::dxil
