/*
 * ID3D12PipelineLibrary1 for DXMT.
 *
 * A library maps names to pipeline states. Within a process, StorePipeline keeps the pipeline and the Load*
 * calls hand it back. Serialize writes the stored names; a library created from that blob in a later run knows
 * the names, and Load* with a known name builds the pipeline from the description the application passes
 * (that is what the description is for) and keeps it. Metal-side compilation is cached by Metal's own shader
 * cache, so a reload is cheap. Unknown names fail with E_INVALIDARG, which tells the application to create
 * the pipeline and store it, as on Windows.
 */

#include "d3d12_device_child.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstring>

namespace dxmt {

namespace {

constexpr char kLibraryMagic[8] = {'D', 'X', 'M', 'T', 'P', 'L', 'B', '1'};

} // namespace

class MTLD3D12PipelineLibrary : public MTLD3D12DeviceChild<ID3D12PipelineLibrary1> {
public:
  MTLD3D12PipelineLibrary(MTLD3D12Device *device) : MTLD3D12DeviceChild<ID3D12PipelineLibrary1>(device) {}

  HRESULT
  Initialize(const void *blob, SIZE_T size) {
    if (!size)
      return S_OK;
    if (!blob)
      return E_INVALIDARG;
    auto p = static_cast<const uint8_t *>(blob);
    if (size < sizeof(kLibraryMagic) + 4 || memcmp(p, kLibraryMagic, sizeof(kLibraryMagic)))
      return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
    size_t off = sizeof(kLibraryMagic);
    uint32_t count;
    memcpy(&count, p + off, 4);
    off += 4;
    for (uint32_t i = 0; i < count; i++) {
      if (off + 4 > size)
        return E_INVALIDARG;
      uint32_t len;
      memcpy(&len, p + off, 4);
      off += 4;
      if (off + size_t(len) * sizeof(WCHAR) > size)
        return E_INVALIDARG;
      std::wstring name(len, L'\0');
      memcpy(name.data(), p + off, size_t(len) * sizeof(WCHAR));
      off += size_t(len) * sizeof(WCHAR);
      known_.insert(std::move(name));
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (!ppvObject)
      return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12PipelineLibrary) || riid == __uuidof(ID3D12PipelineLibrary1)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE
  StorePipeline(LPCWSTR name, ID3D12PipelineState *pipeline) final {
    if (!name || !pipeline)
      return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(mutex_);
    auto [it, inserted] = stored_.emplace(name, nullptr);
    if (!inserted)
      return E_INVALIDARG; /* a name can be stored once */
    it->second = pipeline;
    known_.insert(name);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  LoadGraphicsPipeline(LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline) final {
    return Load(name, riid, pipeline, [&](ID3D12PipelineState **out) {
      return device_->CreateGraphicsPipelineState(desc, IID_PPV_ARGS(out));
    }, desc != nullptr);
  }

  HRESULT STDMETHODCALLTYPE
  LoadComputePipeline(LPCWSTR name, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline) final {
    return Load(name, riid, pipeline, [&](ID3D12PipelineState **out) {
      return device_->CreateComputePipelineState(desc, IID_PPV_ARGS(out));
    }, desc != nullptr);
  }

  HRESULT STDMETHODCALLTYPE
  LoadPipeline(LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **pipeline) final {
    return Load(name, riid, pipeline, [&](ID3D12PipelineState **out) {
      return device_->CreatePipelineState(desc, IID_PPV_ARGS(out));
    }, desc != nullptr);
  }

  SIZE_T STDMETHODCALLTYPE
  GetSerializedSize() final {
    std::lock_guard<std::mutex> lock(mutex_);
    SIZE_T size = sizeof(kLibraryMagic) + 4;
    for (auto &n : known_)
      size += 4 + n.size() * sizeof(WCHAR);
    return size;
  }

  HRESULT STDMETHODCALLTYPE
  Serialize(void *data, SIZE_T size) final {
    if (!data)
      return E_INVALIDARG;
    if (size < GetSerializedSize())
      return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(mutex_);
    auto p = static_cast<uint8_t *>(data);
    memcpy(p, kLibraryMagic, sizeof(kLibraryMagic));
    size_t off = sizeof(kLibraryMagic);
    uint32_t count = uint32_t(known_.size());
    memcpy(p + off, &count, 4);
    off += 4;
    for (auto &n : known_) {
      uint32_t len = uint32_t(n.size());
      memcpy(p + off, &len, 4);
      off += 4;
      memcpy(p + off, n.data(), n.size() * sizeof(WCHAR));
      off += n.size() * sizeof(WCHAR);
    }
    return S_OK;
  }

private:
  template <typename Create>
  HRESULT
  Load(LPCWSTR name, REFIID riid, void **pipeline, Create &&create, bool has_desc) {
    if (pipeline)
      *pipeline = nullptr;
    if (!name || !has_desc)
      return E_INVALIDARG;
    std::unique_lock<std::mutex> lock(mutex_);
    auto it = stored_.find(name);
    if (it != stored_.end())
      return it->second->QueryInterface(riid, pipeline);
    if (!known_.count(name))
      return E_INVALIDARG;
    lock.unlock();
    Com<ID3D12PipelineState> pso;
    HRESULT hr = create(&pso);
    if (FAILED(hr))
      return hr;
    lock.lock();
    stored_.emplace(name, pso);
    return pso->QueryInterface(riid, pipeline);
  }

  std::mutex mutex_;
  std::unordered_map<std::wstring, Com<ID3D12PipelineState>> stored_;
  std::unordered_set<std::wstring> known_;
};

HRESULT
CreatePipelineLibrary(MTLD3D12Device *device, const void *blob, SIZE_T size, REFIID riid, void **library) {
  if (library)
    *library = nullptr;
  auto lib = Com(new MTLD3D12PipelineLibrary(device));
  HRESULT hr = lib->Initialize(blob, size);
  if (FAILED(hr))
    return hr;
  if (!library)
    return S_FALSE;
  return lib->QueryInterface(riid, library);
}

} // namespace dxmt
