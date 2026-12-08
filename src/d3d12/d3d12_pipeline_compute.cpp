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

#include "Metal.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include <cstring>
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include <atomic>
#include <cstdio>
#include <string_view>

namespace dxmt {

class MTLD3D12ComputePipelineStateImpl : public MTLD3D12Pageable<MTLD3D12ComputePipelineState> {

  MTL_SHADER_REFLECTION ref_cs;

public:
  MTLD3D12ComputePipelineStateImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12ComputePipelineState>(pDevice) {
    IsComputePipelineState = 1;
  }

  HRESULT
  Initialize(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc) {
    if (pDesc && pDesc->CS.pShaderBytecode) {
      uint64_t h = 0xcbf29ce484222325ull;
      auto *b = static_cast<const uint8_t *>(pDesc->CS.pShaderBytecode);
      for (SIZE_T i = 0; i < pDesc->CS.BytecodeLength; i++)
        h = (h * 0x100000001b3ull) ^ b[i];
      debug_hash = h;
      if (auto dir = env::getEnvVar("DXMT_CS_DUMP"); !dir.empty()) {
        auto path = str::format(dir, "cs_", std::hex, h, ".dxbc");
        if (FILE *f = fopen(path.c_str(), "wb")) {
          fwrite(b, 1, pDesc->CS.BytecodeLength, f);
          fclose(f);
        }
      }
    }

    SM50Shader shader_cs;
    SM50Error sm50_err;

    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    if (pDesc->pRootSignature) {
      rootsig.bytecode_length = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->GetBlob(&rootsig.bytecode);
    } else {
      rootsig.bytecode = pDesc->CS.pShaderBytecode;
      rootsig.bytecode_length = pDesc->CS.BytecodeLength;
    }
    rootsig.next = nullptr;

    SM50_SHADER_COMMON_DATA common;
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = device_->GetShaderMetalVersion();
    common.next = &rootsig;

    if (HRESULT hr = InitializeShader(pDesc->CS, &shader_cs, &ref_cs); FAILED(hr))
      return hr;

    threadgroup_size = {ref_cs.ThreadgroupSize[0], ref_cs.ThreadgroupSize[1], ref_cs.ThreadgroupSize[2]};
    /* stores / atomics are ordered before the next dispatch (see PreDispatch): the title issues no barrier for them */
    writes_buffers = ref_cs.WritesUAV != 0;

    SM50ShaderBitcode cs_bitcode;

    if (SM50Compile(shader_cs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&common, "cs_main", &cs_bitcode, &sm50_err)) {
      ERR("Failed to compile cs shader: ", SM50GetErrorMessageString(sm50_err));
      return E_FAIL;
    }

    SM50_COMPILED_BITCODE cs_bitcode_compiled;

    SM50GetCompiledBitcode(cs_bitcode, &cs_bitcode_compiled);

    auto cs_data = WMT::MakeDispatchData(cs_bitcode_compiled.Data, cs_bitcode_compiled.Size);
    /* debug: DXMT_AIR_DUMP=C:\dir\ saves every compiled compute metallib */
    if (static std::string dump_dir = env::getEnvVar("DXMT_AIR_DUMP"); !dump_dir.empty()) {
      static std::atomic<uint32_t> n{0};
      auto path = str::format(dump_dir, "cs", n.fetch_add(1), "_", std::hex, debug_hash, ".metallib");
      if (FILE *f = fopen(path.c_str(), "wb")) {
        fwrite(cs_bitcode_compiled.Data, 1, cs_bitcode_compiled.Size, f);
        fclose(f);
      }
    }

    auto metal = device_->GetMTLDevice();

    WMT::Reference<WMT::Error> err;

    auto cs_lib = metal.newLibrary(cs_data, err);

    auto cs_func = cs_lib.newFunction("cs_main");

    // PSO
    {
      WMTComputePipelineInfo info;
      WMT::InitializeComputePipelineInfo(info);
      info.compute_function = cs_func;
      info.support_indirect_command_buffers = true;

      pso = metal.newComputePipelineState(info, err);
      if (!pso) {
        ERR("Failed to create compute PSO: ", err.description().getUTF8String());
        return E_FAIL;
      }
      /* debug: DXMT_PSO_OCCUPANCY=1 logs how many threads per threadgroup the compiled kernel allows (register use) */
      static bool occupancy_log = env::getEnvVar("DXMT_PSO_OCCUPANCY") == "1";
      if (occupancy_log)
        WARN("CreateComputePipelineState: max threads per group ", pso.maxTotalThreadsPerThreadgroup());
    }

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
      WARN("D3D12ComputePipelineState: Unknown interface query ", str::format(riid));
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
};

HRESULT
CreateComputePipelineState(
    MTLD3D12Device *pDevice, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
) {
  auto pso = Com(new MTLD3D12ComputePipelineStateImpl(pDevice));
  HRESULT hr = pso->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  return pso->QueryInterface(riid, ppPipelineState);
};

} // namespace dxmt