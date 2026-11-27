#include <metal_stdlib>
using namespace metal;

#define DXMT_NOINLINE __attribute__((noinline))

static inline float dxmt_snorm8_to_f(uchar v) {
  char s = as_type<char>(v);
  return max(-1.0f, float(s) / 127.0f);
}
static inline float dxmt_snorm16_to_f(ushort v) {
  short s = as_type<short>(v);
  return max(-1.0f, float(s) / 32767.0f);
}
static inline uchar dxmt_f_to_unorm8(float f) {
  return uchar(round(clamp(f, 0.0f, 1.0f) * 255.0f));
}
static inline uchar dxmt_f_to_snorm8(float f) {
  return as_type<uchar>(char(round(clamp(f, -1.0f, 1.0f) * 127.0f)));
}
static inline ushort dxmt_f_to_unorm16(float f) {
  return ushort(round(clamp(f, 0.0f, 1.0f) * 65535.0f));
}
static inline ushort dxmt_f_to_snorm16(float f) {
  return as_type<ushort>(short(round(clamp(f, -1.0f, 1.0f) * 32767.0f)));
}

static inline uint dxmt_read_u32(device const uchar *base, ulong off) {
  return *reinterpret_cast<device const uint *>(base + off);
}
static inline ushort dxmt_read_u16(device const uchar *base, ulong off) {
  return *reinterpret_cast<device const ushort *>(base + off);
}
static inline uchar dxmt_read_u8(device const uchar *base, ulong off) {
  return *(base + off);
}
static inline void dxmt_write_u32(device uchar *base, ulong off, uint v) {
  *reinterpret_cast<device uint *>(base + off) = v;
}
static inline void dxmt_write_u16(device uchar *base, ulong off, ushort v) {
  *reinterpret_cast<device ushort *>(base + off) = v;
}
static inline void dxmt_write_u8(device uchar *base, ulong off, uchar v) {
  *(base + off) = v;
}

/* WMTPixelFormat numeric constants from winemetal.h */
enum {
  DXMT_FMT_A8_UNORM = 1,
  DXMT_FMT_R8_UNORM = 10,
  DXMT_FMT_R8_SNORM = 12,
  DXMT_FMT_R8_UINT = 13,
  DXMT_FMT_R8_SINT = 14,
  DXMT_FMT_R16_UNORM = 20,
  DXMT_FMT_R16_SNORM = 22,
  DXMT_FMT_R16_UINT = 23,
  DXMT_FMT_R16_SINT = 24,
  DXMT_FMT_R16_FLOAT = 25,
  DXMT_FMT_RG8_UNORM = 30,
  DXMT_FMT_RG8_SNORM = 32,
  DXMT_FMT_RG8_UINT = 33,
  DXMT_FMT_RG8_SINT = 34,
  DXMT_FMT_R32_UINT = 53,
  DXMT_FMT_R32_SINT = 54,
  DXMT_FMT_R32_FLOAT = 55,
  DXMT_FMT_RG16_UNORM = 60,
  DXMT_FMT_RG16_SNORM = 62,
  DXMT_FMT_RG16_UINT = 63,
  DXMT_FMT_RG16_SINT = 64,
  DXMT_FMT_RG16_FLOAT = 65,
  DXMT_FMT_RGBA8_UNORM = 70,
  DXMT_FMT_RGBA8_UNORM_SRGB = 71,
  DXMT_FMT_RGBA8_SNORM = 72,
  DXMT_FMT_RGBA8_UINT = 73,
  DXMT_FMT_RGBA8_SINT = 74,
  DXMT_FMT_BGRA8_UNORM = 80,
  DXMT_FMT_BGRA8_UNORM_SRGB = 81,
  DXMT_FMT_RGB10A2_UNORM = 90,
  DXMT_FMT_RGB10A2_UINT = 91,
  DXMT_FMT_RG11B10_FLOAT = 92,
  DXMT_FMT_RG32_UINT = 103,
  DXMT_FMT_RG32_SINT = 104,
  DXMT_FMT_RG32_FLOAT = 105,
  DXMT_FMT_RGBA16_UNORM = 110,
  DXMT_FMT_RGBA16_SNORM = 112,
  DXMT_FMT_RGBA16_UINT = 113,
  DXMT_FMT_RGBA16_SINT = 114,
  DXMT_FMT_RGBA16_FLOAT = 115,
  DXMT_FMT_RGBA32_UINT = 123,
  DXMT_FMT_RGBA32_SINT = 124,
  DXMT_FMT_RGBA32_FLOAT = 125,
};

extern "C" DXMT_NOINLINE float4 dxmt_sparse_texel_load_f32(ulong base_ptr, uint elem_idx, uint mtl_fmt) {
  device const uchar *base = reinterpret_cast<device const uchar *>(base_ptr);
  ulong idx = ulong(elem_idx);
  switch (mtl_fmt) {
  case DXMT_FMT_RG16_FLOAT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    half2 h = as_type<half2>(w);
    return float4(float(h.x), float(h.y), 0.0f, 1.0f);
  }
  case DXMT_FMT_RGBA16_FLOAT: {
    uint w0 = dxmt_read_u32(base, idx * 8ul);
    uint w1 = dxmt_read_u32(base, idx * 8ul + 4ul);
    half2 h0 = as_type<half2>(w0);
    half2 h1 = as_type<half2>(w1);
    return float4(float(h0.x), float(h0.y), float(h1.x), float(h1.y));
  }
  case DXMT_FMT_R16_FLOAT: {
    half h = as_type<half>(dxmt_read_u16(base, idx * 2ul));
    return float4(float(h), 0.0f, 0.0f, 1.0f);
  }
  case DXMT_FMT_R32_FLOAT:
    return float4(as_type<float>(dxmt_read_u32(base, idx * 4ul)), 0.0f, 0.0f, 1.0f);
  case DXMT_FMT_RG32_FLOAT:
    return float4(as_type<float>(dxmt_read_u32(base, idx * 8ul)),
                  as_type<float>(dxmt_read_u32(base, idx * 8ul + 4ul)), 0.0f, 1.0f);
  case DXMT_FMT_RGBA32_FLOAT:
    return float4(as_type<float>(dxmt_read_u32(base, idx * 16ul)),
                  as_type<float>(dxmt_read_u32(base, idx * 16ul + 4ul)),
                  as_type<float>(dxmt_read_u32(base, idx * 16ul + 8ul)),
                  as_type<float>(dxmt_read_u32(base, idx * 16ul + 12ul)));
  case DXMT_FMT_A8_UNORM:
    return float4(0.0f, 0.0f, 0.0f, float(dxmt_read_u8(base, idx)) / 255.0f);
  case DXMT_FMT_R8_UNORM:
    return float4(float(dxmt_read_u8(base, idx)) / 255.0f, 0.0f, 0.0f, 1.0f);
  case DXMT_FMT_R8_SNORM:
    return float4(dxmt_snorm8_to_f(dxmt_read_u8(base, idx)), 0.0f, 0.0f, 1.0f);
  case DXMT_FMT_RG8_UNORM: {
    ushort w = dxmt_read_u16(base, idx * 2ul);
    return float4(float(w & 0xFFu) / 255.0f, float((w >> 8) & 0xFFu) / 255.0f, 0.0f, 1.0f);
  }
  case DXMT_FMT_RG8_SNORM: {
    ushort w = dxmt_read_u16(base, idx * 2ul);
    return float4(dxmt_snorm8_to_f(uchar(w & 0xFFu)), dxmt_snorm8_to_f(uchar((w >> 8) & 0xFFu)), 0.0f, 1.0f);
  }
  case DXMT_FMT_RGBA8_UNORM:
  case DXMT_FMT_RGBA8_UNORM_SRGB:
    return unpack_unorm4x8_to_float(dxmt_read_u32(base, idx * 4ul));
  case DXMT_FMT_BGRA8_UNORM:
  case DXMT_FMT_BGRA8_UNORM_SRGB: {
    float4 c = unpack_unorm4x8_to_float(dxmt_read_u32(base, idx * 4ul));
    return float4(c.z, c.y, c.x, c.w);
  }
  case DXMT_FMT_RGBA8_SNORM:
    return unpack_snorm4x8_to_float(dxmt_read_u32(base, idx * 4ul));
  case DXMT_FMT_R16_UNORM:
    return float4(float(dxmt_read_u16(base, idx * 2ul)) / 65535.0f, 0.0f, 0.0f, 1.0f);
  case DXMT_FMT_R16_SNORM:
    return float4(dxmt_snorm16_to_f(dxmt_read_u16(base, idx * 2ul)), 0.0f, 0.0f, 1.0f);
  case DXMT_FMT_RG16_UNORM: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return float4(unpack_unorm2x16_to_float(w), 0.0f, 1.0f);
  }
  case DXMT_FMT_RG16_SNORM: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return float4(unpack_snorm2x16_to_float(w), 0.0f, 1.0f);
  }
  case DXMT_FMT_RGBA16_UNORM: {
    uint w0 = dxmt_read_u32(base, idx * 8ul);
    uint w1 = dxmt_read_u32(base, idx * 8ul + 4ul);
    return float4(unpack_unorm2x16_to_float(w0), unpack_unorm2x16_to_float(w1));
  }
  case DXMT_FMT_RGBA16_SNORM: {
    uint w0 = dxmt_read_u32(base, idx * 8ul);
    uint w1 = dxmt_read_u32(base, idx * 8ul + 4ul);
    return float4(unpack_snorm2x16_to_float(w0), unpack_snorm2x16_to_float(w1));
  }
  case DXMT_FMT_RGB10A2_UNORM: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return float4(float(w & 0x3FFu) / 1023.0f,
                  float((w >> 10) & 0x3FFu) / 1023.0f,
                  float((w >> 20) & 0x3FFu) / 1023.0f,
                  float((w >> 30) & 0x3u) / 3.0f);
  }
  case DXMT_FMT_RG11B10_FLOAT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    /* 11-bit (6m,5e) -> half (shift left 4); 10-bit (5m,5e) -> half (shift left 5) */
    ushort hx = ushort((w & 0x7FFu) << 4);
    ushort hy = ushort(((w >> 11) & 0x7FFu) << 4);
    ushort hz = ushort(((w >> 22) & 0x3FFu) << 5);
    return float4(float(as_type<half>(hx)), float(as_type<half>(hy)), float(as_type<half>(hz)), 1.0f);
  }
  default:
    return float4(0.0f);
  }
}

extern "C" DXMT_NOINLINE uint4 dxmt_sparse_texel_load_u32(ulong base_ptr, uint elem_idx, uint mtl_fmt) {
  device const uchar *base = reinterpret_cast<device const uchar *>(base_ptr);
  ulong idx = ulong(elem_idx);
  switch (mtl_fmt) {
  case DXMT_FMT_R8_UINT:
    return uint4(uint(dxmt_read_u8(base, idx)), 0u, 0u, 1u);
  case DXMT_FMT_RG8_UINT: {
    ushort w = dxmt_read_u16(base, idx * 2ul);
    return uint4(w & 0xFFu, (w >> 8) & 0xFFu, 0u, 1u);
  }
  case DXMT_FMT_RGBA8_UINT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return uint4(w & 0xFFu, (w >> 8) & 0xFFu, (w >> 16) & 0xFFu, (w >> 24) & 0xFFu);
  }
  case DXMT_FMT_R16_UINT:
    return uint4(uint(dxmt_read_u16(base, idx * 2ul)), 0u, 0u, 1u);
  case DXMT_FMT_RG16_UINT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return uint4(w & 0xFFFFu, w >> 16, 0u, 1u);
  }
  case DXMT_FMT_RGBA16_UINT: {
    uint w0 = dxmt_read_u32(base, idx * 8ul);
    uint w1 = dxmt_read_u32(base, idx * 8ul + 4ul);
    return uint4(w0 & 0xFFFFu, w0 >> 16, w1 & 0xFFFFu, w1 >> 16);
  }
  case DXMT_FMT_RGB10A2_UINT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return uint4(w & 0x3FFu, (w >> 10) & 0x3FFu, (w >> 20) & 0x3FFu, (w >> 30) & 0x3u);
  }
  case DXMT_FMT_R32_UINT:
    return uint4(dxmt_read_u32(base, idx * 4ul), 0u, 0u, 1u);
  case DXMT_FMT_RG32_UINT:
    return uint4(dxmt_read_u32(base, idx * 8ul), dxmt_read_u32(base, idx * 8ul + 4ul), 0u, 1u);
  case DXMT_FMT_RGBA32_UINT:
    return uint4(dxmt_read_u32(base, idx * 16ul), dxmt_read_u32(base, idx * 16ul + 4ul),
                 dxmt_read_u32(base, idx * 16ul + 8ul), dxmt_read_u32(base, idx * 16ul + 12ul));
  default:
    return uint4(0u);
  }
}

extern "C" DXMT_NOINLINE int4 dxmt_sparse_texel_load_s32(ulong base_ptr, uint elem_idx, uint mtl_fmt) {
  device const uchar *base = reinterpret_cast<device const uchar *>(base_ptr);
  ulong idx = ulong(elem_idx);
  switch (mtl_fmt) {
  case DXMT_FMT_R8_SINT:
    return int4(int(as_type<char>(dxmt_read_u8(base, idx))), 0, 0, 1);
  case DXMT_FMT_RG8_SINT: {
    ushort w = dxmt_read_u16(base, idx * 2ul);
    return int4(int(as_type<char>(uchar(w & 0xFFu))), int(as_type<char>(uchar((w >> 8) & 0xFFu))), 0, 1);
  }
  case DXMT_FMT_RGBA8_SINT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return int4(int(as_type<char>(uchar(w & 0xFFu))),
                int(as_type<char>(uchar((w >> 8) & 0xFFu))),
                int(as_type<char>(uchar((w >> 16) & 0xFFu))),
                int(as_type<char>(uchar((w >> 24) & 0xFFu))));
  }
  case DXMT_FMT_R16_SINT:
    return int4(int(as_type<short>(dxmt_read_u16(base, idx * 2ul))), 0, 0, 1);
  case DXMT_FMT_RG16_SINT: {
    uint w = dxmt_read_u32(base, idx * 4ul);
    return int4(int(as_type<short>(ushort(w & 0xFFFFu))), int(as_type<short>(ushort(w >> 16))), 0, 1);
  }
  case DXMT_FMT_RGBA16_SINT: {
    uint w0 = dxmt_read_u32(base, idx * 8ul);
    uint w1 = dxmt_read_u32(base, idx * 8ul + 4ul);
    return int4(int(as_type<short>(ushort(w0 & 0xFFFFu))), int(as_type<short>(ushort(w0 >> 16))),
                int(as_type<short>(ushort(w1 & 0xFFFFu))), int(as_type<short>(ushort(w1 >> 16))));
  }
  case DXMT_FMT_R32_SINT:
    return int4(as_type<int>(dxmt_read_u32(base, idx * 4ul)), 0, 0, 1);
  case DXMT_FMT_RG32_SINT:
    return int4(as_type<int>(dxmt_read_u32(base, idx * 8ul)),
                as_type<int>(dxmt_read_u32(base, idx * 8ul + 4ul)), 0, 1);
  case DXMT_FMT_RGBA32_SINT:
    return int4(as_type<int>(dxmt_read_u32(base, idx * 16ul)),
                as_type<int>(dxmt_read_u32(base, idx * 16ul + 4ul)),
                as_type<int>(dxmt_read_u32(base, idx * 16ul + 8ul)),
                as_type<int>(dxmt_read_u32(base, idx * 16ul + 12ul)));
  default:
    return int4(0);
  }
}

extern "C" DXMT_NOINLINE void dxmt_sparse_texel_store_f32(ulong base_ptr, uint elem_idx, uint mtl_fmt, float4 val) {
  device uchar *base = reinterpret_cast<device uchar *>(base_ptr);
  ulong idx = ulong(elem_idx);
  switch (mtl_fmt) {
  case DXMT_FMT_RG16_FLOAT:
    dxmt_write_u32(base, idx * 4ul, as_type<uint>(half2(half(val.x), half(val.y))));
    break;
  case DXMT_FMT_RGBA16_FLOAT:
    dxmt_write_u32(base, idx * 8ul, as_type<uint>(half2(half(val.x), half(val.y))));
    dxmt_write_u32(base, idx * 8ul + 4ul, as_type<uint>(half2(half(val.z), half(val.w))));
    break;
  case DXMT_FMT_R16_FLOAT:
    dxmt_write_u16(base, idx * 2ul, as_type<ushort>(half(val.x)));
    break;
  case DXMT_FMT_R32_FLOAT:
    dxmt_write_u32(base, idx * 4ul, as_type<uint>(val.x));
    break;
  case DXMT_FMT_RG32_FLOAT:
    dxmt_write_u32(base, idx * 8ul, as_type<uint>(val.x));
    dxmt_write_u32(base, idx * 8ul + 4ul, as_type<uint>(val.y));
    break;
  case DXMT_FMT_RGBA32_FLOAT:
    dxmt_write_u32(base, idx * 16ul, as_type<uint>(val.x));
    dxmt_write_u32(base, idx * 16ul + 4ul, as_type<uint>(val.y));
    dxmt_write_u32(base, idx * 16ul + 8ul, as_type<uint>(val.z));
    dxmt_write_u32(base, idx * 16ul + 12ul, as_type<uint>(val.w));
    break;
  case DXMT_FMT_A8_UNORM:
    dxmt_write_u8(base, idx, dxmt_f_to_unorm8(val.w));
    break;
  case DXMT_FMT_R8_UNORM:
    dxmt_write_u8(base, idx, dxmt_f_to_unorm8(val.x));
    break;
  case DXMT_FMT_R8_SNORM:
    dxmt_write_u8(base, idx, dxmt_f_to_snorm8(val.x));
    break;
  case DXMT_FMT_RG8_UNORM:
    dxmt_write_u16(base, idx * 2ul, ushort(dxmt_f_to_unorm8(val.x)) | (ushort(dxmt_f_to_unorm8(val.y)) << 8));
    break;
  case DXMT_FMT_RG8_SNORM:
    dxmt_write_u16(base, idx * 2ul, ushort(dxmt_f_to_snorm8(val.x)) | (ushort(dxmt_f_to_snorm8(val.y)) << 8));
    break;
  case DXMT_FMT_RGBA8_UNORM:
  case DXMT_FMT_RGBA8_UNORM_SRGB:
    dxmt_write_u32(base, idx * 4ul, pack_float_to_unorm4x8(val));
    break;
  case DXMT_FMT_BGRA8_UNORM:
  case DXMT_FMT_BGRA8_UNORM_SRGB:
    dxmt_write_u32(base, idx * 4ul, pack_float_to_unorm4x8(float4(val.z, val.y, val.x, val.w)));
    break;
  case DXMT_FMT_RGBA8_SNORM:
    dxmt_write_u32(base, idx * 4ul, pack_float_to_snorm4x8(val));
    break;
  case DXMT_FMT_R16_UNORM:
    dxmt_write_u16(base, idx * 2ul, dxmt_f_to_unorm16(val.x));
    break;
  case DXMT_FMT_R16_SNORM:
    dxmt_write_u16(base, idx * 2ul, dxmt_f_to_snorm16(val.x));
    break;
  case DXMT_FMT_RG16_UNORM:
    dxmt_write_u32(base, idx * 4ul, pack_float_to_unorm2x16(val.xy));
    break;
  case DXMT_FMT_RG16_SNORM:
    dxmt_write_u32(base, idx * 4ul, pack_float_to_snorm2x16(val.xy));
    break;
  case DXMT_FMT_RGBA16_UNORM:
    dxmt_write_u32(base, idx * 8ul, pack_float_to_unorm2x16(val.xy));
    dxmt_write_u32(base, idx * 8ul + 4ul, pack_float_to_unorm2x16(val.zw));
    break;
  case DXMT_FMT_RGBA16_SNORM:
    dxmt_write_u32(base, idx * 8ul, pack_float_to_snorm2x16(val.xy));
    dxmt_write_u32(base, idx * 8ul + 4ul, pack_float_to_snorm2x16(val.zw));
    break;
  case DXMT_FMT_RGB10A2_UNORM: {
    uint r = uint(round(clamp(val.x, 0.0f, 1.0f) * 1023.0f));
    uint g = uint(round(clamp(val.y, 0.0f, 1.0f) * 1023.0f));
    uint b = uint(round(clamp(val.z, 0.0f, 1.0f) * 1023.0f));
    uint a = uint(round(clamp(val.w, 0.0f, 1.0f) * 3.0f));
    dxmt_write_u32(base, idx * 4ul, r | (g << 10) | (b << 20) | (a << 30));
    break;
  }
  default:
    break;
  }
}

extern "C" DXMT_NOINLINE void dxmt_sparse_texel_store_u32(ulong base_ptr, uint elem_idx, uint mtl_fmt, uint4 val) {
  device uchar *base = reinterpret_cast<device uchar *>(base_ptr);
  ulong idx = ulong(elem_idx);
  switch (mtl_fmt) {
  case DXMT_FMT_R8_UINT:
    dxmt_write_u8(base, idx, uchar(val.x));
    break;
  case DXMT_FMT_RG8_UINT:
    dxmt_write_u16(base, idx * 2ul, ushort(val.x & 0xFFu) | (ushort(val.y & 0xFFu) << 8));
    break;
  case DXMT_FMT_RGBA8_UINT:
    dxmt_write_u32(base, idx * 4ul, (val.x & 0xFFu) | ((val.y & 0xFFu) << 8) | ((val.z & 0xFFu) << 16) | ((val.w & 0xFFu) << 24));
    break;
  case DXMT_FMT_R16_UINT:
    dxmt_write_u16(base, idx * 2ul, ushort(val.x));
    break;
  case DXMT_FMT_RG16_UINT:
    dxmt_write_u32(base, idx * 4ul, (val.x & 0xFFFFu) | ((val.y & 0xFFFFu) << 16));
    break;
  case DXMT_FMT_RGBA16_UINT:
    dxmt_write_u32(base, idx * 8ul, (val.x & 0xFFFFu) | ((val.y & 0xFFFFu) << 16));
    dxmt_write_u32(base, idx * 8ul + 4ul, (val.z & 0xFFFFu) | ((val.w & 0xFFFFu) << 16));
    break;
  case DXMT_FMT_RGB10A2_UINT:
    dxmt_write_u32(base, idx * 4ul, (val.x & 0x3FFu) | ((val.y & 0x3FFu) << 10) | ((val.z & 0x3FFu) << 20) | ((val.w & 0x3u) << 30));
    break;
  case DXMT_FMT_R32_UINT:
    dxmt_write_u32(base, idx * 4ul, val.x);
    break;
  case DXMT_FMT_RG32_UINT:
    dxmt_write_u32(base, idx * 8ul, val.x);
    dxmt_write_u32(base, idx * 8ul + 4ul, val.y);
    break;
  case DXMT_FMT_RGBA32_UINT:
    dxmt_write_u32(base, idx * 16ul, val.x);
    dxmt_write_u32(base, idx * 16ul + 4ul, val.y);
    dxmt_write_u32(base, idx * 16ul + 8ul, val.z);
    dxmt_write_u32(base, idx * 16ul + 12ul, val.w);
    break;
  default:
    break;
  }
}

extern "C" DXMT_NOINLINE void dxmt_sparse_texel_store_s32(ulong base_ptr, uint elem_idx, uint mtl_fmt, int4 val) {
  dxmt_sparse_texel_store_u32(base_ptr, elem_idx, mtl_fmt, as_type<uint4>(val));
}
