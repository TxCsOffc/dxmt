#include "dxil_converter_base.hpp"

#include "../airconv_error.hpp"
#include "../dxbc_converter.hpp"
#include "dxil_constants.hpp"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

#include <string>
#include <utility>
#include <vector>

using namespace llvm;
using namespace llvm::air;

namespace dxmt::dxil {

llvm::Error
unsupported(llvm::StringRef what) {
  return llvm::make_error<dxmt::UnsupportedFeature>(what);
}

std::optional<uint32_t>
asU32(Value *value) {
  if (auto *ci = dyn_cast<ConstantInt>(value))
    return (uint32_t)ci->getZExtValue();
  return std::nullopt;
}

int32_t
tryGetI32(Value *value) {
  if (auto *ci = dyn_cast<ConstantInt>(value))
    return (int32_t)ci->getSExtValue();
  return (int32_t)0;
}

Converter::Converter(EntryPoint const &entry, dxmt::dxbc::context &ctx) :
    ctx(ctx),
    ir(ctx.builder),
    air(ctx.air),
    entry(entry) {
  for (const auto &property : entry.properties) {
    if (property.tag == EntryPropertyTag::HSState) {
      pcf_ = property.hs_state.patch_constant_function;
      output_control_point_count_ = property.hs_state.output_control_point_count;
    }
  }
  /* RT export parameters (payload, attributes, callable parameter) are thread pointers into the ray state */
  if (entry.function) {
    auto &args = ctx.resource.rt_entry_args;
    for (unsigned i = 0; i < entry.function->arg_size() && i < args.size(); i++) {
      auto *arg = entry.function->getArg(i);
      if (!args[i])
        continue;
      value_map_[arg] = ir.CreatePointerCast(args[i], MapType(arg->getType()));
    }
  }
}

bool
Converter::IsLibraryResourcePointer(const llvm::Value *Ptr) const {
  Ptr = Ptr->stripPointerCasts();
  if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(Ptr))
    Ptr = gep->getPointerOperand()->stripPointerCasts();
  if (!llvm::isa<llvm::GlobalVariable>(Ptr))
    return false;
  for (auto &res : entry.resources)
    if (res.symbol && res.symbol->stripPointerCasts() == Ptr)
      return true;
  return false;
}

static bool
isHandleType(const llvm::Type *Ty) {
  auto *ST = llvm::dyn_cast<llvm::StructType>(Ty);
  return ST && ST->hasName() && ST->getName() == "dx.types.Handle";
}

llvm::Error
Converter::TranslateFunction(const llvm::Function *Fn, llvm::BasicBlock *ReturnBB) {
  llvm::ReversePostOrderTraversal<const llvm::Function *> RPOT(Fn);
  llvm::SmallVector<const llvm::BasicBlock *, 32> Blocks(RPOT.begin(), RPOT.end());

  for (auto *BB : Blocks) {
    auto *NewBB = llvm::BasicBlock::Create(air.getContext(), "", ctx.function);
    block_map_[BB] = NewBB;
    ir.SetInsertPoint(NewBB);
    for (auto &Inst : *BB) {
      auto *PHI = dyn_cast<PHINode>(&Inst);
      if (!PHI)
        break;
      if (isHandleType(PHI->getType())) {
        auto Key = resolve_handle(PHI, entry);
        if (!Key)
          return Key.takeError();
        auto *IdxPHI = ir.CreatePHI(ir.getInt32Ty(), 0);
        handle_phi_map_[PHI] = IdxPHI;
        handles_[PHI] = HandleInfo{
            static_cast<ResourceClass>(Key->first), Key->second, IdxPHI, Key->second >= 0x80000000u
        };
      } else {
        value_map_[PHI] = ir.CreatePHI(MapType(PHI->getType()), 0);
      }
    }
  }

  // FIXME: remove const_cast
  for (auto *BB : Blocks) {
    ir.SetInsertPoint(block_map_[BB]);
    for (auto &Inst : *const_cast<llvm::BasicBlock *>(BB)) {
      if (isa<PHINode>(&Inst))
        continue;
      if (Inst.isTerminator()) {
        exit_block_map_[BB] = ir.GetInsertBlock();
        if (auto err = TranslateTerminator(&Inst, ReturnBB))
          return err;
        break;
      }
      auto Result = TranslateInstruction(&Inst);
      if (!Result)
        return Result.takeError();
      if (*Result && !(*Result)->getType()->isVoidTy()) {
        /* debug hooks (DXMT_PS_SCALE / DXMT_PS_FORCE / DXMT_PS_REF): "<slots>:<n>:<v>:..." edit float value %n of the
           DXIL function with <slots> numbered values (args, then per BB the BB slot and each non-void instruction).
           SCALE multiplies by <v>, FORCE replaces with the constant <v>, REF replaces with the earlier value %<v>. */
        struct DbgSlots {
          const llvm::Function *F = nullptr;
          unsigned Total = 0;
          llvm::DenseMap<const llvm::Instruction *, unsigned> Of;
          std::vector<const llvm::Instruction *> ByNum;
        };
        static const std::string SpecS = []() { const char *e = getenv("DXMT_PS_SCALE"); return std::string(e ? e : ""); }();
        static const std::string SpecF = []() { const char *e = getenv("DXMT_PS_FORCE"); return std::string(e ? e : ""); }();
        static const std::string SpecR = []() { const char *e = getenv("DXMT_PS_REF"); return std::string(e ? e : ""); }();
        if ((!SpecS.empty() || !SpecF.empty() || !SpecR.empty()) && (*Result)->getType()->isFloatTy()) {
          thread_local DbgSlots Dbg;
          auto *F = Inst.getFunction();
          if (Dbg.F != F || !Dbg.Of.count(&Inst)) {
            Dbg.F = F;
            Dbg.Of.clear();
            Dbg.ByNum.clear();
            unsigned Slot = 0;
            for (auto &Arg : F->args()) { (void)Arg; Dbg.ByNum.push_back(nullptr); Slot++; }
            for (auto &B : *F) {
              Dbg.ByNum.push_back(nullptr);
              Slot++;
              for (auto &I : B)
                if (!I.getType()->isVoidTy()) {
                  Dbg.Of[&I] = Slot;
                  Dbg.ByNum.push_back(&I);
                  Slot++;
                }
            }
            Dbg.Total = Slot;
          }
          auto MineIt = Dbg.Of.find(&Inst);
          unsigned Mine = MineIt == Dbg.Of.end() ? ~0u : MineIt->second;
          auto Spec3 = [&](const std::string &Spec, auto &&Apply) {
            if (Spec.empty() || Mine == ~0u)
              return;
            unsigned Total = 0;
            if (sscanf(Spec.c_str(), "%u", &Total) != 1 || Total != Dbg.Total)
              return;
            const char *q = strchr(Spec.c_str(), ':');
            while (q) {
              unsigned N = 0;
              char Tail[64] = {0};
              if (sscanf(q + 1, "%u:%63[^:]", &N, Tail) != 2)
                break;
              if (N == Mine)
                Apply(Tail);
              q = strchr(q + 1, ':');
              if (q) q = strchr(q + 1, ':');
            }
          };
          Spec3(SpecS, [&](const char *V) {
            *Result = ir.CreateFMul(*Result, llvm::ConstantFP::get(ir.getFloatTy(), (float)atof(V)));
          });
          Spec3(SpecF, [&](const char *V) { *Result = llvm::ConstantFP::get(ir.getFloatTy(), (float)atof(V)); });
          Spec3(SpecR, [&](const char *V) {
            unsigned Src = (unsigned)atoi(V);
            if (Src < Dbg.ByNum.size() && Dbg.ByNum[Src]) {
              auto It = value_map_.find(Dbg.ByNum[Src]);
              if (It != value_map_.end() && It->second->getType()->isFloatTy())
                *Result = It->second;
            }
          });
        }
        value_map_[&Inst] = *Result;
      }
    }
  }

  for (auto *BB : Blocks) {
    for (auto &Inst : *BB) {
      auto *PHI = dyn_cast<PHINode>(&Inst);
      if (!PHI)
        break;
      if (isHandleType(PHI->getType())) {
        auto *IdxPHI = handle_phi_map_[PHI];
        for (unsigned i = 0; i < PHI->getNumIncomingValues(); ++i) {
          auto ExitIt = exit_block_map_.find(PHI->getIncomingBlock(i));
          if (ExitIt == exit_block_map_.end())
            continue;
          auto *InVal = PHI->getIncomingValue(i);
          if (isa<UndefValue>(InVal)) {
            IdxPHI->addIncoming(UndefValue::get(ir.getInt32Ty()), ExitIt->second);
          } else {
            auto InHandle = ResolveHandleOperand(InVal);
            if (!InHandle)
              return InHandle.takeError();
            IdxPHI->addIncoming(InHandle->index, ExitIt->second);
          }
        }
      } else {
        auto *NewPHI = cast<PHINode>(value_map_[PHI]);
        for (unsigned i = 0; i < PHI->getNumIncomingValues(); ++i) {
          auto ExitIt = exit_block_map_.find(PHI->getIncomingBlock(i));
          if (ExitIt == exit_block_map_.end())
            continue;
          auto Incoming = Get(PHI->getIncomingValue(i));
          if (!Incoming)
            return Incoming.takeError();
          NewPHI->addIncoming(*Incoming, ExitIt->second);
        }
      }
    }
  }

  return llvm::Error::success();
}

llvm::Expected<llvm::BasicBlock *>
Converter::Run(llvm::BasicBlock *ReturnBB) {

  auto PCFStart = pcf_ ? llvm::BasicBlock::Create(air.getContext(), "pcf_start", ctx.function) : nullptr;
  auto PCFEnd = pcf_ ? llvm::BasicBlock::Create(air.getContext(), "pcf_end", ctx.function) : nullptr;

  if (entry.function) {
    if (auto err = TranslateFunction(entry.function, pcf_ ? PCFStart : ReturnBB))
      return std::move(err);
  }

  if (pcf_) {
    if (auto err = TranslateFunction(pcf_, PCFEnd))
      return std::move(err);
    ir.SetInsertPoint(PCFStart);
    ir.CreateCondBr(
        ir.CreateICmp(llvm::CmpInst::ICMP_EQ, ctx.resource.thread_id_in_patch, ir.getInt32(0)),
        block_map_[&pcf_->getEntryBlock()], PCFEnd
    );
    ir.SetInsertPoint(PCFEnd);
    air.CreateBarrier(llvm::air::MemFlags::Threadgroup);
    ir.CreateBr(ReturnBB);
    if (!entry.function)
      return PCFStart;
  }

  if (output_control_point_count_) {
    auto cp_active = llvm::BasicBlock::Create(air.getContext(), "cp_active", ctx.function);
    auto cp_end = llvm::BasicBlock::Create(air.getContext(), "cp_end", ctx.function);
    ir.SetInsertPoint(cp_active);
    auto is_active_control_point_thread = ctx.builder.CreateICmp(
        llvm::CmpInst::ICMP_ULT, ctx.resource.thread_id_in_patch, ctx.builder.getInt32(output_control_point_count_)
    );
    ir.CreateCondBr(is_active_control_point_thread, block_map_[&entry.function->getEntryBlock()], cp_end);
    ir.SetInsertPoint(cp_end);
    air.CreateBarrier(llvm::air::MemFlags::Threadgroup);
    ir.CreateBr(pcf_ ? PCFStart : ReturnBB);
    return cp_active;
  }

  return block_map_[&entry.function->getEntryBlock()];
}

llvm::Type *
Converter::MapType(llvm::Type *Type) {
  auto Found = type_map_.find(Type);
  if (Found != type_map_.end())
    return Found->second;

  llvm::Type *TyMapped = nullptr;
  if (Type->isVoidTy()) {
    TyMapped = llvm::Type::getVoidTy(air.getContext());
  } else if (Type->isIntegerTy()) {
    TyMapped = llvm::IntegerType::get(air.getContext(), Type->getIntegerBitWidth());
  } else if (Type->isHalfTy()) {
    TyMapped = llvm::Type::getHalfTy(air.getContext());
  } else if (Type->isFloatTy()) {
    TyMapped = llvm::Type::getFloatTy(air.getContext());
  } else if (Type->isDoubleTy()) {
    TyMapped = llvm::Type::getDoubleTy(air.getContext());
  } else if (auto *pointer = llvm::dyn_cast<llvm::PointerType>(Type)) {
    TyMapped = MapType(pointer->getNonOpaquePointerElementType())->getPointerTo(pointer->getAddressSpace());
  } else if (auto *array = llvm::dyn_cast<llvm::ArrayType>(Type)) {
    TyMapped = llvm::ArrayType::get(MapType(array->getElementType()), array->getNumElements());
  } else if (auto *vector = llvm::dyn_cast<llvm::FixedVectorType>(Type)) {
    TyMapped = llvm::FixedVectorType::get(MapType(vector->getElementType()), vector->getNumElements());
  } else if (auto *function = llvm::dyn_cast<llvm::FunctionType>(Type)) {
    llvm::SmallVector<llvm::Type *, 8> Params;
    for (auto *param : function->params())
      Params.push_back(MapType(param));
    TyMapped = llvm::FunctionType::get(MapType(function->getReturnType()), Params, function->isVarArg());
  } else if (auto *TyStruct = llvm::dyn_cast<llvm::StructType>(Type)) {
    if (TyStruct->isOpaque()) {
      TyMapped = llvm::StructType::create(air.getContext(), TyStruct->getName());
    } else if (TyStruct->hasName()) {
      auto *TyNamed = llvm::StructType::create(air.getContext(), TyStruct->getName());
      type_map_[Type] = TyNamed;
      llvm::SmallVector<llvm::Type *, 8> Elements;
      for (auto *TyElement : TyStruct->elements())
        Elements.push_back(MapType(TyElement));
      TyNamed->setBody(Elements);
      TyMapped = TyNamed;
    } else {
      llvm::SmallVector<llvm::Type *, 8> Elements;
      for (auto *TyElement : TyStruct->elements())
        Elements.push_back(MapType(TyElement));
      TyMapped = llvm::StructType::get(air.getContext(), Elements);
    }
  } else {
    TyMapped = Type;
  }

  type_map_[Type] = TyMapped;
  return TyMapped;
}

llvm::Expected<llvm::Constant *>
Converter::MapConstantExpr(llvm::ConstantExpr *Expr) {
  switch (Expr->getOpcode()) {
  case llvm::Instruction::GetElementPtr: {
    llvm::SmallVector<llvm::Constant *, 8> Indices;
    for (unsigned i = 1; i < Expr->getNumOperands(); i++) {
      auto Index = MapConstant(llvm::cast<llvm::Constant>(Expr->getOperand(i)));
      if (!Index)
        return Index.takeError();
      Indices.push_back(*Index);
    }
    auto Ptr = MapConstant(llvm::cast<llvm::Constant>(Expr->getOperand(0)));
    if (!Ptr)
      return Ptr.takeError();
    auto *TySrc = MapType(Expr->getOperand(0)->getType()->getNonOpaquePointerElementType());
    return llvm::ConstantExpr::getGetElementPtr(TySrc, *Ptr, Indices);
  }
  case llvm::Instruction::BitCast:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::FPTrunc:
  case llvm::Instruction::FPExt:
  case llvm::Instruction::UIToFP:
  case llvm::Instruction::SIToFP:
  case llvm::Instruction::FPToUI:
  case llvm::Instruction::FPToSI:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::AddrSpaceCast: {
    auto Operand = MapConstant(llvm::cast<llvm::Constant>(Expr->getOperand(0)));
    if (!Operand)
      return Operand.takeError();
    return llvm::ConstantExpr::getCast(Expr->getOpcode(), *Operand, MapType(Expr->getType()));
  }
  default:
    return unsupported(
        std::string("dxil: unsupported constant expression: ") + Instruction::getOpcodeName(Expr->getOpcode())
    );
  }
}

llvm::Expected<llvm::Constant *>
Converter::MapConstant(llvm::Constant *Constant) {
  auto Found = constant_map_.find(Constant);
  if (Found != constant_map_.end())
    return Found->second;

  llvm::Constant *Mapped = nullptr;
  if (auto *Integer = llvm::dyn_cast<llvm::ConstantInt>(Constant)) {
    Mapped = llvm::ConstantInt::get(MapType(Integer->getType()), Integer->getValue());
  } else if (auto *FP = llvm::dyn_cast<llvm::ConstantFP>(Constant)) {
    Mapped = llvm::ConstantFP::get(air.getContext(), FP->getValueAPF());
  } else if (llvm::isa<llvm::ConstantPointerNull>(Constant)) {
    Mapped = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(MapType(Constant->getType())));
  } else if (llvm::isa<llvm::UndefValue>(Constant)) {
    Mapped = llvm::UndefValue::get(MapType(Constant->getType()));
  } else if (llvm::isa<llvm::PoisonValue>(Constant)) {
    Mapped = llvm::PoisonValue::get(MapType(Constant->getType()));
  } else if (llvm::isa<llvm::ConstantAggregateZero>(Constant)) {
    Mapped = llvm::ConstantAggregateZero::get(MapType(Constant->getType()));
  } else if (auto *Global = llvm::dyn_cast<llvm::GlobalVariable>(Constant)) {
    auto MappedGlobal = MapGlobal(Global);
    if (!MappedGlobal)
      return MappedGlobal.takeError();
    Mapped = *MappedGlobal;
  } else if (auto *Sequence = llvm::dyn_cast<llvm::ConstantDataSequential>(Constant)) {
    llvm::SmallVector<llvm::Constant *, 16> Elements;
    for (unsigned i = 0; i < Sequence->getNumElements(); i++) {
      auto Element = MapConstant(Sequence->getElementAsConstant(i));
      if (!Element)
        return Element.takeError();
      Elements.push_back(*Element);
    }
    if (Sequence->getType()->isVectorTy())
      Mapped = llvm::ConstantVector::get(Elements);
    else
      Mapped = llvm::ConstantArray::get(llvm::cast<llvm::ArrayType>(MapType(Sequence->getType())), Elements);
  } else if (auto *Vector = llvm::dyn_cast<llvm::ConstantVector>(Constant)) {
    llvm::SmallVector<llvm::Constant *, 16> Elements;
    for (auto &Operand : Vector->operands()) {
      auto Element = MapConstant(llvm::cast<llvm::Constant>(Operand));
      if (!Element)
        return Element.takeError();
      Elements.push_back(*Element);
    }
    Mapped = llvm::ConstantVector::get(Elements);
  } else if (auto *Array = llvm::dyn_cast<llvm::ConstantArray>(Constant)) {
    llvm::SmallVector<llvm::Constant *, 16> Elements;
    for (auto &Operand : Array->operands()) {
      auto Element = MapConstant(llvm::cast<llvm::Constant>(Operand));
      if (!Element)
        return Element.takeError();
      Elements.push_back(*Element);
    }
    Mapped = llvm::ConstantArray::get(llvm::cast<llvm::ArrayType>(MapType(Array->getType())), Elements);
  } else if (auto *Structure = llvm::dyn_cast<llvm::ConstantStruct>(Constant)) {
    llvm::SmallVector<llvm::Constant *, 16> Elements;
    for (auto &Operand : Structure->operands()) {
      auto Element = MapConstant(llvm::cast<llvm::Constant>(Operand));
      if (!Element)
        return Element.takeError();
      Elements.push_back(*Element);
    }
    Mapped = llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(MapType(Structure->getType())), Elements);
  } else if (auto *Expr = llvm::dyn_cast<llvm::ConstantExpr>(Constant)) {
    auto MappedExpr = MapConstantExpr(Expr);
    if (!MappedExpr)
      return MappedExpr.takeError();
    Mapped = *MappedExpr;
  } else {
    return unsupported("dxil: unsupported Constant");
  }

  constant_map_[Constant] = Mapped;
  return Mapped;
}

llvm::Expected<llvm::GlobalVariable *>
Converter::MapGlobal(llvm::GlobalVariable *Global) {
  auto Found = global_map_.find(Global);
  if (Found != global_map_.end())
    return Found->second;

  auto is_readonly_global = [](const llvm::GlobalVariable *GV) {
    llvm::SmallVector<const llvm::Value *, 16> worklist;
    llvm::SmallPtrSet<const llvm::Value *, 16> visited;
    worklist.push_back(GV);
    while (!worklist.empty()) {
      const llvm::Value *V = worklist.pop_back_val();
      if (!visited.insert(V).second)
        continue;
      for (const llvm::Use &U : V->uses()) {
        const llvm::User *Usr = U.getUser();
        if (llvm::isa<llvm::LoadInst>(Usr)) {
          continue;
        } else if (llvm::isa<llvm::GetElementPtrInst>(Usr) || llvm::isa<llvm::BitCastInst>(Usr) ||
                   llvm::isa<llvm::AddrSpaceCastInst>(Usr) || llvm::isa<llvm::ConstantExpr>(Usr) ||
                   llvm::isa<llvm::PHINode>(Usr) || llvm::isa<llvm::SelectInst>(Usr)) {
          worklist.push_back(Usr);
        } else if (const auto *CI = llvm::dyn_cast<llvm::CallInst>(Usr)) {
          if (CI->onlyReadsMemory() || CI->isLifetimeStartOrEnd())
            continue;
          if (const auto *Callee = CI->getCalledFunction()) {
            if (Callee->getName().startswith("llvm.memcpy.") && U.getOperandNo() == 1)
              continue;
          }
          return false;
        } else {
          return false;
        }
      }
    }
    return true;
  };

  auto *Type = MapType(Global->getValueType());
  llvm::GlobalVariable *Mapped = nullptr;
  if (Global->getAddressSpace() == 3) {
    if (Global->hasInitializer() && !isa<llvm::UndefValue>(Global->getInitializer()))
      return unsupported("dxil: unsupported tgsm initializer");
    Mapped = new llvm::GlobalVariable(
        *air.getModule(), Type, false, llvm::GlobalValue::InternalLinkage, llvm::UndefValue::get(Type),
        Global->getName(), nullptr, Global->getThreadLocalMode(), 3
    );
  } else if (Global->hasInitializer() && (Global->isConstant() || (Global->getAddressSpace() == 0 && is_readonly_global(Global)))) {
    auto initializer = MapConstant(Global->getInitializer());
    if (!initializer)
      return initializer.takeError();
    Mapped = new llvm::GlobalVariable(
        *air.getModule(), Type, true, llvm::GlobalValue::InternalLinkage, *initializer, Global->getName(), nullptr,
        Global->getThreadLocalMode(), 2
    );
  } else {
    return unsupported(
        "dxil: unsupported Global variable " + Global->getName().str() +
        " (as=" + std::to_string(Global->getAddressSpace()) +
        ", const=" + std::to_string(Global->isConstant()) +
        ", init=" + std::to_string(Global->hasInitializer()) +
        ", linkage=" + std::to_string(static_cast<unsigned>(Global->getLinkage())) + ")"
    );
  }
  Mapped->setAlignment(Global->getAlign());
  Mapped->setUnnamedAddr(Global->getUnnamedAddr());
  global_map_[Global] = Mapped;
  return Mapped;
}

/* A static (non-const) HLSL global that the shader writes: per-invocation private memory.
 * Metal has no writable program-scope variables, so it becomes an alloca in the entry
 * block, initialized there from a constant copy of the DXIL initializer. */
bool
Converter::IsPrivateGlobal(const llvm::GlobalVariable *Global) {
  if (Global->getAddressSpace() != 0 || Global->isConstant())
    return false;
  auto *G = const_cast<llvm::GlobalVariable *>(Global);
  auto Found = global_map_.find(G);
  if (Found != global_map_.end())
    return false; // already mapped as a read-only constant
  // Read-only ones with an initializer stay constants (MapGlobal handles them).
  if (Global->hasInitializer() && !llvm::isa<llvm::UndefValue>(Global->getInitializer())) {
    llvm::SmallVector<const llvm::Value *, 16> worklist{Global};
    llvm::SmallPtrSet<const llvm::Value *, 16> visited;
    while (!worklist.empty()) {
      const llvm::Value *V = worklist.pop_back_val();
      if (!visited.insert(V).second)
        continue;
      for (const llvm::Use &U : V->uses()) {
        const llvm::User *Usr = U.getUser();
        if (llvm::isa<llvm::LoadInst>(Usr))
          continue;
        if (llvm::isa<llvm::GetElementPtrInst>(Usr) || llvm::isa<llvm::BitCastInst>(Usr) ||
            llvm::isa<llvm::AddrSpaceCastInst>(Usr) || llvm::isa<llvm::ConstantExpr>(Usr) ||
            llvm::isa<llvm::PHINode>(Usr) || llvm::isa<llvm::SelectInst>(Usr)) {
          worklist.push_back(Usr);
          continue;
        }
        if (const auto *CI = llvm::dyn_cast<llvm::CallInst>(Usr)) {
          if (CI->onlyReadsMemory() || CI->isLifetimeStartOrEnd())
            continue;
          if (const auto *Callee = CI->getCalledFunction())
            if (Callee->getName().startswith("llvm.memcpy.") && U.getOperandNo() == 1)
              continue;
        }
        return true; // written somewhere
      }
    }
    return false;
  }
  return true;
}

bool
Converter::ReferencesPrivateGlobal(const llvm::Constant *Constant) {
  if (auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(Constant))
    return IsPrivateGlobal(GV);
  if (auto *Expr = llvm::dyn_cast<llvm::ConstantExpr>(Constant)) {
    for (auto &Op : Expr->operands())
      if (ReferencesPrivateGlobal(llvm::cast<llvm::Constant>(Op)))
        return true;
  }
  return false;
}

/* dxc marks every float op `fast`, which includes nnan/ninf. D3D drivers do not exploit
 * those, but the Metal compiler does: NaN/Inf guards in game shaders (isnan, max(x, 0),
 * comparisons) are folded away and NaNs reach blur/bloom passes as black blocks. Keep the
 * other fast-math flags, like the DXBC path (UseFastMath) does. */
static void
CopyFastMathFlagsKeepNaNInf(llvm::Instruction *To, const llvm::Instruction *From) {
  auto FMF = From->getFastMathFlags();
  FMF.setNoNaNs(false);
  FMF.setNoInfs(false);
  To->setFastMathFlags(FMF);
}

static void
SetEntryInsertPoint(llvm::IRBuilder<> &B, llvm::Function *Fn, bool AtTop) {
  auto &EntryBB = Fn->getEntryBlock();
  if (AtTop)
    B.SetInsertPoint(&EntryBB, EntryBB.getFirstInsertionPt());
  else if (auto *Term = EntryBB.getTerminator())
    B.SetInsertPoint(Term);
  else
    B.SetInsertPoint(&EntryBB);
}

llvm::Expected<llvm::Value *>
Converter::GetPrivateGlobal(llvm::GlobalVariable *Global) {
  auto Found = private_global_map_.find(Global);
  if (Found != private_global_map_.end())
    return Found->second;

  auto *Type = MapType(Global->getValueType());
  llvm::IRBuilder<> Top(air.getContext());
  SetEntryInsertPoint(Top, ctx.function, true);
  auto *Alloca = Top.CreateAlloca(Type, nullptr, Global->getName());
  if (auto Align = Global->getAlign())
    Alloca->setAlignment(*Align);

  if (Global->hasInitializer() && !llvm::isa<llvm::UndefValue>(Global->getInitializer())) {
    auto Init = MapConstant(Global->getInitializer());
    if (!Init)
      return Init.takeError();
    llvm::IRBuilder<> End(air.getContext());
  SetEntryInsertPoint(End, ctx.function, false);
    End.CreateStore(*Init, Alloca);
  }

  llvm::Value *Result = Alloca;
  auto *WantTy = MapType(Global->getType());
  if (Result->getType() != WantTy) {
    llvm::IRBuilder<> Top2(air.getContext());
  SetEntryInsertPoint(Top2, ctx.function, false);
    Result = Top2.CreatePointerBitCastOrAddrSpaceCast(Alloca, WantTy);
  }
  private_global_map_[Global] = Result;
  return Result;
}

llvm::Expected<llvm::Value *>
Converter::MapConstantExprValue(llvm::ConstantExpr *Expr) {
  auto Found = value_map_.find(Expr);
  if (Found != value_map_.end())
    return Found->second;
  llvm::IRBuilder<> B(air.getContext());
  SetEntryInsertPoint(B, ctx.function, false);
  llvm::Value *Result = nullptr;
  switch (Expr->getOpcode()) {
  case llvm::Instruction::GetElementPtr: {
    auto Ptr = Get(Expr->getOperand(0));
    if (!Ptr)
      return Ptr.takeError();
    llvm::SmallVector<llvm::Value *, 8> Indices;
    for (unsigned i = 1; i < Expr->getNumOperands(); i++) {
      auto Index = Get(Expr->getOperand(i));
      if (!Index)
        return Index.takeError();
      Indices.push_back(*Index);
    }
    auto *TySrc = MapType(Expr->getOperand(0)->getType()->getNonOpaquePointerElementType());
    Result = B.CreateGEP(TySrc, *Ptr, Indices);
    break;
  }
  case llvm::Instruction::BitCast:
  case llvm::Instruction::AddrSpaceCast:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr: {
    auto Op = Get(Expr->getOperand(0));
    if (!Op)
      return Op.takeError();
    auto *DstTy = MapType(Expr->getType());
    if ((*Op)->getType() == DstTy)
      Result = *Op;
    else if ((*Op)->getType()->isPointerTy() && DstTy->isPointerTy())
      Result = B.CreatePointerBitCastOrAddrSpaceCast(*Op, DstTy);
    else
      Result = B.CreateCast(llvm::Instruction::CastOps(Expr->getOpcode()), *Op, DstTy);
    break;
  }
  default:
    return unsupported(
        std::string("dxil: unsupported constant expression on a private global: ") +
        Instruction::getOpcodeName(Expr->getOpcode())
    );
  }
  value_map_[Expr] = Result;
  return Result;
}

llvm::Expected<llvm::Value *>
Converter::Get(llvm::Value *Value) {
  auto Found = value_map_.find(Value);
  if (Found != value_map_.end())
    return Found->second;
  if (auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(Value)) {
    if (IsPrivateGlobal(GV))
      return GetPrivateGlobal(GV);
  }
  if (auto *Expr = llvm::dyn_cast<llvm::ConstantExpr>(Value)) {
    if (ReferencesPrivateGlobal(Expr))
      return MapConstantExprValue(Expr);
  }
  if (auto *Constant = llvm::dyn_cast<llvm::Constant>(Value)) {
    auto Mapped = MapConstant(Constant);
    if (!Mapped)
      return Mapped.takeError();
    return *Mapped;
  }
  std::string buf;
  llvm::raw_string_ostream os(buf);
  os << "dxil: reference to untranslated Value: ";
  Value->print(os);
  return unsupported(os.str());
}

llvm::Error
Converter::TranslateTerminator(llvm::Instruction *Inst, llvm::BasicBlock *ReturnBB) {
  if (auto *Return = dyn_cast<ReturnInst>(Inst)) {
    if (Return->getNumOperands())
      return unsupported("dxil: non-void return");
    ir.CreateBr(ReturnBB);
  } else if (auto *Branch = dyn_cast<BranchInst>(Inst)) {
    if (Branch->isConditional()) {
      auto Cond = Get(Branch->getCondition());
      if (!Cond)
        return Cond.takeError();
      ir.CreateCondBr(*Cond, block_map_[Branch->getSuccessor(0)], block_map_[Branch->getSuccessor(1)]);
    } else {
      ir.CreateBr(block_map_[Branch->getSuccessor(0)]);
    }
  } else if (llvm::isa<llvm::UnreachableInst>(Inst)) {
    /* in ray tracing shaders IgnoreHit / AcceptHitAndEndSearch end the shader and DXC follows them with
       unreachable; keeping it would let the optimizer drop the whole branch, call included */
    if (ctx.resource.rt_state)
      ir.CreateBr(ReturnBB);
    else
      ir.CreateUnreachable();
  } else if (auto *Switch = dyn_cast<SwitchInst>(Inst)) {
    auto Cond = Get(Switch->getCondition());
    if (!Cond)
      return Cond.takeError();
    auto *NewSwitch = ir.CreateSwitch(*Cond, block_map_[Switch->getDefaultDest()], Switch->getNumCases());
    for (auto &Case : Switch->cases()) {
      auto CaseValue = MapConstant(Case.getCaseValue());
      if (!CaseValue)
        return CaseValue.takeError();
      NewSwitch->addCase(llvm::cast<llvm::ConstantInt>(*CaseValue), block_map_[Case.getCaseSuccessor()]);
    }
  } else {
    return unsupported("dxil: unsupported terminator");
  }
  return llvm::Error::success();
}

llvm::Expected<llvm::Value *>
Converter::TranslateInstruction(llvm::Instruction *Inst) {
  auto operand = [&](unsigned index) { return Get(Inst->getOperand(index)); };

  switch (Inst->getOpcode()) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::Mul:
  case llvm::Instruction::UDiv:
  case llvm::Instruction::SDiv:
  case llvm::Instruction::URem:
  case llvm::Instruction::SRem:
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
  case llvm::Instruction::FAdd:
  case llvm::Instruction::FSub:
  case llvm::Instruction::FMul:
  case llvm::Instruction::FDiv:
  case llvm::Instruction::FRem: {
    auto LHS = operand(0);
    if (!LHS)
      return LHS.takeError();
    auto RHS = operand(1);
    if (!RHS)
      return RHS.takeError();
    if (Inst->getType()->isDoubleTy() && Inst->getOpcode() != llvm::Instruction::FRem) {
      auto *Narrow = llvm::BinaryOperator::Create(
          (llvm::Instruction::BinaryOps)Inst->getOpcode(), F64ToF32(*LHS), F64ToF32(*RHS)
      );
      CopyFastMathFlagsKeepNaNInf(Narrow, Inst);
      ir.Insert(Narrow);
      return F32ToF64(Narrow);
    }
    auto *BinOp = llvm::BinaryOperator::Create((llvm::Instruction::BinaryOps)Inst->getOpcode(), *LHS, *RHS);
    if (llvm::isa<llvm::FPMathOperator>(BinOp))
      CopyFastMathFlagsKeepNaNInf(BinOp, Inst);
    ir.Insert(BinOp);
    return BinOp;
  }
  case llvm::Instruction::FNeg: {
    auto Value = operand(0);
    if (!Value)
      return Value.takeError();
    if (Inst->getType()->isDoubleTy()) {
      auto *Bits = ir.CreateBitCast(*Value, ir.getInt64Ty());
      return ir.CreateBitCast(ir.CreateXor(Bits, ir.getInt64(0x8000000000000000ull)), ir.getDoubleTy());
    }
    auto *UnOp = llvm::UnaryOperator::Create((llvm::Instruction::UnaryOps)Inst->getOpcode(), *Value);
    if (llvm::isa<llvm::FPMathOperator>(UnOp))
      CopyFastMathFlagsKeepNaNInf(UnOp, Inst);
    ir.Insert(UnOp);
    return UnOp;
  }
  case llvm::Instruction::ICmp:
  case llvm::Instruction::FCmp: {
    auto LHS = operand(0);
    if (!LHS)
      return LHS.takeError();
    auto RHS = operand(1);
    if (!RHS)
      return RHS.takeError();
    if (Inst->getOpcode() == llvm::Instruction::FCmp && Inst->getOperand(0)->getType()->isDoubleTy()) {
      LHS = F64ToF32(*LHS);
      RHS = F64ToF32(*RHS);
    }
    auto *Cmp = llvm::CmpInst::Create(
        (llvm::Instruction::OtherOps)Inst->getOpcode(), llvm::cast<llvm::CmpInst>(Inst)->getPredicate(), *LHS, *RHS
    );
    if (llvm::isa<llvm::FPMathOperator>(Cmp))
      CopyFastMathFlagsKeepNaNInf(Cmp, Inst);
    ir.Insert(Cmp);
    return Cmp;
  }
  case llvm::Instruction::Select: {
    auto Cond = operand(0);
    if (!Cond)
      return Cond.takeError();
    if (isHandleType(Inst->getType())) {
      if (isa<UndefValue>(Inst->getOperand(1))) {
        auto FalseH = ResolveHandleOperand(Inst->getOperand(2));
        if (!FalseH)
          return FalseH.takeError();
        handles_[Inst] = *FalseH;
        return (llvm::Value *)nullptr;
      }
      if (isa<UndefValue>(Inst->getOperand(2))) {
        auto TrueH = ResolveHandleOperand(Inst->getOperand(1));
        if (!TrueH)
          return TrueH.takeError();
        handles_[Inst] = *TrueH;
        return (llvm::Value *)nullptr;
      }
      auto TrueH = ResolveHandleOperand(Inst->getOperand(1));
      if (!TrueH)
        return TrueH.takeError();
      auto FalseH = ResolveHandleOperand(Inst->getOperand(2));
      if (!FalseH)
        return FalseH.takeError();
      if (TrueH->resource_class != FalseH->resource_class || TrueH->range_id != FalseH->range_id ||
          TrueH->is_heap_handle != FalseH->is_heap_handle) {
        return unsupported("dxil: select between different resource handles");
      }
      handles_[Inst] = HandleInfo{
          TrueH->resource_class, TrueH->range_id, ir.CreateSelect(*Cond, TrueH->index, FalseH->index),
          TrueH->is_heap_handle
      };
      return (llvm::Value *)nullptr;
    }
    auto True = operand(1);
    if (!True)
      return True.takeError();
    auto False = operand(2);
    if (!False)
      return False.takeError();
    return ir.CreateSelect(*Cond, *True, *False);
  }
  case llvm::Instruction::Trunc:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::FPTrunc:
  case llvm::Instruction::FPExt:
  case llvm::Instruction::FPToUI:
  case llvm::Instruction::FPToSI:
  case llvm::Instruction::UIToFP:
  case llvm::Instruction::SIToFP:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
  case llvm::Instruction::AddrSpaceCast: {
    auto Value = operand(0);
    if (!Value)
      return Value.takeError();
    {
      // 64-bit float conversions go through the 32-bit emulation (see F64ToF32).
      auto Op = (llvm::Instruction::CastOps)Inst->getOpcode();
      auto *SrcTy = Inst->getOperand(0)->getType();
      auto *DstTy = Inst->getType();
      auto *DstMapped = MapType(DstTy);
      auto Insert = [&](llvm::Instruction::CastOps O, llvm::Value *V, llvm::Type *T) -> llvm::Value * {
        if (V->getType() == T)
          return V;
        auto *C = llvm::CastInst::Create(O, V, T);
        ir.Insert(C);
        return C;
      };
      if (SrcTy->isDoubleTy() && (Op == llvm::Instruction::FPTrunc || Op == llvm::Instruction::FPToUI ||
                                  Op == llvm::Instruction::FPToSI)) {
        auto *Narrow = F64ToF32(*Value);
        if (Op == llvm::Instruction::FPTrunc)
          return Insert(llvm::Instruction::FPTrunc, Narrow, DstMapped);
        return Insert(Op, Narrow, DstMapped);
      }
      if (DstTy->isDoubleTy() && (Op == llvm::Instruction::FPExt || Op == llvm::Instruction::UIToFP ||
                                  Op == llvm::Instruction::SIToFP)) {
        llvm::Value *AsFloat = *Value;
        if (Op == llvm::Instruction::FPExt) {
          if (!AsFloat->getType()->isFloatTy())
            AsFloat = Insert(llvm::Instruction::FPExt, AsFloat, ir.getFloatTy());
        } else {
          AsFloat = Insert(Op, AsFloat, ir.getFloatTy());
        }
        return F32ToF64(AsFloat);
      }
    }
    auto *Cast =
        llvm::CastInst::Create((llvm::Instruction::CastOps)Inst->getOpcode(), *Value, MapType(Inst->getType()));
    ir.Insert(Cast);
    return Cast;
  }
  case llvm::Instruction::GetElementPtr: {
    if (IsLibraryResourcePointer(Inst))
      return (llvm::Value *)nullptr;
    auto *OldGEP = llvm::cast<llvm::GetElementPtrInst>(Inst);
    auto Ptr = operand(0);
    if (!Ptr)
      return Ptr.takeError();
    llvm::SmallVector<llvm::Value *, 8> Indices;
    for (unsigned i = 1; i < Inst->getNumOperands(); i++) {
      auto Index = operand(i);
      if (!Index)
        return Index.takeError();
      Indices.push_back(*Index);
    }
    auto *GEP = llvm::GetElementPtrInst::Create(MapType(OldGEP->getSourceElementType()), *Ptr, Indices);
    GEP->setIsInBounds(OldGEP->isInBounds());
    ir.Insert(GEP);
    return GEP;
  }
  case llvm::Instruction::Load: {
    auto *OldLoad = llvm::cast<llvm::LoadInst>(Inst);
    /* DXIL libraries load resources from their global symbols for dx.op.createHandleForLib, which resolves the
       binding from the symbol itself: the loaded value is never used otherwise */
    if (IsLibraryResourcePointer(OldLoad->getPointerOperand()))
      return (llvm::Value *)nullptr;
    auto Ptr = operand(0);
    if (!Ptr)
      return Ptr.takeError();
    auto *Load = new llvm::LoadInst(MapType(Inst->getType()), *Ptr, "", OldLoad->isVolatile(), OldLoad->getAlign());
    if (OldLoad->isAtomic())
      Load->setOrdering(OldLoad->getOrdering());
    ir.Insert(Load);
    return Load;
  }
  case llvm::Instruction::Store: {
    auto *OldStore = llvm::cast<llvm::StoreInst>(Inst);
    auto Value = operand(0);
    if (!Value)
      return Value.takeError();
    auto Ptr = operand(1);
    if (!Ptr)
      return Ptr.takeError();
    auto *Store = new llvm::StoreInst(*Value, *Ptr, OldStore->isVolatile(), OldStore->getAlign());
    if (OldStore->isAtomic())
      Store->setOrdering(OldStore->getOrdering());
    ir.Insert(Store);
    return (llvm::Value *)nullptr;
  }
  case llvm::Instruction::Alloca: {
    auto *OldAlloca = llvm::cast<llvm::AllocaInst>(Inst);
    llvm::Value *Size = nullptr;
    if (OldAlloca->isArrayAllocation()) {
      auto MappedSize = operand(0);
      if (!MappedSize)
        return MappedSize.takeError();
      Size = *MappedSize;
    }
    auto *Alloca = new llvm::AllocaInst(
        MapType(OldAlloca->getAllocatedType()), OldAlloca->getAddressSpace(), Size, OldAlloca->getAlign()
    );
    ir.Insert(Alloca);
    return Alloca;
  }
  case llvm::Instruction::ExtractElement: {
    auto Vectpr = operand(0);
    if (!Vectpr)
      return Vectpr.takeError();
    auto Index = operand(1);
    if (!Index)
      return Index.takeError();
    auto *ExtractElement = llvm::ExtractElementInst::Create(*Vectpr, *Index);
    ir.Insert(ExtractElement);
    return ExtractElement;
  }
  case llvm::Instruction::InsertElement: {
    auto Vector = operand(0);
    if (!Vector)
      return Vector.takeError();
    auto Element = operand(1);
    if (!Element)
      return Element.takeError();
    auto Index = operand(2);
    if (!Index)
      return Index.takeError();
    auto *InsertElement = llvm::InsertElementInst::Create(*Vector, *Element, *Index);
    ir.Insert(InsertElement);
    return InsertElement;
  }
  case llvm::Instruction::ShuffleVector: {
    auto First = operand(0);
    if (!First)
      return First.takeError();
    auto Second = operand(1);
    if (!Second)
      return Second.takeError();
    auto Mask = operand(2);
    if (!Mask)
      return Mask.takeError();
    return ir.CreateShuffleVector(*First, *Second, *Mask);
  }
  case llvm::Instruction::ExtractValue: {
    auto *OldExtract = llvm::cast<llvm::ExtractValueInst>(Inst);
    auto Aggregate = operand(0);
    if (!Aggregate)
      return Aggregate.takeError();
    auto *ExtractValue = llvm::ExtractValueInst::Create(*Aggregate, OldExtract->getIndices());
    ir.Insert(ExtractValue);
    return ExtractValue;
  }
  case llvm::Instruction::InsertValue: {
    auto *OldInsert = llvm::cast<llvm::InsertValueInst>(Inst);
    auto Aggregate = operand(0);
    if (!Aggregate)
      return Aggregate.takeError();
    auto Value = operand(1);
    if (!Value)
      return Value.takeError();
    auto *InsertValue = llvm::InsertValueInst::Create(*Aggregate, *Value, OldInsert->getIndices());
    ir.Insert(InsertValue);
    return InsertValue;
  }
  case llvm::Instruction::Freeze: {
    auto Value = operand(0);
    if (!Value)
      return Value.takeError();
    return ir.CreateFreeze(*Value);
  }
  case llvm::Instruction::Call:
    return TranslateCall(*llvm::cast<llvm::CallInst>(Inst));
  case llvm::Instruction::AtomicRMW: {
    auto *OldAtomic = llvm::cast<llvm::AtomicRMWInst>(Inst);
    auto Ptr = operand(0);
    if (!Ptr)
      return Ptr.takeError();
    auto Value = operand(1);
    if (!Value)
      return Value.takeError();
    return ir.CreateAtomicRMW(
        OldAtomic->getOperation(), *Ptr, *Value, OldAtomic->getAlign(), OldAtomic->getOrdering(),
        OldAtomic->getSyncScopeID()
    );
  }
  case llvm::Instruction::AtomicCmpXchg: {
    // groupshared InterlockedCompareExchange: { old value, success }.
    auto *OldCmpXchg = llvm::cast<llvm::AtomicCmpXchgInst>(Inst);
    auto Ptr = operand(0);
    if (!Ptr)
      return Ptr.takeError();
    auto Compare = operand(1);
    if (!Compare)
      return Compare.takeError();
    auto New = operand(2);
    if (!New)
      return New.takeError();
    auto *CmpXchg = ir.CreateAtomicCmpXchg(
        *Ptr, *Compare, *New, OldCmpXchg->getAlign(), OldCmpXchg->getSuccessOrdering(),
        OldCmpXchg->getFailureOrdering(), OldCmpXchg->getSyncScopeID()
    );
    CmpXchg->setWeak(OldCmpXchg->isWeak());
    CmpXchg->setVolatile(OldCmpXchg->isVolatile());
    return CmpXchg;
  }
  default:
    return unsupported(std::string("dxil: unsupported instruction: ") + Inst->getOpcodeName());
  }
}

llvm::Expected<HandleInfo>
Converter::ResolveHandleOperand(llvm::Value *Operand) {
  auto Found = handles_.find(Operand);
  if (Found == handles_.end())
    return unsupported("dxil: unresolvable resource handle");
  return Found->second;
}

llvm::Optional<dxmt::dxbc::TextureDescirptor>
Converter::GetTextureDescriptor(const HandleInfo &Handle) {
  return Handle.resource_class == ResourceClass::SRV ? ctx.binding.GetSRVTexture(air, Handle.range_id, Handle.index)
                                                     : ctx.binding.GetUAVTexture(air, Handle.range_id, Handle.index);
}

/* A range is typed depth when any access to it compares (SampleCmp, GatherCmp). In a bindless range that also holds
   colour textures (Forza's CommonLightScenarioTextures2D: a shadow map compared at one index, a BC7 colour map sampled
   at another) the other accesses must not go through the depth type, whose sample returns only one channel: they
   read the texture as a colour texture of the same shape, which Metal allows for depth formats too. */
void
Converter::UseColorTexture(dxmt::dxbc::TextureDescirptor &Descriptor) {
  auto color = [](llvm::air::Texture::ResourceKind Kind) {
    using T = llvm::air::Texture;
    switch (Kind) {
    case T::depth2d: return T::texture2d;
    case T::depth2d_array: return T::texture2d_array;
    case T::depthcube: return T::texturecube;
    case T::depthcube_array: return T::texturecube_array;
    case T::depth_2d_ms: return T::texture2d_ms;
    case T::depth_2d_ms_array: return T::texture2d_ms_array;
    default: return Kind;
    }
  };
  auto Kind = color(Descriptor.ResourceKind);
  if (Kind == Descriptor.ResourceKind)
    return;
  Descriptor.ResourceKind = Kind;
  Descriptor.ResourceKindLogical = color(Descriptor.ResourceKindLogical);
  Descriptor.SampleType = llvm::air::Texture::sample_float;
  Descriptor.ResourceHandle = ir.CreatePointerCast(Descriptor.ResourceHandle, air.getTextureHandleType(Kind));
}

llvm::Optional<dxmt::dxbc::BufferDescriptor>
Converter::GetBufferDescriptor(const HandleInfo &Handle) {
  return Handle.resource_class == ResourceClass::SRV ? ctx.binding.GetSRVBuffer(air, Handle.range_id, Handle.index)
                                                     : ctx.binding.GetUAVBuffer(air, Handle.range_id, Handle.index);
}

llvm::Expected<dxmt::dxbc::SamplerDescriptor>
Converter::GetSamplerDescriptor(const HandleInfo &Handle) {
  auto descriptor = ctx.binding.GetSampler(air, Handle.range_id, Handle.index);
  if (!descriptor)
    return unsupported("dxil: no sampler descriptor for resource");
  return *descriptor;
}

bool
Converter::SupportsMemoryCoherency() const {
  return ctx.metal_version >= SM50_SHADER_METAL_320;
}

bool
Converter::SupportsNonExecutionBarrier() const {
  return ctx.metal_version >= SM50_SHADER_METAL_320;
}

llvm::air::Texture
Converter::MakeTexture(const dxmt::dxbc::TextureDescirptor &Descriptor) {
  return llvm::air::Texture{
      .kind = Descriptor.ResourceKind,
      .sample_type = Descriptor.SampleType,
      .memory_access = Descriptor.MemoryAccess,
  };
}

Value *
Converter::BitcastIfNeeded(Value *Value, Type *Type) {
  if (Value->getType() == Type)
    return Value;
  /* 16-bit DXIL values written through 32-bit Metal lanes (textureStore.f16, bufferStore.i16) */
  auto *Ty = Value->getType();
  if (Ty->isHalfTy() && Type->isFloatTy())
    return ir.CreateFPExt(Value, Type);
  if (Ty->isIntegerTy() && Type->isIntegerTy())
    return ir.CreateZExtOrTrunc(Value, Type);
  if (Ty->isHalfTy() && Type->isIntegerTy(32))
    return ir.CreateZExt(ir.CreateBitCast(Value, ir.getInt16Ty()), Type);
  return ir.CreateBitCast(Value, Type);
}

Value *
Converter::BuildResRet(const CallInst &Call, Value *VecOrScalar, Value *Residency) {
  auto *TyStruct = cast<StructType>(MapType(Call.getType()));
  Type *Element = TyStruct->getElementType(0);
  /* Metal reads return 32-bit lanes; 16-bit DXIL results (textureLoad.f16, bufferLoad.i16, ...) need narrowing. */
  auto Coerce = [&](Value *V) -> Value * {
    auto *Ty = V->getType();
    if (Ty == Element)
      return V;
    if (Ty->isFloatTy() && Element->isHalfTy())
      return ir.CreateFPTrunc(V, Element);
    if (Ty->isIntegerTy() && Element->isIntegerTy())
      return ir.CreateZExtOrTrunc(V, Element);
    if (Ty->isIntegerTy(32) && Element->isHalfTy())
      return ir.CreateBitCast(ir.CreateTrunc(V, ir.getInt16Ty()), Element);
    if (Ty->getPrimitiveSizeInBits() == Element->getPrimitiveSizeInBits())
      return ir.CreateBitCast(V, Element);
    return V;
  };
  Value *Result = PoisonValue::get(TyStruct);
  if (auto *Vector = dyn_cast<FixedVectorType>(VecOrScalar->getType())) {
    for (unsigned i = 0; i < 4 && i < Vector->getNumElements(); i++)
      Result = ir.CreateInsertValue(Result, Coerce(ir.CreateExtractElement(VecOrScalar, (uint64_t)i)), i);
  } else {
    Result = ir.CreateInsertValue(Result, Coerce(VecOrScalar), 0);
    for (unsigned i = 1; i < 4; i++)
      Result = ir.CreateInsertValue(Result, Constant::getNullValue(Element), i);
  }
  Value *Status = Residency ? ir.CreateZExt(Residency, ir.getInt32Ty()) : ir.getInt32(0);
  Result = ir.CreateInsertValue(Result, Status, 4);
  return Result;
}

Value *
Converter::MakeVec(ArrayRef<Value *> Components) {
  Type *element = Components.front()->getType();
  Value *vec = PoisonValue::get(FixedVectorType::get(element, Components.size()));
  for (unsigned i = 0; i < Components.size(); i++)
    vec = ir.CreateInsertElement(vec, Components[i], (uint64_t)i);
  return vec;
}

Value *
Converter::AddOffsetIfNeeded(Value *Coord, int32_t Offset) {
  if (Offset == 0)
    return Coord;
  return ir.CreateAdd(Coord, ir.getInt32(Offset));
}

Type *
Converter::GetTextureSampleType(Texture::SampleType SampleType) {
  switch (SampleType) {
  case Texture::sample_float:
    return ir.getFloatTy();
  case Texture::sample_int:
  case Texture::sample_uint:
    return ir.getInt32Ty();
  case Texture::sample_half:
    return ir.getHalfTy();
  case Texture::sample_short:
  case Texture::sample_ushort:
    return ir.getInt16Ty();
  case Texture::sample_ulong:
    return ir.getInt64Ty();
  }
}

llvm::Value *
Converter::GetSamplePos(llvm::Value *SampleCount, llvm::Value *Index) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadNone)}}
  );

  std::string FnName = "dxmt.sample_pos.i32";
  auto Fn = air.getModule()->getOrInsertFunction(
      FnName, llvm::FunctionType::get(air.getFloatTy(2), {air.getIntTy(), air.getIntTy()}, false), Attrs
  );
  return ir.CreateCall(Fn, {SampleCount, Index});
}

llvm::Expected<std::tuple<Value *, Value *, Value *>>
Converter::BuildRwAddress(
    Texture::ResourceKind LogicalKind, Value *C0, Value *C1, Value *C2, Value *MipOrSampleIndex, int32_t Off0,
    int32_t Off1, int32_t Off2
) {
  Value *Position = nullptr;
  Value *ArraySlice = nullptr;
  Value *SampleIndex = nullptr;
  switch (LogicalKind) {
  case Texture::texture1d:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), ir.getInt32(0)});
    break;
  case Texture::texture1d_array:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), ir.getInt32(0)});
    ArraySlice = C1;
    break;
  case Texture::texture2d:
  case Texture::depth2d:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), AddOffsetIfNeeded(C1, Off1)});
    break;
  case Texture::texture2d_array:
  case Texture::depth2d_array:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), AddOffsetIfNeeded(C1, Off1)});
    ArraySlice = C2;
    break;
  case Texture::texture3d:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), AddOffsetIfNeeded(C1, Off1), AddOffsetIfNeeded(C2, Off2)});
    break;
  case Texture::texture2d_ms:
  case Texture::depth_2d_ms:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), AddOffsetIfNeeded(C1, Off1)});
    SampleIndex = MipOrSampleIndex;
    break;
  case Texture::texture2d_ms_array:
  case Texture::depth_2d_ms_array:
    Position = MakeVec({AddOffsetIfNeeded(C0, Off0), AddOffsetIfNeeded(C1, Off1)});
    ArraySlice = C2;
    SampleIndex = MipOrSampleIndex;
    break;
  case Texture::texture_buffer:
    Position = C0;
    break;
  default:
    return unsupported(
        "dxil: unsupported texture kind for indexing: " + std::to_string(static_cast<uint32_t>(LogicalKind))
    );
  }
  return std::make_tuple(Position, ArraySlice, SampleIndex);
}

llvm::Expected<llvm::Value *>
Converter::TranslateCall(llvm::CallInst &Call) {
  auto *Callee = Call.getCalledFunction();
  if (!Callee)
    return unsupported("dxil: indirect call");
  StringRef Name = Callee->getName();
  if (Name.startswith("dx.op."))
    return EmitDxilOp(Call);
  if (Name.startswith("llvm.lifetime.start") || Name.startswith("llvm.lifetime.end") ||
      Name.startswith("llvm.dbg.") || Name.startswith("llvm.invariant.") || Name == "llvm.assume")
    return (llvm::Value *)nullptr;
  if (Name.startswith("llvm.memcpy.")) {
    auto Dst = Get(Call.getArgOperand(0));
    if (!Dst)
      return Dst.takeError();
    auto Src = Get(Call.getArgOperand(1));
    if (!Src)
      return Src.takeError();
    auto Size = Get(Call.getArgOperand(2));
    if (!Size)
      return Size.takeError();
    if (Call.arg_size() == 5) {
      int32_t AlignVal = tryGetI32(Call.getArgOperand(3));
      bool IsVol = tryGetI32(Call.getArgOperand(4)) != 0;
      MaybeAlign A = AlignVal > 0 ? MaybeAlign(AlignVal) : MaybeAlign(1);
      return ir.CreateMemCpy(*Dst, A, *Src, A, *Size, IsVol);
    }
    bool IsVol = Call.arg_size() >= 4 ? (tryGetI32(Call.getArgOperand(3)) != 0) : false;
    return ir.CreateMemCpy(*Dst, MaybeAlign(), *Src, MaybeAlign(), *Size, IsVol);
  }
  if (Name.startswith("llvm.memset.")) {
    auto Dst = Get(Call.getArgOperand(0));
    if (!Dst)
      return Dst.takeError();
    auto Val = Get(Call.getArgOperand(1));
    if (!Val)
      return Val.takeError();
    auto Size = Get(Call.getArgOperand(2));
    if (!Size)
      return Size.takeError();
    if (Call.arg_size() == 5) {
      int32_t AlignVal = tryGetI32(Call.getArgOperand(3));
      bool IsVol = tryGetI32(Call.getArgOperand(4)) != 0;
      MaybeAlign A = AlignVal > 0 ? MaybeAlign(AlignVal) : MaybeAlign(1);
      return ir.CreateMemSet(*Dst, *Val, *Size, A, IsVol);
    }
    bool IsVol = Call.arg_size() >= 4 ? (tryGetI32(Call.getArgOperand(3)) != 0) : false;
    return ir.CreateMemSet(*Dst, *Val, *Size, MaybeAlign(), IsVol);
  }
  return unsupported("dxil: unsupported call to " + Name.str());
}

llvm::Expected<llvm::Value *>
Converter::EmitDxilOp(CallInst &Call) {
  auto Op = asU32(Call.getArgOperand(0));
  if (!Op)
    return unsupported("dxil: non-constant dxil op");

  switch (auto OpId = *Op) {
  case kOpCreateHandle:
    return EmitCreateHandle(Call);
  case kOpCreateHandleFromBinding:
    return EmitCreateHandleFromBinding(Call);
  case kOpCreateHandleFromHeap:
    return EmitCreateHandleFromHeap(Call);
  case kOpAnnotateHandle:
    return EmitAnnotateHandle(Call);
  case kOpCBufferLoadLegacy:
    return EmitCbufferLoadLegacy(Call);
  case kOpThreadId:
    return EmitThreadId(Call, ThreadBuiltin::kGlobalId);
  case kOpGroupId:
    return EmitThreadId(Call, ThreadBuiltin::kGroupId);
  case kOpThreadIdInGroup:
    return EmitThreadId(Call, ThreadBuiltin::kLocalId);
  case kOpFlattenedThreadIdInGroup:
    return EmitThreadId(Call, ThreadBuiltin::kLocalLinearId);
  case kOpBufferStore:
    return EmitBufferStore(Call);
  case kOpBufferLoad:
    return EmitBufferLoad(Call);
  case kOpTextureStore:
    return EmitTextureStore(Call);
  case kOpTextureLoad:
    return EmitTextureLoad(Call);
  case kOpBufferUpdateCounter:
    return EmitBufferUpdateCounter(Call);
  case kOpGetDimensions:
    return EmitGetDimensions(Call);
  case kOpRawBufferStore:
    return EmitRawBufferStore(Call);
  case kOpRawBufferLoad:
    return EmitRawBufferLoad(Call);
  case kOpLegacyF16ToF32:
    return EmitLegacyF16ToF32(Call);
  case kOpLegacyF32ToF16:
    return EmitLegacyF32ToF16(Call);
  case kOpCountbits:
  case kOpFirstbitLo:
  case kOpFirstbitHi:
  case kOpFirstbitSHi:
    return EmitUnaryBits(Call, OpId);
  case kOpBarrier:
    return EmitBarrier(Call);
  case kOpLoadInput:
    return EmitLoadInput(Call);
  case kOpStoreOutput:
    return EmitStoreOutput(Call);
  case kOpStoreVertexOutput: {
    if (!ctx.resource.ms_vertex_slot)
      return unsupported("dxil: storeVertexOutput outside of a mesh shader");
    auto Vertex = Get(Call.getArgOperand(5));
    if (!Vertex)
      return Vertex.takeError();
    // the vertex a thread writes is remembered; the outputs are copied to the mesh when the thread is done
    ir.CreateStore(*Vertex, ctx.resource.ms_vertex_slot);
    return EmitStoreOutput(Call);
  }
  case kOpSetMeshOutputCounts: {
    if (!ctx.resource.ms_scratch)
      return unsupported("dxil: setMeshOutputCounts outside of a mesh shader");
    auto Primitives = Get(Call.getArgOperand(2));
    if (!Primitives)
      return Primitives.takeError();
    // every thread passes the same value
    ir.CreateStore(*Primitives, ir.CreateGEP(ir.getInt32Ty(), ctx.resource.ms_scratch, {ir.getInt32(0)}));
    return (llvm::Value *)nullptr;
  }
  case kOpEmitIndices: {
    llvm::Value *Operands[4];
    for (unsigned i = 0; i < 4; i++) {
      auto V = Get(Call.getArgOperand(1 + i));
      if (!V)
        return V.takeError();
      Operands[i] = *V;
    }
    if (!ctx.resource.ms_scratch)
      return unsupported("dxil: emitIndices outside of a mesh shader");
    auto *Base = ir.CreateAdd(ir.CreateMul(Operands[0], ir.getInt32(3)), ir.getInt32(ctx.resource.ms_index_base));
    for (unsigned i = 0; i < 3; i++)
      ir.CreateStore(
          Operands[1 + i],
          ir.CreateGEP(ir.getInt32Ty(), ctx.resource.ms_scratch, {ir.CreateAdd(Base, ir.getInt32(i))})
      );
    return (llvm::Value *)nullptr;
  }
  case kOpSample:
  case kOpSampleLevel:
  case kOpSampleBias:
  case kOpSampleCmp:
  case kOpSampleCmpLevelZero:
  case kOpSampleGrad:
    return EmitSample(Call, OpId);
  case kOpTextureGather:
  case kOpTextureGatherCmp:
    return EmitGather(Call, OpId);
  case kOpBfrev:
  case kOpDerivCoarseX:
  case kOpDerivCoarseY:
  case kOpDerivFineX:
  case kOpDerivFineY:
  case kOpFAbs:
  case kOpSaturate:
  case kOpCos:
  case kOpSin:
  case kOpTan:
  case kOpAcos:
  case kOpAsin:
  case kOpAtan:
  case kOpHcos:
  case kOpHsin:
  case kOpHtan:
  case kOpExp:
  case kOpFrc:
  case kOpLog:
  case kOpSqrt:
  case kOpRsqrt:
  case kOpRound_ne:
  case kOpRound_ni:
  case kOpRound_pi:
  case kOpRound_z:
    return EmitUnary(Call, OpId);
  case kOpFMax:
  case kOpFMin:
  case kOpIMax:
  case kOpIMin:
  case kOpUMax:
  case kOpUMin:
    return EmitBinary(Call, OpId);
  case kOpFMad:
  case kOpFma:
  case kOpIMad:
  case kOpUMad:
  case kOpIbfe:
  case kOpUbfe:
    return EmitTertiary(Call, OpId);
  case kOpDot2:
    return EmitDotProduct(Call, 2);
  case kOpDot3:
    return EmitDotProduct(Call, 3);
  case kOpDot4:
    return EmitDotProduct(Call, 4);
  case kOpIsNaN:
  case kOpIsInf:
  case kOpIsFinite:
  case kOpIsNormal:
    return EmitIsSpecialFloat(Call, OpId);
  case kOpAtomicBinOp:
    return EmitAtomicRMW(Call);
  case kOpAtomicCmpXchg:
    return EmitAtomicCmpXchg(Call);
  case kOpDiscard:
    return EmitDiscard(Call);
  case kOpCalculateLOD:
    return EmitCalculateLOD(Call);
  case kOpTexture2DMSGetSamplePosition:
    return EmitGetTextureSamplePos(Call);
  case kOpWaveGetLaneIndex:
    return air.CreateGetBuiltinID("get_thread_index_in_simdgroup");
  case kOpWaveGetLaneCount:
    return air.CreateGetBuiltinID("get_simdgroup_size");
  case kOpQuadReadLaneAt:
    return EmitReadLaneAt(Call, true);
  case kOpWaveReadLaneAt:
    return EmitReadLaneAt(Call, false);
  case kOpQuadOp:
    return EmitQuadOp(Call);
  case kOpSampleIndex:
    return ctx.resource.sample_index_arg;
  case kOpCoverage:
    return ctx.pso_sample_mask != 0xffffffff ? ir.CreateAnd(ctx.resource.coverage_mask_arg, ctx.pso_sample_mask)
                                             : ctx.resource.coverage_mask_arg;
  case kOpRenderTargetGetSampleCount:
    return air.CreateGetNumSamples();
  case kOpRenderTargetGetSamplePosition: {
    auto Index = Get(Call.getOperand(1));
    if (!Index)
      return Index.takeError();
    auto Position = GetSamplePos(air.CreateGetNumSamples(), *Index);
    return ir.CreateInsertValue(
        ir.CreateInsertValue(
            llvm::PoisonValue::get(MapType(Call.getType())), ir.CreateExtractElement(Position, 0ull), {0ull}
        ),
        ir.CreateExtractElement(Position, 1ull), {1ull}
    );
  }
  case kOpEmitStream: {
    ctx.resource.call_emit();
    return nullptr;
  }
  case kOpEmitThenCutStream: {
    ctx.resource.call_emit();
    ctx.resource.call_cut();
    return nullptr;
  }
  case kOpCutStream: {
    ctx.resource.call_cut();
    return nullptr;
  }
  case kOpGSInstanceID:
    return ctx.resource.gs_instance_id;
  case kOpPrimitiveID:
    return ctx.resource.patch_id;
  case kOpUDiv:
  case kOpUMul:
  case kOpIMul:
  case kOpUAddc:
  case kOpUSubb:
    return EmitBinaryWithTwoOutputs(Call, OpId);
  case kOpBitcastF16toI16:
  case kOpBitcastF32toI32:
  case kOpBitcastI16toF16:
  case kOpBitcastI32toF32: {
    auto Operand = Get(Call.getOperand(1));
    if (!Operand)
      return Operand.takeError();
    return ir.CreateBitCast(*Operand, MapType(Call.getType()));
  }
  case kOpOutputControlPointID:
    return ctx.resource.thread_id_in_patch;
  case kOpDomainLocation: {
    auto Component = asU32(Call.getOperand(1));
    if (!Component)
      return unsupported("dxil: non-constant domainLocation component");
    return ir.CreateExtractElement(ctx.resource.domain, *Component);
  }
  case kOpStorePatchConstant:
    return EmitStorePatchConstant(Call);
  case kOpLoadOutputControlPoint:
    return EmitLoadOutputControlPoint(Call);
  case kOpLoadPatchConstant:
    return EmitLoadPatchConstant(Call);
  case kOpViewID:
    return Constant::getNullValue(MapType(Call.getType()));
  case kOpEvalCentroid:
  case kOpEvalSampleIndex:
  case kOpEvalSnapped:
    return EmitEval(Call, OpId);
  case kOpAttributeAtVertex:
    return EmitAttributeAtVertex(Call);
  case kOpMakeDouble: {
    // asdouble(lo, hi): only the bits (Metal has no 64-bit float arithmetic).
    auto Lo = Get(Call.getArgOperand(1));
    if (!Lo)
      return Lo.takeError();
    auto Hi = Get(Call.getArgOperand(2));
    if (!Hi)
      return Hi.takeError();
    auto *Pair = ir.CreateInsertElement(
        ir.CreateInsertElement(PoisonValue::get(FixedVectorType::get(ir.getInt32Ty(), 2)), *Lo, (uint64_t)0), *Hi,
        (uint64_t)1
    );
    return ir.CreateBitCast(Pair, MapType(Call.getType()));
  }
  case kOpSplitDouble: {
    auto Value = Get(Call.getArgOperand(1));
    if (!Value)
      return Value.takeError();
    auto *Pair = ir.CreateBitCast(*Value, FixedVectorType::get(ir.getInt32Ty(), 2));
    auto *StructTy = MapType(Call.getType());
    llvm::Value *Result = UndefValue::get(StructTy);
    Result = ir.CreateInsertValue(Result, ir.CreateExtractElement(Pair, (uint64_t)0), {0});
    Result = ir.CreateInsertValue(Result, ir.CreateExtractElement(Pair, (uint64_t)1), {1});
    return Result;
  }
  case kOpWaveAllTrue:
  case kOpWaveAnyTrue: {
    auto Expr = Get(Call.getOperand(1));
    if (!Expr)
      return Expr.takeError();
    return air.CreateSIMDAllAny(*Expr, OpId == kOpWaveAnyTrue);
  }
  case kOpWaveIsFirstLane:
    return air.CreateSIMDIsFirst();
  case kOpIsHelperLane:
    return air.CreateSIMDIsHelperThread();
  case kOpWaveActiveOp:
  case kOpWavePrefixOp: {
    auto Operand = Get(Call.getOperand(1));
    if (!Operand)
      return Operand.takeError();
    auto Op = asU32(Call.getOperand(2));
    if (!Op || *Op > 4)
      return unsupported("dxil: invalid waveActiveOp op");
    auto Sign = asU32(Call.getOperand(3));
    if (!Sign || *Sign > 1)
      return unsupported("dxil: invalid waveActiveOp sign");
    if (Operand.get()->getType()->getScalarType()->isIntegerTy(64))
      return EmitWaveArith64(*Operand, *Op, !*Sign, OpId == kOpWavePrefixOp);
    if (Operand.get()->getType()->isDoubleTy() && *Op <= 3) /* sum, product, min, max of 64-bit floats: in 32 bits */
      return F32ToF64(air.CreateSIMDOp(
          (AIRBuilder::SIMDOp)(AIRBuilder::simd_sum + *Op), F64ToF32(*Operand), false, OpId == kOpWavePrefixOp
      ));
    return air.CreateSIMDOp(
        (AIRBuilder::SIMDOp)(AIRBuilder::simd_sum + *Op), *Operand, !*Sign, OpId == kOpWavePrefixOp
    );
  }
  case kOpWaveAllBitCount:
  case kOpWavePrefixBitCount: {
    auto Expr = Get(Call.getOperand(1));
    if (!Expr)
      return Expr.takeError();
    return air.CreateSIMDOp(
        AIRBuilder::simd_sum, ir.CreateZExt(*Expr, ir.getInt32Ty()), false, OpId == kOpWavePrefixBitCount
    );
  }
  case kOpWaveActiveBit: {
    auto Operand = Get(Call.getOperand(1));
    if (!Operand)
      return Operand.takeError();
    auto Op = asU32(Call.getOperand(2));
    if (!Op || *Op > 2)
      return unsupported("dxil: invalid waveActiveBit op");
    /* bitwise ops work on each 32-bit half */
    return Join64(
        air.CreateSIMDOp((AIRBuilder::SIMDOp)(AIRBuilder::simd_and + *Op), Split64(*Operand), false),
        Operand.get()->getType()
    );
  }
  case kOpWaveActiveBallot: {
    auto Cond = Get(Call.getOperand(1));
    if (!Cond)
      return Cond.takeError();
    auto Result = ir.CreateBitCast(air.CreateSIMDBallot(*Cond), air.getIntTy(2));
    return ir.CreateInsertValue(
        ir.CreateInsertValue(
            llvm::ConstantAggregateZero::get(MapType(Call.getType())), ir.CreateExtractElement(Result, 0ull), {0ull}
        ),
        ir.CreateExtractElement(Result, 1ull), {1ull}
    );
  }
  case kOpWaveReadLaneFirst: {
    auto Operand = Get(Call.getOperand(1));
    if (!Operand)
      return Operand.takeError();
    return Join64(air.CreateSIMDBroadcastFirst(Split64(*Operand)), Operand.get()->getType());
  }
  case kOpWaveActiveAllEqual:
    return EmitWaveActiveAllEqual(Call);
  case kOpAllocateRayQuery:
  case kOpRayQuery_TraceRayInline:
  case kOpRayQuery_Proceed:
  case kOpRayQuery_Abort:
  case kOpRayQuery_CommitNonOpaqueTriangleHit:
  case kOpRayQuery_CommitProceduralPrimitiveHit:
  case kOpRayQuery_CommittedStatus:
  case kOpRayQuery_CandidateType:
  case kOpRayQuery_CandidateObjectToWorld3x4:
  case kOpRayQuery_CandidateWorldToObject3x4:
  case kOpRayQuery_CommittedObjectToWorld3x4:
  case kOpRayQuery_CommittedWorldToObject3x4:
  case kOpRayQuery_CandidateProceduralPrimitiveNonOpaque:
  case kOpRayQuery_CandidateTriangleFrontFace:
  case kOpRayQuery_CommittedTriangleFrontFace:
  case kOpRayQuery_CandidateTriangleBarycentrics:
  case kOpRayQuery_CommittedTriangleBarycentrics:
  case kOpRayQuery_RayFlags:
  case kOpRayQuery_WorldRayOrigin:
  case kOpRayQuery_WorldRayDirection:
  case kOpRayQuery_RayTMin:
  case kOpRayQuery_CandidateTriangleRayT:
  case kOpRayQuery_CommittedRayT:
  case kOpRayQuery_CandidateInstanceIndex:
  case kOpRayQuery_CandidateInstanceID:
  case kOpRayQuery_CandidateGeometryIndex:
  case kOpRayQuery_CandidatePrimitiveIndex:
  case kOpRayQuery_CandidateObjectRayOrigin:
  case kOpRayQuery_CandidateObjectRayDirection:
  case kOpRayQuery_CommittedInstanceIndex:
  case kOpRayQuery_CommittedInstanceID:
  case kOpRayQuery_CommittedGeometryIndex:
  case kOpRayQuery_CommittedPrimitiveIndex:
  case kOpRayQuery_CommittedObjectRayOrigin:
  case kOpRayQuery_CommittedObjectRayDirection:
  case kOpRayQuery_CandidateInstanceContributionToHitGroupIndex:
  case kOpRayQuery_CommittedInstanceContributionToHitGroupIndex:
    return EmitRayQuery(Call, OpId);
  case kOpCreateHandleForLib:
    return EmitCreateHandleForLib(Call);
  case kOpInstanceID:
  case kOpInstanceIndex:
  case kOpHitKind:
  case kOpRayFlags:
  case kOpDispatchRaysIndex:
  case kOpDispatchRaysDimensions:
  case kOpWorldRayOrigin:
  case kOpWorldRayDirection:
  case kOpObjectRayOrigin:
  case kOpObjectRayDirection:
  case kOpObjectToWorld:
  case kOpWorldToObject:
  case kOpRayTMin:
  case kOpRayTCurrent:
  case kOpIgnoreHit:
  case kOpAcceptHitAndEndSearch:
  case kOpTraceRay:
  case kOpReportHit:
  case kOpCallShader:
  case kOpPrimitiveIndex:
  case kOpGeometryIndex:
    return EmitRaytracingOp(Call, OpId);
  case kOpMsad:
    return EmitMSAD(Call);
  case kOpBfi:
    return EmitBitfieldInsert(Call);
  case kOpCBufferLoad:
    return EmitCbufferLoad(Call);
  default:
    break;
  }
  auto *callee = Call.getCalledFunction();
  return unsupported("dxil: unsupported operation " + callee->getName().str() + "(" + std::to_string(*Op) + ")");
}

llvm::Expected<llvm::Value *>
Converter::EmitCreateHandle(CallInst &Call) {
  auto Class = asU32(Call.getArgOperand(1));
  auto Range = asU32(Call.getArgOperand(2));
  if (!Class || !Range)
    return unsupported("dxil: non-constant createHandle arguments");
  auto Index = Get(Call.getArgOperand(3));
  if (!Index)
    return Index.takeError();
  handles_[&Call] = HandleInfo{(ResourceClass)*Class, *Range, *Index, false};
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitCreateHandleFromBinding(CallInst &Call) {
  auto Bind = parse_res_bind(Call.getArgOperand(1));
  if (!Bind)
    return unsupported("dxil: non-constant createHandleFromBinding arguments");
  auto Range = find_resource_range_id(entry, *Bind);
  if (!Range)
    return unsupported("dxil: unmapped createHandleFromBinding resource");
  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();
  handles_[&Call] = HandleInfo{Bind->resource_class, *Range, *Index, false};
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitCreateHandleFromHeap(CallInst &Call) {
  auto Index = Get(Call.getArgOperand(1));
  if (!Index)
    return Index.takeError();
  handles_[&Call] = HandleInfo{ResourceClass::SRV, 0, *Index, true};
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitAnnotateHandle(CallInst &Call) {
  auto Base = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Base)
    return Base.takeError();
  if (Base->is_heap_handle) {
    auto Found = entry.direct_heap_handles.find(&Call);
    if (Found == entry.direct_heap_handles.end())
      return unsupported("dxil: unmapped annotateHandle heap resource");
    handles_[&Call] = HandleInfo{Found->second.resource_class, Found->second.range_id, Base->index, true};
  } else {
    handles_[&Call] = *Base;
  }
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitCbufferLoadLegacy(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();
  auto Descriptor = ctx.binding.GetConstantBuffer(air, Handle->range_id, Handle->index);
  if (!Descriptor)
    return unsupported("dxil: no constant buffer descriptor for resource");
  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();

  auto *TyResult = MapType(Call.getType());
  auto *TyElement = TyResult->getStructElementType(0);
  auto *PackedType = FixedVectorType::get(TyElement, TyResult->getStructNumElements());
  auto *PackedPtr = ir.CreateBitCast(
      ir.CreateGEP(air.getIntTy(4), Descriptor->Pointer, {*Index}),
      PackedType->getPointerTo(Descriptor->Pointer->getType()->getPointerAddressSpace())
  );
  auto *PackedLoad = ir.CreateLoad(PackedType, PackedPtr);
  llvm::Value *Result = PoisonValue::get(TyResult);
  for (unsigned i = 0; i < PackedType->getNumElements(); i++)
    Result = ir.CreateInsertValue(Result, ir.CreateExtractElement(PackedLoad, (uint64_t)i), i);
  return Result;
}

llvm::Expected<llvm::Value *>
Converter::EmitThreadId(CallInst &Call, ThreadBuiltin Kind) {
  if (ctx.resource.ms_group_id) { // mesh shader: the ids are arguments of the function
    if (Kind == ThreadBuiltin::kLocalLinearId)
      return ctx.resource.ms_local_linear_id;
    auto component = asU32(Call.getArgOperand(1));
    if (!component || *component > 2)
      return unsupported("dxil: invalid thread id component");
    switch (Kind) {
    case ThreadBuiltin::kGroupId:
      return ir.CreateExtractElement(ctx.resource.ms_group_id, (uint64_t)*component);
    case ThreadBuiltin::kLocalId:
      return ir.CreateExtractElement(ctx.resource.ms_local_id, (uint64_t)*component);
    default:
      return unsupported("dxil: global thread id in a mesh shader");
    }
  }
  if (Kind == ThreadBuiltin::kLocalLinearId)
    return air.CreateGetLocalLinearID();
  auto component = asU32(Call.getArgOperand(1));
  if (!component || *component > 2)
    return unsupported("dxil: invalid thread id component");
  switch (Kind) {
  case ThreadBuiltin::kGlobalId:
    return air.CreateGetGlobalID(*component);
  case ThreadBuiltin::kGroupId:
    return air.CreateGetGroupID(*component);
  default:
    return air.CreateGetLocalID(*component);
  }
}

llvm::Value *
Converter::CreateGEPInt32WithBoundCheck(dxbc::BufferDescriptor &Buffer, llvm::Value *Index) {
  auto *Index64 = ir.CreateZExt(Index, ir.getInt64Ty());
  auto Addr = ir.CreateGEP(ir.getInt32Ty(), Buffer.Pointer, {Index64});
  if (!Buffer.Metadata) {
    auto *NonNull = ir.CreateICmpNE(ir.CreatePtrToInt(Buffer.Pointer, ir.getInt64Ty()), ir.getInt64(0));
    return ir.CreateSelect(NonNull, Addr, llvm::Constant::getNullValue(Addr->getType()));
  }
  auto ByteLength = ir.CreateTrunc(Buffer.Metadata, air.getIntTy());
  return ir.CreateSelect(
      ir.CreateICmpULT(Index, ir.CreateLShr(ByteLength, 2)), Addr, llvm::Constant::getNullValue(Addr->getType())
  );
}

static std::pair<Value *, Value *>
EmitTextureBufferReadWithSparseFallback(
    llvm::IRBuilder<> &ir, llvm::air::AIRBuilder &air, const dxmt::dxbc::TextureDescirptor &Texture,
    Value *Index, bool Coherent
) {
  auto *ElemCount = ir.CreateTrunc(ir.CreateLShr(Texture.Metadata, 32uLL), air.getIntTy());
  auto *OOB = ir.CreateICmpUGE(Index, ElemCount);
  auto *Address = ir.CreateAdd(Index, ir.CreateTrunc(Texture.Metadata, air.getIntTy()));
  llvm::air::Texture AirTex{
      .kind = Texture.ResourceKind,
      .sample_type = Texture.SampleType,
      .memory_access = Texture.MemoryAccess,
  };
  if (!Texture.FallbackPointer || !Texture.FallbackFormat) {
    return air.CreateRead(
        AirTex, Texture.ResourceHandle,
        ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Address->getType()), Address), nullptr, nullptr,
        air.getInt(0), Coherent
    );
  }

  auto &Ctx = air.getContext();
  auto *Fn = ir.GetInsertBlock()->getParent();
  auto *FastBB = llvm::BasicBlock::Create(Ctx, "texbuf.fast", Fn);
  auto *SparseChkBB = llvm::BasicBlock::Create(Ctx, "texbuf.sparse_chk", Fn);
  auto *SparseLdBB = llvm::BasicBlock::Create(Ctx, "texbuf.sparse_ld", Fn);
  auto *MergeBB = llvm::BasicBlock::Create(Ctx, "texbuf.merge", Fn);

  auto *IsSparse = ir.CreateICmpNE(Texture.FallbackFormat, ir.getInt64(0));
  ir.CreateCondBr(IsSparse, SparseChkBB, FastBB);

  ir.SetInsertPoint(FastBB);
  auto [FastVal, FastRes] = air.CreateRead(
      AirTex, Texture.ResourceHandle,
      ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Address->getType()), Address), nullptr, nullptr,
      air.getInt(0), Coherent
  );
  auto *FastEndBB = ir.GetInsertBlock();
  ir.CreateBr(MergeBB);

  ir.SetInsertPoint(SparseChkBB);
  ir.CreateCondBr(OOB, MergeBB, SparseLdBB);

  ir.SetInsertPoint(SparseLdBB);
  const char *HelperName = "dxmt_sparse_texel_load_f32";
  Type *RetElemTy = ir.getFloatTy();
  if (Texture.SampleType == llvm::air::Texture::sample_int ||
      Texture.SampleType == llvm::air::Texture::sample_short) {
    HelperName = "dxmt_sparse_texel_load_s32";
    RetElemTy = ir.getInt32Ty();
  } else if (Texture.SampleType == llvm::air::Texture::sample_uint ||
             Texture.SampleType == llvm::air::Texture::sample_ushort) {
    HelperName = "dxmt_sparse_texel_load_u32";
    RetElemTy = ir.getInt32Ty();
  }
  auto *HelperTy = llvm::FunctionType::get(
      FixedVectorType::get(RetElemTy, 4), {ir.getInt64Ty(), ir.getInt32Ty(), ir.getInt32Ty()}, false
  );
  auto HelperFn = air.getModule()->getOrInsertFunction(HelperName, HelperTy);
  Value *SparseVal = ir.CreateCall(
      HelperFn, {Texture.FallbackPointer, Address, ir.CreateTrunc(Texture.FallbackFormat, ir.getInt32Ty())}
  );
  if (SparseVal->getType() != FastVal->getType()) {
    auto *DstVec = cast<FixedVectorType>(FastVal->getType());
    if (RetElemTy->isFloatTy() && DstVec->getElementType()->isHalfTy())
      SparseVal = ir.CreateFPTrunc(SparseVal, FastVal->getType());
    else if (RetElemTy->isIntegerTy() && DstVec->getElementType()->isIntegerTy())
      SparseVal = ir.CreateTrunc(SparseVal, FastVal->getType());
  }
  auto *SparseLdEndBB = ir.GetInsertBlock();
  ir.CreateBr(MergeBB);

  ir.SetInsertPoint(MergeBB);
  auto *PhiVal = ir.CreatePHI(FastVal->getType(), 3);
  PhiVal->addIncoming(FastVal, FastEndBB);
  PhiVal->addIncoming(llvm::Constant::getNullValue(FastVal->getType()), SparseChkBB);
  PhiVal->addIncoming(SparseVal, SparseLdEndBB);
  Value *PhiRes = nullptr;
  if (FastRes) {
    auto *PhiR = ir.CreatePHI(FastRes->getType(), 3);
    PhiR->addIncoming(FastRes, FastEndBB);
    PhiR->addIncoming(ir.getFalse(), SparseChkBB);
    PhiR->addIncoming(ir.getTrue(), SparseLdEndBB);
    PhiRes = PhiR;
  }
  return {PhiVal, PhiRes};
}

llvm::Expected<llvm::Value *>
Converter::EmitBufferStore(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();

  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();
  auto Mask = asU32(Call.getArgOperand(8));
  if (!Mask)
    return unsupported("dxil: non-constant bufferStore mask");

  auto Texture = GetTextureDescriptor(*Handle);
  if (Texture) {
    auto *TyElement = GetTextureSampleType(Texture->SampleType);
    auto *VecType = FixedVectorType::get(TyElement, 4);
    Value *Value = Constant::getNullValue(VecType);
    for (unsigned i = 0; i < 4; i++) {
      if (!(*Mask & (1u << i)))
        continue;
      auto component = Get(Call.getArgOperand(4 + i));
      if (!component)
        return component.takeError();
      Value = ir.CreateInsertElement(Value, BitcastIfNeeded(*component, TyElement), (uint64_t)i);
    }
    auto *Address = *Index;
    auto *OOB = ir.CreateICmpUGE(Address, ir.CreateTrunc(ir.CreateLShr(Texture->Metadata, 32uLL), air.getIntTy()));
    Address = ir.CreateAdd(Address, ir.CreateTrunc(Texture->Metadata, air.getIntTy()));
    bool Coherent = Texture->GlobalCoherent && SupportsMemoryCoherency();
    if (!Texture->FallbackPointer || !Texture->FallbackFormat) {
      air.CreateWrite(
          MakeTexture(*Texture), Texture->ResourceHandle,
          ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Address->getType()), Address), nullptr, nullptr,
          air.getInt(0), Value, Coherent
      );
      return (llvm::Value *)nullptr;
    }
    auto &Ctx = air.getContext();
    auto *Fn = ir.GetInsertBlock()->getParent();
    auto *FastBB = llvm::BasicBlock::Create(Ctx, "texbuf_st.fast", Fn);
    auto *SparseChkBB = llvm::BasicBlock::Create(Ctx, "texbuf_st.sparse_chk", Fn);
    auto *SparseStBB = llvm::BasicBlock::Create(Ctx, "texbuf_st.sparse_st", Fn);
    auto *MergeBB = llvm::BasicBlock::Create(Ctx, "texbuf_st.merge", Fn);
    ir.CreateCondBr(ir.CreateICmpNE(Texture->FallbackFormat, ir.getInt64(0)), SparseChkBB, FastBB);

    ir.SetInsertPoint(FastBB);
    air.CreateWrite(
        MakeTexture(*Texture), Texture->ResourceHandle,
        ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Address->getType()), Address), nullptr, nullptr,
        air.getInt(0), Value, Coherent
    );
    ir.CreateBr(MergeBB);

    ir.SetInsertPoint(SparseChkBB);
    ir.CreateCondBr(OOB, MergeBB, SparseStBB);

    ir.SetInsertPoint(SparseStBB);
    const char *HelperName = "dxmt_sparse_texel_store_f32";
    Type *ArgElemTy = ir.getFloatTy();
    bool IsSigned = false;
    if (Texture->SampleType == Texture::sample_int || Texture->SampleType == Texture::sample_short) {
      HelperName = "dxmt_sparse_texel_store_s32";
      ArgElemTy = ir.getInt32Ty();
      IsSigned = true;
    } else if (Texture->SampleType == Texture::sample_uint || Texture->SampleType == Texture::sample_ushort) {
      HelperName = "dxmt_sparse_texel_store_u32";
      ArgElemTy = ir.getInt32Ty();
    }
    auto *ArgVecTy = FixedVectorType::get(ArgElemTy, 4);
    llvm::Value *StoreVal = Value;
    if (StoreVal->getType() != ArgVecTy) {
      if (TyElement->isHalfTy() && ArgElemTy->isFloatTy())
        StoreVal = ir.CreateFPExt(StoreVal, ArgVecTy);
      else if (TyElement->isIntegerTy() && ArgElemTy->isIntegerTy())
        StoreVal = IsSigned ? ir.CreateSExt(StoreVal, ArgVecTy) : ir.CreateZExt(StoreVal, ArgVecTy);
    }
    auto *HelperTy = llvm::FunctionType::get(
        ir.getVoidTy(), {ir.getInt64Ty(), ir.getInt32Ty(), ir.getInt32Ty(), ArgVecTy}, false
    );
    ir.CreateCall(
        air.getModule()->getOrInsertFunction(HelperName, HelperTy),
        {Texture->FallbackPointer, Address, ir.CreateTrunc(Texture->FallbackFormat, ir.getInt32Ty()), StoreVal}
    );
    ir.CreateBr(MergeBB);
    ir.SetInsertPoint(MergeBB);
    return (llvm::Value *)nullptr;
  }

  auto Buffer = GetBufferDescriptor(*Handle);
  if (!Buffer)
    return unsupported("dxil: no buffer descriptor for resource");

  Value *ByteOffset = *Index;
  if (Buffer->StructureStride != 0) {
    auto ElementOffset = Get(Call.getArgOperand(3));
    if (!ElementOffset)
      return ElementOffset.takeError();
    ByteOffset = ir.CreateMul(ByteOffset, ir.getInt32(Buffer->StructureStride));
    ByteOffset = ir.CreateAdd(ByteOffset, *ElementOffset);
  }
  auto Base = ir.CreateLShr(ByteOffset, ir.getInt32(2));
  bool Coherent = Buffer->GlobalCoherent && SupportsMemoryCoherency();

  for (unsigned i = 0; i < 4; i++) {
    if (!(*Mask & (1u << i)))
      continue;
    auto Component = Get(Call.getArgOperand(4 + i));
    if (!Component)
      return Component.takeError();
    Value *Word = BitcastIfNeeded(*Component, ir.getInt32Ty());
    auto *Ptr = CreateGEPInt32WithBoundCheck(*Buffer, ir.CreateAdd(Base, ir.getInt32(i)));
    if (Coherent)
      air.CreateDeviceCoherentStore(Word, Ptr);
    else
      ir.CreateStore(Word, Ptr);
  }
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitBufferLoad(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();

  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();

  auto Texture = GetTextureDescriptor(*Handle);
  if (Texture) {
    bool Coherent = Texture->GlobalCoherent && SupportsMemoryCoherency();
    auto [Value, Residency] = EmitTextureBufferReadWithSparseFallback(ir, air, *Texture, *Index, Coherent);
    return BuildResRet(Call, Value, Residency);
  }

  auto Buffer = GetBufferDescriptor(*Handle);
  if (!Buffer)
    return unsupported("dxil: no buffer descriptor for resource");

  Value *ByteOffset = *Index;
  if (Buffer->StructureStride != 0) {
    auto ElementOffset = Get(Call.getArgOperand(3));
    if (!ElementOffset)
      return ElementOffset.takeError();
    ByteOffset = ir.CreateMul(ByteOffset, ir.getInt32(Buffer->StructureStride));
    ByteOffset = ir.CreateAdd(ByteOffset, *ElementOffset);
  }
  auto Base = ir.CreateLShr(ByteOffset, ir.getInt32(2));
  bool Coherent = Buffer->GlobalCoherent && SupportsMemoryCoherency();

  Value *Words = Constant::getNullValue(FixedVectorType::get(ir.getInt32Ty(), 4));
  for (unsigned i = 0; i < 4; i++) {
    auto *Ptr = CreateGEPInt32WithBoundCheck(*Buffer, ir.CreateAdd(Base, ir.getInt32(i)));
    Value *Word = Coherent ? (Value *)air.CreateDeviceCoherentLoad(ir.getInt32Ty(), Ptr)
                           : (Value *)ir.CreateLoad(ir.getInt32Ty(), Ptr);
    Words = ir.CreateInsertElement(Words, Word, (uint64_t)i);
  }

  auto *TyStruct = cast<StructType>(MapType(Call.getType()));
  Type *TyElement = TyStruct->getElementType(0);
  if (TyElement->isFloatTy())
    Words = ir.CreateBitCast(Words, FixedVectorType::get(TyElement, 4));
  return BuildResRet(Call, Words, nullptr);
}

llvm::Expected<llvm::Value *>
Converter::EmitTextureStore(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();
  auto Descriptor = GetTextureDescriptor(*Handle);
  if (!Descriptor)
    return unsupported("dxil: no texture descriptor for resource");

  auto C0 = Get(Call.getArgOperand(2));
  if (!C0)
    return C0.takeError();
  auto C1 = Get(Call.getArgOperand(3));
  if (!C1)
    return C1.takeError();
  auto C2 = Get(Call.getArgOperand(4));
  if (!C2)
    return C2.takeError();

  auto Mask = asU32(Call.getArgOperand(9));
  if (!Mask)
    return unsupported("dxil: non-constant textureStore mask");

  auto Address = BuildRwAddress(Descriptor->ResourceKindLogical, *C0, *C1, *C2, nullptr, 0, 0, 0);
  if (!Address)
    return Address.takeError();

  auto [Position, Slice, Unused] = *Address;
  auto Texture = MakeTexture(*Descriptor);
  auto *TyElement = GetTextureSampleType(Texture.sample_type);
  auto *TyVec = FixedVectorType::get(TyElement, 4);
  Value *Value = Constant::getNullValue(TyVec);
  for (unsigned i = 0; i < 4; i++) {
    if (!(*Mask & (1u << i)))
      continue;
    auto Component = Get(Call.getArgOperand(5 + i));
    if (!Component)
      return Component.takeError();
    Value = ir.CreateInsertElement(Value, BitcastIfNeeded(*Component, TyElement), (uint64_t)i);
  }

  bool Coherent = Descriptor->GlobalCoherent && SupportsMemoryCoherency();
  air.CreateWrite(Texture, Descriptor->ResourceHandle, Position, Slice, nullptr, air.getInt(0), Value, Coherent);
  if (Texture.memory_access == llvm::air::Texture::acesss_readwrite &&
      Texture.kind != llvm::air::Texture::texture_buffer) {
    air.CreateTextureFence(Texture, Descriptor->ResourceHandle);
  }
  return (llvm::Value *)nullptr;
}


/* Non-comparing reads of a range typed depth (some access to it compares) go through the colour type: a bindless
   range may hold colour textures, which the depth type reads as one channel, and Metal reads depth textures through
   the colour type with the same values (forza-debug/biastest/depthread.m). */
template <typename F>
llvm::Expected<llvm::Value *>
Converter::EmitDepthOrColorRead(const llvm::Value *HandleOperand, F &&Emit) {
  (void)HandleOperand;
  force_color_ = true;
  auto V = Emit();
  force_color_ = false;
  return V;
}

llvm::Expected<llvm::Value *>
Converter::EmitSample(const CallInst &Call, uint32_t OpId) {
  if (OpId == kOpSampleCmp || OpId == kOpSampleCmpLevelZero || OpId == kOpSampleCmpLevel || OpId == kOpSampleCmpGrad ||
      OpId == kOpSampleCmpBias)
    return EmitSampleImpl(Call, OpId);
  return EmitDepthOrColorRead(Call.getArgOperand(1), [&] { return EmitSampleImpl(Call, OpId); });
}

llvm::Expected<llvm::Value *>
Converter::EmitGather(const CallInst &Call, uint32_t OpId) {
  if (OpId == kOpTextureGatherCmp)
    return EmitGatherImpl(Call, OpId);
  return EmitDepthOrColorRead(Call.getArgOperand(1), [&] { return EmitGatherImpl(Call, OpId); });
}

llvm::Expected<llvm::Value *>
Converter::EmitTextureLoad(CallInst &Call) {
  return EmitDepthOrColorRead(Call.getArgOperand(1), [&] { return EmitTextureLoadImpl(Call); });
}

llvm::Expected<llvm::Value *>
Converter::EmitTextureLoadImpl(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();
  auto Descriptor = GetTextureDescriptor(*Handle);
  if (!Descriptor)
    return unsupported("dxil: no texture descriptor for resource");
  if (force_color_)
    UseColorTexture(*Descriptor);

  auto MipOrSampleIndex = Get(Call.getArgOperand(2));
  if (!MipOrSampleIndex)
    return MipOrSampleIndex.takeError();
  auto C0 = Get(Call.getArgOperand(3));
  if (!C0)
    return C0.takeError();
  auto C1 = Get(Call.getArgOperand(4));
  if (!C1)
    return C1.takeError();
  auto C2 = Get(Call.getArgOperand(5));
  if (!C2)
    return C2.takeError();

  int32_t O0 = tryGetI32(Call.getArgOperand(6));
  int32_t O1 = tryGetI32(Call.getArgOperand(7));
  int32_t O2 = tryGetI32(Call.getArgOperand(8));

  auto Address = BuildRwAddress(Descriptor->ResourceKindLogical, *C0, *C1, *C2, *MipOrSampleIndex, O0, O1, O2);
  if (!Address)
    return Address.takeError();

  auto [Position, Slice, SampleIndex] = *Address;
  auto Texture = MakeTexture(*Descriptor);
  Value *Level = (SampleIndex || Handle->resource_class == ResourceClass::UAV ||
                  llvm::isa<llvm::UndefValue>(*MipOrSampleIndex))
                     ? air.getInt(0)
                     : *MipOrSampleIndex;
  bool Coherent = Descriptor->GlobalCoherent && SupportsMemoryCoherency();
  auto [Value, Residency] =
      air.CreateRead(Texture, Descriptor->ResourceHandle, Position, Slice, SampleIndex, Level, Coherent);
  return BuildResRet(Call, Value, Residency);
}

llvm::Expected<llvm::Value *>
Converter::EmitBufferUpdateCounter(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();
  auto Descriptor = ctx.binding.GetUAVCounter(air, Handle->range_id, Handle->index);
  if (!Descriptor)
    return unsupported("dxil: no counter descriptor for resource");
  if (auto Increment = llvm::dyn_cast<llvm::ConstantInt>(Call.getArgOperand(2))) {
    auto Amount = Increment->getSExtValue();
    auto *OldValue = air.CreateAtomicRMW(AtomicRMWInst::Add, Descriptor->Pointer, ir.getInt32(Amount));
    if (!OldValue)
      return unsupported("dxil: buffer counter update failed");
    if (Amount < 0)
      return ir.CreateAdd(OldValue, ir.getInt32(Amount));
    return OldValue;
  }
  return unsupported("dxil: non-constant buffer counter increment");
}

llvm::Expected<llvm::Value *>
Converter::EmitGetDimensions(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();

  auto Level = Get(Call.getArgOperand(2));
  if (!Level)
    return Level.takeError();

  Value *C1 = llvm::UndefValue::get(ir.getInt32Ty());
  Value *C2 = llvm::UndefValue::get(ir.getInt32Ty());
  Value *C3 = llvm::UndefValue::get(ir.getInt32Ty());
  Value *C4 = llvm::UndefValue::get(ir.getInt32Ty());

  if (auto Descriptor = GetTextureDescriptor(*Handle)) {
    auto Texture = MakeTexture(*Descriptor);
    switch (Descriptor->ResourceKindLogical) {
    case Texture::texture_buffer:
      C1 = ir.CreateTrunc(ir.CreateLShr(Descriptor->Metadata, 32uLL), air.getIntTy());
      break;
    case Texture::texture1d:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texture1d_array:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::array_length, nullptr);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texture2d:
    case Texture::depth2d:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, *Level);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texture2d_array:
    case Texture::depth2d_array:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, *Level);
      C3 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::array_length, nullptr);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texture3d:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, *Level);
      C3 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::depth, *Level);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texturecube:
    case Texture::depthcube:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, *Level);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texturecube_array:
    case Texture::depthcube_array:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, *Level);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, *Level);
      C3 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::array_length, nullptr);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_mip_levels, nullptr);
      break;
    case Texture::texture2d_ms:
    case Texture::depth_2d_ms:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, nullptr);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, nullptr);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_samples, nullptr);
      break;
    case Texture::texture2d_ms_array:
    case Texture::depth_2d_ms_array:
      C1 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::width, nullptr);
      C2 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::height, nullptr);
      C3 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::array_length, nullptr);
      C4 = air.CreateTextureQuery(Texture, Descriptor->ResourceHandle, Texture::num_samples, nullptr);
      break;
    }
  } else if (auto Buffer = GetBufferDescriptor(*Handle)) {
    C1 = ir.CreateTrunc(Buffer->Metadata, air.getIntTy());
    if (Buffer->StructureStride) {
      C1 = ir.CreateUDiv(C1, ir.getInt32(Buffer->StructureStride));
    }
  } else
    return unsupported("dxil: no buffer descriptor for resource");

  auto *TyStruct = cast<StructType>(MapType(Call.getType()));
  Value *Ret = llvm::PoisonValue::get(TyStruct);
  Ret = ir.CreateInsertValue(Ret, C1, {0u});
  Ret = ir.CreateInsertValue(Ret, C2, {1u});
  Ret = ir.CreateInsertValue(Ret, C3, {2u});
  Ret = ir.CreateInsertValue(Ret, C4, {3u});
  return Ret;
}

llvm::Expected<llvm::Value *>
Converter::EmitRawBufferStore(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();

  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();
  auto Mask = asU32(Call.getArgOperand(8));
  if (!Mask)
    return unsupported("dxil: non-constant rawBufferStore mask");

  auto Component0 = Get(Call.getArgOperand(4));
  if (!Component0)
    return Component0.takeError();

  auto Buffer = GetBufferDescriptor(*Handle);
  if (!Buffer)
    return unsupported("dxil: no buffer descriptor for resource");

  Value *ByteOffset64 = ir.CreateZExt(*Index, ir.getInt64Ty());
  if (Buffer->StructureStride != 0) {
    auto ElementOffset = Get(Call.getArgOperand(3));
    if (!ElementOffset)
      return ElementOffset.takeError();
    ByteOffset64 = ir.CreateMul(ByteOffset64, ir.getInt64(Buffer->StructureStride));
    ByteOffset64 = ir.CreateAdd(ByteOffset64, ir.CreateZExt(*ElementOffset, ir.getInt64Ty()));
  }
  bool Coherent = Buffer->GlobalCoherent && SupportsMemoryCoherency();
  auto BufferAddrSpace = Buffer->Pointer->getType()->getPointerAddressSpace();
  auto *TyElement = (*Component0)->getType();
  auto *BaseI8 = ir.CreatePointerCast(Buffer->Pointer, ir.getInt8PtrTy(BufferAddrSpace));
  auto *PtrTy = TyElement->getPointerTo(BufferAddrSpace);
  uint64_t ElemBytes = ctx.module.getDataLayout().getTypeAllocSize(TyElement);
  Value *ByteLen64 =
      Buffer->Metadata ? ir.CreateZExt(ir.CreateTrunc(Buffer->Metadata, air.getIntTy()), ir.getInt64Ty()) : nullptr;
  Value *PtrNonNull =
      Buffer->Metadata ? nullptr : ir.CreateICmpNE(ir.CreatePtrToInt(Buffer->Pointer, ir.getInt64Ty()), ir.getInt64(0));

  for (unsigned i = 0; i < 4; i++) {
    if (!(*Mask & (1u << i)))
      continue;
    auto Component = Get(Call.getArgOperand(4 + i));
    if (!Component)
      return Component.takeError();
    auto *LaneOff = ir.CreateAdd(ByteOffset64, ir.getInt64(i * ElemBytes));
    auto *Addr = ir.CreatePointerCast(ir.CreateGEP(ir.getInt8Ty(), BaseI8, {LaneOff}), PtrTy);
    auto *InBounds = ByteLen64 ? ir.CreateICmpULE(ir.CreateAdd(LaneOff, ir.getInt64(ElemBytes)), ByteLen64) : PtrNonNull;
    auto *Ptr = ir.CreateSelect(InBounds, Addr, llvm::Constant::getNullValue(PtrTy));
    if (Coherent)
      air.CreateDeviceCoherentStore(*Component, Ptr);
    else
      ir.CreateStore(*Component, Ptr);
  }
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitRawBufferLoad(CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();

  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();

  auto Buffer = GetBufferDescriptor(*Handle);
  if (!Buffer)
    return unsupported("dxil: no buffer descriptor for resource");
  auto Mask = asU32(Call.getArgOperand(4));
  if (!Mask)
    return unsupported("dxil: non-constant rawBufferLoad mask");

  Value *ByteOffset64 = ir.CreateZExt(*Index, ir.getInt64Ty());
  if (Buffer->StructureStride != 0) {
    auto ElementOffset = Get(Call.getArgOperand(3));
    if (!ElementOffset)
      return ElementOffset.takeError();
    ByteOffset64 = ir.CreateMul(ByteOffset64, ir.getInt64(Buffer->StructureStride));
    ByteOffset64 = ir.CreateAdd(ByteOffset64, ir.CreateZExt(*ElementOffset, ir.getInt64Ty()));
  }
  bool Coherent = Buffer->GlobalCoherent && SupportsMemoryCoherency();
  auto *TyStruct = cast<StructType>(MapType(Call.getType()));
  Type *TyElement = TyStruct->getElementType(0);
  auto BufferAddrSpace = Buffer->Pointer->getType()->getPointerAddressSpace();
  auto *BaseI8 = ir.CreatePointerCast(Buffer->Pointer, ir.getInt8PtrTy(BufferAddrSpace));
  auto *PtrTy = TyElement->getPointerTo(BufferAddrSpace);
  uint64_t ElemBytes = ctx.module.getDataLayout().getTypeAllocSize(TyElement);
  Value *ByteLen64 =
      Buffer->Metadata ? ir.CreateZExt(ir.CreateTrunc(Buffer->Metadata, air.getIntTy()), ir.getInt64Ty()) : nullptr;
  Value *PtrNonNull =
      Buffer->Metadata ? nullptr : ir.CreateICmpNE(ir.CreatePtrToInt(Buffer->Pointer, ir.getInt64Ty()), ir.getInt64(0));

  Value *Vector = Constant::getNullValue(FixedVectorType::get(TyElement, 4));
  for (unsigned i = 0; i < 4; i++) {
    if (!(*Mask & (1u << i)))
      continue;
    auto *LaneOff = ir.CreateAdd(ByteOffset64, ir.getInt64(i * ElemBytes));
    auto *Addr = ir.CreatePointerCast(ir.CreateGEP(ir.getInt8Ty(), BaseI8, {LaneOff}), PtrTy);
    auto *InBounds = ByteLen64 ? ir.CreateICmpULE(ir.CreateAdd(LaneOff, ir.getInt64(ElemBytes)), ByteLen64) : PtrNonNull;
    auto *Ptr = ir.CreateSelect(InBounds, Addr, llvm::Constant::getNullValue(PtrTy));
    Value *Component =
        Coherent ? (Value *)air.CreateDeviceCoherentLoad(TyElement, Ptr) : (Value *)ir.CreateLoad(TyElement, Ptr);
    Vector = ir.CreateInsertElement(Vector, Component, (uint64_t)i);
  }
  return BuildResRet(Call, Vector, nullptr);
}

llvm::Expected<llvm::Value *>
Converter::EmitLegacyF16ToF32(CallInst &Call) {
  auto HalfInI32 = Get(Call.getArgOperand(1));
  if (!HalfInI32)
    return HalfInI32.takeError();

  return air.CreateConvertToFloat(ir.CreateBitCast(ir.CreateTrunc(*HalfInI32, ir.getInt16Ty()), ir.getHalfTy()));
}

llvm::Expected<llvm::Value *>
Converter::EmitLegacyF32ToF16(CallInst &Call) {
  auto Float = Get(Call.getArgOperand(1));
  if (!Float)
    return Float.takeError();

  return ir.CreateZExt(ir.CreateBitCast(air.CreateConvertToHalf(*Float), ir.getInt16Ty()), ir.getInt32Ty());
}

llvm::Expected<llvm::Value *>
Converter::EmitUnaryBits(const CallInst &Call, uint32_t OpId) {
  auto Bits = Get(Call.getArgOperand(1));
  if (!Bits)
    return Bits.takeError();

  auto NormalizeOverflow = [this](llvm::Value *Value) {
    llvm::Value *Max = llvm::ConstantInt::getAllOnesValue(Value->getType());
    auto BitWidth = Max->getType()->getIntegerBitWidth();
    return ir.CreateSExtOrTrunc(
        ir.CreateSelect(ir.CreateIsNull(ir.CreateAnd(Value, ~(BitWidth - 1))), Value, Max), ir.getInt32Ty()
    );
  };

  switch (OpId) {
  case kOpCountbits:
    return ir.CreateSExtOrTrunc(air.CreateIntUnOp(AIRBuilder::popcount, *Bits), ir.getInt32Ty());
  case kOpFirstbitLo:
    return NormalizeOverflow(air.CreateCountZero(*Bits, true));
  case kOpFirstbitHi:
    return NormalizeOverflow(air.CreateCountZero(*Bits, false));
  case kOpFirstbitSHi:
    return NormalizeOverflow(ir.CreateSelect(
        ir.CreateIsNotNeg(*Bits), air.CreateCountZero(*Bits, false),
        ir.CreateAdd(
            air.CreateCountZero(ir.CreateShl(ir.CreateNot(*Bits), 1ull), false),
            llvm::ConstantInt::get((*Bits)->getType(), 1)
        )
    ));
  default:
    return unsupported("dxil: unsupported unaryBits op " + std::to_string(OpId));
  }
}

/* D3D globallycoherent UAVs: writes are visible to every thread group once they are ordered before an atomic (or a
 * device barrier) the other group observes; D3D hardware makes these accesses bypass the non-coherent caches. On
 * Metal the accesses are device_coherent, and the ordering has to be explicit: device-scope fences on texture and
 * device memory around atomics on such resources and around group barriers of a shader that has them. Without them
 * a "last thread group" reduction (FidelityFX SPD: MipGeneration_Reflection) reads stale texels of the other groups. */
bool
Converter::ShaderHasGloballyCoherentUAV(const llvm::Module &M) {
  if (has_coherent_uav_ >= 0)
    return has_coherent_uav_ != 0;
  bool found = false;
  /* SM 6.6 handles: dx.op.annotateHandle(..., %dx.types.ResourceProperties { flags, ... }), bit 12 UAV, bit 14 coherent */
  for (const auto &F : M) {
    if (!F.getName().startswith("dx.op.annotateHandle"))
      continue;
    for (const auto *U : F.users()) {
      auto *CI = llvm::dyn_cast<llvm::CallInst>(U);
      if (!CI || CI->arg_size() < 3)
        continue;
      if (auto *Props = llvm::dyn_cast<llvm::ConstantStruct>(CI->getArgOperand(2))) {
        if (auto *Flags = llvm::dyn_cast<llvm::ConstantInt>(Props->getOperand(0)))
          found |= (Flags->getZExtValue() & 0x5000) == 0x5000;
      }
    }
  }
  /* resource metadata: !dx.resources = !{SRVs, UAVs, CBVs, samplers}, UAV field 7 is globallycoherent */
  if (!found) {
    if (auto *Res = M.getNamedMetadata("dx.resources")) {
      for (auto *Tuple : Res->operands()) {
        if (Tuple->getNumOperands() < 2)
          continue;
        auto *UAVs = llvm::dyn_cast_or_null<llvm::MDNode>(Tuple->getOperand(1).get());
        if (!UAVs)
          continue;
        for (auto &Op : UAVs->operands()) {
          auto *UAV = llvm::dyn_cast_or_null<llvm::MDNode>(Op.get());
          if (!UAV || UAV->getNumOperands() < 8)
            continue;
          if (auto *C = llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(UAV->getOperand(7)))
            found |= !C->isZero();
        }
      }
    }
  }
  has_coherent_uav_ = found ? 1 : 0;
  return found;
}

void
Converter::EmitCoherentAtomicFence() {
  if (SupportsNonExecutionBarrier())
    air.CreateAtomicFence((MemFlags)((uint32_t)MemFlags::Device | (uint32_t)MemFlags::Texture), ThreadScope::Device);
}

llvm::Expected<llvm::Value *>
Converter::EmitBarrier(CallInst &Call) {
  auto Mode = asU32(Call.getArgOperand(1));
  if (!Mode)
    return unsupported("dxil: non-constant barrier mode");
  uint32_t Flags = 0;
  if (*Mode & (2 | 4))
    Flags |= (uint32_t)MemFlags::Device | (uint32_t)MemFlags::Texture;
  if (*Mode & 8)
    Flags |= (uint32_t)MemFlags::Threadgroup;
  // UAVFenceGlobal = 2
  // UAVFenceThreadGroup = 4
  // TGSMFence = 8
  if ((*Mode & (2 | 4 | 8)) && SupportsNonExecutionBarrier())
    air.CreateAtomicFence((MemFlags)Flags, (*Mode & 2) ? ThreadScope::Device : ThreadScope::Threadgroup);
  // SyncThreadGroup = 1
  const bool CoherentSync = (*Mode & 1) && ShaderHasGloballyCoherentUAV(*Call.getModule());
  if (CoherentSync)
    EmitCoherentAtomicFence(); // release this thread's coherent writes before the group meets
  if ((*Mode & 1) || !(SupportsNonExecutionBarrier()))
    air.CreateBarrier((MemFlags)Flags);
  if (CoherentSync)
    EmitCoherentAtomicFence(); // acquire what another group published (seen by a thread of this group)
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitLoadInput(const CallInst &Call) {
  auto Element = asU32(Call.getArgOperand(1));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Component)
    return unsupported("dxil: non-constant loadInput index");
  auto Row = Get(Call.getArgOperand(2));
  if (!Row)
    return Row.takeError();
  if (*Element >= entry.inputs.size())
    return unsupported("dxil: loadInput element index out of range");
  const auto &signature = entry.inputs[*Element];
  if (signature.semantic_kind == SemanticKind::ShadingRate) {
    return Constant::getNullValue(MapType(Call.getType()));
  }
  if (signature.semantic_kind == SemanticKind::Barycentrics) {
    if (!ctx.resource.barycentric_arg)
      return unsupported("dxil: barycentric coordinates are not available");
    if (*Component > 2)
      return unsupported("dxil: barycentric component out of range");
    llvm::Value *Weight = ir.CreateExtractElement(ctx.resource.barycentric_arg, ir.getInt32(*Component));
    if (Call.getType()->isHalfTy())
      return ir.CreateFPTrunc(Weight, Call.getType());
    return Weight;
  }
  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: input signature element is not mapped");
  if (!ctx.resource.input.ptr_int4 || !ctx.resource.input.ptr_float4)
    return unsupported("dxil: input register file is not available");

  auto GSVertex = Get(Call.getArgOperand(4));
  if (!GSVertex)
    return GSVertex.takeError();

  switch (signature.semantic_kind) {
  case SemanticKind::Position:
  case SemanticKind::VertexID:
  case SemanticKind::InstanceID:
  case SemanticKind::Arbitrary:
  case SemanticKind::IsFrontFace:
  case SemanticKind::RenderTargetArrayIndex:
  case SemanticKind::ViewPortArrayIndex:
  case SemanticKind::ClipDistance:
  case SemanticKind::CullDistance:
  case SemanticKind::PrimitiveID:
    break;
  default:
    return unsupported("dxil: unsupported loadInput semantic " + std::to_string((uint32_t)signature.semantic_kind));
  }

  auto *Type = Call.getType();
  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: loadInput component out of range");

  SmallVector<Value *> RegIdxs;
  RegIdxs.push_back(ir.getInt32(0));
  if (!isa<UndefValue>(*GSVertex))
    RegIdxs.push_back(*GSVertex);
  RegIdxs.push_back(ir.CreateAdd(*Row, ir.getInt32(signature.start_row)));
  RegIdxs.push_back(ir.getInt32(Lane));

  if (Type->isIntegerTy()) {
    auto *Ptr = ir.CreateGEP(
        ctx.resource.input.ptr_int4->getType()->getNonOpaquePointerElementType(), ctx.resource.input.ptr_int4, RegIdxs
    );
    auto *Value = ir.CreateLoad(ir.getInt32Ty(), Ptr);
    if (Type->getIntegerBitWidth() < 32)
      return ir.CreateTrunc(Value, Type);
    if (Type->getIntegerBitWidth() == 32)
      return Value;
    return unsupported("dxil: unsupported loadInput integer width");
  }
  if (Type->isFloatTy()) {
    auto *Ptr = ir.CreateGEP(
        ctx.resource.input.ptr_float4->getType()->getNonOpaquePointerElementType(), ctx.resource.input.ptr_float4,
        RegIdxs
    );
    return ir.CreateLoad(ir.getFloatTy(), Ptr);
  }
  if (Type->isHalfTy()) {
    if (signature.semantic_kind == SemanticKind::Position) {
      auto *Ptr = ir.CreateGEP(
          ctx.resource.input.ptr_float4->getType()->getNonOpaquePointerElementType(), ctx.resource.input.ptr_float4,
          RegIdxs
      );
      return air.CreateConvertToHalf(ir.CreateLoad(ir.getFloatTy(), Ptr));
    }
    auto *Ptr = ir.CreateGEP(
        ctx.resource.input.ptr_int4->getType()->getNonOpaquePointerElementType(), ctx.resource.input.ptr_int4, RegIdxs
    );
    auto *Value = ir.CreateLoad(ir.getInt32Ty(), Ptr);
    return ir.CreateBitCast(ir.CreateTrunc(Value, ir.getInt16Ty()), ir.getHalfTy());
  }
  return unsupported("dxil: unsupported loadInput type");
}

llvm::Expected<llvm::Value *>
Converter::EmitStoreOutput(const CallInst &Call) {
  auto Element = asU32(Call.getArgOperand(1));
  auto Row = asU32(Call.getArgOperand(2));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Row || !Component)
    return unsupported("dxil: non-constant storeOutput index");
  if (*Element >= entry.outputs.size())
    return unsupported("dxil: storeOutput element index out of range");
  auto Value = Get(Call.getArgOperand(4));
  if (!Value)
    return Value.takeError();
  if (!*Value)
    return unsupported("dxil: missing storeOutput value");
  const auto &signature = entry.outputs[*Element];
  auto *Stored = *Value;

  /* debug: DXMT_PS_PROBE="<slots>:<iR>:<sR>:<iG>:<sG>:<iB>:<sB>" replaces the colour of the pixel shader whose DXIL
     function has <slots> numbered values (the %N of the disassembly) with %iR*sR, %iG*sG, %iB*sB, to read a shader's
     intermediate values from a dump of its target. Only values that dominate the store work. */
  if (signature.semantic_kind == SemanticKind::Target && *Component < 3) {
    static const std::string ProbeSpec = []() {
      const char *e = getenv("DXMT_PS_PROBE");
      return std::string(e ? e : "");
    }();
    if (!ProbeSpec.empty()) {
      unsigned Total = 0, Idx[3] = {0, 0, 0};
      float Scale[3] = {1, 1, 1};
      if (sscanf(ProbeSpec.c_str(), "%u:%u:%f:%u:%f:%u:%f", &Total, &Idx[0], &Scale[0], &Idx[1], &Scale[1], &Idx[2],
                 &Scale[2]) == 7) {
        auto *F = Call.getFunction();
        std::vector<const llvm::Value *> Slots;
        for (auto &Arg : F->args())
          Slots.push_back(&Arg);
        for (auto &BB : *F) {
          Slots.push_back(&BB);
          for (auto &I : BB)
            if (!I.getType()->isVoidTy())
              Slots.push_back(&I);
        }
        if (Slots.size() == Total) {
          auto Probe = Get(const_cast<llvm::Value *>(Slots[Idx[*Component]]));
          if (Probe && *Probe) {
            llvm::Value *V = *Probe;
            if (V->getType()->isIntegerTy(32))
              V = ir.CreateBitCast(V, ir.getFloatTy());
            if (V->getType()->isFloatTy())
              Stored = ir.CreateFMul(V, llvm::ConstantFP::get(ir.getFloatTy(), Scale[*Component]));
          }
        }
      }
    }
  }

  switch (signature.semantic_kind) {
  case SemanticKind::Position:
  case SemanticKind::Target:
  case SemanticKind::Arbitrary:
  case SemanticKind::RenderTargetArrayIndex:
  case SemanticKind::ViewPortArrayIndex:
  case SemanticKind::ClipDistance:
  case SemanticKind::CullDistance:
  case SemanticKind::PrimitiveID:
    break;
  case SemanticKind::Depth:
  case SemanticKind::DepthLessEqual:
  case SemanticKind::DepthGreaterEqual: {
    if (!ctx.resource.depth_output_reg)
      return unsupported("dxil: depth output is not available");
    if (!Stored->getType()->isFloatTy())
      return unsupported("dxil: unsupported depth output type");
    ir.CreateStore(Stored, ir.CreateConstInBoundsGEP1_32(ir.getFloatTy(), ctx.resource.depth_output_reg, 0));
    return (llvm::Value *)nullptr;
  }
  case SemanticKind::Coverage: {
    if (!ctx.resource.coverage_mask_reg)
      return unsupported("dxil: coverage output is not available");
    if (!Stored->getType()->isIntegerTy(32))
      return unsupported("dxil: unsupported coverage output type");
    ir.CreateStore(Stored, ir.CreateConstInBoundsGEP1_32(ir.getInt32Ty(), ctx.resource.coverage_mask_reg, 0));
    return (llvm::Value *)nullptr;
  }
  case SemanticKind::StencilRef: {
    if (!ctx.resource.stencil_ref_reg)
      return unsupported("dxil: stencil_ref output is not available");
    if (!Stored->getType()->isIntegerTy(32))
      return unsupported("dxil: unsupported stencil output type");
    ir.CreateStore(Stored, ir.CreateConstInBoundsGEP1_32(ir.getInt32Ty(), ctx.resource.stencil_ref_reg, 0));
    return (llvm::Value *)nullptr;
  }
  case SemanticKind::ShadingRate:
    return (llvm::Value *)nullptr;
  default:
    return unsupported("dxil: unsupported storeOutput semantic " + std::to_string((uint32_t)signature.semantic_kind));
  }

  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: output signature element is not mapped");
  if (!ctx.resource.output.ptr_int4 || !ctx.resource.output.ptr_float4)
    return unsupported("dxil: output register file is not available");
  uint32_t Reg = (uint32_t)signature.start_row + *Row;
  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: storeOutput component out of range");

  SmallVector<llvm::Value *> RegIdxs;
  RegIdxs.push_back(ir.getInt32(0));
  if (ctx.shader_type == microsoft::D3D11_SB_HULL_SHADER)
    RegIdxs.push_back(ctx.resource.thread_id_in_patch);
  RegIdxs.push_back(ir.getInt32(Reg));
  RegIdxs.push_back(ir.getInt32(Lane));

  if (Stored->getType()->isFloatTy()) {
    auto *Ptr = ir.CreateGEP(
        ctx.resource.output.ptr_float4->getType()->getNonOpaquePointerElementType(), ctx.resource.output.ptr_float4,
        RegIdxs
    );
    ir.CreateStore(Stored, Ptr);
    return (llvm::Value *)nullptr;
  }
  if (Stored->getType()->isHalfTy()) {
    if (signature.semantic_kind == SemanticKind::Position) {
      auto *Ptr = ir.CreateGEP(
          ctx.resource.output.ptr_float4->getType()->getNonOpaquePointerElementType(), ctx.resource.output.ptr_float4,
          RegIdxs
      );
      ir.CreateStore(air.CreateConvertToFloat(Stored), Ptr);
      return (llvm::Value *)nullptr;
    }
    Stored = ir.CreateZExt(ir.CreateBitCast(Stored, ir.getInt16Ty()), ir.getInt32Ty());
    auto *Ptr = ir.CreateGEP(
        ctx.resource.output.ptr_int4->getType()->getNonOpaquePointerElementType(), ctx.resource.output.ptr_int4, RegIdxs
    );
    ir.CreateStore(Stored, Ptr);
    return (llvm::Value *)nullptr;
  }
  if (Stored->getType()->isIntegerTy()) {
    if (Stored->getType()->getIntegerBitWidth() < 32)
      Stored = ir.CreateZExt(Stored, ir.getInt32Ty());
    else if (Stored->getType()->getIntegerBitWidth() > 32)
      return unsupported("dxil: unsupported storeOutput integer width");
    auto *Ptr = ir.CreateGEP(
        ctx.resource.output.ptr_int4->getType()->getNonOpaquePointerElementType(), ctx.resource.output.ptr_int4, RegIdxs
    );
    ir.CreateStore(Stored, Ptr);
    return (llvm::Value *)nullptr;
  }
  return unsupported("dxil: unsupported storeOutput type");
}

llvm::Expected<llvm::Value *>
Converter::EmitSampleImpl(const CallInst &Call, uint32_t OpId) {
  auto TextureHandle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!TextureHandle)
    return TextureHandle.takeError();
  auto TextureDescriptor = GetTextureDescriptor(*TextureHandle);
  if (!TextureDescriptor)
    return unsupported("dxil: no texture descriptor for resource");
  if (force_color_)
    UseColorTexture(*TextureDescriptor);
  auto SamplerHandle = ResolveHandleOperand(Call.getArgOperand(2));
  if (!SamplerHandle)
    return SamplerHandle.takeError();
  auto SamplerDescriptor = GetSamplerDescriptor(*SamplerHandle);
  if (!SamplerDescriptor)
    return SamplerDescriptor.takeError();
  auto Texture = MakeTexture(*TextureDescriptor);
  auto Sampler = SamplerDescriptor->SamplerHandle;
  auto SamplerBias =
      ir.CreateBitCast(ir.CreateTrunc(SamplerDescriptor->Metadata, air.getIntTy()), air.getFloatTy());
  auto ResourceMinLOD =
      ir.CreateBitCast(ir.CreateTrunc(TextureDescriptor->Metadata, air.getIntTy()), air.getFloatTy());

  auto C0 = Get(Call.getArgOperand(3));
  if (!C0)
    return C0.takeError();
  auto C1 = Get(Call.getArgOperand(4));
  if (!C1)
    return C1.takeError();
  auto C2 = Get(Call.getArgOperand(5));
  if (!C2)
    return C2.takeError();
  auto C3 = Get(Call.getArgOperand(6));
  if (!C3)
    return C3.takeError();

  const int32_t Offset[3] = {
      tryGetI32(Call.getArgOperand(7)), tryGetI32(Call.getArgOperand(8)), tryGetI32(Call.getArgOperand(9))
  };

  Value *Coord = nullptr;
  Value *Array = nullptr;

  auto ConvertArrayIndexFromFloat = [this, Metadata = TextureDescriptor->Metadata](Value *Val) {
    auto Rounded = air.CreateFPUnOp(AIRBuilder::rint, Val);
    auto Integer = air.CreateConvertToSigned(Rounded);
    auto Positive = air.CreateIntBinOp(AIRBuilder::max, Integer, ir.getInt32(0), true);
    /* the array length is the low 31 bits of the high word */
    auto ArrayLen = ir.CreateAnd(ir.CreateTrunc(ir.CreateLShr(Metadata, 32uLL), air.getIntTy()), ir.getInt32(0x7fffffff));
    auto MaxIdx = air.CreateIntBinOp(AIRBuilder::max, ir.CreateSub(ArrayLen, ir.getInt32(1)), ir.getInt32(0), true);
    return air.CreateIntBinOp(AIRBuilder::min, Positive, MaxIdx, true);
  };

  auto ApplyShaderClamp = [&](unsigned ArgIdx, Value *MinLOD) -> llvm::Expected<Value *> {
    if (ArgIdx < Call.arg_size() && !llvm::isa<llvm::UndefValue>(Call.getArgOperand(ArgIdx))) {
      auto ShaderClamp = Get(Call.getArgOperand(ArgIdx));
      if (!ShaderClamp)
        return ShaderClamp.takeError();
      return air.CreateFPBinOp(AIRBuilder::fmax, MinLOD, *ShaderClamp);
    }
    return MinLOD;
  };

  switch (TextureDescriptor->ResourceKindLogical) {
  case Texture::texture1d:
    Coord = MakeVec({*C0, air.getFloat(0)});
    break;
  case Texture::texture1d_array:
    Coord = MakeVec({*C0, air.getFloat(0)});
    Array = ConvertArrayIndexFromFloat(*C1);
    break;
  case Texture::texture2d:
  case Texture::depth2d:
    Coord = MakeVec({*C0, *C1});
    break;
  case Texture::texture2d_array:
  case Texture::depth2d_array:
    Coord = MakeVec({*C0, *C1});
    Array = ConvertArrayIndexFromFloat(*C2);
    break;
  case Texture::texture3d:
    Coord = MakeVec({*C0, *C1, *C2});
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = MakeVec({*C0, *C1, *C2});
    Sampler = SamplerDescriptor->CubeSamplerHandle;
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = MakeVec({*C0, *C1, *C2});
    Array = ConvertArrayIndexFromFloat(*C3);
    Sampler = SamplerDescriptor->CubeSamplerHandle;
    break;
  default:
    return unsupported(
        "dxil: unsupported texture kind for sampling: " +
        std::to_string(static_cast<uint32_t>(TextureDescriptor->ResourceKindLogical))
    );
  }

  const bool IsPixelShader = (ctx.shader_type == microsoft::D3D10_SB_PIXEL_SHADER);
  llvm::Value *Value = nullptr, *Residency = nullptr;
  if (OpId == kOpSampleLevel) {
    auto Level = Get(Call.getArgOperand(10));
    if (!Level)
      return Level.takeError();
    auto ClampedLOD = air.CreateFPBinOp(AIRBuilder::fmax, *Level, ResourceMinLOD);
    std::tie(Value, Residency) = air.CreateSample(
        Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, Offset, sample_level{ClampedLOD}
    );
  } else if (OpId == kOpSampleBias) {
    auto Bias = Get(Call.getArgOperand(10));
    if (!Bias)
      return Bias.takeError();
    auto MinLOD = ApplyShaderClamp(11, ResourceMinLOD);
    if (!MinLOD)
      return MinLOD.takeError();
    if (IsPixelShader) {
      auto TotalBias = ir.CreateFAdd(SamplerBias, *Bias);
      std::tie(Value, Residency) = air.CreateSample(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, Offset, sample_bias{TotalBias},
          sample_min_lod_clamp{*MinLOD}
      );
    } else {
      std::tie(Value, Residency) = air.CreateSample(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, Offset, sample_level{*MinLOD}
      );
    }
  } else if (OpId == kOpSampleCmpLevelZero) {
    auto Reference = Get(Call.getArgOperand(10));
    if (!Reference)
      return Reference.takeError();
    std::tie(Value, Residency) = air.CreateSampleCmp(
        Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, *Reference, Offset,
        sample_level{air.getFloat(0)}
    );
  } else if (OpId == kOpSampleCmp) {
    auto Reference = Get(Call.getArgOperand(10));
    if (!Reference)
      return Reference.takeError();
    auto MinLOD = ApplyShaderClamp(11, ResourceMinLOD);
    if (!MinLOD)
      return MinLOD.takeError();
    if (IsPixelShader) {
      std::tie(Value, Residency) = air.CreateSampleCmp(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, *Reference, Offset,
          sample_bias{SamplerBias}, sample_min_lod_clamp{*MinLOD}
      );
    } else {
      std::tie(Value, Residency) = air.CreateSampleCmp(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, *Reference, Offset,
          sample_level{air.getFloat(0)}
      );
    }
  } else if (OpId == kOpSampleGrad) {
    auto DDX0 = Get(Call.getArgOperand(10));
    if (!DDX0)
      return DDX0.takeError();
    auto DDX1 = Get(Call.getArgOperand(11));
    if (!DDX1)
      return DDX1.takeError();
    auto DDX2 = Get(Call.getArgOperand(12));
    if (!DDX2)
      return DDX2.takeError();
    auto DDY0 = Get(Call.getArgOperand(13));
    if (!DDY0)
      return DDY0.takeError();
    auto DDY1 = Get(Call.getArgOperand(14));
    if (!DDY1)
      return DDY1.takeError();
    auto DDY2 = Get(Call.getArgOperand(15));
    if (!DDY2)
      return DDY2.takeError();
    auto MinLOD = ApplyShaderClamp(16, ResourceMinLOD);
    if (!MinLOD)
      return MinLOD.takeError();
    switch (TextureDescriptor->ResourceKindLogical) {
    case Texture::texture1d:
    case Texture::texture1d_array:
      std::tie(Value, Residency) = air.CreateSampleGrad(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, MakeVec({*DDX0, *DDX0}),
          MakeVec({*DDY0, *DDY0}), *MinLOD, Offset
      );
      break;
    case Texture::texture2d:
    case Texture::texture2d_array:
    case Texture::depth2d:
    case Texture::depth2d_array:
      std::tie(Value, Residency) = air.CreateSampleGrad(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, MakeVec({*DDX0, *DDX1}),
          MakeVec({*DDY0, *DDY1}), *MinLOD, Offset
      );
      break;
    case Texture::texture3d:
    case Texture::texturecube:
    case Texture::texturecube_array:
    case Texture::depthcube:
    case Texture::depthcube_array:
      std::tie(Value, Residency) = air.CreateSampleGrad(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, MakeVec({*DDX0, *DDX1, *DDX2}),
          MakeVec({*DDY0, *DDY1, *DDY2}), *MinLOD, Offset
      );
      break;
    default:
      break;
    }
  } else {
    auto MinLOD = ApplyShaderClamp(10, ResourceMinLOD);
    if (!MinLOD)
      return MinLOD.takeError();
    if (IsPixelShader) {
      std::tie(Value, Residency) = air.CreateSample(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, Offset, sample_bias{SamplerBias},
          sample_min_lod_clamp{*MinLOD}
      );
    } else {
      std::tie(Value, Residency) = air.CreateSample(
          Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, Offset, sample_level{*MinLOD}
      );
    }
  }
  if (!Value)
    return unsupported("dxil: sampling operation failed");
  // Metal depth texture must use float type, resolve potential type mismatch here
  if (Call.getType()->getStructElementType(0)->isHalfTy())
    Value = air.CreateConvertToHalf(Value);
  return BuildResRet(Call, Value, Residency);
}

llvm::Expected<llvm::Value *>
Converter::EmitGatherImpl(const CallInst &Call, uint32_t OpId) {
  auto TextureHandle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!TextureHandle)
    return TextureHandle.takeError();
  auto TextureDescriptor = GetTextureDescriptor(*TextureHandle);
  if (TextureDescriptor && force_color_)
    UseColorTexture(*TextureDescriptor);
  if (!TextureDescriptor)
    return unsupported("dxil: no texture descriptor for resource");
  auto SamplerHandle = ResolveHandleOperand(Call.getArgOperand(2));
  if (!SamplerHandle)
    return SamplerHandle.takeError();
  auto SamplerDescriptor = GetSamplerDescriptor(*SamplerHandle);
  if (!SamplerDescriptor)
    return SamplerDescriptor.takeError();
  auto Texture = MakeTexture(*TextureDescriptor);
  auto Sampler = SamplerDescriptor->SamplerHandle;

  auto C0 = Get(Call.getArgOperand(3));
  if (!C0)
    return C0.takeError();
  auto C1 = Get(Call.getArgOperand(4));
  if (!C1)
    return C1.takeError();
  auto C2 = Get(Call.getArgOperand(5));
  if (!C2)
    return C2.takeError();
  auto C3 = Get(Call.getArgOperand(6));
  if (!C3)
    return C3.takeError();
  auto O0 = Get(Call.getArgOperand(7));
  if (!O0)
    return O0.takeError();
  auto O1 = Get(Call.getArgOperand(8));
  if (!O1)
    return O1.takeError();
  auto Component = Get(Call.getArgOperand(9));
  if (!Component)
    return Component.takeError();

  Value *Offset = nullptr;
  Value *Coord = nullptr;
  Value *Array = nullptr;

  auto ConvertArrayIndexFromFloat = [this, Metadata = TextureDescriptor->Metadata](Value *Val) {
    auto Rounded = air.CreateFPUnOp(AIRBuilder::rint, Val);
    auto Integer = air.CreateConvertToSigned(Rounded);
    auto Positive = air.CreateIntBinOp(AIRBuilder::max, Integer, ir.getInt32(0), true);
    /* the array length is the low 31 bits of the high word */
    auto ArrayLen = ir.CreateAnd(ir.CreateTrunc(ir.CreateLShr(Metadata, 32uLL), air.getIntTy()), ir.getInt32(0x7fffffff));
    auto MaxIdx = air.CreateIntBinOp(AIRBuilder::max, ir.CreateSub(ArrayLen, ir.getInt32(1)), ir.getInt32(0), true);
    return air.CreateIntBinOp(AIRBuilder::min, Positive, MaxIdx, true);
  };

  switch (TextureDescriptor->ResourceKindLogical) {
  case Texture::texture2d:
  case Texture::depth2d:
    Coord = MakeVec({*C0, *C1});
    Offset = MakeVec({*O0, *O1});
    break;
  case Texture::texture2d_array:
  case Texture::depth2d_array:
    Coord = MakeVec({*C0, *C1});
    Array = ConvertArrayIndexFromFloat(*C2);
    Offset = MakeVec({*O0, *O1});
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = MakeVec({*C0, *C1, *C2});
    Offset = air.getInt2(0, 0);
    Sampler = SamplerDescriptor->CubeSamplerHandle;
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = MakeVec({*C0, *C1, *C2});
    Array = ConvertArrayIndexFromFloat(*C3);
    Offset = air.getInt2(0, 0);
    Sampler = SamplerDescriptor->CubeSamplerHandle;
    break;
  default:
    return unsupported(
        "dxil: unsupported texture kind for gathering: " +
        std::to_string(static_cast<uint32_t>(TextureDescriptor->ResourceKindLogical))
    );
  }

  llvm::Value *Value = nullptr, *Residency = nullptr;
  if (OpId == kOpTextureGatherCmp) {
    auto Reference = Get(Call.getArgOperand(10));
    if (!Reference)
      return Reference.takeError();
    std::tie(Value, Residency) =
        air.CreateGatherCompare(Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, *Reference, Offset);
  } else {
    std::tie(Value, Residency) =
        air.CreateGather(Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, Array, Offset, *Component);
  }
  if (!Value)
    return unsupported("dxil: gather operation failed");
  // Metal depth texture must use float type, resolve potential type mismatch here
  if (Call.getType()->getStructElementType(0)->isHalfTy())
    Value = air.CreateConvertToHalf(Value);
  return BuildResRet(Call, Value, Residency);
}

llvm::Expected<llvm::Value *>
Converter::EmitUnary(const CallInst &Call, uint32_t OpId) {
  if (Call.arg_size() != 2)
    return unsupported("dxil: unexpected unary signature");
  auto Operand = Get(Call.getArgOperand(1));
  if (!Operand)
    return Operand.takeError();

  AIRBuilder::FPUnOp FPUnOp;
  switch (OpId) {
  case kOpBfrev:
    if (!(*Operand)->getType()->isIntegerTy())
      return unsupported("dxil: bfrev on a non-integer operand");
    return air.CreateIntUnOp(AIRBuilder::reverse_bits, *Operand);
  case kOpDerivCoarseX:
  case kOpDerivCoarseY:
  case kOpDerivFineX:
  case kOpDerivFineY:
    if (!(*Operand)->getType()->isFloatingPointTy())
      return unsupported("dxil: derivative on a non-float operand");
    return air.CreateDerivative(*Operand, OpId == kOpDerivCoarseY || OpId == kOpDerivFineY);
  case kOpFAbs:
    FPUnOp = AIRBuilder::fabs;
    break;
  case kOpSaturate:
    FPUnOp = AIRBuilder::saturate;
    break;
  case kOpCos:
    FPUnOp = AIRBuilder::cos;
    break;
  case kOpSin:
    FPUnOp = AIRBuilder::sin;
    break;
  case kOpTan:
    FPUnOp = AIRBuilder::tan;
    break;
  case kOpAcos:
    FPUnOp = AIRBuilder::acos;
    break;
  case kOpAsin:
    FPUnOp = AIRBuilder::asin;
    break;
  case kOpAtan:
    FPUnOp = AIRBuilder::atan;
    break;
  case kOpHcos:
    FPUnOp = AIRBuilder::hcos;
    break;
  case kOpHsin:
    FPUnOp = AIRBuilder::hsin;
    break;
  case kOpHtan:
    FPUnOp = AIRBuilder::htan;
    break;
  case kOpExp:
    FPUnOp = AIRBuilder::exp2;
    break;
  case kOpFrc:
    FPUnOp = AIRBuilder::fract;
    break;
  case kOpLog:
    FPUnOp = AIRBuilder::log2;
    break;
  case kOpSqrt:
    FPUnOp = AIRBuilder::sqrt;
    break;
  case kOpRsqrt:
    FPUnOp = AIRBuilder::rsqrt;
    break;
  case kOpRound_ne:
    FPUnOp = AIRBuilder::rint;
    break;
  case kOpRound_ni:
    FPUnOp = AIRBuilder::floor;
    break;
  case kOpRound_pi:
    FPUnOp = AIRBuilder::ceil;
    break;
  case kOpRound_z:
    FPUnOp = AIRBuilder::trunc;
    break;
  default:
    return unsupported("dxil: unsupported unary operation: " + std::to_string(OpId));
  }
  if (!(*Operand)->getType()->isFloatingPointTy())
    return unsupported("dxil: float unary operation on a non-float operand");
  return air.CreateFPUnOp(FPUnOp, *Operand);
}

llvm::Expected<llvm::Value *>
Converter::EmitBinary(const CallInst &Call, uint32_t OpId) {
  if (Call.arg_size() != 3)
    return unsupported("dxil: unexpected binary signature");
  auto LHS = Get(Call.getArgOperand(1));
  if (!LHS)
    return LHS.takeError();
  auto RHS = Get(Call.getArgOperand(2));
  if (!RHS)
    return RHS.takeError();

  switch (OpId) {
  case kOpFMax:
  case kOpFMin:
    if (!(*LHS)->getType()->isFloatingPointTy())
      return unsupported("dxil: fp binary operation on a non-float operand");
    return air.CreateFPBinOp(OpId == kOpFMax ? AIRBuilder::fmax : AIRBuilder::fmin, *LHS, *RHS);
  case kOpIMax:
  case kOpIMin:
  case kOpUMax:
  case kOpUMin: {
    if (!(*LHS)->getType()->isIntegerTy())
      return unsupported("dxil: integer binary operation on a non-integer operand");
    bool IsMax = OpId == kOpIMax || OpId == kOpUMax;
    bool IsSigned = OpId == kOpIMax || OpId == kOpIMin;
    return air.CreateIntBinOp(IsMax ? AIRBuilder::max : AIRBuilder::min, *LHS, *RHS, IsSigned);
  }
  default:
    return unsupported("dxil: unsupported binary operation: " + std::to_string(OpId));
  }
}

llvm::Expected<llvm::Value *>
Converter::EmitTertiary(const CallInst &Call, uint32_t OpId) {
  if (Call.arg_size() != 4)
    return unsupported("dxil: unexpected tertiary signature");
  auto A = Get(Call.getArgOperand(1));
  if (!A)
    return A.takeError();
  auto B = Get(Call.getArgOperand(2));
  if (!B)
    return B.takeError();
  auto C = Get(Call.getArgOperand(3));
  if (!C)
    return C.takeError();

  switch (OpId) {
  case kOpFMad:
    return ir.CreateFAdd(ir.CreateFMul(*A, *B), *C);
  case kOpFma:
    return air.CreateFMA(*A, *B, *C);
  case kOpIMad:
  case kOpUMad:
    return ir.CreateAdd(ir.CreateMul(*A, *B), *C);
  case kOpIbfe:
  case kOpUbfe: {
    auto Width = ir.CreateAnd(*A, 0x1F);
    auto Offset = ir.CreateAnd(*B, 0X1F);
    auto WidthAddOffset = ir.CreateAdd(Width, Offset);
    auto Constant_32 = llvm::ConstantInt::get(Width->getType(), 32);
    auto ClampedC = ir.CreateShl(*C, ir.CreateSub(Constant_32, WidthAddOffset));

    llvm::Value *NeedClamp, *NoClamp, *Clamped;

    if (OpId == kOpIbfe) {
      NeedClamp = ir.CreateICmpSLT(WidthAddOffset, Constant_32);
      NoClamp = ir.CreateAShr(*C, Offset);
      Clamped = ir.CreateAShr(ClampedC, ir.CreateSub(Constant_32, Width));
    } else {
      NeedClamp = ir.CreateICmpULT(WidthAddOffset, Constant_32);
      NoClamp = ir.CreateLShr(*C, Offset);
      Clamped = ir.CreateLShr(ClampedC, ir.CreateSub(Constant_32, Width));
    }
    return ir.CreateSelect(
        ir.CreateIsNull(Width), llvm::ConstantInt::get(Width->getType(), 0),
        ir.CreateSelect(NeedClamp, Clamped, NoClamp)
    );
  }
  default:
    return unsupported("dxil: unsupported tertiary operation: " + std::to_string(OpId));
  }
}

llvm::Expected<llvm::Value *>
Converter::EmitDotProduct(const CallInst &Call, unsigned Dimension) {
  if (Call.arg_size() != 1 + 2 * Dimension)
    return unsupported("dxil: unexpected dot signature");
  SmallVector<Value *, 4> LHSs;
  SmallVector<Value *, 4> RHSs;
  for (unsigned i = 0; i < Dimension; ++i) {
    auto LHS = Get(Call.getArgOperand(1 + i));
    if (!LHS)
      return LHS.takeError();
    auto RHS = Get(Call.getArgOperand(1 + Dimension + i));
    if (!RHS)
      return RHS.takeError();
    LHSs.push_back(*LHS);
    RHSs.push_back(*RHS);
  }
  return air.CreateDotProduct(MakeVec(LHSs), MakeVec(RHSs));
}

llvm::Expected<llvm::Value *>
Converter::EmitIsSpecialFloat(const CallInst &Call, uint32_t OpId) {
  auto Operand = Get(Call.getArgOperand(1));
  if (!Operand)
    return Operand.takeError();

  switch (OpId) {
  case kOpIsNaN:
    return air.CreateIsNaN(*Operand);
  case kOpIsInf:
    return air.CreateIsInfinite(*Operand);
  case kOpIsFinite:
    return air.CreateIsFinite(*Operand);
  case kOpIsNormal:
    return air.CreateIsNormal(*Operand);
  default:
    return unsupported("dxil: unsupported isSpecialFloat operation: " + std::to_string(OpId));
  }
}

static llvm::Expected<llvm::Value *>
EmitTexelBufferAtomicViaFallback(
    llvm::IRBuilder<> &ir, llvm::air::AIRBuilder &air, const dxmt::dxbc::TextureDescirptor &Texture,
    llvm::Value *Position, llvm::Type *TyVal, llvm::function_ref<llvm::Expected<llvm::Value *>(llvm::Value *)> EmitAtomic
) {
  auto *ElemCount = ir.CreateTrunc(ir.CreateLShr(Texture.Metadata, 32uLL), air.getIntTy());
  auto *FirstElem = ir.CreateTrunc(Texture.Metadata, air.getIntTy());
  auto *InBounds = ir.CreateICmpULT(Position, ElemCount);
  auto *ElemIdx = ir.CreateAdd(Position, FirstElem);
  auto *BasePtr = ir.CreateIntToPtr(Texture.FallbackPointer, air.getIntTy()->getPointerTo(1));
  auto *Ptr = ir.CreateGEP(air.getIntTy(), BasePtr, {ElemIdx});
  auto *Fn = ir.GetInsertBlock()->getParent();
  auto *OkBB = llvm::BasicBlock::Create(air.getContext(), "tb_atomic.ok", Fn);
  auto *MergeBB = llvm::BasicBlock::Create(air.getContext(), "tb_atomic.merge", Fn);
  auto *EntryBB = ir.GetInsertBlock();
  ir.CreateCondBr(InBounds, OkBB, MergeBB);
  ir.SetInsertPoint(OkBB);
  auto AtomicVal = EmitAtomic(Ptr);
  if (!AtomicVal)
    return AtomicVal.takeError();
  ir.CreateBr(MergeBB);
  ir.SetInsertPoint(MergeBB);
  auto *Phi = ir.CreatePHI(TyVal, 2);
  Phi->addIncoming(llvm::ConstantInt::getNullValue(TyVal), EntryBB);
  Phi->addIncoming(*AtomicVal, OkBB);
  return Phi;
}

llvm::Expected<llvm::Value *>
Converter::EmitAtomicRMW(const CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();
  auto Op = asU32(Call.getArgOperand(2));
  if (!Op)
    return unsupported("dxil: non-constant atomic operation");

  AtomicRMWInst::BinOp BinOp;
  switch (auto OpId = *Op) {
  case kAtomicOpAdd:
    BinOp = AtomicRMWInst::Add;
    break;
  case kAtomicOpAnd:
    BinOp = AtomicRMWInst::And;
    break;
  case kAtomicOpOr:
    BinOp = AtomicRMWInst::Or;
    break;
  case kAtomicOpXor:
    BinOp = AtomicRMWInst::Xor;
    break;
  case kAtomicOpIMin:
    BinOp = AtomicRMWInst::Min;
    break;
  case kAtomicOpIMax:
    BinOp = AtomicRMWInst::Max;
    break;
  case kAtomicOpUMin:
    BinOp = AtomicRMWInst::UMin;
    break;
  case kAtomicOpUMax:
    BinOp = AtomicRMWInst::UMax;
    break;
  case kAtomicOpExchange:
    BinOp = AtomicRMWInst::Xchg;
    break;
  default:
    return unsupported("dxil: unsupported atomic operation: " + std::to_string(OpId));
  }

  auto NewValue = Get(Call.getArgOperand(6));
  if (!NewValue)
    return NewValue.takeError();

  auto Buffer = GetBufferDescriptor(*Handle);
  if (Buffer) {
    auto Offset0 = Get(Call.getArgOperand(3));
    if (!Offset0)
      return Offset0.takeError();
    Value *ByteOffset = *Offset0;
    if (Buffer->StructureStride != 0) {
      auto ElementOffset = Get(Call.getArgOperand(4));
      if (!ElementOffset)
        return ElementOffset.takeError();
      ByteOffset = ir.CreateMul(ByteOffset, ir.getInt32(Buffer->StructureStride));
      ByteOffset = ir.CreateAdd(ByteOffset, *ElementOffset);
    }
    auto Index = ir.CreateLShr(ByteOffset, ir.getInt32(2));
    auto *Index64 = ir.CreateZExt(Index, ir.getInt64Ty());
    auto *Ptr = ir.CreateGEP(ir.getInt32Ty(), Buffer->Pointer, {Index64});
    Value *InBounds = Buffer->Metadata
                          ? ir.CreateICmpULT(Index, ir.CreateLShr(ir.CreateTrunc(Buffer->Metadata, air.getIntTy()), 2))
                          : ir.CreateICmpNE(ir.CreatePtrToInt(Buffer->Pointer, ir.getInt64Ty()), ir.getInt64(0));
    auto *Fn = ir.GetInsertBlock()->getParent();
    auto *EntryBB = ir.GetInsertBlock();
    auto *OkBB = llvm::BasicBlock::Create(air.getContext(), "dxil_atomic.ok", Fn);
    auto *MergeBB = llvm::BasicBlock::Create(air.getContext(), "dxil_atomic.merge", Fn);
    ir.CreateCondBr(InBounds, OkBB, MergeBB);
    ir.SetInsertPoint(OkBB);
    const bool Coherent = Buffer->GlobalCoherent;
    if (Coherent)
      EmitCoherentAtomicFence();
    auto Value = air.CreateAtomicRMW(BinOp, Ptr, *NewValue);
    if (!Value)
      return unsupported("dxil: atomic operation failed");
    if (Coherent)
      EmitCoherentAtomicFence();
    auto *OkEndBB = ir.GetInsertBlock();
    ir.CreateBr(MergeBB);
    ir.SetInsertPoint(MergeBB);
    auto *Phi = ir.CreatePHI(Value->getType(), 2);
    Phi->addIncoming(llvm::Constant::getNullValue(Value->getType()), EntryBB);
    Phi->addIncoming(Value, OkEndBB);
    return Phi;
  }

  auto Texture = GetTextureDescriptor(*Handle);
  if (!Texture)
    return unsupported("dxil: no descriptor for atomic operation");

  auto X = Get(Call.getArgOperand(3));
  if (!X)
    return X.takeError();
  auto Y = Get(Call.getArgOperand(4));
  if (!Y)
    return Y.takeError();
  auto Z = Get(Call.getArgOperand(5));
  if (!Z)
    return Z.takeError();

  auto Address = BuildRwAddress(Texture->ResourceKindLogical, *X, *Y, *Z, ir.getInt32(0), 0, 0, 0);
  if (!Address)
    return Address.takeError();
  auto [Position, Slice, Unused] = *Address;
  if (Texture->ResourceKindLogical == Texture::texture_buffer && Texture->FallbackPointer &&
      (Texture->SampleType == Texture::sample_uint || Texture->SampleType == Texture::sample_int)) {
    return EmitTexelBufferAtomicViaFallback(
        ir, air, *Texture, Position, (*NewValue)->getType(),
        [&](llvm::Value *Ptr) -> llvm::Expected<llvm::Value *> {
          if (Texture->GlobalCoherent && SupportsNonExecutionBarrier())
            air.CreateAtomicFence(
                (MemFlags)((uint32_t)MemFlags::Device | (uint32_t)MemFlags::Texture), ThreadScope::Device
            );
          auto *Val = air.CreateAtomicRMW(BinOp, Ptr, *NewValue);
          if (!Val)
            return unsupported("dxil: atomic operation failed");
          if (Texture->GlobalCoherent)
            EmitCoherentAtomicFence();
          return Val;
        }
    );
  }
  if (Texture->ResourceKindLogical == Texture::texture_buffer) {
    auto *OOB = ir.CreateICmpUGE(Position, ir.CreateTrunc(ir.CreateLShr(Texture->Metadata, 32uLL), air.getIntTy()));
    Position = ir.CreateAdd(Position, ir.CreateTrunc(Texture->Metadata, air.getIntTy()));
    Position = ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Position->getType()), Position);
  }
  auto *TyVector = FixedVectorType::get(GetTextureSampleType(Texture->SampleType), 4);
  // The unused lanes of a 64-bit texture atomic's value are zeros, as Apple's own compiler writes the call:
  // with poison there Apple's backend (MTLCompilerService) crashes in llvm::TypeFinder on the pipeline.
  auto *Value = ir.CreateInsertElement(
      Texture->SampleType == Texture::sample_ulong ? (llvm::Value *)Constant::getNullValue(TyVector)
                                                   : (llvm::Value *)PoisonValue::get(TyVector),
      *NewValue, 0ull
  );
  if (Texture->GlobalCoherent)
    EmitCoherentAtomicFence();
  auto Result = air.CreateAtomicRMW(MakeTexture(*Texture), Texture->ResourceHandle, BinOp, Position, Value, Slice);
  if (!Result)
    return unsupported("dxil: atomic operation failed");
  if (Texture->GlobalCoherent)
    EmitCoherentAtomicFence();
  return ir.CreateExtractElement(Result, 0ull);
}

llvm::Expected<llvm::Value *>
Converter::EmitAtomicCmpXchg(const CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();

  auto Compare = Get(Call.getArgOperand(5));
  if (!Compare)
    return Compare.takeError();
  auto NewValue = Get(Call.getArgOperand(6));
  if (!NewValue)
    return NewValue.takeError();

  auto Buffer = GetBufferDescriptor(*Handle);
  if (Buffer) {
    auto Offset0 = Get(Call.getArgOperand(2));
    if (!Offset0)
      return Offset0.takeError();
    Value *ByteOffset = *Offset0;
    if (Buffer->StructureStride != 0) {
      auto ElementOffset = Get(Call.getArgOperand(3));
      if (!ElementOffset)
        return ElementOffset.takeError();
      ByteOffset = ir.CreateMul(ByteOffset, ir.getInt32(Buffer->StructureStride));
      ByteOffset = ir.CreateAdd(ByteOffset, *ElementOffset);
    }
    auto Index = ir.CreateLShr(ByteOffset, ir.getInt32(2));
    auto *Index64 = ir.CreateZExt(Index, ir.getInt64Ty());
    auto *Ptr = ir.CreateGEP(ir.getInt32Ty(), Buffer->Pointer, {Index64});
    Value *InBounds = Buffer->Metadata
                          ? ir.CreateICmpULT(Index, ir.CreateLShr(ir.CreateTrunc(Buffer->Metadata, air.getIntTy()), 2))
                          : ir.CreateICmpNE(ir.CreatePtrToInt(Buffer->Pointer, ir.getInt64Ty()), ir.getInt64(0));
    auto *Fn = ir.GetInsertBlock()->getParent();
    auto *EntryBB = ir.GetInsertBlock();
    auto *OkBB = llvm::BasicBlock::Create(air.getContext(), "dxil_cmpxchg.ok", Fn);
    auto *MergeBB = llvm::BasicBlock::Create(air.getContext(), "dxil_cmpxchg.merge", Fn);
    ir.CreateCondBr(InBounds, OkBB, MergeBB);
    ir.SetInsertPoint(OkBB);
    if (Buffer->GlobalCoherent)
      EmitCoherentAtomicFence();
    auto Result = ir.CreateAtomicCmpXchg(
        Ptr, *Compare, *NewValue, MaybeAlign(), AtomicOrdering::Monotonic, AtomicOrdering::Monotonic
    );
    if (Buffer->GlobalCoherent)
      EmitCoherentAtomicFence();
    auto *OldVal = ir.CreateExtractValue(Result, 0);
    auto *OkEndBB = ir.GetInsertBlock();
    ir.CreateBr(MergeBB);
    ir.SetInsertPoint(MergeBB);
    auto *Phi = ir.CreatePHI(OldVal->getType(), 2);
    Phi->addIncoming(llvm::Constant::getNullValue(OldVal->getType()), EntryBB);
    Phi->addIncoming(OldVal, OkEndBB);
    return Phi;
  }

  auto Texture = GetTextureDescriptor(*Handle);
  if (!Texture)
    return unsupported("dxil: no descriptor for atomic operation");

  auto X = Get(Call.getArgOperand(2));
  if (!X)
    return X.takeError();
  auto Y = Get(Call.getArgOperand(3));
  if (!Y)
    return Y.takeError();
  auto Z = Get(Call.getArgOperand(4));
  if (!Z)
    return Z.takeError();

  auto Address = BuildRwAddress(Texture->ResourceKindLogical, *X, *Y, *Z, ir.getInt32(0), 0, 0, 0);
  if (!Address)
    return Address.takeError();
  auto [Position, Slice, Unused] = *Address;
  if (Texture->ResourceKindLogical == Texture::texture_buffer && Texture->FallbackPointer &&
      (Texture->SampleType == Texture::sample_uint || Texture->SampleType == Texture::sample_int)) {
    return EmitTexelBufferAtomicViaFallback(
        ir, air, *Texture, Position, (*NewValue)->getType(),
        [&](llvm::Value *Ptr) -> llvm::Expected<llvm::Value *> {
          if (Texture->GlobalCoherent)
            EmitCoherentAtomicFence();
          auto CmpXchg = ir.CreateAtomicCmpXchg(
              Ptr, *Compare, *NewValue, MaybeAlign(), AtomicOrdering::Monotonic, AtomicOrdering::Monotonic
          );
          if (Texture->GlobalCoherent)
            EmitCoherentAtomicFence();
          return ir.CreateExtractValue(CmpXchg, 0);
        }
    );
  }
  if (Texture->ResourceKindLogical == Texture::texture_buffer) {
    auto *OOB = ir.CreateICmpUGE(Position, ir.CreateTrunc(ir.CreateLShr(Texture->Metadata, 32uLL), air.getIntTy()));
    Position = ir.CreateAdd(Position, ir.CreateTrunc(Texture->Metadata, air.getIntTy()));
    Position = ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Position->getType()), Position);
  }
  auto *TyElement = GetTextureSampleType(Texture->SampleType);
  auto *TyVector = FixedVectorType::get(TyElement, 4);
  auto *Cmp = ir.CreateInsertElement(PoisonValue::get(TyVector), *Compare, 0ull);
  auto *Value = ir.CreateInsertElement(PoisonValue::get(TyVector), *NewValue, 0ull);
  if (Texture->GlobalCoherent)
    EmitCoherentAtomicFence();
  auto [Result, Flag_DISCARDED] =
      air.CreateAtomicCmpXchg(MakeTexture(*Texture), Texture->ResourceHandle, Position, Cmp, Value, Slice);
  if (!Result)
    return unsupported("dxil: atomic operation failed");
  if (Texture->GlobalCoherent)
    EmitCoherentAtomicFence();
  return ir.CreateExtractElement(Result, 0ull);
}

llvm::Expected<llvm::Value *>
Converter::EmitDiscard(const CallInst &Call) {
  auto Cond = Get(Call.getArgOperand(1));
  if (!Cond)
    return Cond.takeError();
  auto *DiscardBB = llvm::BasicBlock::Create(air.getContext(), "discard", ctx.function);
  auto *ContinueBB = llvm::BasicBlock::Create(air.getContext(), "continue", ctx.function);
  ir.CreateCondBr(*Cond, DiscardBB, ContinueBB);
  ir.SetInsertPoint(DiscardBB);
  air.CreateDiscard();
  ir.CreateBr(ContinueBB);
  ir.SetInsertPoint(ContinueBB);
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitCalculateLOD(const CallInst &Call) {
  auto TextureHandle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!TextureHandle)
    return TextureHandle.takeError();
  auto TextureDescriptor = GetTextureDescriptor(*TextureHandle);
  if (!TextureDescriptor)
    return unsupported("dxil: no texture descriptor for resource");
  auto SamplerHandle = ResolveHandleOperand(Call.getArgOperand(2));
  if (!SamplerHandle)
    return SamplerHandle.takeError();
  auto SamplerDescriptor = GetSamplerDescriptor(*SamplerHandle);
  if (!SamplerDescriptor)
    return SamplerDescriptor.takeError();
  auto Texture = MakeTexture(*TextureDescriptor);
  auto Sampler = SamplerDescriptor->SamplerHandle;

  auto C0 = Get(Call.getArgOperand(3));
  if (!C0)
    return C0.takeError();
  auto C1 = Get(Call.getArgOperand(4));
  if (!C1)
    return C1.takeError();
  auto C2 = Get(Call.getArgOperand(5));
  if (!C2)
    return C2.takeError();

  auto Clamped = asU32(Call.getArgOperand(6));
  if (!Clamped)
    return unsupported("dxil: non-constant calculateLOD arguments");

  Value *Coord = nullptr;
  switch (TextureDescriptor->ResourceKindLogical) {
  case Texture::texture1d:
  case Texture::texture1d_array:
    Coord = MakeVec({*C0, air.getFloat(0)});
    break;
  case Texture::texture2d:
  case Texture::depth2d:
  case Texture::texture2d_array:
  case Texture::depth2d_array:
    Coord = MakeVec({*C0, *C1});
    break;
  case Texture::texture3d:
    Coord = MakeVec({*C0, *C1, *C2});
    break;
  case Texture::texturecube:
  case Texture::depthcube:
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = MakeVec({*C0, *C1, *C2});
    Sampler = SamplerDescriptor->CubeSamplerHandle;
    break;
  default:
    return unsupported(
        "dxil: unsupported texture kind for calculateLOD: " +
        std::to_string(static_cast<uint32_t>(TextureDescriptor->ResourceKindLogical))
    );
  }

  return air.CreateCalculateLOD(Texture, TextureDescriptor->ResourceHandle, Sampler, Coord, *Clamped);
}

llvm::Expected<llvm::Value *>
Converter::EmitGetTextureSamplePos(const CallInst &Call) {
  auto TextureHandle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!TextureHandle)
    return TextureHandle.takeError();
  auto TextureDescriptor = GetTextureDescriptor(*TextureHandle);
  if (!TextureDescriptor)
    return unsupported("dxil: no texture descriptor for resource");
  auto Texture = MakeTexture(*TextureDescriptor);

  auto Index = Get(Call.getArgOperand(2));
  if (!Index)
    return Index.takeError();
  auto *SampleCount =
      air.CreateTextureQuery(Texture, TextureDescriptor->ResourceHandle, Texture::num_samples, ir.getInt32(0));
  auto Position = GetSamplePos(SampleCount, *Index);
  return ir.CreateInsertValue(
      ir.CreateInsertValue(
          llvm::PoisonValue::get(MapType(Call.getType())), ir.CreateExtractElement(Position, 0ull), {0ull}
      ),
      ir.CreateExtractElement(Position, 1ull), {1ull}
  );
}

llvm::Expected<llvm::Value *>
Converter::EmitReadLaneAt(const CallInst &Call, bool Quad) {
  auto Value = Get(Call.getArgOperand(1));
  if (!Value)
    return Value.takeError();

  auto LaneId = Get(Call.getArgOperand(2));
  if (!LaneId)
    return LaneId.takeError();

  return Join64(air.CreateShuffle(Split64(*Value), ir.CreateTrunc(*LaneId, ir.getInt16Ty()), Quad), (*Value)->getType());
}

llvm::Expected<llvm::Value *>
Converter::EmitQuadOp(const CallInst &Call) {
  auto Value = Get(Call.getArgOperand(1));
  if (!Value)
    return Value.takeError();

  auto Kind = asU32(Call.getArgOperand(2));
  if (!Kind)
    return unsupported("dxil: non-constant quadOp kind");

  return Join64(air.CreateQuadShuffleXor(Split64(*Value), *Kind + 1), (*Value)->getType());
}

llvm::Expected<llvm::Value *>
Converter::EmitBinaryWithTwoOutputs(const CallInst &Call, uint32_t OpId) {
  if (Call.arg_size() != 3)
    return unsupported("dxil: unexpected binary signature");
  auto LHS = Get(Call.getArgOperand(1));
  if (!LHS)
    return LHS.takeError();
  auto RHS = Get(Call.getArgOperand(2));
  if (!RHS)
    return RHS.takeError();

  switch (OpId) {
  case kOpUDiv: {
    return ir.CreateInsertValue(
        ir.CreateInsertValue(llvm::PoisonValue::get(MapType(Call.getType())), ir.CreateUDiv(*LHS, *RHS), {0ull}),
        ir.CreateURem(*LHS, *RHS), {1ull}
    );
  }
  case kOpUMul: {
    auto Result = ir.CreateMul(
        ir.CreateZExt(*LHS, (*LHS)->getType()->getExtendedType()),
        ir.CreateZExt(*RHS, (*RHS)->getType()->getExtendedType())
    );
    return ir.CreateInsertValue(
        ir.CreateInsertValue(
            llvm::PoisonValue::get(MapType(Call.getType())),
            ir.CreateTrunc(ir.CreateLShr(Result, 32u), (*LHS)->getType()), {0ull}
        ),
        ir.CreateTrunc(Result, (*RHS)->getType()), {1ull}
    );
  }
  case kOpIMul: {
    auto Result = ir.CreateMul(
        ir.CreateSExt(*LHS, (*LHS)->getType()->getExtendedType()),
        ir.CreateSExt(*RHS, (*RHS)->getType()->getExtendedType())
    );
    return ir.CreateInsertValue(
        ir.CreateInsertValue(
            llvm::PoisonValue::get(MapType(Call.getType())),
            ir.CreateTrunc(ir.CreateLShr(Result, 32u), (*LHS)->getType()), {0ull}
        ),
        ir.CreateTrunc(Result, (*RHS)->getType()), {1ull}
    );
  }
  case kOpUAddc: {
    auto Result = ir.CreateAdd(
        ir.CreateZExt(*LHS, (*LHS)->getType()->getExtendedType()),
        ir.CreateZExt(*RHS, (*RHS)->getType()->getExtendedType())
    );
    return ir.CreateInsertValue(
        ir.CreateInsertValue(
            llvm::PoisonValue::get(MapType(Call.getType())), ir.CreateTrunc(Result, (*LHS)->getType()), {0ull}
        ),
        ir.CreateTrunc(ir.CreateLShr(Result, 32u), Result->getType()->getWithNewBitWidth(1)), {1ull}
    );
  }
  case kOpUSubb: {
    auto Result = ir.CreateSub(
        ir.CreateZExt(*LHS, (*LHS)->getType()->getExtendedType()),
        ir.CreateZExt(*RHS, (*RHS)->getType()->getExtendedType())
    );
    return ir.CreateInsertValue(
        ir.CreateInsertValue(
            llvm::PoisonValue::get(MapType(Call.getType())), ir.CreateTrunc(Result, (*LHS)->getType()), {0ull}
        ),
        ir.CreateTrunc(ir.CreateLShr(Result, 32u), Result->getType()->getWithNewBitWidth(1)), {1ull}
    );
  }
  default:
    return unsupported("dxil: unsupported binaryWithTwoOutputs operation: " + std::to_string(OpId));
  }
}

llvm::Expected<llvm::Value *>
Converter::EmitStorePatchConstant(const CallInst &Call) {
  auto Element = asU32(Call.getArgOperand(1));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Component)
    return unsupported("dxil: non-constant storePatchConstant index");
  if (*Element >= entry.patch_constants.size())
    return unsupported("dxil: storePatchConstant element index out of range");
  auto Row = Get(Call.getArgOperand(2));
  if (!Row)
    return Row.takeError();
  auto Value = Get(Call.getArgOperand(4));
  if (!Value)
    return Value.takeError();
  if (!*Value)
    return unsupported("dxil: missing storePatchConstant value");
  const auto &signature = entry.patch_constants[*Element];
  auto *Stored = *Value;

  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: storePatchConstant component out of range");

  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: storePatchConstant signature element is not mapped");
  auto &registers = ctx.resource.patch_constant_output;
  if (!registers.ptr_int4 || !ctx.resource.output.ptr_float4)
    return unsupported("dxil: storePatchConstant register file is not available");

  SmallVector<llvm::Value *> RegIdxs;
  RegIdxs.push_back(ir.getInt32(0));
  RegIdxs.push_back(ir.CreateAdd(*Row, ir.getInt32(signature.start_row)));
  RegIdxs.push_back(ir.getInt32(Lane));

  if (Stored->getType()->isFloatTy()) {
    auto *Ptr =
        ir.CreateGEP(registers.ptr_float4->getType()->getNonOpaquePointerElementType(), registers.ptr_float4, RegIdxs);
    ir.CreateStore(Stored, Ptr);
    return (llvm::Value *)nullptr;
  }
  if (Stored->getType()->isHalfTy()) {
    Stored = ir.CreateZExt(ir.CreateBitCast(Stored, ir.getInt16Ty()), ir.getInt32Ty());
    auto *Ptr =
        ir.CreateGEP(registers.ptr_int4->getType()->getNonOpaquePointerElementType(), registers.ptr_int4, RegIdxs);
    ir.CreateStore(Stored, Ptr);
    return (llvm::Value *)nullptr;
  }
  if (Stored->getType()->isIntegerTy()) {
    if (Stored->getType()->getIntegerBitWidth() < 32)
      Stored = ir.CreateZExt(Stored, ir.getInt32Ty());
    else if (Stored->getType()->getIntegerBitWidth() > 32)
      return unsupported("dxil: unsupported storeOutput integer width");
    auto *Ptr =
        ir.CreateGEP(registers.ptr_int4->getType()->getNonOpaquePointerElementType(), registers.ptr_int4, RegIdxs);
    ir.CreateStore(Stored, Ptr);
    return (llvm::Value *)nullptr;
  }
  return unsupported("dxil: unsupported storePatchConstant type");
}

llvm::Expected<llvm::Value *>
Converter::EmitLoadOutputControlPoint(const CallInst &Call) {
  auto Element = asU32(Call.getArgOperand(1));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Component)
    return unsupported("dxil: non-constant loadOutputControlPoint index");
  auto Row = Get(Call.getArgOperand(2));
  if (!Row)
    return Row.takeError();
  if (*Element >= entry.outputs.size())
    return unsupported("dxil: loadOutputControlPoint element index out of range");
  const auto &signature = entry.outputs[*Element];
  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: loadOutputControlPoint signature element is not mapped");
  auto &registers = ctx.resource.output;
  if (!registers.ptr_int4 || !registers.ptr_float4)
    return unsupported("dxil: loadOutputControlPoint register file is not available");

  auto CPId = Get(Call.getArgOperand(4));
  if (!CPId)
    return CPId.takeError();

  auto *Type = Call.getType();
  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: loadOutputControlPoint component out of range");

  SmallVector<Value *> RegIdxs;
  RegIdxs.push_back(ir.getInt32(0));
  RegIdxs.push_back(*CPId);
  RegIdxs.push_back(ir.CreateAdd(*Row, ir.getInt32(signature.start_row)));
  RegIdxs.push_back(ir.getInt32(Lane));

  if (Type->isIntegerTy()) {
    auto *Ptr =
        ir.CreateGEP(registers.ptr_int4->getType()->getNonOpaquePointerElementType(), registers.ptr_int4, RegIdxs);
    auto *Value = ir.CreateLoad(ir.getInt32Ty(), Ptr);
    if (Type->getIntegerBitWidth() < 32)
      return ir.CreateTrunc(Value, Type);
    if (Type->getIntegerBitWidth() == 32)
      return Value;
    return unsupported("dxil: unsupported loadInput integer width");
  }
  if (Type->isFloatTy()) {
    auto *Ptr =
        ir.CreateGEP(registers.ptr_float4->getType()->getNonOpaquePointerElementType(), registers.ptr_float4, RegIdxs);
    return ir.CreateLoad(ir.getFloatTy(), Ptr);
  }
  if (Type->isHalfTy()) {
    if (signature.semantic_kind == SemanticKind::Position) {
      auto *Ptr = ir.CreateGEP(
          registers.ptr_float4->getType()->getNonOpaquePointerElementType(), registers.ptr_float4, RegIdxs
      );
      return air.CreateConvertToHalf(ir.CreateLoad(ir.getFloatTy(), Ptr));
    }
    auto *Ptr =
        ir.CreateGEP(registers.ptr_int4->getType()->getNonOpaquePointerElementType(), registers.ptr_int4, RegIdxs);
    auto *Value = ir.CreateLoad(ir.getInt32Ty(), Ptr);
    return ir.CreateBitCast(ir.CreateTrunc(Value, ir.getInt16Ty()), ir.getHalfTy());
  }
  return unsupported("dxil: unsupported loadOutputControlPoint type");
}

llvm::Expected<llvm::Value *>
Converter::EmitLoadPatchConstant(const CallInst &Call) {
  auto Element = asU32(Call.getArgOperand(1));
  auto Row = asU32(Call.getArgOperand(2));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Row || !Component)
    return unsupported("dxil: non-constant loadPatchConstant index");
  if (*Element >= entry.patch_constants.size())
    return unsupported("dxil: loadPatchConstant element index out of range");
  const auto &signature = entry.patch_constants[*Element];
  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: loadPatchConstant signature element is not mapped");
  auto &registers = ctx.resource.patch_constant_output;
  if (!registers.ptr_int4 || !registers.ptr_float4)
    return unsupported("dxil: loadPatchConstant register file is not available");

  auto *Type = Call.getType();
  uint32_t Reg = (uint32_t)signature.start_row + *Row;
  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: loadPatchConstant component out of range");

  SmallVector<Value *> RegIdxs;
  RegIdxs.push_back(ir.getInt32(0));
  RegIdxs.push_back(ir.getInt32(Reg));
  RegIdxs.push_back(ir.getInt32(Lane));

  if (Type->isIntegerTy()) {
    auto *Ptr =
        ir.CreateGEP(registers.ptr_int4->getType()->getNonOpaquePointerElementType(), registers.ptr_int4, RegIdxs);
    auto *Value = ir.CreateLoad(ir.getInt32Ty(), Ptr);
    if (Type->getIntegerBitWidth() < 32)
      return ir.CreateTrunc(Value, Type);
    if (Type->getIntegerBitWidth() == 32)
      return Value;
    return unsupported("dxil: unsupported loadPatchConstant integer width");
  }
  if (Type->isFloatTy()) {
    auto *Ptr =
        ir.CreateGEP(registers.ptr_float4->getType()->getNonOpaquePointerElementType(), registers.ptr_float4, RegIdxs);
    return ir.CreateLoad(ir.getFloatTy(), Ptr);
  }
  if (Type->isHalfTy()) {
    auto *Ptr =
        ir.CreateGEP(registers.ptr_int4->getType()->getNonOpaquePointerElementType(), registers.ptr_int4, RegIdxs);
    auto *Value = ir.CreateLoad(ir.getInt32Ty(), Ptr);
    return ir.CreateBitCast(ir.CreateTrunc(Value, ir.getInt16Ty()), ir.getHalfTy());
  }
  return unsupported("dxil: unsupported loadPatchConstant type");
}

llvm::Expected<llvm::Value *>
Converter::EmitAttributeAtVertex(const CallInst &Call) {
  // dx.op.attributeAtVertex(inputSigId, row, col, vertexID): the attribute as
  // the triangle's vertex vertexID (0..2) wrote it, from its vertex_value.
  auto Element = asU32(Call.getArgOperand(1));
  auto Row = asU32(Call.getArgOperand(2));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Row || !Component)
    return unsupported("dxil: non-constant attributeAtVertex index");
  if (*Element >= entry.inputs.size())
    return unsupported("dxil: attributeAtVertex element index out of range");
  const auto &signature = entry.inputs[*Element];
  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: attributeAtVertex signature element is not mapped");
  uint32_t Reg = (uint32_t)signature.start_row + *Row;
  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: attributeAtVertex component out of range");
  auto iter = ctx.resource.vertex_value_map.find(Reg);
  if (iter == ctx.resource.vertex_value_map.end())
    return unsupported("dxil: no per-vertex value for attributeAtVertex");
  auto &[ArgIndex, TypeName] = iter->second;
  auto Vertex = Get(Call.getArgOperand(4));
  if (!Vertex)
    return Vertex.takeError();
  auto *Index = ir.CreateZExtOrTrunc(*Vertex, ir.getInt32Ty());
  auto *VertexValue = ctx.function->getArg(ArgIndex);
  llvm::Value *Value = nullptr;
  if (auto *C = dyn_cast<ConstantInt>(Index)) {
    if (C->getZExtValue() > 2)
      return unsupported("dxil: attributeAtVertex vertex out of range");
    Value = air.CreateGetVertexValue(VertexValue, Index, TypeName);
  } else {
    // A vertex chosen at run time: read all three and pick.
    auto *V0 = air.CreateGetVertexValue(VertexValue, ir.getInt32(0), TypeName);
    auto *V1 = air.CreateGetVertexValue(VertexValue, ir.getInt32(1), TypeName);
    auto *V2 = air.CreateGetVertexValue(VertexValue, ir.getInt32(2), TypeName);
    if (V0 && V1 && V2)
      Value = ir.CreateSelect(
          ir.CreateICmpEQ(Index, ir.getInt32(0)), V0, ir.CreateSelect(ir.CreateICmpEQ(Index, ir.getInt32(1)), V1, V2)
      );
  }
  if (!Value)
    return unsupported("dxil: unsupported attributeAtVertex type " + TypeName);
  if (auto *Vec = dyn_cast<FixedVectorType>(Value->getType())) {
    if (Lane >= Vec->getNumElements())
      return unsupported("dxil: attributeAtVertex component beyond the declared width");
    Value = ir.CreateExtractElement(Value, Lane);
  } else if (Lane != 0) {
    return unsupported("dxil: attributeAtVertex component beyond the declared width");
  }
  auto *Want = MapType(Call.getType());
  if (Value->getType() == Want)
    return Value;
  if (Value->getType()->getPrimitiveSizeInBits() == Want->getPrimitiveSizeInBits())
    return ir.CreateBitCast(Value, Want);
  if (Value->getType()->isFloatTy() && Want->isHalfTy())
    return ir.CreateFPTrunc(Value, Want);
  if (Value->getType()->isHalfTy() && Want->isFloatTy())
    return ir.CreateFPExt(Value, Want);
  if (Value->getType()->isIntegerTy() && Want->isIntegerTy())
    return ir.CreateZExtOrTrunc(Value, Want);
  return unsupported("dxil: attributeAtVertex type mismatch");
}

llvm::Expected<llvm::Value *>
Converter::EmitEval(const CallInst &Call, uint32_t OpId) {
  auto Element = asU32(Call.getArgOperand(1));
  auto Row = asU32(Call.getArgOperand(2));
  auto Component = asU32(Call.getArgOperand(3));
  if (!Element || !Row || !Component)
    return unsupported("dxil: non-constant eval index");
  if (*Element >= entry.inputs.size())
    return unsupported("dxil: eval element index out of range");
  const auto &signature = entry.inputs[*Element];
  if (signature.semantic_kind == SemanticKind::ShadingRate) {
    return Constant::getNullValue(MapType(Call.getType()));
  }
  if (signature.start_row < 0 || signature.start_col < 0)
    return unsupported("dxil: eval signature element is not mapped");

  auto *Type = Call.getType();
  uint32_t Reg = (uint32_t)signature.start_row + *Row;
  uint32_t Lane = (uint32_t)signature.start_col + *Component;
  if (Lane > 3)
    return unsupported("dxil: eval component out of range");

  auto iter = ctx.resource.interpolant_map.find(Reg);
  if (iter == ctx.resource.interpolant_map.end())
    return unsupported("dxil: no eval interpolant");

  if (Type->isFloatTy() || Type->isHalfTy()) {
    auto &[ArgIndex, Perspective] = iter->second;

    if (OpId == kOpEvalSampleIndex) {
      auto SampleIndex = Get(Call.getArgOperand(4));
      if (!SampleIndex)
        return SampleIndex.takeError();
      return ir.CreateExtractElement(
          air.CreateInterpolateAtSample(ctx.function->getArg(ArgIndex), *SampleIndex, Perspective), Lane
      );
    } else if (OpId == kOpEvalSnapped) {
      auto X = Get(Call.getArgOperand(4));
      if (!X)
        return X.takeError();
      auto Y = Get(Call.getArgOperand(5));
      if (!Y)
        return Y.takeError();
      auto Truncated = ir.CreateAnd(
          ir.CreateAdd(
              ir.CreateInsertElement(ir.CreateInsertElement(PoisonValue::get(air.getIntTy(2)), *X, 0ull), *Y, 1ull),
              air.getInt2(8, 8)
          ),
          air.getInt2(0b1111, 0b1111)
      );
      auto OffsetFloat = ir.CreateFMul(air.CreateConvertToFloat(Truncated), air.getFloat2(1.0f / 16.0f, 1.0f / 16.0f));
      return ir.CreateExtractElement(
          air.CreateInterpolateAtOffset(ctx.function->getArg(ArgIndex), OffsetFloat, Perspective), Lane
      );
    } else {
      return ir.CreateExtractElement(
          air.CreateInterpolateAtCentroid(ctx.function->getArg(ArgIndex), Perspective), Lane
      );
    }
  }
  return unsupported("dxil: unsupported eval type");
}


llvm::Value *
Converter::F64ToF32(llvm::Value *D) {
  using namespace llvm;
  auto *F32 = ir.getFloatTy();
  if (auto *C = dyn_cast<ConstantFP>(D))
    return ConstantFP::get(F32, (float)C->getValueAPF().convertToDouble());
  auto *I32 = ir.getInt32Ty();
  auto *Pair = ir.CreateBitCast(D, FixedVectorType::get(I32, 2));
  auto *Lo = ir.CreateExtractElement(Pair, (uint64_t)0);
  auto *Hi = ir.CreateExtractElement(Pair, (uint64_t)1);
  auto *Sign = ir.CreateAnd(Hi, ir.getInt32(0x80000000u));
  auto *E = ir.CreateAnd(ir.CreateLShr(Hi, 20), ir.getInt32(0x7ff));
  auto *M23 = ir.CreateOr(ir.CreateShl(ir.CreateAnd(Hi, ir.getInt32(0xfffff)), 3), ir.CreateLShr(Lo, 29));
  auto *Round = ir.CreateAnd(ir.CreateLShr(Lo, 28), ir.getInt32(1));
  auto *E32 = ir.CreateSub(E, ir.getInt32(896));
  auto *Normal = ir.CreateOr(Sign, ir.CreateAdd(ir.CreateOr(ir.CreateShl(E32, 23), M23), Round));
  auto *Inf = ir.CreateOr(Sign, ir.getInt32(0x7f800000u));
  auto *HasMant = ir.CreateICmpNE(ir.CreateOr(ir.CreateAnd(Hi, ir.getInt32(0xfffff)), Lo), ir.getInt32(0));
  auto *Special = ir.CreateSelect(HasMant, ir.CreateOr(Sign, ir.getInt32(0x7fc00000u)), Inf);
  llvm::Value *R = Normal;
  R = ir.CreateSelect(ir.CreateICmpSLE(E32, ir.getInt32(0)), Sign, R);
  R = ir.CreateSelect(ir.CreateICmpSGE(E32, ir.getInt32(255)), Inf, R);
  R = ir.CreateSelect(ir.CreateICmpEQ(E, ir.getInt32(0x7ff)), Special, R);
  R = ir.CreateSelect(ir.CreateICmpEQ(E, ir.getInt32(0)), Sign, R);
  return ir.CreateBitCast(R, F32);
}

llvm::Value *
Converter::F32ToF64(llvm::Value *F) {
  using namespace llvm;
  auto *I32 = ir.getInt32Ty();
  auto *B = ir.CreateBitCast(F, I32);
  auto *Sign = ir.CreateAnd(B, ir.getInt32(0x80000000u));
  auto *E = ir.CreateAnd(ir.CreateLShr(B, 23), ir.getInt32(0xff));
  auto *M = ir.CreateAnd(B, ir.getInt32(0x7fffff));
  auto *Hi = ir.CreateOr(ir.CreateOr(Sign, ir.CreateShl(ir.CreateAdd(E, ir.getInt32(896)), 20)), ir.CreateLShr(M, 3));
  auto *Lo = ir.CreateShl(ir.CreateAnd(M, ir.getInt32(7)), 29);
  auto *Quiet = ir.CreateSelect(ir.CreateICmpNE(M, ir.getInt32(0)), ir.getInt32(0x00080000u), ir.getInt32(0));
  auto *HiInf = ir.CreateOr(ir.CreateOr(Sign, ir.getInt32(0x7ff00000u)), ir.CreateOr(ir.CreateLShr(M, 3), Quiet));
  llvm::Value *H = ir.CreateSelect(ir.CreateICmpEQ(E, ir.getInt32(255)), HiInf, Hi);
  llvm::Value *L = Lo;
  auto *Zero = ir.CreateICmpEQ(E, ir.getInt32(0));
  H = ir.CreateSelect(Zero, Sign, H);
  L = ir.CreateSelect(Zero, ir.getInt32(0), L);
  llvm::Value *Pair = PoisonValue::get(FixedVectorType::get(I32, 2));
  Pair = ir.CreateInsertElement(Pair, L, (uint64_t)0);
  Pair = ir.CreateInsertElement(Pair, H, (uint64_t)1);
  return ir.CreateBitCast(Pair, ir.getDoubleTy());
}

/* Metal's SIMD-group functions take 32-bit lanes at most: 64-bit values travel as pairs of 32-bit halves */
llvm::Value *
Converter::Split64(llvm::Value *V) {
  auto *Ty = V->getType();
  auto *Scalar = Ty->getScalarType();
  if (!Scalar->isIntegerTy(64) && !Scalar->isDoubleTy())
    return V;
  unsigned n = 1;
  if (auto *VT = llvm::dyn_cast<llvm::FixedVectorType>(Ty))
    n = VT->getNumElements();
  return ir.CreateBitCast(V, llvm::FixedVectorType::get(ir.getInt32Ty(), 2 * n));
}

llvm::Value *
Converter::Join64(llvm::Value *V, llvm::Type *Orig) {
  if (V->getType() == Orig)
    return V;
  return ir.CreateBitCast(V, Orig);
}

/* exact 64-bit sum / product / min / max over the active lanes (prefix: exclusive, as DXIL defines it) */
llvm::Value *
Converter::EmitWaveArith64(llvm::Value *V, uint32_t Op, bool Signed, bool Prefix) {
  if (auto *VT = llvm::dyn_cast<llvm::FixedVectorType>(V->getType())) {
    llvm::Value *R = llvm::UndefValue::get(VT);
    for (unsigned i = 0; i < VT->getNumElements(); i++)
      R = ir.CreateInsertElement(R, EmitWaveArith64(ir.CreateExtractElement(V, (uint64_t)i), Op, Signed, Prefix),
                                 (uint64_t)i);
    return R;
  }
  auto *i64 = ir.getInt64Ty();
  auto *i32 = ir.getInt32Ty();
  switch (Op) {
  case 0: { /* sum: 16-bit pieces never overflow a 32-bit lane sum (32 lanes * 0xffff) */
    llvm::Value *R = ir.getInt64(0);
    for (unsigned k = 0; k < 4; k++) {
      auto *piece = ir.CreateTrunc(ir.CreateAnd(ir.CreateLShr(V, 16 * k), 0xffff), i32);
      auto *sum = air.CreateSIMDOp(AIRBuilder::simd_sum, piece, false, Prefix);
      R = ir.CreateAdd(R, ir.CreateShl(ir.CreateZExt(sum, i64), 16 * k));
    }
    return R;
  }
  case 2:
  case 3: { /* min / max: decide on the high word, then on the low word among lanes sharing it */
    bool is_min = Op == 2;
    auto *hi = ir.CreateTrunc(ir.CreateLShr(V, 32), i32);
    auto *lo = ir.CreateTrunc(V, i32);
    auto *hi_r = air.CreateSIMDOp(is_min ? AIRBuilder::simd_min : AIRBuilder::simd_max, hi, Signed);
    auto *lo_in = ir.CreateSelect(ir.CreateICmpEQ(hi, hi_r), lo, ir.getInt32(is_min ? 0xffffffffu : 0u));
    auto *lo_r = air.CreateSIMDOp(is_min ? AIRBuilder::simd_min : AIRBuilder::simd_max, lo_in, false);
    return ir.CreateOr(ir.CreateShl(ir.CreateZExt(hi_r, i64), 32), ir.CreateZExt(lo_r, i64));
  }
  default: { /* product: multiply in every active (preceding, for prefix) lane's value */
    auto *ballot = air.CreateSIMDBallot(ir.getTrue());
    llvm::Value *mask = ballot->getType()->isIntegerTy(64) ? (llvm::Value *)ballot
                                                            : ir.CreateBitCast(ballot, i64);
    auto *lane = ir.CreateZExtOrTrunc(air.CreateGetBuiltinID("get_thread_index_in_simdgroup"), i32);
    auto *halves = Split64(V);
    llvm::Value *R = ir.getInt64(1);
    for (unsigned i = 0; i < 32; i++) {
      auto *x = Join64(air.CreateShuffle(halves, ir.getInt16(i), false), i64);
      llvm::Value *take = ir.CreateICmpNE(ir.CreateAnd(ir.CreateLShr(mask, i), 1), ir.getInt64(0));
      if (Prefix)
        take = ir.CreateAnd(take, ir.CreateICmpULT(ir.getInt32(i), lane));
      R = ir.CreateSelect(take, ir.CreateMul(R, x), R);
    }
    return R;
  }
  }
}

llvm::Expected<llvm::Value *>
Converter::EmitWaveActiveAllEqual(const CallInst &Call) {
  auto Operand = Get(Call.getArgOperand(1));
  if (!Operand)
    return Operand.takeError();

  if (Operand.get()->getType()->getScalarType()->isIntOrIntVectorTy(64) ||
      Operand.get()->getType()->getScalarType()->isDoubleTy()) {
    /* equal to the first active lane's value in every active lane, compared on the full 64 bits */
    auto *V = *Operand;
    auto *First = Join64(air.CreateSIMDBroadcastFirst(Split64(V)), V->getType());
    llvm::Value *Eq = V->getType()->isFPOrFPVectorTy() ? ir.CreateFCmpOEQ(V, First) : ir.CreateICmpEQ(V, First);
    if (auto *VT = llvm::dyn_cast<llvm::FixedVectorType>(Eq->getType())) {
      llvm::Value *R = llvm::UndefValue::get(VT);
      for (unsigned i = 0; i < VT->getNumElements(); i++)
        R = ir.CreateInsertElement(R, air.CreateSIMDAllAny(ir.CreateExtractElement(Eq, (uint64_t)i), false), (uint64_t)i);
      return R;
    }
    return air.CreateSIMDAllAny(Eq, false);
  }

  auto *Value = *Operand;

  if (Value->getType()->isFPOrFPVectorTy()) {
    if (auto TyVec = dyn_cast<FixedVectorType>(Value->getType())) {
      if (TyVec->getElementType()->isFloatTy()) {
        Value = ir.CreateBitCast(Value, FixedVectorType::get(ir.getInt32Ty(), TyVec->getNumElements()));
      } else if (TyVec->getElementType()->isHalfTy()) {
        Value = ir.CreateBitCast(Value, FixedVectorType::get(ir.getInt16Ty(), TyVec->getNumElements()));
      } else {
        return unsupported("dxil: unhandled floating point type");
      }
    } else if (Value->getType()->isFloatTy()) {
      Value = ir.CreateBitCast(Value, ir.getInt32Ty());
    } else if (Value->getType()->isHalfTy()) {
      Value = ir.CreateBitCast(Value, ir.getInt16Ty());
    } else {
      return unsupported("dxil: unhandled floating point type");
    }
  }

  llvm::Value *ValueFirst = air.CreateSIMDBroadcastFirst(Value);

  auto *Result = ir.CreateICmpEQ(Value, ValueFirst);
  if (auto TyVec = dyn_cast<FixedVectorType>(Result->getType())) {
    llvm::Value *Ret = Constant::getNullValue(Result->getType());
    for (unsigned i = 0; i < TyVec->getNumElements(); i++) {
      Ret = ir.CreateInsertElement(Ret, air.CreateSIMDAllAny(ir.CreateExtractElement(Result, i), false), i);
    }
    return Ret;
  } else {
    return air.CreateSIMDAllAny(Result, false);
  }
}

llvm::Expected<llvm::Value *>
Converter::EmitMSAD(const CallInst &Call) {
  auto Ref = Get(Call.getArgOperand(1));
  if (!Ref)
    return Ref.takeError();
  auto Src = Get(Call.getArgOperand(2));
  if (!Src)
    return Src.takeError();
  auto Accum = Get(Call.getArgOperand(3));
  if (!Accum)
    return Accum.takeError();

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::ReadNone)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back((*Ref)->getType());
  Ops.push_back(*Ref);
  Tys.push_back((*Src)->getType());
  Ops.push_back(*Src);
  Tys.push_back((*Accum)->getType());
  Ops.push_back(*Accum);

  std::string FnName = "dxmt.msad";
  FnName += air.getTypeOverloadSuffix((*Ref)->getType());

  auto Fn = air.getModule()->getOrInsertFunction(FnName, FunctionType::get((*Accum)->getType(), Tys, false), Attrs);
  return ir.CreateCall(Fn, Ops);
}

llvm::Expected<llvm::Value *>
Converter::EmitBitfieldInsert(const CallInst &Call) {
  auto Src0 = Get(Call.getArgOperand(1));
  if (!Src0)
    return Src0.takeError();
  auto Src1 = Get(Call.getArgOperand(2));
  if (!Src1)
    return Src1.takeError();
  auto Src2 = Get(Call.getArgOperand(3));
  if (!Src2)
    return Src2.takeError();
  auto Src3 = Get(Call.getArgOperand(4));
  if (!Src3)
    return Src3.takeError();

  auto Width = ir.CreateAnd(*Src0, 0x1F);
  auto Offset = ir.CreateAnd(*Src1, 0X1F);
  auto Constant_1 = llvm::ConstantInt::get(Width->getType(), 1);
  auto Bitmask = ir.CreateShl(ir.CreateSub(ir.CreateShl(Constant_1, Width), Constant_1), Offset);

  return ir.CreateOr(ir.CreateAnd(ir.CreateShl(*Src2, Offset), Bitmask), ir.CreateAnd(*Src3, ir.CreateNot(Bitmask)));
}

llvm::Expected<llvm::Value *>
Converter::EmitCbufferLoad(const CallInst &Call) {
  auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
  if (!Handle)
    return Handle.takeError();
  auto Descriptor = ctx.binding.GetConstantBuffer(air, Handle->range_id, Handle->index);
  if (!Descriptor)
    return unsupported("dxil: no constant buffer descriptor for resource");
  auto ByteOffset = Get(Call.getArgOperand(2));
  if (!ByteOffset)
    return ByteOffset.takeError();
  auto Alignment = asU32(Call.getArgOperand(3));
  if (!Alignment)
    return unsupported("dxil: non-constant cbufferLoad alignment");

  auto *TyResult = MapType(Call.getType());
  auto AddrSpace = Descriptor->Pointer->getType()->getPointerAddressSpace();
  auto *PtrCast = ir.CreatePointerCast(
      ir.CreateGEP(
          ir.getInt8Ty(), ir.CreatePointerCast(Descriptor->Pointer, ir.getInt8PtrTy(AddrSpace)), {*ByteOffset}
      ),
      TyResult->getPointerTo(AddrSpace)
  );
  return ir.CreateAlignedLoad(TyResult, PtrCast, *Alignment ? Align(*Alignment) : Align());
}

void
Converter::FinalizeRayQueries(llvm::BasicBlock *return_bb) {
  if (rq_handles_.empty() || !return_bb)
    return;
  /* every path leaves through return_bb, which the caller fills with the epilogue afterwards */
  llvm::IRBuilder<> b(return_bb, return_bb->begin());
  for (auto *handle : rq_handles_) {
    auto dealloc = ctx.module.getOrInsertFunction(
        "air.deallocate_intersection_query.instancing.triangle_data",
        llvm::FunctionType::get(b.getVoidTy(), {handle->getType()}, false)
    );
    b.CreateCall(dealloc, {handle});
  }
}

llvm::StructType *
Converter::GetRayQueryType() {
  auto *existing = llvm::StructType::getTypeByName(ctx.llvm, "struct.metal::raytracing::intersection_query");
  if (existing)
    return existing;
  auto *iq_opaque = llvm::StructType::getTypeByName(ctx.llvm, "struct._intersection_query_t");
  if (!iq_opaque)
    iq_opaque = llvm::StructType::create(ctx.llvm, "struct._intersection_query_t");
  return llvm::StructType::create(ctx.llvm, {llvm::PointerType::get(iq_opaque, 0)},
                                  "struct.metal::raytracing::intersection_query");
}

Converter::RayQuerySlot *
Converter::ResolveRayQuerySlot(llvm::Value *HandleOperand) {
  auto it = rq_value_map_.find(HandleOperand);
  if (it != rq_value_map_.end() && it->second < rq_slots_.size())
    return &rq_slots_[it->second];
  if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(HandleOperand)) {
    uint32_t idx = ci->getZExtValue();
    if (idx < rq_slots_.size())
      return &rq_slots_[idx];
  }
  if (!rq_slots_.empty())
    return &rq_slots_[0];
  return nullptr;
}

llvm::Function *
Converter::GetOrDeclareRQFn(llvm::StringRef Name, llvm::Type *RetTy, llvm::ArrayRef<llvm::Type *> ArgTys) {
  if (auto *fn = ctx.module.getFunction(Name))
    return fn;
  auto *fty = llvm::FunctionType::get(RetTy, ArgTys, false);
  auto *fn = llvm::Function::Create(fty, llvm::GlobalValue::ExternalLinkage, Name, &ctx.module);
  fn->addFnAttr(llvm::Attribute::AlwaysInline);
  return fn;
}

llvm::Expected<llvm::Value *>
Converter::EmitRayQuery(const CallInst &Call, uint32_t OpId) {
  auto *rq_ty = GetRayQueryType();
  auto *rq_ptr_ty = rq_ty->getPointerTo(0);
  auto *i32_ty = ir.getInt32Ty();
  auto *i64_ty = ir.getInt64Ty();
  auto *i1_ty = ir.getInt1Ty();
  auto *f32_ty = ir.getFloatTy();

  if (OpId == kOpAllocateRayQuery) {
    auto ConstFlags = Get(Call.getArgOperand(1));
    if (!ConstFlags)
      return ConstFlags.takeError();
    llvm::IRBuilder<> entry_ir(&ctx.function->getEntryBlock(), ctx.function->getEntryBlock().getFirstInsertionPt());
    RayQuerySlot slot;
    slot.iq = entry_ir.CreateAlloca(rq_ty, nullptr, "rq.iq");
    slot.const_flags = entry_ir.CreateAlloca(i32_ty, nullptr, "rq.cflags");
    slot.eff_flags = entry_ir.CreateAlloca(i32_ty, nullptr, "rq.eflags");
    slot.sidecar = entry_ir.CreateAlloca(i64_ty, nullptr, "rq.sidecar");

    /* Metal intersection queries are opaque objects the GPU compiler creates with
       air.allocate_intersection_query (and frees with air.deallocate_intersection_query); the
       runtime's intersection_query struct only wraps that handle. */
    {
      auto *iq_opaque_ptr = rq_ty->getElementType(0);
      auto alloc_fn = ctx.module.getOrInsertFunction(
          "air.allocate_intersection_query.instancing.triangle_data", llvm::FunctionType::get(iq_opaque_ptr, {}, false)
      );
      auto *handle = entry_ir.CreateCall(alloc_fn, {}, "rq.handle");
      entry_ir.CreateStore(handle, entry_ir.CreateStructGEP(rq_ty, slot.iq, 0));
      rq_handles_.push_back(handle);
    }
    ir.CreateStore(*ConstFlags, slot.const_flags);
    ir.CreateStore(*ConstFlags, slot.eff_flags);
    ir.CreateStore(ir.getInt64(0), slot.sidecar);

    uint32_t idx = static_cast<uint32_t>(rq_slots_.size());
    rq_slots_.push_back(slot);
    llvm::Value *ret_id = ir.getInt32(idx);
    rq_value_map_[&Call] = idx;
    return ret_id;
  }

  auto *slot = ResolveRayQuerySlot(Call.getArgOperand(1));
  if (!slot)
    return unsupported("dxil: invalid RayQuery handle");

  if (OpId == kOpRayQuery_TraceRayInline) {
    auto Handle = ResolveHandleOperand(Call.getArgOperand(2));
    if (!Handle)
      return Handle.takeError();
    auto Buf = ctx.binding.GetSRVBuffer(air, Handle->range_id, Handle->index);
    if (!Buf)
      return unsupported("dxil: no acceleration structure SRV descriptor");
    llvm::Value *tlas_va = ir.CreatePtrToInt(Buf->Pointer, i64_ty);

    auto DynFlags = Get(Call.getArgOperand(3));
    auto Mask = Get(Call.getArgOperand(4));
    auto Ox = Get(Call.getArgOperand(5));
    auto Oy = Get(Call.getArgOperand(6));
    auto Oz = Get(Call.getArgOperand(7));
    auto TMin = Get(Call.getArgOperand(8));
    auto Dx = Get(Call.getArgOperand(9));
    auto Dy = Get(Call.getArgOperand(10));
    auto Dz = Get(Call.getArgOperand(11));
    auto TMax = Get(Call.getArgOperand(12));
    if (!DynFlags || !Mask || !Ox || !Oy || !Oz || !TMin || !Dx || !Dy || !Dz || !TMax)
      return unsupported("dxil: invalid TraceRayInline operands");

    llvm::Value *cflags = ir.CreateLoad(i32_ty, slot->const_flags);
    llvm::Value *eflags = ir.CreateOr(cflags, *DynFlags);
    ir.CreateStore(eflags, slot->eff_flags);

    llvm::Value *va_tbl = ctx.resource.rt_va_table
                              ? ctx.resource.rt_va_table
                              : llvm::ConstantPointerNull::get(i64_ty->getPointerTo(1));
    auto *fn = GetOrDeclareRQFn(
        "dxmt.rq.trace", i64_ty,
        {rq_ptr_ty, va_tbl->getType(), i64_ty, i32_ty, i32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty}
    );
    llvm::Value *sidecar_va = ir.CreateCall(
        fn, {slot->iq, va_tbl, tlas_va, eflags, *Mask, *Ox, *Oy, *Oz, *TMin, *Dx, *Dy, *Dz, *TMax}
    );
    ir.CreateStore(sidecar_va, slot->sidecar);
    return (llvm::Value *)nullptr;
  }

  auto call0 = [&](llvm::StringRef name, llvm::Type *ret_ty) -> llvm::Value * {
    auto *fn = GetOrDeclareRQFn(name, ret_ty, {rq_ptr_ty});
    return ir.CreateCall(fn, {slot->iq});
  };
  auto call1 = [&](llvm::StringRef name, llvm::Type *ret_ty, llvm::Value *a1) -> llvm::Expected<llvm::Value *> {
    auto v = Get(a1);
    if (!v)
      return v.takeError();
    llvm::Value *arg = *v;
    if (arg->getType() == ir.getInt8Ty())
      arg = ir.CreateZExt(arg, i32_ty);
    auto *fn = GetOrDeclareRQFn(name, ret_ty, {rq_ptr_ty, arg->getType()});
    return ir.CreateCall(fn, {slot->iq, arg});
  };
  auto call2 = [&](llvm::StringRef name, llvm::Type *ret_ty, llvm::Value *a1, llvm::Value *a2) -> llvm::Expected<llvm::Value *> {
    auto v1 = Get(a1);
    auto v2 = Get(a2);
    if (!v1 || !v2)
      return unsupported("dxil: invalid RayQuery matrix operand");
    llvm::Value *x1 = (*v1)->getType()->isIntegerTy(8) ? ir.CreateZExt(*v1, i32_ty) : *v1;
    llvm::Value *x2 = (*v2)->getType()->isIntegerTy(8) ? ir.CreateZExt(*v2, i32_ty) : *v2;
    auto *fn = GetOrDeclareRQFn(name, ret_ty, {rq_ptr_ty, i32_ty, i32_ty});
    return ir.CreateCall(fn, {slot->iq, x1, x2});
  };

  switch (OpId) {
  case kOpRayQuery_Proceed:
    return call0("dxmt.rq.proceed", i1_ty);
  case kOpRayQuery_Abort:
    call0("dxmt.rq.abort", ir.getVoidTy());
    return (llvm::Value *)nullptr;
  case kOpRayQuery_CommitNonOpaqueTriangleHit:
    call0("dxmt.rq.commit_tri", ir.getVoidTy());
    return (llvm::Value *)nullptr;
  case kOpRayQuery_CommitProceduralPrimitiveHit:
    return call1("dxmt.rq.commit_proc", ir.getVoidTy(), Call.getArgOperand(2));
  case kOpRayQuery_CommittedStatus:
    return call0("dxmt.rq.committed_status", i32_ty);
  case kOpRayQuery_CandidateType:
    return call0("dxmt.rq.candidate_type", i32_ty);
  case kOpRayQuery_CandidateProceduralPrimitiveNonOpaque:
    return call0("dxmt.rq.cand_proc_non_opaque", i1_ty);
  case kOpRayQuery_RayFlags:
    return ir.CreateLoad(i32_ty, slot->eff_flags);
  case kOpRayQuery_WorldRayOrigin:
    return call1("dxmt.rq.world_origin", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_WorldRayDirection:
    return call1("dxmt.rq.world_dir", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_RayTMin:
    return call0("dxmt.rq.tmin", f32_ty);
  case kOpRayQuery_CandidateTriangleRayT:
    return call0("dxmt.rq.cand_t", f32_ty);
  case kOpRayQuery_CommittedRayT:
    return call0("dxmt.rq.comm_t", f32_ty);
  case kOpRayQuery_CandidateInstanceIndex:
    return call0("dxmt.rq.cand_inst_idx", i32_ty);
  case kOpRayQuery_CandidateInstanceID:
    return call0("dxmt.rq.cand_inst_id", i32_ty);
  case kOpRayQuery_CandidateGeometryIndex:
    return call0("dxmt.rq.cand_geom_idx", i32_ty);
  case kOpRayQuery_CandidatePrimitiveIndex:
    return call0("dxmt.rq.cand_prim_idx", i32_ty);
  case kOpRayQuery_CommittedInstanceIndex:
    return call0("dxmt.rq.comm_inst_idx", i32_ty);
  case kOpRayQuery_CommittedInstanceID:
    return call0("dxmt.rq.comm_inst_id", i32_ty);
  case kOpRayQuery_CommittedGeometryIndex:
    return call0("dxmt.rq.comm_geom_idx", i32_ty);
  case kOpRayQuery_CommittedPrimitiveIndex:
    return call0("dxmt.rq.comm_prim_idx", i32_ty);
  case kOpRayQuery_CandidateObjectRayOrigin:
    return call1("dxmt.rq.cand_obj_origin", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_CandidateObjectRayDirection:
    return call1("dxmt.rq.cand_obj_dir", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_CommittedObjectRayOrigin:
    return call1("dxmt.rq.comm_obj_origin", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_CommittedObjectRayDirection:
    return call1("dxmt.rq.comm_obj_dir", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_CandidateTriangleBarycentrics:
    return call1("dxmt.rq.cand_bary", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_CommittedTriangleBarycentrics:
    return call1("dxmt.rq.comm_bary", f32_ty, Call.getArgOperand(2));
  case kOpRayQuery_CandidateTriangleFrontFace:
    return call0("dxmt.rq.cand_front_face", i1_ty);
  case kOpRayQuery_CommittedTriangleFrontFace:
    return call0("dxmt.rq.comm_front_face", i1_ty);
  case kOpRayQuery_CandidateInstanceContributionToHitGroupIndex: {
    llvm::Value *sc = ir.CreateLoad(i64_ty, slot->sidecar);
    auto *fn = GetOrDeclareRQFn("dxmt.rq.cand_contrib", i32_ty, {rq_ptr_ty, i64_ty});
    return ir.CreateCall(fn, {slot->iq, sc});
  }
  case kOpRayQuery_CommittedInstanceContributionToHitGroupIndex: {
    llvm::Value *sc = ir.CreateLoad(i64_ty, slot->sidecar);
    auto *fn = GetOrDeclareRQFn("dxmt.rq.comm_contrib", i32_ty, {rq_ptr_ty, i64_ty});
    return ir.CreateCall(fn, {slot->iq, sc});
  }
  case kOpRayQuery_CandidateObjectToWorld3x4:
    return call2("dxmt.rq.cand_o2w", f32_ty, Call.getArgOperand(2), Call.getArgOperand(3));
  case kOpRayQuery_CandidateWorldToObject3x4:
    return call2("dxmt.rq.cand_w2o", f32_ty, Call.getArgOperand(2), Call.getArgOperand(3));
  case kOpRayQuery_CommittedObjectToWorld3x4:
    return call2("dxmt.rq.comm_o2w", f32_ty, Call.getArgOperand(2), Call.getArgOperand(3));
  case kOpRayQuery_CommittedWorldToObject3x4:
    return call2("dxmt.rq.comm_w2o", f32_ty, Call.getArgOperand(2), Call.getArgOperand(3));
  default:
    return unsupported("dxil: unhandled RayQuery op");
  }
}


llvm::Expected<llvm::Value *>
Converter::EmitCreateHandleForLib(CallInst &Call) {
  auto Resolved = resolve_create_handle_for_lib(Call.getArgOperand(1), entry);
  if (!Resolved)
    return Resolved.takeError();
  auto [Key, IndexValue] = *Resolved;
  /* the handle index is the absolute register, like createHandleFromBinding */
  uint32_t lower = 0;
  for (auto &res : entry.resources)
    if (res.id == Key.second && (uint8_t)res.resource_class == Key.first)
      lower = res.lower_bound;
  llvm::Value *Index = ir.getInt32(lower);
  if (IndexValue) {
    auto Offset = Get(const_cast<llvm::Value *>(IndexValue));
    if (!Offset)
      return Offset.takeError();
    llvm::Value *Off = *Offset;
    if (Off->getType() != ir.getInt32Ty())
      Off = ir.CreateIntCast(Off, ir.getInt32Ty(), false);
    Index = ir.CreateAdd(Index, Off);
  }
  handles_[&Call] = HandleInfo{(ResourceClass)Key.first, Key.second, Index, false};
  return (llvm::Value *)nullptr;
}

llvm::Expected<llvm::Value *>
Converter::EmitRaytracingOp(const CallInst &Call, uint32_t OpId) {
  auto &res = ctx.resource;
  if (!res.rt_state)
    return unsupported("dxil: ray tracing system value outside of a ray tracing shader");
  auto *i32_ty = ir.getInt32Ty();
  auto *i64_ty = ir.getInt64Ty();
  auto *f32_ty = ir.getFloatTy();
  auto *i1_ty = ir.getInt1Ty();
  auto *st_ty = res.rt_state->getType();
  auto *void_ty = ir.getVoidTy();
  auto *thread_i8 = ir.getInt8PtrTy(0);

  auto u32_operand = [&](unsigned i) -> llvm::Expected<llvm::Value *> {
    auto v = Get(Call.getArgOperand(i));
    if (!v)
      return v.takeError();
    llvm::Value *x = *v;
    if (x->getType() != i32_ty)
      x = ir.CreateIntCast(x, i32_ty, false);
    return x;
  };
  auto get0 = [&](const char *name, llvm::Type *ret) -> llvm::Value * {
    return ir.CreateCall(GetOrDeclareRQFn(name, ret, {st_ty}), {res.rt_state});
  };
  auto get1 = [&](const char *name, llvm::Type *ret, unsigned op) -> llvm::Expected<llvm::Value *> {
    auto c = u32_operand(op);
    if (!c)
      return c.takeError();
    return ir.CreateCall(GetOrDeclareRQFn(name, ret, {st_ty, i32_ty}), {res.rt_state, *c});
  };
  auto get2 = [&](const char *name, llvm::Type *ret) -> llvm::Expected<llvm::Value *> {
    auto r = u32_operand(1);
    auto c = u32_operand(2);
    if (!r || !c)
      return unsupported("dxil: invalid matrix operand");
    return ir.CreateCall(GetOrDeclareRQFn(name, ret, {st_ty, i32_ty, i32_ty}), {res.rt_state, *r, *c});
  };
  /* the five values every RT runtime call that may invoke another RT function needs */
  auto common_args = [&]() -> llvm::SmallVector<llvm::Value *, 8> {
    return {res.rt_state, res.rt_global_rootsig, res.rt_static_samplers, res.rt_va_table, res.rt_vft_wrap};
  };
  auto common_types = [&]() -> llvm::SmallVector<llvm::Type *, 8> {
    return {st_ty, res.rt_global_rootsig->getType(), res.rt_static_samplers->getType(), res.rt_va_table->getType(),
            res.rt_vft_wrap->getType()};
  };
  auto as_thread_i8 = [&](unsigned op) -> llvm::Expected<llvm::Value *> {
    auto v = Get(Call.getArgOperand(op));
    if (!v)
      return v.takeError();
    return ir.CreatePointerCast(*v, thread_i8);
  };

  switch (OpId) {
  case kOpInstanceID:
    return get0("dxmt.rt.inst_id", i32_ty);
  case kOpInstanceIndex:
    return get0("dxmt.rt.inst_idx", i32_ty);
  case kOpHitKind:
    return get0("dxmt.rt.hit_kind", i32_ty);
  case kOpRayFlags:
    return get0("dxmt.rt.ray_flags", i32_ty);
  case kOpPrimitiveIndex:
    return get0("dxmt.rt.prim_idx", i32_ty);
  case kOpGeometryIndex:
    return get0("dxmt.rt.geom_idx", i32_ty);
  case kOpRayTMin:
    return get0("dxmt.rt.tmin", f32_ty);
  case kOpRayTCurrent:
    return get0("dxmt.rt.tcur", f32_ty);
  case kOpDispatchRaysIndex:
    return get1("dxmt.rt.dispatch_idx", i32_ty, 1);
  case kOpDispatchRaysDimensions:
    return get1("dxmt.rt.dispatch_dim", i32_ty, 1);
  case kOpWorldRayOrigin:
    return get1("dxmt.rt.world_origin", f32_ty, 1);
  case kOpWorldRayDirection:
    return get1("dxmt.rt.world_dir", f32_ty, 1);
  case kOpObjectRayOrigin:
    return get1("dxmt.rt.obj_origin", f32_ty, 1);
  case kOpObjectRayDirection:
    return get1("dxmt.rt.obj_dir", f32_ty, 1);
  case kOpObjectToWorld:
    return get2("dxmt.rt.o2w", f32_ty);
  case kOpWorldToObject:
    return get2("dxmt.rt.w2o", f32_ty);
  case kOpIgnoreHit:
    ir.CreateCall(GetOrDeclareRQFn("dxmt.rt.ignore_hit", void_ty, {st_ty}), {res.rt_state});
    return (llvm::Value *)nullptr;
  case kOpAcceptHitAndEndSearch:
    ir.CreateCall(GetOrDeclareRQFn("dxmt.rt.accept_hit", void_ty, {st_ty}), {res.rt_state});
    return (llvm::Value *)nullptr;
  case kOpTraceRay: {
    auto Handle = ResolveHandleOperand(Call.getArgOperand(1));
    if (!Handle)
      return Handle.takeError();
    auto Buf = ctx.binding.GetSRVBuffer(air, Handle->range_id, Handle->index);
    if (!Buf)
      return unsupported("dxil: no acceleration structure SRV descriptor for TraceRay");
    llvm::Value *tlas_va = ir.CreatePtrToInt(Buf->Pointer, i64_ty);
    llvm::SmallVector<llvm::Value *, 24> args = common_args();
    args.push_back(tlas_va);
    for (unsigned op = 2; op <= 6; op++) {
      auto v = u32_operand(op);
      if (!v)
        return v.takeError();
      args.push_back(*v);
    }
    for (unsigned op = 7; op <= 14; op++) {
      auto v = Get(Call.getArgOperand(op));
      if (!v)
        return v.takeError();
      args.push_back(*v);
    }
    auto payload = as_thread_i8(15);
    if (!payload)
      return payload.takeError();
    args.push_back(*payload);
    /* the payload's size: the intersector path copies it into the ray payload the intersection function sees */
    uint32_t payload_bytes = ~0u;
    if (auto *pt = llvm::dyn_cast<llvm::PointerType>(Call.getArgOperand(15)->getType()))
      payload_bytes = (uint32_t)ctx.module.getDataLayout().getTypeAllocSize(MapType(pt->getNonOpaquePointerElementType()));
    args.push_back(ir.getInt32(payload_bytes));
    args.push_back(ir.getInt32(res.rt_nested_trace ? 1 : 0));
    auto types = common_types();
    types.append({i64_ty, i32_ty, i32_ty, i32_ty, i32_ty, i32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty, f32_ty,
                  f32_ty, thread_i8, i32_ty, i32_ty});
    ir.CreateCall(GetOrDeclareRQFn("dxmt.rt.trace_ray", void_ty, types), args);
    return (llvm::Value *)nullptr;
  }
  case kOpReportHit: {
    auto THit = Get(Call.getArgOperand(1));
    auto Kind = u32_operand(2);
    if (!THit || !Kind)
      return unsupported("dxil: invalid ReportHit operands");
    auto attr = as_thread_i8(3);
    if (!attr)
      return attr.takeError();
    auto *attr_ty = Call.getArgOperand(3)->getType();
    uint32_t attr_bytes = 0;
    if (auto *pt = llvm::dyn_cast<llvm::PointerType>(attr_ty))
      attr_bytes = (uint32_t)ctx.module.getDataLayout().getTypeAllocSize(MapType(pt->getNonOpaquePointerElementType()));
    llvm::SmallVector<llvm::Value *, 12> args = common_args();
    args.append({*THit, *Kind, *attr, ir.getInt32(attr_bytes)});
    auto types = common_types();
    types.append({f32_ty, i32_ty, thread_i8, i32_ty});
    return ir.CreateCall(GetOrDeclareRQFn("dxmt.rt.report_hit", i1_ty, types), args);
  }
  case kOpCallShader: {
    auto Index = u32_operand(1);
    if (!Index)
      return Index.takeError();
    auto param = as_thread_i8(2);
    if (!param)
      return param.takeError();
    llvm::SmallVector<llvm::Value *, 8> args = common_args();
    args.append({*Index, *param});
    auto types = common_types();
    types.append({i32_ty, thread_i8});
    ir.CreateCall(GetOrDeclareRQFn("dxmt.rt.call_shader", void_ty, types), args);
    return (llvm::Value *)nullptr;
  }
  default:
    break;
  }
  return unsupported("dxil: unsupported ray tracing operation " + std::to_string(OpId));
}

} // namespace dxmt::dxil
