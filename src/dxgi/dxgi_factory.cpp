#include "com/com_pointer.hpp"
#include "config/config.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "com/com_guid.hpp"
#include "log/log.hpp"
#include "util_hotpatch.h"
#include "util_string.hpp"
#include "wsi_window.hpp"
#include "Metal.hpp"
#include <mutex>
#include <vector>
#include <algorithm>

namespace dxmt {

/* DXGI status notifications. Occlusion: a watcher thread posts the registered message / sets the registered event
 * when a registered window becomes occluded (hidden or minimized) or visible again. Stereo status never changes
 * (stereo is not available), so stereo registrations are kept but never fire. */
class DXGIStatusRegistry {
public:
  static DXGIStatusRegistry &
  get() {
    static DXGIStatusRegistry r;
    return r;
  }

  DWORD
  add(bool occlusion, HWND hwnd, UINT msg, HANDLE event) {
    std::lock_guard<std::mutex> lock(mutex_);
    Entry e{};
    e.cookie = ++next_cookie_;
    e.occlusion = occlusion;
    e.hwnd = hwnd;
    e.msg = msg;
    if (event)
      DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &e.event, 0, FALSE, DUPLICATE_SAME_ACCESS);
    e.occluded = occlusion && IsOccluded(hwnd);
    entries_.push_back(e);
    if (occlusion && !thread_) {
      stop_ = false;
      thread_ = CreateThread(nullptr, 0, &DXGIStatusRegistry::Run, this, 0, nullptr);
    }
    return e.cookie;
  }

  void
  remove(bool occlusion, DWORD cookie) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->cookie == cookie && it->occlusion == occlusion) {
        if (it->event)
          CloseHandle(it->event);
        entries_.erase(it);
        return;
      }
    }
  }

private:
  struct Entry {
    DWORD cookie;
    bool occlusion;
    HWND hwnd;
    UINT msg;
    HANDLE event;
    bool occluded;
  };

  static bool
  IsOccluded(HWND hwnd) {
    if (!hwnd)
      return false;
    return !IsWindowVisible(hwnd) || IsIconic(hwnd);
  }

  static DWORD WINAPI
  Run(void *ctx) {
    auto self = static_cast<DXGIStatusRegistry *>(ctx);
    for (;;) {
      Sleep(100);
      std::lock_guard<std::mutex> lock(self->mutex_);
      for (auto &e : self->entries_) {
        if (!e.occlusion)
          continue;
        /* an event registration watches the window the application associated with the factory, else the
         * foreground window of this process */
        HWND hwnd = e.hwnd ? e.hwnd : GetForegroundWindow();
        bool occluded = IsOccluded(hwnd);
        if (occluded == e.occluded)
          continue;
        e.occluded = occluded;
        if (e.hwnd && e.msg)
          PostMessageW(e.hwnd, e.msg, 0, 0);
        if (e.event)
          SetEvent(e.event);
      }
    }
    return 0;
  }

  std::mutex mutex_;
  std::vector<Entry> entries_;
  DWORD next_cookie_ = 0;
  HANDLE thread_ = nullptr;
  bool stop_ = false;
};

Com<IMTLDXGIAdapter> CreateAdapter(WMT::Device Device,
                                   IDXGIFactory2 *pFactory, Config &config);

class MTLDXGIFactory : public MTLDXGIObject<IDXGIFactory6> {

public:
  MTLDXGIFactory(UINT Flags) : flags_(Flags) {};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIFactory) || riid == __uuidof(IDXGIFactory1) ||
        riid == __uuidof(IDXGIFactory2) || riid == __uuidof(IDXGIFactory2) ||
        riid == __uuidof(IDXGIFactory3) || riid == __uuidof(IDXGIFactory4) ||
        riid == __uuidof(IDXGIFactory5) || riid == __uuidof(IDXGIFactory6)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDXGIFactory2), riid)) {
      WARN("DXGIFactory: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) final {
    InitReturnPtr(ppParent);

    WARN("DXGIFactory::GetParent: Unknown interface query ", str::format(riid));
    return E_NOINTERFACE;
  }

  BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() final {
    // We don't support Stereo 3D at the moment
    return FALSE;
  }

  HRESULT STDMETHODCALLTYPE
  CreateSoftwareAdapter(HMODULE Module, IDXGIAdapter **ppAdapter) final {
    InitReturnPtr(ppAdapter);

    if (ppAdapter == nullptr)
      return DXGI_ERROR_INVALID_CALL;

    ERR("Software adapters not supported");
    return DXGI_ERROR_UNSUPPORTED;
  }

  DXMT_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(IUnknown *pDevice, DXGI_SWAP_CHAIN_DESC *pDesc,
                  IDXGISwapChain **ppSwapChain) final {
    if (ppSwapChain == nullptr || pDesc == nullptr || pDevice == nullptr)
      return DXGI_ERROR_INVALID_CALL;

    DXGI_SWAP_CHAIN_DESC1 desc;
    desc.Width = pDesc->BufferDesc.Width;
    desc.Height = pDesc->BufferDesc.Height;
    desc.Format = pDesc->BufferDesc.Format;
    desc.Stereo = FALSE;
    desc.SampleDesc = pDesc->SampleDesc;
    desc.BufferUsage = pDesc->BufferUsage;
    desc.BufferCount = pDesc->BufferCount;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = pDesc->SwapEffect;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = pDesc->Flags;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC descFs;
    descFs.RefreshRate = pDesc->BufferDesc.RefreshRate;
    descFs.ScanlineOrdering = pDesc->BufferDesc.ScanlineOrdering;
    descFs.Scaling = pDesc->BufferDesc.Scaling;
    descFs.Windowed = pDesc->Windowed;

    IDXGISwapChain1 *swapChain = nullptr;
    HRESULT hr = CreateSwapChainForHwnd(pDevice, pDesc->OutputWindow, &desc,
                                        &descFs, nullptr, &swapChain);

    *ppSwapChain = swapChain;
    return hr;
  }

  DXMT_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(
      IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
      IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) final {
    InitReturnPtr(ppSwapChain);

    if (!ppSwapChain || !pDesc || !hWnd || !pDevice)
      return DXGI_ERROR_INVALID_CALL;

    Com<IMTLSwapChainFactory> swapchain_factory;
    if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&swapchain_factory)))) {
      ERR("Unsupported device type");
      return DXGI_ERROR_UNSUPPORTED;
    }

    // Make sure the back buffer size is not zero
    DXGI_SWAP_CHAIN_DESC1 desc = *pDesc;

    wsi::getWindowSize(hWnd, desc.Width ? nullptr : &desc.Width,
                       desc.Height ? nullptr : &desc.Height);

    // If necessary, set up a default set of
    // fullscreen parameters for the swap chain
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc;

    if (pFullscreenDesc) {
      fsDesc = *pFullscreenDesc;
    } else {
      fsDesc.RefreshRate = {0, 0};
      fsDesc.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
      fsDesc.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
      fsDesc.Windowed = TRUE;
    }

    return swapchain_factory->CreateSwapChain(this, hWnd, &desc, &fsDesc,
                                              ppSwapChain);
  }

  DXMT_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(
      IUnknown *pDevice, IUnknown *pWindow, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) final {
    InitReturnPtr(ppSwapChain);
    /* CoreWindow exists only for UWP apps; for a desktop process DXGI rejects the call the same way */
    if (!pDevice || !pWindow || !pDesc || !ppSwapChain)
      return DXGI_ERROR_INVALID_CALL;
    return DXGI_ERROR_INVALID_CALL;
  }

  DXMT_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(
      IUnknown *pDevice, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      IDXGIOutput *pRestrictToOutput, IDXGISwapChain1 **ppSwapChain) final {
    InitReturnPtr(ppSwapChain);
    if (!pDevice || !pDesc || !ppSwapChain)
      return DXGI_ERROR_INVALID_CALL;
    /* A composition swap chain has no window of its own; DirectComposition would attach it to a visual. Back it
     * with a hidden window of the requested size so that rendering and Present work; nothing is shown. */
    static ATOM cls = 0;
    if (!cls) {
      WNDCLASSW wc{};
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = L"DXMTCompositionSwapChain";
      cls = RegisterClassW(&wc);
    }
    HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE, L"DXMTCompositionSwapChain", L"", WS_POPUP, 0, 0, std::max(1u, pDesc->Width),
        std::max(1u, pDesc->Height), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
    );
    if (!hwnd)
      return E_FAIL;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
    fs.Windowed = TRUE;
    return CreateSwapChainForHwnd(pDevice, hwnd, pDesc, &fs, pRestrictToOutput, ppSwapChain);
  }

  HRESULT STDMETHODCALLTYPE EnumAdapters(UINT Adapter,
                                         IDXGIAdapter **ppAdapter) final {
    InitReturnPtr(ppAdapter);

    if (ppAdapter == nullptr)
      return DXGI_ERROR_INVALID_CALL;

    IDXGIAdapter1 *handle = nullptr;
    HRESULT hr = this->EnumAdapters1(Adapter, &handle);
    *ppAdapter = handle;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT Adapter,
                                          IDXGIAdapter1 **ppAdapter) final {
    InitReturnPtr(ppAdapter);

    auto devices = WMT::CopyAllDevices();
    UINT adapter_count = devices.count();

    if (Adapter >= adapter_count)
      return DXGI_ERROR_NOT_FOUND;

    UINT adjusted_adapter = Adapter;
    if (adapter_count > 1) {
      UINT preferred_adapter = 0;
      for (unsigned i = 0; i < adapter_count; i++) {
        if (!devices.object(i).hasUnifiedMemory())
          preferred_adapter = i;
      }
      if (Adapter == 0)
        adjusted_adapter = preferred_adapter;
      else
        adjusted_adapter = Adapter <= preferred_adapter ? Adapter - 1 : Adapter;
    }

    auto device = devices.object(adjusted_adapter);

    *ppAdapter = CreateAdapter(device, this, Config::getInstance());
    // devices->release(); // no you should not release it...
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *pWindowHandle) final {
    if (pWindowHandle == nullptr)
      return DXGI_ERROR_INVALID_CALL;

    *pWindowHandle = associated_window_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE hResource,
                                                         LUID *pLuid) final {
    if (!hResource || !pLuid)
      return DXGI_ERROR_INVALID_CALL;
    /* shared resources live on the (single) Metal device */
    Com<IDXGIAdapter1> adapter;
    HRESULT hr = this->EnumAdapters1(0, &adapter);
    if (FAILED(hr))
      return hr;
    DXGI_ADAPTER_DESC desc;
    adapter->GetDesc(&desc);
    *pLuid = desc.AdapterLuid;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND WindowHandle,
                                                  UINT Flags) final {
    if (Flags) {
      WARN("MakeWindowAssociation: Ignoring flags ", Flags);
    }
    associated_window_ = WindowHandle;
    return S_OK;
  }

  BOOL STDMETHODCALLTYPE IsCurrent() final { return TRUE; }

  HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(
      HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) final {
    if (!WindowHandle || !pdwCookie || wMsg < WM_USER)
      return DXGI_ERROR_INVALID_CALL;
    *pdwCookie = DXGIStatusRegistry::get().add(true, WindowHandle, wMsg, nullptr);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE hEvent,
                                                      DWORD *pdwCookie) final {
    if (!hEvent || !pdwCookie)
      return DXGI_ERROR_INVALID_CALL;
    *pdwCookie = DXGIStatusRegistry::get().add(false, nullptr, 0, hEvent);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND WindowHandle,
                                                       UINT wMsg,
                                                       DWORD *pdwCookie) final {
    if (!WindowHandle || !pdwCookie || wMsg < WM_USER)
      return DXGI_ERROR_INVALID_CALL;
    *pdwCookie = DXGIStatusRegistry::get().add(false, WindowHandle, wMsg, nullptr);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  RegisterOcclusionStatusEvent(HANDLE hEvent, DWORD *pdwCookie) final {
    if (!hEvent || !pdwCookie)
      return DXGI_ERROR_INVALID_CALL;
    *pdwCookie = DXGIStatusRegistry::get().add(true, associated_window_, 0, hEvent);
    return S_OK;
  }

  void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD dwCookie) final {
    DXGIStatusRegistry::get().remove(false, dwCookie);
  }

  void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD dwCookie) final {
    DXGIStatusRegistry::get().remove(true, dwCookie);
  }

  UINT STDMETHODCALLTYPE GetCreationFlags() override { return flags_; }

  HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID luid, REFIID riid,
                                              void **ppAdapter) override {
    InitReturnPtr(ppAdapter);

    // luid ignored, since Apple Silicon has only 1 GPU anyway
    Com<IDXGIAdapter1> adapter;
    HRESULT hr = this->EnumAdapters1(0, &adapter);
    if (FAILED(hr))
      return hr;

    DXGI_ADAPTER_DESC desc;
    adapter->GetDesc(&desc);
    if (desc.AdapterLuid.HighPart != luid.HighPart || desc.AdapterLuid.LowPart != luid.LowPart)
      WARN("EnumAdapterByLuid: returning an adapter with mismatched luid");

    return adapter->QueryInterface(riid, ppAdapter);
  }

  HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID iid,
                                            void **adapter) override {
    InitReturnPtr(adapter);
    if (!adapter)
      return DXGI_ERROR_INVALID_CALL;
    /* there is no software rasterizer: the Metal adapter serves WARP requests */
    Com<IDXGIAdapter1> hw;
    HRESULT hr = this->EnumAdapters1(0, &hw);
    if (FAILED(hr))
      return hr;
    return hw->QueryInterface(iid, adapter);
  };

  HRESULT STDMETHODCALLTYPE
  CheckFeatureSupport(DXGI_FEATURE Feature, void *pFeatureSupportData,
                      UINT FeatureSupportDataSize) override {
    switch (Feature) {
    case DXGI_FEATURE_PRESENT_ALLOW_TEARING: {
      auto info = static_cast<BOOL *>(pFeatureSupportData);

      if (FeatureSupportDataSize != sizeof(*info))
        return E_INVALIDARG;

      *info = TRUE;
      return S_OK;
    }
    default: {
      ERR("DXGIFactory::CheckFeatureSupport: unknown feature ", Feature);
      return E_INVALIDARG;
    }
    }
  };

  HRESULT STDMETHODCALLTYPE
  EnumAdapterByGpuPreference(UINT Adapter, DXGI_GPU_PREFERENCE GpuPreference,
                             REFIID riid, void **ppvAdapter) override {
    // GpuPreference ignored, since Apple Silicon has only 1 GPU anyway
    // FIXME: support Intel Mac with dedicated GPU
    Com<IDXGIAdapter1> adapter;
    HRESULT hr = this->EnumAdapters1(Adapter, &adapter);

    if (FAILED(hr))
      return hr;
    return adapter->QueryInterface(riid, ppvAdapter);
  };

private:
  UINT flags_;

  HWND associated_window_ = nullptr;
};

extern "C" HRESULT __stdcall CreateDXGIFactory2(UINT Flags, REFIID riid,
                                                void **ppFactory) {
  try {
    MTLDXGIFactory* factory = new MTLDXGIFactory(Flags);
    HRESULT hr = factory->QueryInterface(riid, ppFactory);
    factory->Release();

    if (FAILED(hr))
      return hr;

    return S_OK;
  } catch (const MTLD3DError &e) {
    Logger::err(e.message());
    return E_FAIL;
  }
}

extern "C" HRESULT __stdcall CreateDXGIFactory1(REFIID riid, void **ppFactory) {
  return CreateDXGIFactory2(0, riid, ppFactory);
}

extern "C" HRESULT __stdcall CreateDXGIFactory(REFIID riid, void **factory) {
  return CreateDXGIFactory2(0, riid, factory);
}

} // namespace dxmt