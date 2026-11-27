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

#include "d3d12.h"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "dxgi_interfaces.h"
#include "log/log.hpp"
#include "util_string.hpp"

namespace dxmt {

Logger Logger::s_instance("d3d12.log");

extern "C" HRESULT WINAPI
D3D12CreateDevice(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice) {

  Com<IDXGIAdapter> dxgi_adapter = nullptr;
  Com<IDXGIFactory> dxgi_factory = nullptr;
  Com<IMTLDXGIAdapter> dxgi_adapter_mtl = nullptr;

  WARN("D3D12CreateDevice: minimum feature level ", std::hex, uint32_t(MinimumFeatureLevel), std::dec, ppDevice ? "" : " (probe)");
  if (MinimumFeatureLevel < D3D_FEATURE_LEVEL_11_0)
    return E_INVALIDARG;

  HRESULT hr;

  if (!pAdapter) {
    hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory));

    if (FAILED(hr)) {
      ERR("D3D12CreateDevice: Failed to create a DXGI factory");
      return hr;
    }

    if (FAILED(hr = dxgi_factory->EnumAdapters(0, &dxgi_adapter))) {
      ERR("D3D12CreateDevice: No default adapter available");
      return hr;
    }
  } else {
    dxgi_adapter = com_cast<IDXGIAdapter>(pAdapter);
  }

  if (FAILED(hr = dxgi_adapter->QueryInterface(IID_PPV_ARGS(&dxgi_adapter_mtl)))) {
    ERR("D3D12CreateDevice: Not a DXMT adapter");
    return hr;
  }

  if (!ppDevice)
    return S_FALSE;

  return dxmt::CreateD3D12Device(dxgi_adapter_mtl.ptr(), MinimumFeatureLevel, riid, ppDevice);
}

extern "C" HRESULT WINAPI
D3D12GetInterface(REFCLSID rcslid, REFIID iid, void **debug) {
  WARN("D3D12GetInterface: Unknown interface query ", dxmt::str::format(iid));
  return E_NOINTERFACE;
}

/* DRED settings: games enable device-removed breadcrumbs and page fault data
 * before creating the device. There is nothing to record here, so the settings
 * are accepted and ignored (vkd3d-proton does the same). */
class DredSettings final : public ID3D12DeviceRemovedExtendedDataSettings1 {
public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12DeviceRemovedExtendedDataSettings) ||
        riid == __uuidof(ID3D12DeviceRemovedExtendedDataSettings1)) {
      *ppv = this;
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  void STDMETHODCALLTYPE SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT e) override {
    dxmt::GetDredEnablement().auto_breadcrumbs = e;
  }
  void STDMETHODCALLTYPE SetPageFaultEnablement(D3D12_DRED_ENABLEMENT e) override {
    dxmt::GetDredEnablement().page_fault = e;
  }
  void STDMETHODCALLTYPE SetWatsonDumpEnablement(D3D12_DRED_ENABLEMENT e) override {
    dxmt::GetDredEnablement().watson_dump = e;
  }
  void STDMETHODCALLTYPE SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT e) override {
    dxmt::GetDredEnablement().breadcrumb_context = e;
  }
};

static DredSettings dred_settings;

extern "C" HRESULT WINAPI
D3D12GetDebugInterface(REFIID iid, void **debug) {
  if (iid == __uuidof(ID3D12DeviceRemovedExtendedDataSettings) ||
      iid == __uuidof(ID3D12DeviceRemovedExtendedDataSettings1)) {
    if (!debug) return S_FALSE;
    return dred_settings.QueryInterface(iid, debug);
  }
  WARN("D3D12GetDebugInterface: Unknown interface query ", dxmt::str::format(iid));
  if (debug) *debug = nullptr;
  return E_NOINTERFACE;
}

BOOL WINAPI
DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);
  return TRUE;
}

} // namespace dxmt