#pragma once

#include "airconv_public.h"

#include "llvm/Support/Error.h"

#include <cstddef>

namespace llvm {
class BasicBlock;
class Function;
class LLVMContext;
class Module;
} // namespace llvm

namespace dxmt::dxbc {
struct context;
class IOHelper;
class SM50ShaderInternal;
} // namespace dxmt::dxbc

namespace dxmt::dxil {

struct EntryPoint;

int initialize(
    const void *pDxilBlob, size_t DxilBlobSize, sm50_shader_t *ppShader, MTL_SHADER_REFLECTION *pRefl,
    sm50_error_t *ppError
);

llvm::Expected<llvm::BasicBlock *>
convert_basicblocks(const dxil::EntryPoint &entry, dxmt::dxbc::context &ctx, llvm::BasicBlock *return_bb);

/* the varying link table of a pixel shader (SM50GetVaryingLink): false if it cannot be built */
bool fill_varying_link(dxmt::dxbc::SM50ShaderInternal *ps, SM50_SHADER_VARYING_LINK_DATA *out);

/* DXIL libraries (lib_6_3+): list the exported ray tracing shaders */
llvm::Error inspect_raytracing_library(
    const void *pDxilBlob, size_t DxilBlobSize, SM50_RT_EXPORT_INFO *pExportsOut, uint32_t *pExportCountInOut
);

/* compile one export into a [[visible]] function named FunctionName with the RT runtime calling convention
   (thread uchar *state, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap) */
llvm::Error compile_raytracing_export(
    const void *pDxilBlob, size_t DxilBlobSize, const SM50_SHADER_RT_EXPORT_DATA *pArgs, const char *FunctionName,
    llvm::LLVMContext &context, llvm::Module &module, bool &uses_ray_query
);

} // namespace dxmt::dxil
