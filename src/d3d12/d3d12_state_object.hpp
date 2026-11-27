#pragma once
#include <string>

#include "Metal.hpp"
#include "d3d12_device.hpp"

namespace dxmt {

/* a ray tracing pipeline (or collection): see d3d12_state_object.cpp */
class MTLD3D12StateObject : public ID3D12StateObject {
public:
  WMT::Reference<WMT::ComputePipelineState> pso;
  WMT::Reference<WMT::VisibleFunctionTable> vft;
  uint64_t vft_resource_id = 0;
  WMT::Reference<WMT::IntersectionFunctionTable> isect_table;
  uint64_t isect_table_resource_id = 0;
  uint32_t rt_flags = 0; /* DXMTRTVFTWrap::flags */
  std::string debug_raygens; /* ray generation export names, for debug dumps */
};

/* buffer slots of the ray generation launcher kernel (0/1/27 as for compute shaders) */
constexpr uint32_t kRTDispatchVFTSlot = 25;
constexpr uint32_t kRTDispatchArgsSlot = 26;

/* must match DXMTRTVFTWrap in air_rt_runtime.metal: the function tables travel as an argument buffer */
struct RTFunctionTables {
  uint64_t vft_resource_id;
  uint64_t isect_table_resource_id;
  uint32_t flags;
  uint32_t pad[3];
};

/* must match DXMTRTDispatchArgs in air_rt_runtime.metal */
struct RTDispatchArgs {
  uint64_t raygen_record_addr;
  uint64_t miss_start_addr;
  uint64_t miss_size;
  uint64_t miss_stride;
  uint64_t hitgroup_start_addr;
  uint64_t hitgroup_size;
  uint64_t hitgroup_stride;
  uint64_t callable_start_addr;
  uint64_t callable_size;
  uint64_t callable_stride;
  uint32_t width, height, depth, pad;
};

HRESULT
CreateStateObject(MTLD3D12Device *pDevice, const D3D12_STATE_OBJECT_DESC *pDesc, REFIID riid, void **ppStateObject);

/* the new state object keeps the existing one's shaders and identifiers and adds the new subobjects */
HRESULT
AddToStateObject(
    MTLD3D12Device *pDevice, const D3D12_STATE_OBJECT_DESC *pAddition, ID3D12StateObject *pExisting, REFIID riid,
    void **ppNewStateObject
);

} // namespace dxmt
