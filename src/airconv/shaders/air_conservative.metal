#include <metal_stdlib>

using namespace metal;

float4 dxmt_conservative_dilate(
    float4 p0, float4 p1, float4 p2, float2 half_pixel_ndc, uint out_idx
) asm("dxmt.conservative_dilate");

float4 dxmt_conservative_dilate(
    float4 p0, float4 p1, float4 p2, float2 half_pixel_ndc, uint out_idx
) {
  float4 orig = (out_idx == 0u) ? p0 : ((out_idx == 1u) ? p1 : p2);
  if (p0.w <= 0.0f || p1.w <= 0.0f || p2.w <= 0.0f) {
    return orig;
  }

  float2 n0 = p0.xy / p0.w;
  float2 n1 = p1.xy / p1.w;
  float2 n2 = p2.xy / p2.w;

  float area2 = (n1.x - n0.x) * (n2.y - n0.y) - (n1.y - n0.y) * (n2.x - n0.x);
  if (abs(area2) < 1e-8f) {
    /* Degenerate zero-area or sliver triangle: emit bounding right triangle covering full pixel AABB */
    float2 bmin = min(min(n0, n1), n2) - half_pixel_ndc;
    float2 bmax = max(max(n0, n1), n2) + half_pixel_ndc;
    float2 span = bmax - bmin;
    float2 ndc = (out_idx == 0u) ? bmin
               : ((out_idx == 1u) ? float2(bmin.x + 2.0f * span.x, bmin.y)
                                  : float2(bmin.x, bmin.y + 2.0f * span.y));
    return float4(ndc * orig.w, orig.z, orig.w);
  }

  float s = (area2 > 0.0f) ? 1.0f : -1.0f;
  float2 d0 = n1 - n0;
  float2 d1 = n2 - n1;
  float2 d2 = n0 - n2;
  float2 o0 = normalize(float2(d0.y, -d0.x) * s);
  float2 o1 = normalize(float2(d1.y, -d1.x) * s);
  float2 o2 = normalize(float2(d2.y, -d2.x) * s);

  float c0 = dot(n0, o0) + abs(o0.x) * half_pixel_ndc.x + abs(o0.y) * half_pixel_ndc.y;
  float c1 = dot(n1, o1) + abs(o1.x) * half_pixel_ndc.x + abs(o1.y) * half_pixel_ndc.y;
  float c2 = dot(n2, o2) + abs(o2.x) * half_pixel_ndc.x + abs(o2.y) * half_pixel_ndc.y;

  float2 ea, eb, ni;
  float ca, cb;
  if (out_idx == 0u) {
    ea = o2; ca = c2; eb = o0; cb = c0; ni = n0;
  } else if (out_idx == 1u) {
    ea = o0; ca = c0; eb = o1; cb = c1; ni = n1;
  } else {
    ea = o1; ca = c1; eb = o2; cb = c2; ni = n2;
  }

  float det = ea.x * eb.y - ea.y * eb.x;
  float2 ndc;
  if (abs(det) < 1e-4f) {
    ndc = ni + normalize(ea + eb) * half_pixel_ndc * 1.5f;
  } else {
    ndc = float2(ca * eb.y - cb * ea.y, ea.x * cb - eb.x * ca) / det;
    float2 max_shift = half_pixel_ndc * 4.0f + float2(1e-4f);
    ndc = clamp(ndc, ni - max_shift, ni + max_shift);
  }
  return float4(ndc * orig.w, orig.z, orig.w);
}
