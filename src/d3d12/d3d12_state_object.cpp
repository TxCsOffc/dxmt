/*
 * DXR 1.0 / 1.1 ray tracing pipeline state objects on Metal.
 *
 * Every exported ray tracing shader of the DXIL libraries is compiled by airconv into a Metal [[visible]] function
 * with the RT runtime calling convention (see airconv/shaders/air_rt_runtime.metal). A pipeline links them all
 * to a small compute kernel (dxmt_rt_dispatch) that runs the ray generation shader of DispatchRays; TraceRay,
 * CallShader and ReportHit call the other functions through a visible function table.
 *
 * Shader identifiers (32 bytes) hold the function table indices (+1) the runtime reads from shader records:
 *   [0] state object tag, [1] closest hit, [2] any hit, [3] ray generation / miss / callable, [4] intersection,
 *   [5] shader kind.
 */

#include "d3d12_state_object.hpp"
#include "Metal.hpp"
#include "airconv_public.h"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_live.hpp"
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace dxmt {

namespace {

/* keep in sync with DXMTRTDispatchArgs / DXMTRTThreadState / DXMTRTVFTWrap in air_rt_runtime.metal */
const char kDispatchKernelSource[] = R"(
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct DXMTRTDispatchArgs {
  ulong raygen_record_addr;
  ulong miss_start_addr;
  ulong miss_size;
  ulong miss_stride;
  ulong hitgroup_start_addr;
  ulong hitgroup_size;
  ulong hitgroup_stride;
  ulong callable_start_addr;
  ulong callable_size;
  ulong callable_stride;
  uint width;
  uint height;
  uint depth;
  uint _pad;
};

struct DXMTRTVFTWrap {
  visible_function_table<void(thread uchar *, constant void *, constant ulong *, device const ulong *, constant void *)> fn_table;
  intersection_function_table<triangle_data, instancing, world_space_data> isect_table;
  uint flags;
  uint _pad[3];
};

#define DXMT_RT_ISECT_PAYLOAD_MAX 16u

struct DXMTRTIsectPayload {
  ulong global_rs;
  ulong static_samplers;
  ulong va_table;
  ulong vft_wrap;
  ulong hit_start, hit_stride, hit_end;
  ulong sidecar;
  ulong sbt_args;
  uint ray_contrib_off, geom_mult, ray_flags, payload_words;
  uint dispatch_id[3];
  float tmin;
  uint dispatch_dim[3];
  uint _pad;
  float ray_origin[3];
  float _pad1;
  float ray_dir[3];
  float _pad2;
  uint payload[DXMT_RT_ISECT_PAYLOAD_MAX / 4u];
};

struct alignas(16) DXMTRTThreadState {
  uint dispatch_id[3];
  uint _pad0;
  uint dispatch_dim[3];
  uint _pad1;
  float ray_origin[3];
  float tmin;
  float ray_dir[3];
  float tmax;
  float obj_origin[3];
  uint ray_flags;
  float obj_dir[3];
  uint hit_kind;
  uint prim_idx;
  uint geom_idx;
  uint inst_idx;
  uint inst_id;
  uint inst_contrib;
  uint status_flags;
  uint active_ahit_fn;
  float proc_best_t;
  float o2w[12];
  float w2o[12];
  ulong record_ptr;
  ulong sbt_args_ptr;
  thread uchar *payload_ptr;
  thread uchar *attrib_ptr;
  float proc_attr[8]; /* D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES = 32 */
};

struct DXMTRTIsectResult {
  bool accept [[accept_intersection]];
  bool continue_search [[continue_search]];
};

/* Every non-opaque triangle the intersector finds: runs the hit group's any hit shader, if it has one, with the
   hit state it reads (identifier word 6) and returns its verdict (IgnoreHit / AcceptHitAndEndSearch). */
[[intersection(triangle, triangle_data, instancing, world_space_data)]]
DXMTRTIsectResult dxmt_rt_isect_tri(
    uint prim [[primitive_id]], uint inst [[instance_id]], uint user_inst [[user_instance_id]], uint geom [[geometry_id]],
    float2 bary [[barycentric_coord]], float dist [[distance]], bool front [[front_facing]],
    float4x3 o2w [[object_to_world_transform]], float4x3 w2o [[world_to_object_transform]],
    ray_data DXMTRTIsectPayload &p [[payload]]) {
  DXMTRTIsectResult r;
  r.accept = true;
  r.continue_search = true;
  if (!p.hit_start)
    return r;
  device const uint *sidecar = reinterpret_cast<device const uint *>(p.sidecar);
  uint contrib = p.sidecar ? sidecar[inst] : 0u;
  ulong rec = p.hit_start + (ulong(p.ray_contrib_off) + ulong(p.geom_mult) * ulong(geom) + ulong(contrib)) * p.hit_stride;
  if (p.hit_end && rec + 32ul > p.hit_end)
    return r;
  device const uint *rec_u = reinterpret_cast<device const uint *>(rec);
  uint ahit_fn = rec_u[2];
  if (!ahit_fn)
    return r;
  uint uses = rec_u[6] & 0xffffu;

  DXMTRTThreadState st;
  for (uint c = 0; c < 3u; c++) {
    st.dispatch_id[c] = p.dispatch_id[c];
    st.dispatch_dim[c] = p.dispatch_dim[c];
    st.ray_origin[c] = p.ray_origin[c];
    st.ray_dir[c] = p.ray_dir[c];
  }
  st._pad0 = 1u;
  st.tmin = p.tmin;
  st.tmax = dist;
  st.ray_flags = p.ray_flags;
  st.hit_kind = front ? 254u : 255u;
  st.prim_idx = prim;
  st.geom_idx = geom;
  st.inst_idx = inst;
  st.inst_id = user_inst;
  st.inst_contrib = contrib;
  st.status_flags = 1u; /* DXMT_RT_AHIT_ACCEPT */
  st.active_ahit_fn = 0u;
  st.proc_best_t = dist;
  if (uses & 0x3u) { /* DXMT_RT_USES_OBJECT_TRANSFORMS | DXMT_RT_USES_OBJECT_RAY */
    float3 coo = w2o * float4(p.ray_origin[0], p.ray_origin[1], p.ray_origin[2], 1.0f);
    float3 cod = w2o * float4(p.ray_dir[0], p.ray_dir[1], p.ray_dir[2], 0.0f);
    st.obj_origin[0] = coo.x; st.obj_origin[1] = coo.y; st.obj_origin[2] = coo.z;
    st.obj_dir[0] = cod.x; st.obj_dir[1] = cod.y; st.obj_dir[2] = cod.z;
    for (uint row = 0; row < 3u; row++)
      for (uint col = 0; col < 4u; col++) {
        st.o2w[row * 4u + col] = o2w[col][row];
        st.w2o[row * 4u + col] = w2o[col][row];
      }
  }
  st.record_ptr = rec + 32ul;
  st.sbt_args_ptr = p.sbt_args;
  uint pl[DXMT_RT_ISECT_PAYLOAD_MAX / 4u];
  uint words = (uses & 0x80u) ? p.payload_words : 0u; /* DXMT_RT_USES_PAYLOAD */
  for (uint i = 0; i < words; i++)
    pl[i] = p.payload[i];
  float attr[2] = {bary.x, bary.y};
  st.payload_ptr = reinterpret_cast<thread uchar *>(pl);
  st.attrib_ptr = reinterpret_cast<thread uchar *>(attr);
  constant DXMTRTVFTWrap *w = reinterpret_cast<constant DXMTRTVFTWrap *>(p.vft_wrap);
  w->fn_table[ahit_fn - 1u](reinterpret_cast<thread uchar *>(&st), reinterpret_cast<constant void *>(p.global_rs),
                            reinterpret_cast<constant ulong *>(p.static_samplers),
                            reinterpret_cast<device const ulong *>(p.va_table), reinterpret_cast<constant void *>(p.vft_wrap));
  for (uint i = 0; i < words; i++)
    p.payload[i] = pl[i];
  r.accept = (st.status_flags & 1u) != 0u;
  r.continue_search = (st.status_flags & 2u) == 0u; /* DXMT_RT_TERMINATE */
  return r;
}

kernel void dxmt_rt_dispatch(
    constant uchar *global_rs [[buffer(0)]], constant ulong *static_samplers [[buffer(1)]],
    constant DXMTRTVFTWrap *vft [[buffer(25)]], device const DXMTRTDispatchArgs *args [[buffer(26)]],
    device const ulong *va_table [[buffer(27)]], uint3 tid [[thread_position_in_grid]]) {
  if (tid.x >= args->width || tid.y >= args->height || tid.z >= args->depth)
    return;
  DXMTRTThreadState st = {};
  st.dispatch_id[0] = tid.x; st.dispatch_id[1] = tid.y; st.dispatch_id[2] = tid.z;
  st.dispatch_dim[0] = args->width; st.dispatch_dim[1] = args->height; st.dispatch_dim[2] = args->depth;
  st.tmax = INFINITY;
  st.sbt_args_ptr = reinterpret_cast<ulong>(args);
  ulong rec = args->raygen_record_addr;
  if (rec == 0ul)
    return;
  uint fn = reinterpret_cast<device const uint *>(rec)[3];
  if (fn == 0u)
    return;
  st.record_ptr = rec + 32ul;
  vft->fn_table[fn - 1u](reinterpret_cast<thread uchar *>(&st), reinterpret_cast<constant void *>(global_rs),
                         static_samplers, va_table, reinterpret_cast<constant void *>(vft));
}
)";

enum RTShaderKind : uint32_t {
  kRayGeneration = 7,
  kIntersection = 8,
  kAnyHit = 9,
  kClosestHit = 10,
  kMiss = 11,
  kCallable = 12,
};

std::string
narrow(LPCWSTR s) {
  std::string out;
  if (!s)
    return out;
  for (; *s; s++)
    out.push_back(*s < 128 ? (char)*s : '?');
  return out;
}

std::mutex g_kernel_mutex;
WMT::Reference<WMT::Function> g_dispatch_kernel;
WMT::Reference<WMT::Function> g_isect_tri_fn;
std::atomic<uint32_t> g_state_object_serial{1};

WMT::Function
GetDispatchKernel(WMT::Device device) {
  std::lock_guard lock(g_kernel_mutex);
  if (!g_dispatch_kernel) {
    WMT::Reference<WMT::Error> err;
    auto lib = device.newLibraryWithSource(kDispatchKernelSource, err);
    if (!lib) {
      ERR("CreateStateObject: failed to compile the ray dispatch kernel: ",
          err ? err.description().getUTF8String() : "unknown");
      return {};
    }
    g_dispatch_kernel = lib.newFunction("dxmt_rt_dispatch");
    g_isect_tri_fn = lib.newFunction("dxmt_rt_isect_tri");
  }
  return g_dispatch_kernel;
}

WMT::Function
GetIsectTriFunction() {
  std::lock_guard lock(g_kernel_mutex);
  return g_isect_tri_fn;
}

} // namespace

class MTLD3D12StateObjectImpl : public MTLD3D12Pageable<MTLD3D12StateObject> {
  struct Export {
    std::string name;     /* the name the state object exports it as */
    std::string dxil_name; /* the name inside the DXIL library */
    const void *library = nullptr;
    size_t library_size = 0;
    uint32_t kind = 0;
    uint32_t uses = SM50_RT_USES_ALL;
    uint32_t vft_index = 0;
    std::string fn_name; /* the Metal function name */
    bool compiled_with_global_rs = false;
    WMT::Reference<WMT::Function> function;
    /* hit group shaders: identifies the compiled code, and the first export with the same code (itself if alone) */
    std::array<uint64_t, 3> code_key{};
    uint32_t canonical = 0;
  };
  struct HitGroup {
    std::string name;
    std::string closest_hit, any_hit, intersection;
  };
  struct Identifier {
    uint32_t words[8] = {};
  };

  D3D12_STATE_OBJECT_TYPE type_ = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
  std::vector<std::vector<uint8_t>> library_copies_;
  std::vector<Export> exports_;
  std::vector<HitGroup> hit_groups_;
  std::map<std::string, Identifier> identifiers_;
  std::vector<WMT::Reference<WMT::Library>> libraries_;
  WMT::Reference<WMT::Library> call_lib_;
  WMT::Reference<WMT::Function> call_fn_;
  WMT::Reference<WMT::Function> kernel_fn_;
  uint64_t pipeline_stack_size_ = 0;
  uint32_t max_recursion_ = 1;
  uint32_t tag_ = 0;

  class Properties final : public ID3D12StateObjectProperties {
  public:
    Properties(MTLD3D12StateObjectImpl *so) : so_(so) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) final { return so_->QueryInterface(riid, ppv); }
    ULONG STDMETHODCALLTYPE AddRef() final { return so_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() final { return so_->Release(); }
    void *STDMETHODCALLTYPE GetShaderIdentifier(LPCWSTR name) final { return so_->GetShaderIdentifierImpl(name); }
    UINT64 STDMETHODCALLTYPE GetShaderStackSize(LPCWSTR name) final {
      /* Metal sizes visible function stacks itself; report a conservative per-shader size */
      return so_->GetShaderIdentifierImpl(name) ? 2048 : ~0ull;
    }
    UINT64 STDMETHODCALLTYPE GetPipelineStackSize() final { return so_->pipeline_stack_size_; }
    void STDMETHODCALLTYPE SetPipelineStackSize(UINT64 size) final { so_->pipeline_stack_size_ = size; }

  private:
    MTLD3D12StateObjectImpl *so_;
  } properties_{this};

public:
  MTLD3D12StateObjectImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12StateObject>(pDevice) {}

  void *
  GetShaderIdentifierImpl(LPCWSTR name) {
    auto it = identifiers_.find(narrow(name));
    return it == identifiers_.end() ? nullptr : it->second.words;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12StateObject)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    if (riid == __uuidof(ID3D12StateObjectProperties)) {
      AddRef();
      *ppvObject = &properties_;
      return S_OK;
    }
    if (logQueryInterfaceError(__uuidof(ID3D12StateObject), riid))
      WARN("D3D12StateObject: Unknown interface query ", str::format(riid));
    return E_NOINTERFACE;
  }

  Export *
  FindExport(const std::string &name) {
    for (auto &e : exports_)
      if (e.name == name)
        return &e;
    return nullptr;
  }

  uint32_t
  Tag() const {
    return tag_;
  }

  HRESULT
  Initialize(const D3D12_STATE_OBJECT_DESC *desc, uint32_t keep_tag = 0) {
    if (!desc)
      return E_INVALIDARG;
    type_ = desc->Type;
    tag_ = keep_tag ? keep_tag : g_state_object_serial.fetch_add(1);

    const D3D12_STATE_SUBOBJECT *global_rs = nullptr;
    std::vector<const D3D12_STATE_SUBOBJECT *> local_rs;
    std::map<std::string, const D3D12_STATE_SUBOBJECT *> local_rs_by_export;
    const D3D12_STATE_SUBOBJECT *default_local_rs = nullptr;
    std::vector<const D3D12_STATE_SUBOBJECT *> associated;

    /* first pass: libraries, hit groups, configs */
    for (UINT i = 0; i < desc->NumSubobjects; i++) {
      auto &sub = desc->pSubobjects[i];
      switch (sub.Type) {
      case D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY: {
        auto lib = static_cast<const D3D12_DXIL_LIBRARY_DESC *>(sub.pDesc);
        if (auto hr = AddLibrary(lib); FAILED(hr))
          return hr;
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: {
        auto col = static_cast<const D3D12_EXISTING_COLLECTION_DESC *>(sub.pDesc);
        auto other = static_cast<MTLD3D12StateObjectImpl *>(static_cast<MTLD3D12StateObject *>(col->pExistingCollection));
        auto add_export = [&](const Export &src, const std::string &export_name) {
          if (FindExport(export_name))
            return;
          Export copy = src;
          copy.name = export_name;
          exports_.push_back(std::move(copy));
        };
        if (!col->NumExports) {
          for (auto &e : other->exports_)
            add_export(e, e.name);
        } else {
          for (UINT j = 0; j < col->NumExports; j++) {
            auto &ex = col->pExports[j];
            auto new_name = narrow(ex.Name);
            auto src_name = ex.ExportToRename ? narrow(ex.ExportToRename) : new_name;
            for (auto &e : other->exports_)
              if (e.name == src_name)
                add_export(e, new_name);
            for (auto &h : other->hit_groups_)
              if (h.name == src_name) {
                HitGroup hg = h;
                hg.name = new_name;
                hit_groups_.push_back(std::move(hg));
              }
          }
        }
        if (!col->NumExports)
          for (auto &h : other->hit_groups_)
            hit_groups_.push_back(h);
        if (!col->NumExports)
          for (auto &buf : other->library_copies_)
            library_copies_.push_back(buf);
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP: {
        auto hg = static_cast<const D3D12_HIT_GROUP_DESC *>(sub.pDesc);
        hit_groups_.push_back({narrow(hg->HitGroupExport), narrow(hg->ClosestHitShaderImport),
                               narrow(hg->AnyHitShaderImport), narrow(hg->IntersectionShaderImport)});
        break;
      }
      case D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
        global_rs = &sub;
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        local_rs.push_back(&sub);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:
        max_recursion_ =
            std::max(1u, static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG *>(sub.pDesc)->MaxTraceRecursionDepth);
        break;
      case D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1:
        max_recursion_ =
            std::max(1u, static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG1 *>(sub.pDesc)->MaxTraceRecursionDepth);
        break;
      default:
        break;
      }
    }

    /* associations of local root signatures to exports (a hit group's association covers its shaders) */
    for (UINT i = 0; i < desc->NumSubobjects; i++) {
      auto &sub = desc->pSubobjects[i];
      if (sub.Type != D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION)
        continue;
      auto assoc = static_cast<const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION *>(sub.pDesc);
      if (!assoc->pSubobjectToAssociate ||
          assoc->pSubobjectToAssociate->Type != D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE)
        continue;
      associated.push_back(assoc->pSubobjectToAssociate);
      if (!assoc->NumExports) {
        default_local_rs = assoc->pSubobjectToAssociate;
        continue;
      }
      for (UINT j = 0; j < assoc->NumExports; j++) {
        auto name = narrow(assoc->pExports[j]);
        local_rs_by_export[name] = assoc->pSubobjectToAssociate;
        for (auto &hg : hit_groups_)
          if (hg.name == name)
            for (auto *member : {&hg.closest_hit, &hg.any_hit, &hg.intersection})
              if (!member->empty())
                local_rs_by_export[*member] = assoc->pSubobjectToAssociate;
      }
    }
    if (!default_local_rs)
      for (auto *rs : local_rs)
        if (std::find(associated.begin(), associated.end(), rs) == associated.end()) {
          default_local_rs = rs;
          break;
        }

    auto rs_blob = [](const D3D12_STATE_SUBOBJECT *sub, const void **data) -> size_t {
      *data = nullptr;
      if (!sub)
        return 0;
      auto *rs = sub->Type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE
                     ? static_cast<const D3D12_GLOBAL_ROOT_SIGNATURE *>(sub->pDesc)->pGlobalRootSignature
                     : static_cast<const D3D12_LOCAL_ROOT_SIGNATURE *>(sub->pDesc)->pLocalRootSignature;
      if (!rs)
        return 0;
      return static_cast<MTLD3D12RootSignature *>(rs)->GetBlob(data);
    };

    const void *global_blob;
    size_t global_size = rs_blob(global_rs, &global_blob);

    /* compile every export into a visible function (recompile collection exports if global RS is newly attached) */
    /* Games have one hit group per material, and most of their any hit shaders either do nothing or compile to the
       same code. Doing nothing ones are left out of their hit groups, and hit group shaders with identical code share
       one function: a far smaller traversal kernel (every function is linked into it) and a faster pipeline creation.
       live.txt rt_optimize 0, read when a state object is created: neither */
    const bool optimize = LiveConfig::get().value("rt_optimize", 1.0f) != 0.0f;
    auto left_out = [&](const Export &e) {
      return optimize && e.kind == kAnyHit && (e.uses & SM50_RT_ANY_HIT_NOOP) != 0;
    };
    std::map<std::array<uint64_t, 3>, uint32_t> by_code;
    uint32_t num_left_out = 0, num_shared = 0;
    const uint64_t compile_start = GetTickCount64();
    auto mtl_device = device_->GetMTLDevice();
    for (uint32_t i = 0; i < exports_.size(); i++) {
      auto &e = exports_[i];
      e.vft_index = i;
      e.canonical = i;
      if (left_out(e)) {
        num_left_out++;
        continue;
      }
      const bool shareable = optimize && (e.kind == kAnyHit || e.kind == kClosestHit || e.kind == kIntersection);
      auto share_with = [&](uint32_t first) {
        e.canonical = first;
        e.function = exports_[first].function;
        e.fn_name = exports_[first].fn_name;
        e.compiled_with_global_rs = exports_[first].compiled_with_global_rs;
        num_shared++;
      };
      if (e.function && (global_size == 0 || e.compiled_with_global_rs)) {
        /* from a collection */
        if (shareable && e.code_key[0]) {
          auto first = by_code.emplace(e.code_key, i);
          if (!first.second)
            share_with(first.first->second);
        }
        continue;
      }
      auto it = local_rs_by_export.find(e.name);
      const void *local_blob;
      size_t local_size = rs_blob(it != local_rs_by_export.end() ? it->second : default_local_rs, &local_blob);

      SM50_SHADER_RT_EXPORT_DATA args{};
      args.export_name = e.dxil_name.c_str();
      args.global_rootsig_bytecode = global_blob;
      args.global_rootsig_size = global_size;
      args.local_rootsig_bytecode = local_blob;
      args.local_rootsig_size = local_size;
      args.metal_version = device_->GetShaderMetalVersion();
      std::string fn_name = str::format("dxmt_rt_", tag_, "_", i);
      SM50ShaderBitcode bitcode;
      SM50Error err;
      e.code_key = {};
      if (shareable) {
        /* identical code: compiled under one common name, the results are equal byte for byte */
        SM50ShaderBitcode probe;
        if (SM50CompileRaytracingExport(e.library, e.library_size, &args, "dxmt_rt_shared", &probe, &err)) {
          ERR("CreateStateObject: failed to compile ", e.name, ": ", SM50GetErrorMessageString(err));
          return E_FAIL;
        }
        SM50_COMPILED_BITCODE code;
        SM50GetCompiledBitcode(probe, &code);
        uint64_t a = 0xcbf29ce484222325ull, b = 0x9e3779b97f4a7c15ull;
        for (size_t n = 0; n < code.Size; n++) {
          const uint8_t byte = static_cast<const uint8_t *>(code.Data)[n];
          a = (a ^ byte) * 0x100000001b3ull;
          b = (b + byte + 1) * 0xff51afd7ed558ccdull;
          b ^= b >> 29;
        }
        e.code_key = {(uint64_t(code.Size) << 8) | e.kind, a, b};
        auto first = by_code.find(e.code_key);
        if (first != by_code.end()) {
          share_with(first->second);
          continue;
        }
        by_code.emplace(e.code_key, i);
      }
      if (SM50CompileRaytracingExport(e.library, e.library_size, &args, fn_name.c_str(), &bitcode, &err)) {
        ERR("CreateStateObject: failed to compile ", e.name, ": ", SM50GetErrorMessageString(err));
        return E_FAIL;
      }
      SM50_COMPILED_BITCODE compiled;
      SM50GetCompiledBitcode(bitcode, &compiled);
      /* debug: DXMT_AIR_DUMP=C:\dir\ saves every compiled ray tracing export as rt_<export>.metallib */
      if (static std::string dump_dir = env::getEnvVar("DXMT_AIR_DUMP"); !dump_dir.empty()) {
        if (FILE *f = fopen(str::format(dump_dir, "rt_", e.name, ".metallib").c_str(), "wb")) {
          fwrite(compiled.Data, 1, compiled.Size, f);
          fclose(f);
        }
      }
      auto data = WMT::MakeDispatchData(compiled.Data, compiled.Size);
      WMT::Reference<WMT::Error> mtl_err;
      auto lib = mtl_device.newLibrary(data, mtl_err);
      if (!lib) {
        ERR("CreateStateObject: failed to load ", e.name, ": ",
            mtl_err ? mtl_err.description().getUTF8String() : "unknown");
        return E_FAIL;
      }
      e.function = lib.newFunction(fn_name.c_str());
      e.fn_name = fn_name;
      e.compiled_with_global_rs = (global_size > 0);
      libraries_.push_back(std::move(lib));
    }

    if (optimize)
      WARN("CreateStateObject: ", exports_.size(), " ray tracing shaders compiled in ", GetTickCount64() - compile_start,
           " ms: ", num_left_out, " any hit shaders without effect left out, ", num_shared, " share the code of another");

    /* identifiers */
    for (auto &e : exports_) {
      if (e.kind != kRayGeneration && e.kind != kMiss && e.kind != kCallable)
        continue;
      Identifier id;
      id.words[0] = tag_;
      id.words[3] = e.vft_index + 1;
      id.words[5] = e.kind;
      identifiers_[e.name] = id;
    }
    uint32_t hit_group_ordinal = 0;
    for (auto &hg : hit_groups_) {
      Identifier id;
      id.words[0] = tag_;
      id.words[7] = ++hit_group_ordinal; /* hit groups that share all their code keep distinct identifiers */
      auto index_of = [&](const std::string &name) -> uint32_t {
        if (name.empty())
          return 0;
        auto *e = FindExport(name);
        if (!e)
          WARN("CreateStateObject: hit group ", hg.name, " imports unknown shader ", name);
        return e && !left_out(*e) ? e->canonical + 1 : 0;
      };
      id.words[1] = index_of(hg.closest_hit);
      id.words[2] = index_of(hg.any_hit);
      id.words[4] = index_of(hg.intersection);
      id.words[5] = kClosestHit;
      /* hit state the any hit (low 16 bits) and closest hit (high 16 bits) read: the runtime fills only that */
      auto uses_of = [&](const std::string &name) -> uint32_t {
        auto *e = name.empty() ? nullptr : FindExport(name);
        return e && !left_out(*e) ? (e->uses & 0xffffu) : 0u;
      };
      id.words[6] = uses_of(hg.any_hit) | (uses_of(hg.closest_hit) << 16);
      identifiers_[hg.name] = id;
    }

    if (type_ == D3D12_STATE_OBJECT_TYPE_COLLECTION)
      return S_OK;

    /* the pipeline: ray generation launcher + every export linked in */
    auto kernel = GetDispatchKernel(mtl_device);
    if (!kernel)
      return E_FAIL;
    /* Shader calls from the runtime go through dxmt_rt_call_fn, defined here per pipeline: a switch with direct calls
       for the hit, miss, intersection and callable shaders that do not re-enter the runtime (TraceRay / CallShader),
       which Metal links statically and can inline into the ray generation shader -- far cheaper than a function
       table call per candidate in any hit heavy traversal --, and the visible function table for the rest. */
    std::vector<obj_handle_t> functions, private_functions;
    /* The launcher kernel is built per pipeline with this source too: it calls the ray generation shaders directly
       (linked privately), so the traversal loop TraceRay inlines into them runs in the kernel itself rather than in a
       function called through the table (DXMT_RT_DIRECT_RAYGEN=0: through the table). */
    static bool direct_raygen = env::getEnvVar("DXMT_RT_DIRECT_RAYGEN") != "0";
    std::string sw;
    std::string cases, raygen_cases;
    /* Any hit shaders are called directly by default: they run once per candidate, and a direct call saves the
       function table call (rtbench alpha test shadow rays 4.75 -> 3.67 ms, dxmtbench GI rays 4.66 -> 4.55 ms).
       Every shader called directly bloated the traversal instead (opaque 0.92 -> 1.99 ms): DXMT_RT_DIRECT_CALLS=all
       for experiments, =0 for none. */
    static std::string direct_env = env::getEnvVar("DXMT_RT_DIRECT_CALLS");
    bool direct_calls = direct_env != "0";
    bool anyhit_only = direct_env != "all";
    for (auto &e : exports_) {
      if (left_out(e) || e.canonical != e.vft_index)
        continue; /* nothing refers to it: its hit groups name no shader or the one it shares */
      if (direct_raygen && e.kind == kRayGeneration) {
        private_functions.push_back(e.function.handle);
        sw += str::format("[[visible]] void ", e.fn_name, "(thread uchar *, constant void *, constant ulong *, device const ulong *, constant void *);\n");
        raygen_cases += str::format("  case ", e.vft_index, "u: ", e.fn_name, "(st, g, ss, va, w); return;\n");
        continue;
      }
      bool direct = direct_calls && e.kind != kRayGeneration && !(e.uses & SM50_RT_CALLS_SHADERS) &&
                    (!anyhit_only || e.kind == kAnyHit);
      if (!direct) {
        functions.push_back(e.function.handle);
        continue;
      }
      private_functions.push_back(e.function.handle);
      sw += str::format("[[visible]] void ", e.fn_name, "(thread uchar *, constant void *, constant ulong *, device const ulong *, constant void *);\n");
      cases += str::format("  case ", e.vft_index, "u: ", e.fn_name, "(st, g, ss, va, w); return;\n");
    }
    /* every shader linked directly: no call through the table is left in the pipeline */
    bool all_direct = true;
    for (auto &e : exports_)
      if (std::find(functions.begin(), functions.end(), e.function.handle) != functions.end())
        all_direct = false;
    std::string call_default = all_direct ? "  default: return;\n"
                                          : "  default: reinterpret_cast<constant DXMTRTVFTWrap *>(w)->fn_table[idx](st, g, ss, va, w); return;\n";
    sw += "[[visible]] void dxmt_rt_call_fn(uint idx, thread uchar *st, constant void *g, constant ulong *ss, device const ulong *va, constant void *w) {\n"
          "  switch (idx) {\n" + cases + call_default + "  }\n}\n"
          "static void dxmt_rt_call_raygen(uint idx, thread uchar *st, constant void *g, constant ulong *ss, device const ulong *va, constant void *w) {\n"
          "  switch (idx) {\n" + raygen_cases + call_default + "  }\n}\n";
    /* the launcher kernel source with that switch before it, its shader table call replaced by the switch */
    std::string kernel_src = kDispatchKernelSource;
    {
      const std::string kernel_decl = "kernel void dxmt_rt_dispatch(";
      const std::string vft_call = "vft->fn_table[fn - 1u](";
      auto at = kernel_src.find(kernel_decl);
      kernel_src.insert(at, sw);
      auto call_at = kernel_src.find(vft_call);
      kernel_src.replace(call_at, vft_call.size(), "dxmt_rt_call_raygen(fn - 1u, ");
    }
    WMT::Reference<WMT::Error> sw_err;
    call_lib_ = mtl_device.newLibraryWithSource(kernel_src.c_str(), sw_err);
    if (!call_lib_) {
      ERR("CreateStateObject: failed to compile the shader call switch: ", sw_err ? sw_err.description().getUTF8String() : "unknown");
      return E_FAIL;
    }
    call_fn_ = call_lib_.newFunction("dxmt_rt_call_fn");
    private_functions.push_back(call_fn_.handle);
    kernel_fn_ = call_lib_.newFunction("dxmt_rt_dispatch");
    /* The intersector path (any hit shaders run from a triangle intersection function inside the hardware
       traversal) for pipelines without intersection shaders: off by default, DXMT_RT_INTERSECTOR=1 with
       DXMT_RT_DIRECT_CALLS=0 turns it on. Measured on M5 it is no faster than the intersection query loop: an ideal
       intersection function (alpha test inline, payload untouched) costs 2.0 ms where inline RayQuery costs 1.55,
       reading the ray payload in it adds about 1 ms, and dxmtbench GI rays are unchanged. Its stack objects made
       every ray tracing kernel spill, so the runtime has the path only when built with DXMT_RT_INTERSECTOR_PATH. */
    static bool intersector_env = env::getEnvVar("DXMT_RT_INTERSECTOR") == "1";
    /* the intersection function calls any hit shaders through the function table, so not with direct calls */
    bool use_intersector = intersector_env && !direct_calls;
    for (auto &e : exports_)
      if (e.kind == kIntersection)
        use_intersector = false;
    WMT::Function isect_fn = use_intersector ? GetIsectTriFunction() : WMT::Function{};
    if (use_intersector && !isect_fn.handle)
      use_intersector = false;
    if (use_intersector)
      functions.push_back(isect_fn.handle);
    WMTLinkedComputePipelineInfo info{};
    info.compute_function = kernel_fn_ ? kernel_fn_.handle : kernel.handle;
    info.linked_functions.set(functions.data());
    info.num_linked_functions = functions.size();
    info.private_functions.set(private_functions.data());
    info.num_private_functions = private_functions.size();
    /* ray generation -> closest hit / miss -> ... plus any hit / intersection calls inside each trace */
    info.max_call_stack_depth = std::min(64u, 2u * max_recursion_ + 2u);
    WMT::Reference<WMT::Error> err;
    pso = mtl_device.newComputePipelineStateWithLinkedFunctions(info, err);
    if (!pso) {
      ERR("CreateStateObject: failed to create the ray tracing pipeline: ",
          err ? err.description().getUTF8String() : "unknown");
      return E_FAIL;
    }
    vft = pso.newVisibleFunctionTable(std::max<size_t>(1, exports_.size()));
    for (auto &e : exports_) {
      if (std::find(functions.begin(), functions.end(), e.function.handle) == functions.end())
        continue; /* linked privately, reached through the switch */
      auto handle = pso.functionHandleWithFunction(e.function);
      vft.setFunction(handle, e.vft_index);
    }
    vft_resource_id = vft.gpuResourceID();
    rt_flags = 0;
    isect_table = {};
    isect_table_resource_id = 0;
    if (use_intersector) {
      isect_table = pso.newIntersectionFunctionTable(1);
      if (isect_table) {
        isect_table.setFunction(pso.functionHandleWithFunction(isect_fn), 0);
        isect_table_resource_id = isect_table.gpuResourceID();
        rt_flags |= 1u; /* DXMT_RT_PIPE_INTERSECTOR */
      }
    }
    for (auto &e : exports_)
      if (e.kind == kRayGeneration)
        debug_raygens += (debug_raygens.empty() ? "" : ",") + e.name;
    WARN("CreateStateObject: ray tracing pipeline with ", exports_.size(), " shaders (", private_functions.size() - 1,
         " called directly", all_direct ? ", no table calls" : "", ", ", (rt_flags & 1u) ? "intersector" : "intersection query", "), ", hit_groups_.size(), " hit groups, max recursion ", max_recursion_,
         ", max threads per group ", pso.maxTotalThreadsPerThreadgroup());
    return S_OK;
  }

  HRESULT
  AddLibrary(const D3D12_DXIL_LIBRARY_DESC *lib) {
    if (!lib || !lib->DXILLibrary.pShaderBytecode)
      return E_INVALIDARG;
    /* the application may free the bytecode after creation; keep a copy */
    auto &copy = library_copies_.emplace_back(
        (const uint8_t *)lib->DXILLibrary.pShaderBytecode,
        (const uint8_t *)lib->DXILLibrary.pShaderBytecode + lib->DXILLibrary.BytecodeLength
    );
    /* debugging: while C:\highball\dump-dxil-libs exists, every DXIL library is saved once as
       C:\highball\dxil\lib_<fnv1 hash>.dxil, so the ray tracing shaders of a game can be read outside it */
    if (GetFileAttributesA("C:\\highball\\dump-dxil-libs") != INVALID_FILE_ATTRIBUTES) {
      uint64_t h = 0xcbf29ce484222325ull;
      for (uint8_t b : copy)
        h = (h * 0x100000001b3ull) ^ b;
      CreateDirectoryA("C:\\highball\\dxil", nullptr);
      auto path = str::format("C:\\highball\\dxil\\lib_", std::hex, h, ".dxil");
      if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        if (FILE *f = fopen(path.c_str(), "wb")) {
          fwrite(copy.data(), 1, copy.size(), f);
          fclose(f);
        }
    }
    uint32_t count = 0;
    SM50Error err;
    if (SM50InspectRaytracingLibrary(copy.data(), copy.size(), nullptr, &count, &err)) {
      ERR("CreateStateObject: invalid DXIL library: ", SM50GetErrorMessageString(err));
      return E_INVALIDARG;
    }
    std::vector<SM50_RT_EXPORT_INFO> infos(count);
    if (count && SM50InspectRaytracingLibrary(copy.data(), copy.size(), infos.data(), &count, &err)) {
      ERR("CreateStateObject: invalid DXIL library: ", SM50GetErrorMessageString(err));
      return E_INVALIDARG;
    }
    auto add = [&](const std::string &name, const std::string &dxil_name) {
      for (auto &info : infos) {
        if (dxil_name != info.name)
          continue;
        if (FindExport(name))
          return;
        Export e;
        e.name = name;
        e.dxil_name = dxil_name;
        e.library = copy.data();
        e.library_size = copy.size();
        e.kind = info.kind;
        e.uses = info.uses;
        exports_.push_back(std::move(e));
        return;
      }
      WARN("CreateStateObject: DXIL library has no shader ", dxil_name);
    };
    if (!lib->NumExports) {
      for (auto &info : infos)
        add(info.name, info.name);
    } else {
      for (UINT i = 0; i < lib->NumExports; i++) {
        auto &ex = lib->pExports[i];
        auto name = narrow(ex.Name);
        add(name, ex.ExportToRename ? narrow(ex.ExportToRename) : name);
      }
    }
    return S_OK;
  }
};

HRESULT
CreateStateObject(MTLD3D12Device *pDevice, const D3D12_STATE_OBJECT_DESC *pDesc, REFIID riid, void **ppStateObject) {
  InitReturnPtr(ppStateObject);
  auto so = Com(new MTLD3D12StateObjectImpl(pDevice));
  HRESULT hr = so->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  return so->QueryInterface(riid, ppStateObject);
}

HRESULT
AddToStateObject(
    MTLD3D12Device *pDevice, const D3D12_STATE_OBJECT_DESC *pAddition, ID3D12StateObject *pExisting, REFIID riid,
    void **ppNewStateObject
) {
  InitReturnPtr(ppNewStateObject);
  if (!pAddition || !pExisting)
    return E_INVALIDARG;
  /* the existing object first, as a collection: its shaders keep their function table slots and identifiers */
  D3D12_EXISTING_COLLECTION_DESC existing{pExisting, 0, nullptr};
  std::vector<D3D12_STATE_SUBOBJECT> subobjects;
  subobjects.push_back({D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &existing});
  subobjects.insert(subobjects.end(), pAddition->pSubobjects, pAddition->pSubobjects + pAddition->NumSubobjects);
  D3D12_STATE_OBJECT_DESC desc{pAddition->Type, (UINT)subobjects.size(), subobjects.data()};
  auto old = static_cast<MTLD3D12StateObjectImpl *>(static_cast<MTLD3D12StateObject *>(pExisting));
  auto so = Com(new MTLD3D12StateObjectImpl(pDevice));
  HRESULT hr = so->Initialize(&desc, old->Tag());
  if (FAILED(hr))
    return hr;
  return so->QueryInterface(riid, ppNewStateObject);
}

} // namespace dxmt
