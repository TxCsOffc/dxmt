#pragma once
/* LUID of the GPU as Wine (win32u/D3DKMT) knows it. Loaders that look the adapter up through
 * D3DKMTOpenAdapterFromLuid (NGX/Streamline) need the same LUID that DXGI and D3D12 report.
 * Falls back to the Metal registry id when Wine has no single adapter. */
#include <windows.h>
#include <bit>
#include <cstdint>

namespace dxmt {

inline LUID
WineAdapterLuid(uint64_t metal_registry_id) {
  static LUID cached = {};
  static bool done = false;
  if (!done) {
    done = true;
    struct ADAPTER_INFO {
      UINT hAdapter;
      LUID AdapterLuid;
      ULONG NumOfSources;
      BOOL bPrecisePresentRegionsPreferred;
    };
    struct ENUMADAPTERS2 {
      ULONG NumAdapters;
      ADAPTER_INFO *pAdapters;
    };
    typedef LONG(WINAPI * PFN)(ENUMADAPTERS2 *);
    HMODULE gdi = GetModuleHandleA("gdi32.dll");
    if (!gdi)
      gdi = LoadLibraryA("gdi32.dll");
    auto fn = gdi ? (PFN)(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2") : nullptr;
    if (fn) {
      ENUMADAPTERS2 e = {};
      if (fn(&e) == 0 && e.NumAdapters >= 1) {
        ADAPTER_INFO infos[16] = {};
        e.NumAdapters = e.NumAdapters > 16 ? 16 : e.NumAdapters;
        e.pAdapters = infos;
        if (fn(&e) == 0 && e.NumAdapters >= 1)
          cached = infos[0].AdapterLuid;
      }
    }
  }
  if (cached.LowPart || cached.HighPart)
    return cached;
  return std::bit_cast<LUID>(__builtin_bswap64(metal_registry_id));
}

} // namespace dxmt
