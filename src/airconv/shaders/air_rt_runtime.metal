#include <metal_stdlib>
#include <metal_raytracing>

using namespace metal;
using namespace metal::raytracing;

#define DXMT_ALWAYS_INLINE __attribute__((always_inline))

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
  /* one triangle intersection function (dxmt_rt_isect_tri, d3d12_state_object.cpp) that runs the any hit shaders */
  intersection_function_table<triangle_data, instancing, world_space_data> isect_table;
  uint flags;
  uint _pad[3];
};

/* DXMTRTVFTWrap::flags */
constant uint DXMT_RT_PIPE_INTERSECTOR = 0x1u; /* no intersection shaders: trace with intersector + isect_table */

#define DXMT_RT_ISECT_PAYLOAD_MAX 16u

/* the ray payload dxmt_rt_isect_tri sees: what it needs to find the hit record and to run an any hit shader */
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

/* Calls the shader at function table index idx. Every pipeline links its own definition (d3d12_state_object.cpp):
   a switch with direct calls the Metal compiler can inline for the shaders that do not re-enter the runtime, and the
   visible function table for the others. */
[[visible]] void dxmt_rt_call_fn(uint idx, thread uchar *st, constant void *global_rootsig, constant ulong *static_samplers,
                                 device const ulong *va_table, constant void *vft_wrap);

struct DXMTRTSlotVal {
  instance_acceleration_structure as;
};

/* identifier word 6: hit state an any hit (low half) / closest hit (high half) shader reads */
constant uint DXMT_RT_USES_OBJECT_TRANSFORMS = 0x1u;
constant uint DXMT_RT_USES_OBJECT_RAY = 0x2u;
constant uint DXMT_RT_USES_PRIMITIVE_INDEX = 0x4u;
constant uint DXMT_RT_USES_GEOMETRY_INDEX = 0x8u;
constant uint DXMT_RT_USES_INSTANCE_INDEX = 0x10u;
constant uint DXMT_RT_USES_INSTANCE_ID = 0x20u;
constant uint DXMT_RT_USES_HIT_KIND = 0x40u;
constant uint DXMT_RT_USES_PAYLOAD = 0x80u;

enum DXMTRTStatusBits : uint {
  DXMT_RT_AHIT_ACCEPT = 1u << 0,
  DXMT_RT_TERMINATE   = 1u << 1,
  DXMT_RT_PROC_HIT    = 1u << 2,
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

static DXMT_ALWAYS_INLINE device const DXMTRTSlotVal *dxmt_rt_va_find_val(device const ulong *va_table, ulong va) {
  if (va == 0ul || !va_table)
    return nullptr;
  ulong h = (va >> 8) ^ (va >> 24);
  h *= 0x9E3779B97F4A7C15ul;
  uint idx = uint(h ^ (h >> 32)) & 0xFFFFu;
  for (uint step = 0; step < 256u; step++) {
    uint slot = (idx + step) & 0xFFFFu;
    ulong k = va_table[slot * 2u];
    if (k == va)
      return reinterpret_cast<device const DXMTRTSlotVal *>(&va_table[slot * 2u + 1u]);
    if (k == 0ul)
      return nullptr;
  }
  return nullptr;
}

static DXMT_ALWAYS_INLINE ulong dxmt_rt_va_find_u64(device const ulong *va_table, ulong key) {
  if (key == 0ul || !va_table)
    return 0ul;
  ulong h = (key >> 8) ^ (key >> 24);
  h *= 0x9E3779B97F4A7C15ul;
  uint idx = uint(h ^ (h >> 32)) & 0xFFFFu;
  for (uint step = 0; step < 256u; step++) {
    uint slot = (idx + step) & 0xFFFFu;
    ulong k = va_table[slot * 2u];
    if (k == key)
      return va_table[slot * 2u + 1u];
    if (k == 0ul)
      return 0ul;
  }
  return 0ul;
}

static DXMT_ALWAYS_INLINE intersection_params dxmt_rt_make_params(uint ray_flags) {
  intersection_params p;
  p.assume_geometry_type(geometry_type::all);
  if (ray_flags & 0x01u)
    p.force_opacity(forced_opacity::opaque);
  else if (ray_flags & 0x02u)
    p.force_opacity(forced_opacity::non_opaque);
  if (ray_flags & 0x04u)
    p.accept_any_intersection(true);
  if (ray_flags & 0x10u)
    p.set_triangle_cull_mode(triangle_cull_mode::back);
  else if (ray_flags & 0x20u)
    p.set_triangle_cull_mode(triangle_cull_mode::front);
  if (ray_flags & 0x40u)
    p.set_opacity_cull_mode(opacity_cull_mode::opaque);
  else if (ray_flags & 0x80u)
    p.set_opacity_cull_mode(opacity_cull_mode::non_opaque);
  if (ray_flags & 0x100u)
    p.set_geometry_cull_mode(geometry_cull_mode::triangle);
  else if (ray_flags & 0x200u)
    p.set_geometry_cull_mode(geometry_cull_mode::bounding_box);
  return p;
}

static DXMT_ALWAYS_INLINE void dxmt_store_mat4x3(thread float *dst, float4x3 m) {
  for (uint r = 0; r < 3u; r++)
    for (uint c = 0; c < 4u; c++)
      dst[r * 4u + c] = m[c][r];
}

// Runtime entry points called by compiled DXIL [[visible]] shaders:

DXMT_ALWAYS_INLINE ulong dxmt_rt_get_record_ptr(thread uchar *st_ptr) asm("dxmt.rt.get_record_ptr");
DXMT_ALWAYS_INLINE ulong dxmt_rt_get_record_ptr(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->record_ptr;
}

DXMT_ALWAYS_INLINE thread uchar *dxmt_rt_get_payload_ptr(thread uchar *st_ptr) asm("dxmt.rt.get_payload_ptr");
DXMT_ALWAYS_INLINE thread uchar *dxmt_rt_get_payload_ptr(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->payload_ptr;
}

DXMT_ALWAYS_INLINE thread uchar *dxmt_rt_get_attrib_ptr(thread uchar *st_ptr) asm("dxmt.rt.get_attrib_ptr");
DXMT_ALWAYS_INLINE thread uchar *dxmt_rt_get_attrib_ptr(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->attrib_ptr;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_dispatch_idx(thread uchar *st_ptr, uint c) asm("dxmt.rt.dispatch_idx");
DXMT_ALWAYS_INLINE uint dxmt_rt_dispatch_idx(thread uchar *st_ptr, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->dispatch_id[c];
}

DXMT_ALWAYS_INLINE uint dxmt_rt_dispatch_dim(thread uchar *st_ptr, uint c) asm("dxmt.rt.dispatch_dim");
DXMT_ALWAYS_INLINE uint dxmt_rt_dispatch_dim(thread uchar *st_ptr, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->dispatch_dim[c];
}

DXMT_ALWAYS_INLINE float dxmt_rt_world_origin(thread uchar *st_ptr, uint c) asm("dxmt.rt.world_origin");
DXMT_ALWAYS_INLINE float dxmt_rt_world_origin(thread uchar *st_ptr, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->ray_origin[c];
}

DXMT_ALWAYS_INLINE float dxmt_rt_world_dir(thread uchar *st_ptr, uint c) asm("dxmt.rt.world_dir");
DXMT_ALWAYS_INLINE float dxmt_rt_world_dir(thread uchar *st_ptr, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->ray_dir[c];
}

DXMT_ALWAYS_INLINE float dxmt_rt_obj_origin(thread uchar *st_ptr, uint c) asm("dxmt.rt.obj_origin");
DXMT_ALWAYS_INLINE float dxmt_rt_obj_origin(thread uchar *st_ptr, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->obj_origin[c];
}

DXMT_ALWAYS_INLINE float dxmt_rt_obj_dir(thread uchar *st_ptr, uint c) asm("dxmt.rt.obj_dir");
DXMT_ALWAYS_INLINE float dxmt_rt_obj_dir(thread uchar *st_ptr, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->obj_dir[c];
}

DXMT_ALWAYS_INLINE float dxmt_rt_tmin(thread uchar *st_ptr) asm("dxmt.rt.tmin");
DXMT_ALWAYS_INLINE float dxmt_rt_tmin(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->tmin;
}

DXMT_ALWAYS_INLINE float dxmt_rt_tcur(thread uchar *st_ptr) asm("dxmt.rt.tcur");
DXMT_ALWAYS_INLINE float dxmt_rt_tcur(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->tmax;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_ray_flags(thread uchar *st_ptr) asm("dxmt.rt.ray_flags");
DXMT_ALWAYS_INLINE uint dxmt_rt_ray_flags(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->ray_flags;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_hit_kind(thread uchar *st_ptr) asm("dxmt.rt.hit_kind");
DXMT_ALWAYS_INLINE uint dxmt_rt_hit_kind(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->hit_kind;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_prim_idx(thread uchar *st_ptr) asm("dxmt.rt.prim_idx");
DXMT_ALWAYS_INLINE uint dxmt_rt_prim_idx(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->prim_idx;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_geom_idx(thread uchar *st_ptr) asm("dxmt.rt.geom_idx");
DXMT_ALWAYS_INLINE uint dxmt_rt_geom_idx(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->geom_idx;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_inst_idx(thread uchar *st_ptr) asm("dxmt.rt.inst_idx");
DXMT_ALWAYS_INLINE uint dxmt_rt_inst_idx(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->inst_idx;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_inst_id(thread uchar *st_ptr) asm("dxmt.rt.inst_id");
DXMT_ALWAYS_INLINE uint dxmt_rt_inst_id(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->inst_id;
}

DXMT_ALWAYS_INLINE uint dxmt_rt_inst_contrib(thread uchar *st_ptr) asm("dxmt.rt.inst_contrib");
DXMT_ALWAYS_INLINE uint dxmt_rt_inst_contrib(thread uchar *st_ptr) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->inst_contrib;
}

DXMT_ALWAYS_INLINE float dxmt_rt_o2w(thread uchar *st_ptr, uint r, uint c) asm("dxmt.rt.o2w");
DXMT_ALWAYS_INLINE float dxmt_rt_o2w(thread uchar *st_ptr, uint r, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->o2w[r * 4u + c];
}

DXMT_ALWAYS_INLINE float dxmt_rt_w2o(thread uchar *st_ptr, uint r, uint c) asm("dxmt.rt.w2o");
DXMT_ALWAYS_INLINE float dxmt_rt_w2o(thread uchar *st_ptr, uint r, uint c) {
  return reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->w2o[r * 4u + c];
}

DXMT_ALWAYS_INLINE void dxmt_rt_ignore_hit(thread uchar *st_ptr) asm("dxmt.rt.ignore_hit");
DXMT_ALWAYS_INLINE void dxmt_rt_ignore_hit(thread uchar *st_ptr) {
  reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->status_flags &= ~DXMT_RT_AHIT_ACCEPT;
}

DXMT_ALWAYS_INLINE void dxmt_rt_accept_hit(thread uchar *st_ptr) asm("dxmt.rt.accept_hit");
DXMT_ALWAYS_INLINE void dxmt_rt_accept_hit(thread uchar *st_ptr) {
  reinterpret_cast<thread DXMTRTThreadState *>(st_ptr)->status_flags |= DXMT_RT_TERMINATE;
}

DXMT_ALWAYS_INLINE bool dxmt_rt_report_hit(
    thread uchar *st_ptr, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap,
    float t_hit, uint hit_kind, thread uchar *attr_ptr, uint attr_bytes
) asm("dxmt.rt.report_hit");

DXMT_ALWAYS_INLINE bool dxmt_rt_report_hit(
    thread uchar *st_ptr, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap,
    float t_hit, uint hit_kind, thread uchar *attr_ptr, uint attr_bytes
) {
  thread DXMTRTThreadState *st = reinterpret_cast<thread DXMTRTThreadState *>(st_ptr);
  if (t_hit < st->tmin || t_hit > st->tmax)
    return false;

  if (st->active_ahit_fn > 0u) {
    float saved_t = st->tmax;
    uint saved_hk = st->hit_kind;
    thread uchar *saved_attr = st->attrib_ptr;
    st->tmax = t_hit;
    st->hit_kind = hit_kind;
    st->attrib_ptr = attr_ptr;
    st->status_flags |= DXMT_RT_AHIT_ACCEPT;
    constant DXMTRTVFTWrap *w = reinterpret_cast<constant DXMTRTVFTWrap *>(vft_wrap);
    dxmt_rt_call_fn(st->active_ahit_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
    bool accepted = (st->status_flags & DXMT_RT_AHIT_ACCEPT) != 0u;
    if (!accepted) {
      st->tmax = saved_t;
      st->hit_kind = saved_hk;
      st->attrib_ptr = saved_attr;
      return false;
    }
  }

  st->tmax = t_hit;
  st->proc_best_t = t_hit;
  st->hit_kind = hit_kind;
  st->status_flags |= DXMT_RT_PROC_HIT;
  uint ncopy = min(attr_bytes, 32u);
  thread uchar *dst_attr = reinterpret_cast<thread uchar *>(st->proc_attr);
  for (uint i = 0; i < ncopy; i++)
    dst_attr[i] = attr_ptr[i];
  if (st->ray_flags & 0x04u)
    st->status_flags |= DXMT_RT_TERMINATE;
  return true;
}

DXMT_ALWAYS_INLINE void dxmt_rt_call_shader(
    thread uchar *st_ptr, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap,
    uint shader_idx, thread uchar *param_ptr
) asm("dxmt.rt.call_shader");

DXMT_ALWAYS_INLINE void dxmt_rt_call_shader(
    thread uchar *st_ptr, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap,
    uint shader_idx, thread uchar *param_ptr
) {
  thread DXMTRTThreadState *st = reinterpret_cast<thread DXMTRTThreadState *>(st_ptr);
  device const DXMTRTDispatchArgs *args = reinterpret_cast<device const DXMTRTDispatchArgs *>(st->sbt_args_ptr);
  if (!args || !args->callable_start_addr)
    return;
  ulong stride = args->callable_stride;
  ulong rec = args->callable_start_addr + ulong(shader_idx) * stride;
  if (args->callable_size && (rec + 32ul > args->callable_start_addr + args->callable_size))
    return;
  uint fn_idx = reinterpret_cast<device const uint *>(rec)[3];
  if (!fn_idx)
    return;
  ulong saved_rec = st->record_ptr;
  thread uchar *saved_payload = st->payload_ptr;
  st->record_ptr = rec + 32ul;
  st->payload_ptr = param_ptr;
  constant DXMTRTVFTWrap *w = reinterpret_cast<constant DXMTRTVFTWrap *>(vft_wrap);
  dxmt_rt_call_fn(fn_idx - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
  st->record_ptr = saved_rec;
  st->payload_ptr = saved_payload;
}

/* hit group table parameters, read once per TraceRay: a shader call in the candidate loop could have written
 * device memory, so the compiler would otherwise reload them for every candidate */
struct DXMTRTHitTable {
  ulong start, stride, end;
};

static DXMT_ALWAYS_INLINE ulong dxmt_hit_record_addr(
    thread const DXMTRTHitTable &t, device const uint *sidecar,
    uint ray_contrib_off, uint geom_mult, uint inst_index, uint geom_id
) {
  if (!t.start)
    return 0ul;
  uint contrib = sidecar ? sidecar[inst_index] : 0u;
  ulong rec_idx = ulong(ray_contrib_off) + ulong(geom_mult) * ulong(geom_id) + ulong(contrib);
  ulong addr = t.start + rec_idx * t.stride;
  if (t.end && (addr + 32ul > t.end))
    return 0ul;
  return addr;
}

/* finishes an intersector trace: copies the payload back and runs the closest hit or miss shader */
struct DXMTRTIsectDone {
  thread uchar *st_ptr;
  constant void *global_rootsig;
  constant ulong *static_samplers;
  device const ulong *va_table;
  constant void *vft_wrap;
  thread uint *pw;
  uint words;
  thread const DXMTRTHitTable *hit_table;
  device const uint *sidecar;
  uint ray_contrib_off, geom_mult, miss_idx, ray_flags;
  device const DXMTRTDispatchArgs *args;
  float3 o, d;
  float tmax;

  void operator()(thread const intersection_result<triangle_data, instancing, world_space_data> &res,
                  thread const DXMTRTIsectPayload &op) const thread {
    thread DXMTRTThreadState *st = reinterpret_cast<thread DXMTRTThreadState *>(st_ptr);
      for (uint i = 0; i < words; i++)
        pw[i] = op.payload[i];
      if (res.type != intersection_type::none) {
        if (ray_flags & 0x08u)
          return;
        uint inst_index = res.instance_id;
        uint geom_id = res.geometry_id;
        ulong rec = dxmt_hit_record_addr(*hit_table, sidecar, ray_contrib_off, geom_mult, inst_index, geom_id);
        uint chit_fn = rec ? reinterpret_cast<device const uint *>(rec)[1] : 0u;
        if (chit_fn == 0u)
          return;
        uint chit_uses = reinterpret_cast<device const uint *>(rec)[6] >> 16;
        st->inst_idx = inst_index;
        st->geom_idx = geom_id;
        st->inst_contrib = sidecar ? sidecar[inst_index] : 0u;
        if (chit_uses & DXMT_RT_USES_INSTANCE_ID)
          st->inst_id = res.user_instance_id;
        if (chit_uses & DXMT_RT_USES_PRIMITIVE_INDEX)
          st->prim_idx = res.primitive_id;
        st->tmax = res.distance;
        if (chit_uses & DXMT_RT_USES_HIT_KIND)
          st->hit_kind = res.triangle_front_facing ? 254u : 255u;
        float2 bary = res.triangle_barycentric_coord;
        st->proc_attr[0] = bary.x;
        st->proc_attr[1] = bary.y;
        st->attrib_ptr = reinterpret_cast<thread uchar *>(st->proc_attr);
        if (chit_uses & (DXMT_RT_USES_OBJECT_RAY | DXMT_RT_USES_OBJECT_TRANSFORMS)) {
          float4x3 w2o = res.world_to_object_transform;
          float3 coo = w2o * float4(o, 1.0f);
          float3 cod = w2o * float4(d, 0.0f);
          st->obj_origin[0] = coo.x; st->obj_origin[1] = coo.y; st->obj_origin[2] = coo.z;
          st->obj_dir[0] = cod.x; st->obj_dir[1] = cod.y; st->obj_dir[2] = cod.z;
          dxmt_store_mat4x3(st->o2w, res.object_to_world_transform);
          dxmt_store_mat4x3(st->w2o, w2o);
        }
        st->record_ptr = rec + 32ul;
        dxmt_rt_call_fn(chit_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
      } else if (args->miss_start_addr) {
        ulong mstride = args->miss_stride;
        ulong mrec = args->miss_start_addr + ulong(miss_idx) * mstride;
        if (!args->miss_size || (mrec + 32ul <= args->miss_start_addr + args->miss_size)) {
          uint miss_fn = reinterpret_cast<device const uint *>(mrec)[3];
          if (miss_fn > 0u) {
            st->tmax = tmax;
            st->record_ptr = mrec + 32ul;
            dxmt_rt_call_fn(miss_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
          }
        }
      }
  }
};

DXMT_ALWAYS_INLINE void dxmt_rt_trace_ray(
    thread uchar *st_ptr, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap,
    ulong tlas_va, uint ray_flags, uint inst_mask, uint ray_contrib_off, uint geom_mult, uint miss_idx,
    float ox, float oy, float oz, float tmin,
    float dx, float dy, float dz, float tmax,
    thread uchar *payload_ptr, uint payload_bytes, uint nested
) asm("dxmt.rt.trace_ray");

DXMT_ALWAYS_INLINE void dxmt_rt_trace_ray(
    thread uchar *st_ptr, constant void *global_rootsig, constant ulong *static_samplers,
    device const ulong *va_table, constant void *vft_wrap,
    ulong tlas_va, uint ray_flags, uint inst_mask, uint ray_contrib_off, uint geom_mult, uint miss_idx,
    float ox, float oy, float oz, float tmin,
    float dx, float dy, float dz, float tmax,
    thread uchar *payload_ptr, uint payload_bytes, uint nested
) {
  thread DXMTRTThreadState *st = reinterpret_cast<thread DXMTRTThreadState *>(st_ptr);
  /* _pad0 counts nested TraceRay calls. From the ray generation shader (depth 0) nothing but the record, payload
   * and attribute pointers is read after the call returns; nested calls (from closest hit / miss shaders) put the
   * whole hit state back. */
  /* nested is a constant of the calling shader (0 in a ray generation shader): there the copy below is dead code
   * and its 320 bytes of stack go away */
  uint depth = nested ? st->_pad0 : 0u;
  DXMTRTThreadState saved;
  ulong saved_record = st->record_ptr;
  thread uchar *saved_payload = st->payload_ptr;
  thread uchar *saved_attrib = st->attrib_ptr;
  if (depth)
    saved = *st;
  st->_pad0 = depth + 1u;

  st->ray_origin[0] = ox; st->ray_origin[1] = oy; st->ray_origin[2] = oz;
  st->ray_dir[0] = dx; st->ray_dir[1] = dy; st->ray_dir[2] = dz;
  st->tmin = tmin;
  st->tmax = tmax;
  st->ray_flags = ray_flags;
  st->payload_ptr = payload_ptr;
  st->attrib_ptr = nullptr;
  st->status_flags = 0u;
  st->active_ahit_fn = 0u;
  st->proc_best_t = tmax;

  device const DXMTRTDispatchArgs *args = reinterpret_cast<device const DXMTRTDispatchArgs *>(st->sbt_args_ptr);
  constant DXMTRTVFTWrap *w = reinterpret_cast<constant DXMTRTVFTWrap *>(vft_wrap);
  device const DXMTRTSlotVal *as_slot = dxmt_rt_va_find_val(va_table, tlas_va);
  ulong sidecar_va = dxmt_rt_va_find_u64(va_table, tlas_va | (1ul << 63));
  device const uint *sidecar = sidecar_va ? reinterpret_cast<device const uint *>(sidecar_va) : nullptr;

  if (!as_slot || !args) {
    if (args && args->miss_start_addr) {
      ulong mstride = args->miss_stride;
      ulong mrec = args->miss_start_addr + ulong(miss_idx) * mstride;
      if (!args->miss_size || (mrec + 32ul <= args->miss_start_addr + args->miss_size)) {
        uint miss_fn = reinterpret_cast<device const uint *>(mrec)[3];
        if (miss_fn > 0u) {
          st->tmax = tmax;
          st->record_ptr = mrec + 32ul;
          dxmt_rt_call_fn(miss_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
        }
      }
    }
    if (depth) {
      *st = saved;
    } else {
      st->record_ptr = saved_record;
      st->payload_ptr = saved_payload;
      st->attrib_ptr = saved_attrib;
      st->_pad0 = 0u;
    }
    return;
  }

  float cur_best_t = tmax;
  DXMTRTHitTable hit_table;
  hit_table.start = args->hitgroup_start_addr;
  hit_table.stride = args->hitgroup_stride;
  hit_table.end = args->hitgroup_size ? args->hitgroup_start_addr + args->hitgroup_size : 0ul;

#ifdef DXMT_RT_INTERSECTOR_PATH
  /* Pipelines without intersection shaders trace with an intersector: the any hit shaders run from the triangle
   * intersection function inside the hardware traversal instead of returning to a shader loop for every
   * candidate (2-3x faster on alpha tested geometry). */
  if ((w->flags & DXMT_RT_PIPE_INTERSECTOR) && payload_bytes <= DXMT_RT_ISECT_PAYLOAD_MAX && !(ray_flags & 0x100u)) {
    DXMTRTIsectPayload ip;
    ip.global_rs = reinterpret_cast<ulong>(global_rootsig);
    ip.static_samplers = reinterpret_cast<ulong>(static_samplers);
    ip.va_table = reinterpret_cast<ulong>(va_table);
    ip.vft_wrap = reinterpret_cast<ulong>(vft_wrap);
    ip.hit_start = hit_table.start;
    ip.hit_stride = hit_table.stride;
    ip.hit_end = hit_table.end;
    ip.sidecar = sidecar_va;
    ip.sbt_args = st->sbt_args_ptr;
    ip.ray_contrib_off = ray_contrib_off;
    ip.geom_mult = geom_mult;
    ip.ray_flags = ray_flags;
    uint words = (payload_bytes + 3u) / 4u;
    ip.payload_words = words;
    for (uint c = 0; c < 3u; c++) {
      ip.dispatch_id[c] = st->dispatch_id[c];
      ip.dispatch_dim[c] = st->dispatch_dim[c];
    }
    ip.tmin = tmin;
    ip.ray_origin[0] = ox; ip.ray_origin[1] = oy; ip.ray_origin[2] = oz;
    ip.ray_dir[0] = dx; ip.ray_dir[1] = dy; ip.ray_dir[2] = dz;
    /* payload_bytes is the size of the payload type, rounded to its 4 byte alignment */
    thread uint *pw = reinterpret_cast<thread uint *>(payload_ptr);
    for (uint i = 0; i < words; i++)
      ip.payload[i] = pw[i];

    intersector<triangle_data, instancing, world_space_data> isect;
    isect.assume_geometry_type(geometry_type::triangle);
    isect.set_geometry_cull_mode(geometry_cull_mode::bounding_box);
    if (ray_flags & 0x01u)
      isect.force_opacity(forced_opacity::opaque);
    else if (ray_flags & 0x02u)
      isect.force_opacity(forced_opacity::non_opaque);
    if (ray_flags & 0x04u)
      isect.accept_any_intersection(true);
    if (ray_flags & 0x10u)
      isect.set_triangle_cull_mode(triangle_cull_mode::back);
    else if (ray_flags & 0x20u)
      isect.set_triangle_cull_mode(triangle_cull_mode::front);
    if (ray_flags & 0x40u)
      isect.set_opacity_cull_mode(opacity_cull_mode::opaque);
    else if (ray_flags & 0x80u)
      isect.set_opacity_cull_mode(opacity_cull_mode::non_opaque);
    ray r(float3(ox, oy, oz), float3(dx, dy, dz), tmin, tmax);
        DXMTRTIsectDone done{st_ptr, global_rootsig, static_samplers, va_table, vft_wrap, pw, words, &hit_table, sidecar,
                         ray_contrib_off, geom_mult, miss_idx, ray_flags, args, float3(ox, oy, oz), float3(dx, dy, dz), tmax};
    auto res = isect.intersect(r, as_slot->as, inst_mask, w->isect_table, ip);
    done(res, ip);
    if (depth) {
      *st = saved;
    } else {
      st->record_ptr = saved_record;
      st->payload_ptr = saved_payload;
      st->attrib_ptr = saved_attrib;
      st->_pad0 = 0u;
    }
    return;
  }

#endif
  intersection_query<triangle_data, instancing> q;
  ray r(float3(ox, oy, oz), float3(dx, dy, dz), tmin, tmax);
  q.reset(r, as_slot->as, inst_mask, dxmt_rt_make_params(ray_flags));

  /* the hit record of the last candidate's instance and geometry: the candidates of a ray mostly come from the same
   * mesh, and finding the record is a chain of dependent device loads (sidecar, record) per candidate */
  uint cached_inst = ~0u, cached_geom = ~0u;
  ulong cached_rec = 0ul;
  uint cached_ahit = 0u, cached_uses = 0u, cached_contrib = 0u;
  while (q.next()) {
    uint inst_index = q.get_candidate_instance_id();
    uint geom_id = q.get_candidate_geometry_id();
    if (inst_index != cached_inst || geom_id != cached_geom) {
      cached_inst = inst_index;
      cached_geom = geom_id;
      cached_contrib = sidecar ? sidecar[inst_index] : 0u;
      cached_rec = dxmt_hit_record_addr(hit_table, sidecar, ray_contrib_off, geom_mult, inst_index, geom_id);
      cached_ahit = cached_rec ? reinterpret_cast<device const uint *>(cached_rec)[2] : 0u;
      cached_uses = cached_rec ? reinterpret_cast<device const uint *>(cached_rec)[6] & 0xffffu : 0u;
    }
    ulong rec = cached_rec;

    if (q.get_candidate_intersection_type() == intersection_type::triangle) {
      uint ahit_fn = cached_ahit;
      if (ahit_fn > 0u) {
        float cand_t = q.get_candidate_triangle_distance();
        float2 bary = q.get_candidate_triangle_barycentric_coord();
        thread float cand_bary[2] = {bary.x, bary.y};
        /* only the hit state this any hit shader reads (identifier word 6, low half) */
        uint ahit_uses = cached_uses;
        st->inst_idx = inst_index;
        st->geom_idx = geom_id;
        st->inst_contrib = cached_contrib;
        if (ahit_uses & DXMT_RT_USES_INSTANCE_ID)
          st->inst_id = q.get_candidate_user_instance_id();
        if (ahit_uses & DXMT_RT_USES_PRIMITIVE_INDEX)
          st->prim_idx = q.get_candidate_primitive_id();
        if (ahit_uses & DXMT_RT_USES_HIT_KIND)
          st->hit_kind = q.is_candidate_triangle_front_facing() ? 254u : 255u;
        st->tmax = cand_t;
        st->attrib_ptr = reinterpret_cast<thread uchar *>(cand_bary);
        if (ahit_uses & DXMT_RT_USES_OBJECT_RAY) {
          float3 coo = q.get_candidate_ray_origin();
          float3 cod = q.get_candidate_ray_direction();
          st->obj_origin[0] = coo.x; st->obj_origin[1] = coo.y; st->obj_origin[2] = coo.z;
          st->obj_dir[0] = cod.x; st->obj_dir[1] = cod.y; st->obj_dir[2] = cod.z;
        }
        if (ahit_uses & DXMT_RT_USES_OBJECT_TRANSFORMS) {
          dxmt_store_mat4x3(st->o2w, q.get_candidate_object_to_world_transform());
          dxmt_store_mat4x3(st->w2o, q.get_candidate_world_to_object_transform());
        }
        st->record_ptr = rec + 32ul;
        st->status_flags = DXMT_RT_AHIT_ACCEPT;
        dxmt_rt_call_fn(ahit_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
        if (st->status_flags & DXMT_RT_AHIT_ACCEPT) {
          q.commit_triangle_intersection();
          cur_best_t = min(cur_best_t, cand_t);
        }
        st->tmax = cur_best_t;
        if ((st->status_flags & DXMT_RT_TERMINATE) || ((st->status_flags & DXMT_RT_AHIT_ACCEPT) && (ray_flags & 0x04u))) {
          q.abort();
          break;
        }
      } else {
        q.commit_triangle_intersection();
        cur_best_t = min(cur_best_t, q.get_candidate_triangle_distance());
        st->tmax = cur_best_t;
        if (ray_flags & 0x04u) {
          q.abort();
          break;
        }
      }
    } else {
      if (!rec)
        continue;
      device const uint *rec_u = reinterpret_cast<device const uint *>(rec);
      uint isect_fn = rec_u[4];
      uint ahit_fn = rec_u[2];
      if (isect_fn > 0u) {
        st->inst_idx = inst_index;
        st->inst_id = q.get_candidate_user_instance_id();
        st->geom_idx = geom_id;
        st->prim_idx = q.get_candidate_primitive_id();
        st->inst_contrib = sidecar ? sidecar[inst_index] : 0u;
        float3 coo = q.get_candidate_ray_origin();
        float3 cod = q.get_candidate_ray_direction();
        st->obj_origin[0] = coo.x; st->obj_origin[1] = coo.y; st->obj_origin[2] = coo.z;
        st->obj_dir[0] = cod.x; st->obj_dir[1] = cod.y; st->obj_dir[2] = cod.z;
        dxmt_store_mat4x3(st->o2w, q.get_candidate_object_to_world_transform());
        dxmt_store_mat4x3(st->w2o, q.get_candidate_world_to_object_transform());
        st->record_ptr = rec + 32ul;
        st->active_ahit_fn = ahit_fn;
        st->status_flags &= ~(DXMT_RT_PROC_HIT | DXMT_RT_TERMINATE);
        dxmt_rt_call_fn(isect_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
        st->active_ahit_fn = 0u;
        if (st->status_flags & DXMT_RT_PROC_HIT) {
          q.commit_bounding_box_intersection(st->proc_best_t);
          cur_best_t = min(cur_best_t, st->proc_best_t);
        }
        st->tmax = cur_best_t;
        if (st->status_flags & DXMT_RT_TERMINATE) {
          q.abort();
          break;
        }
      }
    }
  }

  intersection_type ctype = q.get_committed_intersection_type();
  if (ctype != intersection_type::none) {
    if (!(ray_flags & 0x08u)) {
      uint inst_index = q.get_committed_instance_id();
      uint geom_id = q.get_committed_geometry_id();
      ulong rec = dxmt_hit_record_addr(hit_table, sidecar, ray_contrib_off, geom_mult, inst_index, geom_id);
      if (rec) {
        uint chit_fn = reinterpret_cast<device const uint *>(rec)[1];
        if (chit_fn > 0u) {
          /* only the hit state this closest hit shader reads (identifier word 6, high half) */
          uint chit_uses = reinterpret_cast<device const uint *>(rec)[6] >> 16;
          st->inst_idx = inst_index;
          st->geom_idx = geom_id;
          st->inst_contrib = sidecar ? sidecar[inst_index] : 0u;
          if (chit_uses & DXMT_RT_USES_INSTANCE_ID)
            st->inst_id = q.get_committed_user_instance_id();
          if (chit_uses & DXMT_RT_USES_PRIMITIVE_INDEX)
            st->prim_idx = q.get_committed_primitive_id();
          st->tmax = q.get_committed_distance();
          if (ctype == intersection_type::triangle) {
            if (chit_uses & DXMT_RT_USES_HIT_KIND)
              st->hit_kind = q.is_committed_triangle_front_facing() ? 254u : 255u;
            float2 bary = q.get_committed_triangle_barycentric_coord();
            st->proc_attr[0] = bary.x;
            st->proc_attr[1] = bary.y;
          }
          st->attrib_ptr = reinterpret_cast<thread uchar *>(st->proc_attr);
          if (chit_uses & DXMT_RT_USES_OBJECT_RAY) {
            float3 coo = q.get_committed_ray_origin();
            float3 cod = q.get_committed_ray_direction();
            st->obj_origin[0] = coo.x; st->obj_origin[1] = coo.y; st->obj_origin[2] = coo.z;
            st->obj_dir[0] = cod.x; st->obj_dir[1] = cod.y; st->obj_dir[2] = cod.z;
          }
          if (chit_uses & DXMT_RT_USES_OBJECT_TRANSFORMS) {
            dxmt_store_mat4x3(st->o2w, q.get_committed_object_to_world_transform());
            dxmt_store_mat4x3(st->w2o, q.get_committed_world_to_object_transform());
          }
          st->record_ptr = rec + 32ul;
          dxmt_rt_call_fn(chit_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
        }
      }
    }
  } else if (args->miss_start_addr) {
    ulong mstride = args->miss_stride;
    ulong mrec = args->miss_start_addr + ulong(miss_idx) * mstride;
    if (!args->miss_size || (mrec + 32ul <= args->miss_start_addr + args->miss_size)) {
      uint miss_fn = reinterpret_cast<device const uint *>(mrec)[3];
      if (miss_fn > 0u) {
        st->tmax = tmax;
        st->record_ptr = mrec + 32ul;
        dxmt_rt_call_fn(miss_fn - 1u, st_ptr, global_rootsig, static_samplers, va_table, vft_wrap);
      }
    }
  }

  if (depth) {
    *st = saved;
  } else {
    st->record_ptr = saved_record;
    st->payload_ptr = saved_payload;
    st->attrib_ptr = saved_attrib;
    st->_pad0 = 0u;
  }
}
