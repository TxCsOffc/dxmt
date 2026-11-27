/*
 * ID3D12ShaderCacheSession and ID3D12LifetimeTracker for DXMT.
 *
 * Shader cache session: an application key/value store (D3D12_SHADER_CACHE_SESSION_DESC). Values live in
 * memory; a session with D3D12_SHADER_CACHE_MODE_DISK is loaded from and written back to
 * %LOCALAPPDATA%\dxmt-shadercache\<identifier>.bin when the session goes away, unless it was marked
 * delete-on-destroy. MaximumValueFileSizeBytes / MaximumInMemoryCacheEntries are honoured.
 *
 * Lifetime tracker: DestroyOwnedObject tells the owner the object is no longer in use once all GPU work
 * submitted before the call has completed.
 */

#include "d3d12_device_child.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include <mutex>
#include <string>
#include <map>
#include <vector>
#include <cstring>
#include <cstdio>
#include <shlobj.h>

namespace dxmt {

class MTLD3D12ShaderCacheSession : public MTLD3D12DeviceChild<ID3D12ShaderCacheSession> {
public:
  MTLD3D12ShaderCacheSession(MTLD3D12Device *device, const D3D12_SHADER_CACHE_SESSION_DESC &desc) :
      MTLD3D12DeviceChild<ID3D12ShaderCacheSession>(device),
      desc_(desc) {
    if (desc_.Mode == D3D12_SHADER_CACHE_MODE_DISK)
      LoadFromDisk();
  }

  ~MTLD3D12ShaderCacheSession() {
    if (desc_.Mode == D3D12_SHADER_CACHE_MODE_DISK) {
      if (delete_on_destroy_)
        DeleteFileW(Path().c_str());
      else
        SaveToDisk();
    }
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (!ppvObject)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12ShaderCacheSession)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  FindValue(const void *key, UINT key_size, void *value, UINT *value_size) final {
    if (!key || !key_size || !value_size)
      return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = values_.find(std::string(static_cast<const char *>(key), key_size));
    if (it == values_.end())
      return DXGI_ERROR_NOT_FOUND;
    if (!value) {
      *value_size = UINT(it->second.size());
      return S_OK;
    }
    if (*value_size < it->second.size())
      return E_INVALIDARG;
    memcpy(value, it->second.data(), it->second.size());
    *value_size = UINT(it->second.size());
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  StoreValue(const void *key, UINT key_size, const void *value, UINT value_size) final {
    if (!key || !key_size || !value || !value_size)
      return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(mutex_);
    if (desc_.MaximumValueFileSizeBytes && total_bytes_ + value_size > desc_.MaximumValueFileSizeBytes)
      return DXGI_ERROR_CACHE_FULL;
    if (desc_.MaximumInMemoryCacheEntries && values_.size() >= desc_.MaximumInMemoryCacheEntries)
      return DXGI_ERROR_CACHE_FULL;
    std::string k(static_cast<const char *>(key), key_size);
    if (values_.count(k))
      return DXGI_ERROR_ALREADY_EXISTS;
    values_.emplace(std::move(k), std::string(static_cast<const char *>(value), value_size));
    total_bytes_ += value_size;
    return S_OK;
  }

  void STDMETHODCALLTYPE
  SetDeleteOnDestroy() final {
    delete_on_destroy_ = true;
  }

  D3D12_SHADER_CACHE_SESSION_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_SHADER_CACHE_SESSION_DESC *out) final {
    *out = desc_;
    return out;
  }

  void
  Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    values_.clear();
    total_bytes_ = 0;
  }

private:
  std::wstring
  Path() const {
    WCHAR base[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, nullptr, 0, base)))
      GetTempPathW(MAX_PATH, base);
    std::wstring dir = std::wstring(base) + L"\\dxmt-shadercache";
    CreateDirectoryW(dir.c_str(), nullptr);
    WCHAR name[64];
    const GUID &g = desc_.Identifier;
    swprintf(name, 64, L"\\%08lx%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x.bin", (unsigned long)g.Data1, g.Data2,
             g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return dir + name;
  }

  void
  LoadFromDisk() {
    FILE *f = _wfopen(Path().c_str(), L"rb");
    if (!f)
      return;
    uint64_t version = 0;
    if (fread(&version, 8, 1, f) == 1 && version == desc_.Version) {
      uint32_t ks, vs;
      while (fread(&ks, 4, 1, f) == 1 && fread(&vs, 4, 1, f) == 1) {
        std::string k(ks, '\0'), v(vs, '\0');
        if (fread(k.data(), 1, ks, f) != ks || fread(v.data(), 1, vs, f) != vs)
          break;
        total_bytes_ += vs;
        values_.emplace(std::move(k), std::move(v));
      }
    }
    fclose(f);
  }

  void
  SaveToDisk() {
    FILE *f = _wfopen(Path().c_str(), L"wb");
    if (!f)
      return;
    uint64_t version = desc_.Version;
    fwrite(&version, 8, 1, f);
    for (auto &[k, v] : values_) {
      uint32_t ks = uint32_t(k.size()), vs = uint32_t(v.size());
      fwrite(&ks, 4, 1, f);
      fwrite(&vs, 4, 1, f);
      fwrite(k.data(), 1, ks, f);
      fwrite(v.data(), 1, vs, f);
    }
    fclose(f);
  }

  D3D12_SHADER_CACHE_SESSION_DESC desc_;
  std::mutex mutex_;
  std::map<std::string, std::string> values_;
  uint64_t total_bytes_ = 0;
  bool delete_on_destroy_ = false;
};

HRESULT
CreateShaderCacheSession(MTLD3D12Device *device, const D3D12_SHADER_CACHE_SESSION_DESC *desc, REFIID riid, void **session) {
  if (session)
    *session = nullptr;
  if (!desc || (desc->Mode != D3D12_SHADER_CACHE_MODE_MEMORY && desc->Mode != D3D12_SHADER_CACHE_MODE_DISK))
    return E_INVALIDARG;
  auto s = Com(new MTLD3D12ShaderCacheSession(device, *desc));
  if (!session)
    return S_FALSE;
  return s->QueryInterface(riid, session);
}

class MTLD3D12LifetimeTracker : public MTLD3D12DeviceChild<ID3D12LifetimeTracker> {
public:
  MTLD3D12LifetimeTracker(MTLD3D12Device *device, ID3D12LifetimeOwner *owner) :
      MTLD3D12DeviceChild<ID3D12LifetimeTracker>(device),
      owner_(owner) {}

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (!ppvObject)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12LifetimeTracker)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  DestroyOwnedObject(ID3D12DeviceChild *object) final {
    if (!object)
      return E_INVALIDARG;
    /* the object stops being in use once the GPU work submitted so far has completed */
    struct Job {
      MTLD3D12Device *device;
      Com<ID3D12LifetimeOwner> owner;
      uint64_t seq;
    };
    auto job = new Job{device_, owner_, device_->GetSubmittedCmdBufSeq()};
    device_->AddRef();
    HANDLE t = CreateThread(nullptr, 0, [](void *p) -> DWORD {
      auto j = static_cast<Job *>(p);
      while (j->device->GetCompletedCmdBufSeq() < j->seq && j->device->DeviceRemovedReason() == S_OK)
        Sleep(1);
      if (j->owner)
        j->owner->LifetimeStateUpdated(D3D12_LIFETIME_STATE_NOT_IN_USE);
      j->device->Release();
      delete j;
      return 0;
    }, job, 0, nullptr);
    if (t)
      CloseHandle(t);
    return S_OK;
  }

private:
  Com<ID3D12LifetimeOwner> owner_;
};

HRESULT
CreateLifetimeTracker(MTLD3D12Device *device, ID3D12LifetimeOwner *owner, REFIID riid, void **tracker) {
  if (tracker)
    *tracker = nullptr;
  if (!owner)
    return E_INVALIDARG;
  auto t = Com(new MTLD3D12LifetimeTracker(device, owner));
  if (!tracker)
    return S_FALSE;
  return t->QueryInterface(riid, tracker);
}

} // namespace dxmt

namespace dxmt {

/* Protected resource sessions: Metal has no protected (hardware content protection) memory, so a session
 * protects nothing, but it is a working object: it reports an OK status and owns a status fence. */
class MTLD3D12ProtectedResourceSession : public MTLD3D12DeviceChild<ID3D12ProtectedResourceSession1> {
public:
  MTLD3D12ProtectedResourceSession(MTLD3D12Device *device, const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 &desc) :
      MTLD3D12DeviceChild<ID3D12ProtectedResourceSession1>(device),
      desc_(desc) {
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (!ppvObject)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12ProtectedSession) || riid == __uuidof(ID3D12ProtectedResourceSession) ||
        riid == __uuidof(ID3D12ProtectedResourceSession1)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  GetStatusFence(REFIID riid, void **fence) final {
    if (!fence)
      return E_INVALIDARG;
    *fence = nullptr;
    if (!fence_)
      return E_FAIL;
    return fence_->QueryInterface(riid, fence);
  }

  D3D12_PROTECTED_SESSION_STATUS STDMETHODCALLTYPE
  GetSessionStatus() final {
    return D3D12_PROTECTED_SESSION_STATUS_OK;
  }

  D3D12_PROTECTED_RESOURCE_SESSION_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_PROTECTED_RESOURCE_SESSION_DESC *out) final {
    out->NodeMask = desc_.NodeMask;
    out->Flags = desc_.Flags;
    return out;
  }

  D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *STDMETHODCALLTYPE
  GetDesc1(D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *out) final {
    *out = desc_;
    return out;
  }

private:
  D3D12_PROTECTED_RESOURCE_SESSION_DESC1 desc_;
  Com<ID3D12Fence> fence_;
};

HRESULT
CreateProtectedResourceSession(
    MTLD3D12Device *device, const D3D12_PROTECTED_RESOURCE_SESSION_DESC1 *desc, REFIID riid, void **session
) {
  if (session)
    *session = nullptr;
  if (!desc)
    return E_INVALIDARG;
  auto s = Com(new MTLD3D12ProtectedResourceSession(device, *desc));
  if (!session)
    return S_FALSE;
  return s->QueryInterface(riid, session);
}

/* Shared handles within the process: the handle is a kernel event (named when the application gives a name),
 * the registry maps it to the shared object. Duplicated handles are matched with CompareObjectHandles. */
namespace {
struct SharedEntry {
  HANDLE handle;
  Com<IUnknown> object;
};
std::mutex g_shared_mutex;

BOOL
SameKernelObject(HANDLE a, HANDLE b) {
  using Fn = BOOL(WINAPI *)(HANDLE, HANDLE);
  static Fn fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles"));
  return fn ? fn(a, b) : FALSE;
}
std::vector<SharedEntry> g_shared;
} // namespace

HRESULT
CreateSharedHandleForObject(IUnknown *object, const SECURITY_ATTRIBUTES *attributes, const WCHAR *name, HANDLE *handle) {
  if (!object || !handle)
    return E_INVALIDARG;
  HANDLE h = CreateEventW(const_cast<SECURITY_ATTRIBUTES *>(attributes), TRUE, FALSE, name);
  if (!h)
    return GetLastError() == ERROR_ALREADY_EXISTS ? E_INVALIDARG : E_FAIL;
  HANDLE keep = nullptr;
  DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &keep, 0, FALSE, DUPLICATE_SAME_ACCESS);
  std::lock_guard<std::mutex> lock(g_shared_mutex);
  g_shared.push_back({keep, object});
  *handle = h;
  return S_OK;
}

HRESULT
OpenSharedObject(HANDLE handle, REFIID riid, void **object) {
  if (!object)
    return E_INVALIDARG;
  *object = nullptr;
  if (!handle)
    return E_INVALIDARG;
  std::lock_guard<std::mutex> lock(g_shared_mutex);
  for (auto &e : g_shared) {
    if (e.handle == handle || SameKernelObject(e.handle, handle))
      return e.object->QueryInterface(riid, object);
  }
  /* not created in this process: cross-process sharing needs the Metal object's mach port */
  return E_INVALIDARG;
}

HRESULT
OpenSharedHandleByNameImpl(const WCHAR *name, DWORD access, HANDLE *handle) {
  if (!name || !handle)
    return E_INVALIDARG;
  HANDLE h = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
  if (!h)
    return E_INVALIDARG;
  *handle = h;
  return S_OK;
}

} // namespace dxmt
