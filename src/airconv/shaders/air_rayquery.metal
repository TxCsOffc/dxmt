#include <metal_stdlib>
#include <metal_raytracing>

using namespace metal;
using namespace metal::raytracing;

using dxmt_rq_t = intersection_query<triangle_data, instancing>;

static_assert(sizeof(instance_acceleration_structure) == sizeof(ulong), "AS handle must be 64-bit");

struct DXMTRayQuerySlotVal {
  instance_acceleration_structure as;
};

#define DXMT_ALWAYS_INLINE __attribute__((always_inline))

static DXMT_ALWAYS_INLINE device const DXMTRayQuerySlotVal *dxmt_va_find_val(device const ulong *va_table, ulong va) {
  if (va == 0ul || !va_table)
    return nullptr;
  ulong h = (va >> 8) ^ (va >> 24);
  h *= 0x9E3779B97F4A7C15ul;
  uint idx = uint(h ^ (h >> 32)) & 0xFFFFu;
  for (uint step = 0; step < 256u; step++) {
    uint slot = (idx + step) & 0xFFFFu;
    ulong k = va_table[slot * 2u];
    if (k == va)
      return reinterpret_cast<device const DXMTRayQuerySlotVal *>(&va_table[slot * 2u + 1u]);
    if (k == 0ul)
      return nullptr;
  }
  return nullptr;
}

static DXMT_ALWAYS_INLINE ulong dxmt_va_find_u64(device const ulong *va_table, ulong key) {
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

static DXMT_ALWAYS_INLINE intersection_params dxmt_make_params(uint ray_flags) {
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

DXMT_ALWAYS_INLINE void dxmt_rq_init(thread dxmt_rq_t &q) asm("dxmt.rq.init");
DXMT_ALWAYS_INLINE void dxmt_rq_init(thread dxmt_rq_t &q) { q.abort(); }

DXMT_ALWAYS_INLINE ulong dxmt_rq_trace(
    thread dxmt_rq_t &q, device const ulong *va_table, ulong tlas_va,
    uint ray_flags, uint mask,
    float ox, float oy, float oz, float tmin,
    float dx, float dy, float dz, float tmax
) asm("dxmt.rq.trace");

DXMT_ALWAYS_INLINE ulong dxmt_rq_trace(
    thread dxmt_rq_t &q, device const ulong *va_table, ulong tlas_va,
    uint ray_flags, uint mask,
    float ox, float oy, float oz, float tmin,
    float dx, float dy, float dz, float tmax
) {
  device const DXMTRayQuerySlotVal *as_slot = dxmt_va_find_val(va_table, tlas_va);
  if (!as_slot) {
    q.abort();
    return 0ul;
  }
  ray r(float3(ox, oy, oz), float3(dx, dy, dz), tmin, tmax);
  q.reset(r, as_slot->as, mask, dxmt_make_params(ray_flags));
  return dxmt_va_find_u64(va_table, tlas_va | (1ul << 63));
}

DXMT_ALWAYS_INLINE bool dxmt_rq_proceed(thread dxmt_rq_t &q) asm("dxmt.rq.proceed");
DXMT_ALWAYS_INLINE bool dxmt_rq_proceed(thread dxmt_rq_t &q) { return q.next(); }

DXMT_ALWAYS_INLINE void dxmt_rq_abort(thread dxmt_rq_t &q) asm("dxmt.rq.abort");
DXMT_ALWAYS_INLINE void dxmt_rq_abort(thread dxmt_rq_t &q) { q.abort(); }

DXMT_ALWAYS_INLINE void dxmt_rq_commit_tri(thread dxmt_rq_t &q) asm("dxmt.rq.commit_tri");
DXMT_ALWAYS_INLINE void dxmt_rq_commit_tri(thread dxmt_rq_t &q) { q.commit_triangle_intersection(); }

DXMT_ALWAYS_INLINE void dxmt_rq_commit_proc(thread dxmt_rq_t &q, float t) asm("dxmt.rq.commit_proc");
DXMT_ALWAYS_INLINE void dxmt_rq_commit_proc(thread dxmt_rq_t &q, float t) { q.commit_bounding_box_intersection(t); }

DXMT_ALWAYS_INLINE uint dxmt_rq_committed_status(thread dxmt_rq_t &q) asm("dxmt.rq.committed_status");
DXMT_ALWAYS_INLINE uint dxmt_rq_committed_status(thread dxmt_rq_t &q) {
  return uint(q.get_committed_intersection_type());
}

DXMT_ALWAYS_INLINE uint dxmt_rq_candidate_type(thread dxmt_rq_t &q) asm("dxmt.rq.candidate_type");
DXMT_ALWAYS_INLINE uint dxmt_rq_candidate_type(thread dxmt_rq_t &q) {
  return (q.get_candidate_intersection_type() == intersection_type::bounding_box) ? 1u : 0u;
}

DXMT_ALWAYS_INLINE bool dxmt_rq_candidate_proc_non_opaque(thread dxmt_rq_t &q) asm("dxmt.rq.cand_proc_non_opaque");
DXMT_ALWAYS_INLINE bool dxmt_rq_candidate_proc_non_opaque(thread dxmt_rq_t &q) {
  return q.is_candidate_non_opaque_bounding_box();
}

DXMT_ALWAYS_INLINE float dxmt_rq_world_origin(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.world_origin");
DXMT_ALWAYS_INLINE float dxmt_rq_world_origin(thread dxmt_rq_t &q, uint comp) {
  return q.get_world_space_ray_origin()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_world_dir(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.world_dir");
DXMT_ALWAYS_INLINE float dxmt_rq_world_dir(thread dxmt_rq_t &q, uint comp) {
  return q.get_world_space_ray_direction()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_tmin(thread dxmt_rq_t &q) asm("dxmt.rq.tmin");
DXMT_ALWAYS_INLINE float dxmt_rq_tmin(thread dxmt_rq_t &q) { return q.get_ray_min_distance(); }

DXMT_ALWAYS_INLINE float dxmt_rq_cand_t(thread dxmt_rq_t &q) asm("dxmt.rq.cand_t");
DXMT_ALWAYS_INLINE float dxmt_rq_cand_t(thread dxmt_rq_t &q) { return q.get_candidate_triangle_distance(); }

DXMT_ALWAYS_INLINE float dxmt_rq_comm_t(thread dxmt_rq_t &q) asm("dxmt.rq.comm_t");
DXMT_ALWAYS_INLINE float dxmt_rq_comm_t(thread dxmt_rq_t &q) { return q.get_committed_distance(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_cand_inst_idx(thread dxmt_rq_t &q) asm("dxmt.rq.cand_inst_idx");
DXMT_ALWAYS_INLINE uint dxmt_rq_cand_inst_idx(thread dxmt_rq_t &q) { return q.get_candidate_instance_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_cand_inst_id(thread dxmt_rq_t &q) asm("dxmt.rq.cand_inst_id");
DXMT_ALWAYS_INLINE uint dxmt_rq_cand_inst_id(thread dxmt_rq_t &q) { return q.get_candidate_user_instance_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_cand_geom_idx(thread dxmt_rq_t &q) asm("dxmt.rq.cand_geom_idx");
DXMT_ALWAYS_INLINE uint dxmt_rq_cand_geom_idx(thread dxmt_rq_t &q) { return q.get_candidate_geometry_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_cand_prim_idx(thread dxmt_rq_t &q) asm("dxmt.rq.cand_prim_idx");
DXMT_ALWAYS_INLINE uint dxmt_rq_cand_prim_idx(thread dxmt_rq_t &q) { return q.get_candidate_primitive_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_comm_inst_idx(thread dxmt_rq_t &q) asm("dxmt.rq.comm_inst_idx");
DXMT_ALWAYS_INLINE uint dxmt_rq_comm_inst_idx(thread dxmt_rq_t &q) { return q.get_committed_instance_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_comm_inst_id(thread dxmt_rq_t &q) asm("dxmt.rq.comm_inst_id");
DXMT_ALWAYS_INLINE uint dxmt_rq_comm_inst_id(thread dxmt_rq_t &q) { return q.get_committed_user_instance_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_comm_geom_idx(thread dxmt_rq_t &q) asm("dxmt.rq.comm_geom_idx");
DXMT_ALWAYS_INLINE uint dxmt_rq_comm_geom_idx(thread dxmt_rq_t &q) { return q.get_committed_geometry_id(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_comm_prim_idx(thread dxmt_rq_t &q) asm("dxmt.rq.comm_prim_idx");
DXMT_ALWAYS_INLINE uint dxmt_rq_comm_prim_idx(thread dxmt_rq_t &q) { return q.get_committed_primitive_id(); }

DXMT_ALWAYS_INLINE float dxmt_rq_cand_obj_origin(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.cand_obj_origin");
DXMT_ALWAYS_INLINE float dxmt_rq_cand_obj_origin(thread dxmt_rq_t &q, uint comp) {
  return q.get_candidate_ray_origin()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_cand_obj_dir(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.cand_obj_dir");
DXMT_ALWAYS_INLINE float dxmt_rq_cand_obj_dir(thread dxmt_rq_t &q, uint comp) {
  return q.get_candidate_ray_direction()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_comm_obj_origin(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.comm_obj_origin");
DXMT_ALWAYS_INLINE float dxmt_rq_comm_obj_origin(thread dxmt_rq_t &q, uint comp) {
  return q.get_committed_ray_origin()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_comm_obj_dir(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.comm_obj_dir");
DXMT_ALWAYS_INLINE float dxmt_rq_comm_obj_dir(thread dxmt_rq_t &q, uint comp) {
  return q.get_committed_ray_direction()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_cand_bary(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.cand_bary");
DXMT_ALWAYS_INLINE float dxmt_rq_cand_bary(thread dxmt_rq_t &q, uint comp) {
  return q.get_candidate_triangle_barycentric_coord()[comp];
}

DXMT_ALWAYS_INLINE float dxmt_rq_comm_bary(thread dxmt_rq_t &q, uint comp) asm("dxmt.rq.comm_bary");
DXMT_ALWAYS_INLINE float dxmt_rq_comm_bary(thread dxmt_rq_t &q, uint comp) {
  return q.get_committed_triangle_barycentric_coord()[comp];
}

DXMT_ALWAYS_INLINE bool dxmt_rq_cand_front_face(thread dxmt_rq_t &q) asm("dxmt.rq.cand_front_face");
DXMT_ALWAYS_INLINE bool dxmt_rq_cand_front_face(thread dxmt_rq_t &q) { return q.is_candidate_triangle_front_facing(); }

DXMT_ALWAYS_INLINE bool dxmt_rq_comm_front_face(thread dxmt_rq_t &q) asm("dxmt.rq.comm_front_face");
DXMT_ALWAYS_INLINE bool dxmt_rq_comm_front_face(thread dxmt_rq_t &q) { return q.is_committed_triangle_front_facing(); }

DXMT_ALWAYS_INLINE uint dxmt_rq_cand_contrib(thread dxmt_rq_t &q, ulong sidecar_va) asm("dxmt.rq.cand_contrib");
DXMT_ALWAYS_INLINE uint dxmt_rq_cand_contrib(thread dxmt_rq_t &q, ulong sidecar_va) {
  if (!sidecar_va)
    return 0u;
  return reinterpret_cast<device const uint *>(sidecar_va)[q.get_candidate_instance_id()];
}

DXMT_ALWAYS_INLINE uint dxmt_rq_comm_contrib(thread dxmt_rq_t &q, ulong sidecar_va) asm("dxmt.rq.comm_contrib");
DXMT_ALWAYS_INLINE uint dxmt_rq_comm_contrib(thread dxmt_rq_t &q, ulong sidecar_va) {
  if (!sidecar_va)
    return 0u;
  return reinterpret_cast<device const uint *>(sidecar_va)[q.get_committed_instance_id()];
}

DXMT_ALWAYS_INLINE float dxmt_rq_cand_o2w(thread dxmt_rq_t &q, uint row, uint col) asm("dxmt.rq.cand_o2w");
DXMT_ALWAYS_INLINE float dxmt_rq_cand_o2w(thread dxmt_rq_t &q, uint row, uint col) {
  return q.get_candidate_object_to_world_transform()[col][row];
}

DXMT_ALWAYS_INLINE float dxmt_rq_cand_w2o(thread dxmt_rq_t &q, uint row, uint col) asm("dxmt.rq.cand_w2o");
DXMT_ALWAYS_INLINE float dxmt_rq_cand_w2o(thread dxmt_rq_t &q, uint row, uint col) {
  return q.get_candidate_world_to_object_transform()[col][row];
}

DXMT_ALWAYS_INLINE float dxmt_rq_comm_o2w(thread dxmt_rq_t &q, uint row, uint col) asm("dxmt.rq.comm_o2w");
DXMT_ALWAYS_INLINE float dxmt_rq_comm_o2w(thread dxmt_rq_t &q, uint row, uint col) {
  return q.get_committed_object_to_world_transform()[col][row];
}

DXMT_ALWAYS_INLINE float dxmt_rq_comm_w2o(thread dxmt_rq_t &q, uint row, uint col) asm("dxmt.rq.comm_w2o");
DXMT_ALWAYS_INLINE float dxmt_rq_comm_w2o(thread dxmt_rq_t &q, uint row, uint col) {
  return q.get_committed_world_to_object_transform()[col][row];
}
