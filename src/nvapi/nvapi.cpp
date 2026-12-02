#include "util_wine_luid.hpp"
#include "../d3d11/d3d11_interfaces.hpp"
#include "../dxgi/dxgi_interfaces.h"
#include <d3d11.h>
#include <d3d12.h>
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include "nvapi_lite_common.h"
#include "util_string.hpp"
#include "winemetal.h"
#include "wsi_monitor.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <memory>
#include <cctype>
#define __NVAPI_EMPTY_SAL
#include "nvapi.h"
#include "nvapi_interface.h"
#include <mutex>
#include <unordered_set>
#include "nvShaderExtnEnums.h"
#undef __NVAPI_EMPTY_SAL

namespace dxmt {
Logger Logger::s_instance("nvapi.log");

static std::atomic_uint32_t s_initialization_count = 0;

NVAPI_INTERFACE
NvAPI_Initialize() {
  if (FAILED(DXGIGetDebugInterface1(0, DXMT_NVEXT_GUID, nullptr))) {
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;
  }
  s_initialization_count++;
  return NVAPI_OK;
};

/* NvAPI_InitializeEx: the driver's newer entry point (Streamline and recent NVAPI SDK static libs try it before
   NvAPI_Initialize). Its argument only selects internal init flags; the result is the same as NvAPI_Initialize. */
NVAPI_INTERFACE
NvAPI_InitializeEx(void *) {
  return NvAPI_Initialize();
}

/* NvAPI_Diag_ReportCallStart / ReportCallReturn: the SDK's static lib reports every call it forwards to the driver
   for the driver's own call tracing. There is no tracing here, so both just accept the report. */
NVAPI_INTERFACE
NvAPI_Diag_ReportCallStart(void *, void *, void *, void *) {
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_Diag_ReportCallReturn(void *, void *, void *, void *) {
  return NVAPI_OK;
}

/* NvAPI_D3D12_SetFlipConfig and its capability query drive hardware flip metering (frame pacing done by the
   display engine, used by DLSS frame generation on RTX 40+). Metal presents through CAMetalLayer and has no
   flip metering, so both report NOT_SUPPORTED: Streamline then paces generated frames on the CPU, the path it
   takes on drivers without flip metering. Neither touches its arguments. */
NVAPI_INTERFACE
NvAPI_D3D12_SetFlipConfig(void *, void *) {
  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_D3D12_GetFlipConfigCaps(void *, void *) {
  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_Unload() {
  if (!s_initialization_count)
    return NVAPI_API_NOT_INITIALIZED;
  s_initialization_count--;
  return NVAPI_OK;
};

NVAPI_INTERFACE
NvAPI_SYS_GetDriverAndBranchVersion(NvU32 *pDriverVersion,
                                    NvAPI_ShortString szBuildBranchString) {
  std::string build_str = std::format("r{}_000", NVAPI_SDK_VERSION);

  if (!pDriverVersion || !szBuildBranchString)
    return NVAPI_INVALID_ARGUMENT;

  memcpy(szBuildBranchString, build_str.c_str(), build_str.size() + 1);
  *pDriverVersion = 99999;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GetDisplayDriverVersion(NvDisplayHandle hNvDisplay, NV_DISPLAY_DRIVER_VERSION *pVersion) {
  std::string build_str = std::format("r{}_000", NVAPI_SDK_VERSION);
  std::string adapter_str = "NVIDIA GeForce RTX";

  if (!pVersion)
    return NVAPI_INVALID_ARGUMENT;

  if (pVersion->version != NV_DISPLAY_DRIVER_VERSION_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  pVersion->drvVersion = 99999;
  pVersion->bldChangeListNum = 0;
  memcpy(pVersion->szBuildBranchString, build_str.c_str(), build_str.size() + 1);
  memcpy(pVersion->szAdapterString, adapter_str.c_str(), adapter_str.size() + 1);

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GetInterfaceVersionString(NvAPI_ShortString szDesc) {
  std::string version_str = "NVAPI Open Source Interface (DXMT-NVAPI)";

  if (!szDesc)
    return NVAPI_INVALID_ARGUMENT;

  memcpy(szDesc, version_str.c_str(), version_str.size() + 1);

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetCurrentSLIState(IUnknown *pDevice,
                             NV_GET_CURRENT_SLI_STATE *pSliState) {
  if (!pDevice || !pSliState)
    return NVAPI_INVALID_ARGUMENT;

  switch (pSliState->version) {
  case NV_GET_CURRENT_SLI_STATE_VER1:
    pSliState->maxNumAFRGroups = 1;
    pSliState->numAFRGroups = 1;
    pSliState->currentAFRIndex = 0;
    pSliState->nextFrameAFRIndex = 0;
    pSliState->previousFrameAFRIndex = 0;
    pSliState->bIsCurAFRGroupNew = FALSE;
    break;
  case NV_GET_CURRENT_SLI_STATE_VER2:
    pSliState->maxNumAFRGroups = 1;
    pSliState->numAFRGroups = 1;
    pSliState->currentAFRIndex = 0;
    pSliState->nextFrameAFRIndex = 0;
    pSliState->previousFrameAFRIndex = 0;
    pSliState->bIsCurAFRGroupNew = FALSE;
    pSliState->numVRSLIGpus = 0;
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE NvAPI_GetErrorMessage(NvAPI_Status nr,
                                      NvAPI_ShortString szDesc) {
  szDesc[0] = '\0';
  return NVAPI_OK;
}

Com<IMTLD3D11ContextExt> GetD3D11ContextExt(IUnknown *pDeviceOrContext) {
  Com<IMTLD3D11ContextExt> context_ext;
  if (FAILED(pDeviceOrContext->QueryInterface(IID_PPV_ARGS(&context_ext)))) {
    Com<ID3D11Device> device;
    if (FAILED(pDeviceOrContext->QueryInterface(IID_PPV_ARGS(&device)))) {
      return nullptr;
    }
    Com<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context_ext)))) {
      return nullptr;
    }
  }
  return context_ext;
}

NVAPI_INTERFACE NvAPI_D3D11_BeginUAVOverlap(__in IUnknown *pDeviceOrContext) {
  if (!pDeviceOrContext)
    return NVAPI_INVALID_ARGUMENT;
  auto context = GetD3D11ContextExt(pDeviceOrContext);
  if (!context)
    return NVAPI_INVALID_ARGUMENT;
  context->BeginUAVOverlap();
  return NVAPI_OK;
}

NVAPI_INTERFACE NvAPI_D3D11_EndUAVOverlap(__in IUnknown *pDeviceOrContext) {
  if (!pDeviceOrContext)
    return NVAPI_INVALID_ARGUMENT;
  auto context = GetD3D11ContextExt(pDeviceOrContext);
  if (!context)
    return NVAPI_INVALID_ARGUMENT;
  context->EndUAVOverlap();
  return NVAPI_OK;
}

NVAPI_INTERFACE NvAPI_D3D11_SetDepthBoundsTest(IUnknown *pDeviceOrContext,
                                               NvU32 bEnable, float fMinDepth,
                                               float fMaxDepth) {
  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE NvAPI_D3D11_IsNvShaderExtnOpCodeSupported(
    __in IUnknown *pDev, __in NvU32 opCode, __out bool *pSupported) {
  switch (opCode) {
  /*
   * UnrealEngine queries it for checking if Nanite capability
   */
  case NV_EXTN_OP_UINT64_ATOMIC:
  /*
   * UnrealEngine queries it for checking if GPU support time query (NVIDIA-specific workaround)
   */
  case NV_EXTN_OP_SHFL:
  /*
   * SOTTR and ROTTR queries it.
   */
  case NV_EXTN_OP_FP16_ATOMIC:
    *pSupported = false;
    break;
  default:
    WARN("nvapi: unsupported shader extension opcode ", opCode);
    *pSupported = false;
    break;
  }
  return NVAPI_OK;
}

Com<IMTLD3D11DeviceExt> GetD3D11DeviceExt(IUnknown *pDevice) {
  Com<IMTLD3D11DeviceExt> device_ext;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&device_ext)))) {
    return nullptr;
  }
  return device_ext;
}

NVAPI_INTERFACE NvAPI_D3D11_SetNvShaderExtnSlot(__in IUnknown *pDev,
                                                __in NvU32 uavSlot) {
  auto device_ext = GetD3D11DeviceExt(pDev);
  if (!device_ext)
    return NVAPI_INVALID_ARGUMENT;
  device_ext->SetShaderExtensionSlot(uavSlot);
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DISP_GetDisplayIdByDisplayName(const char *displayName, NvU32 *displayId) {
  struct MonitorEnumInfo {
    std::string name;
    HMONITOR handle;
    bool is_primary;
  };

  MonitorEnumInfo info;
  info.name = displayName;
  info.handle = nullptr;
  ::EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM lp) -> BOOL {
        auto data = reinterpret_cast<MonitorEnumInfo *>(lp);

        ::MONITORINFOEXW monitor_info;
        monitor_info.cbSize = sizeof(monitor_info);

        if (!::GetMonitorInfoW(hmon, reinterpret_cast<MONITORINFO *>(&monitor_info)))
          return TRUE;

        if (data->name != str::fromws(monitor_info.szDevice))
          return TRUE;

        data->handle = hmon;
        data->is_primary = monitor_info.dwFlags & MONITORINFOF_PRIMARY;
        return FALSE;
      },
      reinterpret_cast<LPARAM>(&info)
  );

  if (!info.handle)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  *displayId = info.is_primary ? WMTGetPrimaryDisplayId() : WMTGetSecondaryDisplayId();

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetObjectHandleForResource(IUnknown *pDevice, IUnknown *pResource, NVDX_ObjectHandle *pHandle) {
  /*
   * SLI related API, return resource pointer as fake handle, since we won't use the handle anyway
   */
  *pHandle = (NVDX_ObjectHandle)pResource;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetResourceHint(
    IUnknown *pDev, NVDX_ObjectHandle obj, NVAPI_D3D_SETRESOURCEHINT_CATEGORY dwHintCategory, NvU32 dwHintName,
    NvU32 *pdwHintValue
) {
  /*
   * SLI related API, just do nothing
   */
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_EnumPhysicalGPUs(NvPhysicalGpuHandle nvGPUHandle[NVAPI_MAX_PHYSICAL_GPUS], NvU32 *pGpuCount) {
  if (!nvGPUHandle || !pGpuCount)
    return NVAPI_INVALID_ARGUMENT;

  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  if (adapter_count == 0)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  *pGpuCount = adapter_count;
  for (unsigned i = 0; i < adapter_count; i++) {
    nvGPUHandle[i] = (NvPhysicalGpuHandle)devices.object(i).registryID();
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_EnumLogicalGPUs(NvLogicalGpuHandle nvGPUHandle[NVAPI_MAX_LOGICAL_GPUS], NvU32 *pGpuCount) {
  if (!nvGPUHandle || !pGpuCount)
    return NVAPI_INVALID_ARGUMENT;

  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  if (adapter_count == 0)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  *pGpuCount = adapter_count;
  for (unsigned i = 0; i < adapter_count; i++) {
    nvGPUHandle[i] = (NvLogicalGpuHandle)devices.object(i).registryID();
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GetPhysicalGPUsFromDisplay(NvDisplayHandle hNvDisp, NvPhysicalGpuHandle nvGPUHandle[NVAPI_MAX_PHYSICAL_GPUS], NvU32 *pGpuCount) {
  if (!hNvDisp || !nvGPUHandle || !pGpuCount)
    return NVAPI_INVALID_ARGUMENT;

  HMONITOR monitor = (HMONITOR)hNvDisp;
  if (!monitor)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  if (adapter_count == 0)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  unsigned count_devices = 0;
  for (unsigned i = 0; i < adapter_count; i++) {
    // TODO: Currently assuming all GPU instances are connected to specific monitor
    nvGPUHandle[count_devices++] = (NvPhysicalGpuHandle)devices.object(i).registryID();
  }
  *pGpuCount = count_devices;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_Disp_GetHdrCapabilities(NvU32 displayId, NV_HDR_CAPABILITIES *pHdrCapabilities) {
  WMTDisplayDescription desc;
  WMTGetDisplayDescription(displayId, &desc);

  switch (pHdrCapabilities->version) {
  case NV_HDR_CAPABILITIES_VER1: {
    *reinterpret_cast<NV_HDR_CAPABILITIES_V1 *>(pHdrCapabilities) = {};
    pHdrCapabilities->version = NV_HDR_CAPABILITIES_VER1;
    break;
  }
  case NV_HDR_CAPABILITIES_VER2: {
    *reinterpret_cast<NV_HDR_CAPABILITIES_V2 *>(pHdrCapabilities) = {};
    pHdrCapabilities->version = NV_HDR_CAPABILITIES_VER2;
    break;
  }
  case NV_HDR_CAPABILITIES_VER3: {
    *pHdrCapabilities = {};
    pHdrCapabilities->version = NV_HDR_CAPABILITIES_VER3;
    break;
  }
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  auto cap_out = reinterpret_cast<NV_HDR_CAPABILITIES_V1 *>(pHdrCapabilities);

  cap_out->isST2084EotfSupported = desc.maximum_potential_edr_color_component_value > 1.0;

  cap_out->display_data.displayPrimary_x0 = desc.red_primaries[0] * 50000;
  cap_out->display_data.displayPrimary_y0 = desc.red_primaries[1] * 50000;
  cap_out->display_data.displayPrimary_x1 = desc.green_primaries[0] * 50000;
  cap_out->display_data.displayPrimary_y1 = desc.green_primaries[1] * 50000;
  cap_out->display_data.displayPrimary_x2 = desc.blue_primaries[0] * 50000;
  cap_out->display_data.displayPrimary_y2 = desc.blue_primaries[1] * 50000;
  cap_out->display_data.displayWhitePoint_x = desc.white_points[0] * 50000;
  cap_out->display_data.displayWhitePoint_y = desc.white_points[1] * 50000;
  cap_out->display_data.desired_content_max_luminance = desc.maximum_potential_edr_color_component_value * 100;
  cap_out->display_data.desired_content_min_luminance = 1;
  cap_out->display_data.desired_content_max_frame_average_luminance =
      cap_out->display_data.desired_content_max_luminance;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_Disp_HdrColorControl(NvU32 displayId, NV_HDR_COLOR_DATA *pHdrColorData) {
  switch (pHdrColorData->version) {
  case NV_HDR_COLOR_DATA_VER1:
  case NV_HDR_COLOR_DATA_VER2:
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  WMTHDRMetadata metadata;
  WMTColorSpace colorspace = WMTColorSpaceSRGB;

  if (pHdrColorData->cmd == NV_HDR_CMD_GET) {
    if (WMTQueryDisplaySetting(displayId, &colorspace, &metadata)) {
      pHdrColorData->hdrMode = colorspace == WMTColorSpaceHDR_scRGB ? NV_HDR_MODE_UHDA
                               : colorspace == WMTColorSpaceHDR_PQ  ? NV_HDR_MODE_UHDA_PASSTHROUGH
                                                                    : NV_HDR_MODE_OFF;
      pHdrColorData->mastering_display_data.displayPrimary_x0 = metadata.red_primary[0];
      pHdrColorData->mastering_display_data.displayPrimary_y0 = metadata.red_primary[1];
      pHdrColorData->mastering_display_data.displayPrimary_x1 = metadata.green_primary[0];
      pHdrColorData->mastering_display_data.displayPrimary_y1 = metadata.green_primary[1];
      pHdrColorData->mastering_display_data.displayPrimary_x2 = metadata.blue_primary[0];
      pHdrColorData->mastering_display_data.displayPrimary_y2 = metadata.blue_primary[1];
      pHdrColorData->mastering_display_data.displayWhitePoint_x = metadata.white_point[0];
      pHdrColorData->mastering_display_data.displayWhitePoint_y = metadata.white_point[1];
      pHdrColorData->mastering_display_data.max_display_mastering_luminance = metadata.max_mastering_luminance;
      pHdrColorData->mastering_display_data.min_display_mastering_luminance = metadata.min_mastering_luminance;
      pHdrColorData->mastering_display_data.max_content_light_level = metadata.max_content_light_level;
      pHdrColorData->mastering_display_data.max_frame_average_light_level = metadata.max_frame_average_light_level;
    } else {
      WMTDisplayDescription desc;
      WMTGetDisplayDescription(displayId, &desc);
      pHdrColorData->hdrMode = NV_HDR_MODE_OFF;
      pHdrColorData->mastering_display_data.displayPrimary_x0 = desc.red_primaries[0] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_y0 = desc.red_primaries[1] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_x1 = desc.green_primaries[0] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_y1 = desc.green_primaries[1] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_x2 = desc.blue_primaries[0] * 50000;
      pHdrColorData->mastering_display_data.displayPrimary_y2 = desc.blue_primaries[1] * 50000;
      pHdrColorData->mastering_display_data.displayWhitePoint_x = desc.white_points[0] * 50000;
      pHdrColorData->mastering_display_data.displayWhitePoint_y = desc.white_points[1] * 50000;
      pHdrColorData->mastering_display_data.max_display_mastering_luminance =
          desc.maximum_potential_edr_color_component_value * 100;
      pHdrColorData->mastering_display_data.min_display_mastering_luminance = 1;
      pHdrColorData->mastering_display_data.max_content_light_level =
          desc.maximum_potential_edr_color_component_value * 100;
      pHdrColorData->mastering_display_data.max_frame_average_light_level =
          desc.maximum_potential_edr_color_component_value * 100;
    }
  } else {
    if (pHdrColorData->hdrMode != NV_HDR_MODE_OFF) {
      metadata.red_primary[0] = pHdrColorData->mastering_display_data.displayPrimary_x0;
      metadata.red_primary[1] = pHdrColorData->mastering_display_data.displayPrimary_y0;
      metadata.green_primary[0] = pHdrColorData->mastering_display_data.displayPrimary_x1;
      metadata.green_primary[1] = pHdrColorData->mastering_display_data.displayPrimary_y1;
      metadata.blue_primary[0] = pHdrColorData->mastering_display_data.displayPrimary_x2;
      metadata.blue_primary[1] = pHdrColorData->mastering_display_data.displayPrimary_y2;
      metadata.white_point[0] = pHdrColorData->mastering_display_data.displayWhitePoint_x;
      metadata.white_point[1] = pHdrColorData->mastering_display_data.displayWhitePoint_y;
      metadata.max_mastering_luminance = pHdrColorData->mastering_display_data.max_display_mastering_luminance;
      metadata.min_mastering_luminance = pHdrColorData->mastering_display_data.min_display_mastering_luminance;
      metadata.max_content_light_level = pHdrColorData->mastering_display_data.max_content_light_level;
      metadata.max_frame_average_light_level = pHdrColorData->mastering_display_data.max_frame_average_light_level;
      colorspace = pHdrColorData->hdrMode == NV_HDR_MODE_UHDA ? WMTColorSpaceHDR_scRGB : WMTColorSpaceHDR_PQ;
      WMTUpdateDisplaySetting(displayId, colorspace, &metadata);
    } else {
      WMTUpdateDisplaySetting(displayId, WMTColorSpaceSRGB, nullptr);
    }
  }

  if (pHdrColorData->version == NV_HDR_COLOR_DATA_VER2) {
    auto pHDRColorDataV2 = reinterpret_cast<NV_HDR_COLOR_DATA_V2 *>(pHdrColorData);
    if (pHDRColorDataV2->cmd == NV_HDR_CMD_GET) {
      pHDRColorDataV2->hdrColorFormat = NV_COLOR_FORMAT_RGB;
      pHDRColorDataV2->hdrDynamicRange = NV_DYNAMIC_RANGE_VESA;
      pHDRColorDataV2->hdrBpc = NV_BPC_10;
    }
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_EnumNvidiaDisplayHandle(NvU32 thisEnum, NvDisplayHandle *pNvDispHandle) {
  if (!pNvDispHandle)
    return NVAPI_INVALID_ARGUMENT;

  HMONITOR monitor = wsi::enumMonitors(thisEnum);

  if (!monitor)
    return NVAPI_END_ENUMERATION;
  *pNvDispHandle = (NvDisplayHandle)monitor;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetConnectedDisplayIds(
    NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_DISPLAYIDS *pDisplayIds, NvU32 *pDisplayIdCount, NvU32 flags
) {
  if (pDisplayIdCount == nullptr)
    return NVAPI_INVALID_ARGUMENT;

  auto primary_display_id = WMTGetPrimaryDisplayId();
  auto nonprimary_display_id = WMTGetSecondaryDisplayId();

  unsigned count = primary_display_id != 0 ? nonprimary_display_id != 0 ? 2 : 1 : 0;
  if (pDisplayIds == nullptr) {
    *pDisplayIdCount = count;
    return NVAPI_OK;
  }

  if (*pDisplayIdCount < count) {
    *pDisplayIdCount = count;
    return NVAPI_INSUFFICIENT_BUFFER;
  }

  for (unsigned i = 0; i < count; i++) {
    auto version = pDisplayIds[i].version;
    switch (version) {
    case NV_GPU_DISPLAYIDS_VER1:
    case NV_GPU_DISPLAYIDS_VER2:
      break;
    default:
      return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    }
    pDisplayIds[i] = {};
    pDisplayIds[i].version = version;
    pDisplayIds[i].displayId = i ? nonprimary_display_id : primary_display_id;
    pDisplayIds[i].connectorType = NV_MONITOR_CONN_TYPE_UNKNOWN;
    pDisplayIds[i].isActive = true;
    pDisplayIds[i].isConnected = true;
    pDisplayIds[i].isPhysicallyConnected = true;
  }
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DISP_GetMonitorCapabilities(__in NvU32 displayId, __inout NV_MONITOR_CAPABILITIES *pMonitorCapabilities) {
  if (!pMonitorCapabilities)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetAllClockFrequencies(__in NvPhysicalGpuHandle hPhysicalGPU,
                                 __inout NV_GPU_CLOCK_FREQUENCIES *pClkFreqs) {
  if (!pClkFreqs)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NOT_SUPPORTED;
}

NVAPI_INTERFACE
NvAPI_GPU_GetArchInfo(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_ARCH_INFO *pGpuArchInfo) {
  if (!hPhysicalGpu || !pGpuArchInfo)
    return NVAPI_INVALID_ARGUMENT;

  // NVIDIA GeForce RTX 4090
  switch (pGpuArchInfo->version) {
    case NV_GPU_ARCH_INFO_VER_1: {
      auto pGpuArchInfoV1 = (NV_GPU_ARCH_INFO_V1 *)(pGpuArchInfo);
      pGpuArchInfoV1->architecture = NV_GPU_ARCHITECTURE_AD100;
      pGpuArchInfoV1->implementation = NV_GPU_ARCH_IMPLEMENTATION_AD102;
      pGpuArchInfoV1->revision = NV_GPU_CHIP_REV_UNKNOWN;
      break;
    }
    case NV_GPU_ARCH_INFO_VER_2:
      pGpuArchInfo->architecture_id = NV_GPU_ARCHITECTURE_AD100;
      pGpuArchInfo->implementation_id = NV_GPU_ARCH_IMPLEMENTATION_AD102;
      pGpuArchInfo->revision_id = NV_GPU_CHIP_REV_UNKNOWN;
      break;
    default:
      return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetGpuCoreCount(NvPhysicalGpuHandle hPhysicalGpu, NvU32 *pCount) {
  if (!hPhysicalGpu || !pCount)
    return NVAPI_INVALID_ARGUMENT;

  /* CUDA cores of the AD102 that NvAPI_GPU_GetArchInfo reports */
  *pCount = 16384;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetBusId(NvPhysicalGpuHandle hPhysicalGpu, NvU32 *pBusId) {
  if (!hPhysicalGpu || !pBusId)
    return NVAPI_INVALID_ARGUMENT;

  /* the one GPU sits on the first PCI bus behind the root port, as a desktop card does */
  *pBusId = 1;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetBusType(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_BUS_TYPE *pBusType) {
  if (!hPhysicalGpu || !pBusType)
    return NVAPI_INVALID_ARGUMENT;

  /* games tell a discrete card from an integrated one by this: Apple silicon has dedicated GPU memory bandwidth */
  *pBusType = NVAPI_GPU_BUS_TYPE_PCI_EXPRESS;
  return NVAPI_OK;
}

static WMT::Device
FindMTLDevice(NvPhysicalGpuHandle hPhysicalGpu) {
  auto registry_id = uint64_t(hPhysicalGpu);
  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  for (unsigned i = 0; i < adapter_count; i++) {
    if (registry_id == devices.object(i).registryID())
      return devices.object(i);
  }
  return {};
}

NVAPI_INTERFACE
NvAPI_GPU_GetMemoryInfo(NvPhysicalGpuHandle hPhysicalGpu, NV_DISPLAY_DRIVER_MEMORY_INFO *pMemoryInfo) {
  if (!hPhysicalGpu || !pMemoryInfo)
    return NVAPI_INVALID_ARGUMENT;

  auto dev = FindMTLDevice(hPhysicalGpu);
  if (!dev)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  uint64_t max_ws_bytes = dev.recommendedMaxWorkingSetSize();
  uint64_t alloc_bytes = dev.currentAllocatedSize();
  uint64_t total_kb = max_ws_bytes / 1024ULL;
  uint64_t avail_kb = (alloc_bytes < max_ws_bytes) ? ((max_ws_bytes - alloc_bytes) / 1024ULL) : 0ULL;
  NvU32 total_u32 = NvU32(std::min<uint64_t>(total_kb, UINT32_MAX));
  NvU32 avail_u32 = NvU32(std::min<uint64_t>(avail_kb, UINT32_MAX));

  switch (pMemoryInfo->version) {
  case NV_DISPLAY_DRIVER_MEMORY_INFO_VER_1: {
    auto *v1 = reinterpret_cast<NV_DISPLAY_DRIVER_MEMORY_INFO_V1 *>(pMemoryInfo);
    v1->dedicatedVideoMemory = total_u32;
    v1->availableDedicatedVideoMemory = total_u32;
    v1->systemVideoMemory = 0;
    v1->sharedSystemMemory = total_u32;
    break;
  }
  case NV_DISPLAY_DRIVER_MEMORY_INFO_VER_2: {
    auto *v2 = reinterpret_cast<NV_DISPLAY_DRIVER_MEMORY_INFO_V2 *>(pMemoryInfo);
    v2->dedicatedVideoMemory = total_u32;
    v2->availableDedicatedVideoMemory = total_u32;
    v2->systemVideoMemory = 0;
    v2->sharedSystemMemory = total_u32;
    v2->curAvailableDedicatedVideoMemory = avail_u32;
    break;
  }
  case NV_DISPLAY_DRIVER_MEMORY_INFO_VER_3:
    pMemoryInfo->dedicatedVideoMemory = total_u32;
    pMemoryInfo->availableDedicatedVideoMemory = total_u32;
    pMemoryInfo->systemVideoMemory = 0;
    pMemoryInfo->sharedSystemMemory = total_u32;
    pMemoryInfo->curAvailableDedicatedVideoMemory = avail_u32;
    pMemoryInfo->dedicatedVideoMemoryEvictionsSize = 0;
    pMemoryInfo->dedicatedVideoMemoryEvictionCount = 0;
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetMemoryInfoEx(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_MEMORY_INFO_EX *pMemoryInfo) {
  if (!hPhysicalGpu || !pMemoryInfo)
    return NVAPI_INVALID_ARGUMENT;

  auto dev = FindMTLDevice(hPhysicalGpu);
  if (!dev)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  if (pMemoryInfo->version != NV_GPU_MEMORY_INFO_EX_VER_1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  uint64_t max_ws_bytes = dev.recommendedMaxWorkingSetSize();
  uint64_t alloc_bytes = dev.currentAllocatedSize();
  uint64_t cur_avail_bytes = (alloc_bytes < max_ws_bytes) ? (max_ws_bytes - alloc_bytes) : 0ULL;

  pMemoryInfo->dedicatedVideoMemory = max_ws_bytes;
  pMemoryInfo->availableDedicatedVideoMemory = max_ws_bytes;
  pMemoryInfo->systemVideoMemory = 0;
  pMemoryInfo->sharedSystemMemory = max_ws_bytes;
  pMemoryInfo->curAvailableDedicatedVideoMemory = cur_avail_bytes;
  pMemoryInfo->dedicatedVideoMemoryEvictionsSize = 0;
  pMemoryInfo->dedicatedVideoMemoryEvictionCount = 0;
  pMemoryInfo->dedicatedVideoMemoryPromotionsSize = 0;
  pMemoryInfo->dedicatedVideoMemoryPromotionCount = 0;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetFullName(NvPhysicalGpuHandle hPhysicalGpu, NvAPI_ShortString szName) {
  std::string adapter_str = "NVIDIA GeForce RTX 4090";

  if (!szName)
    return NVAPI_INVALID_ARGUMENT;

  memcpy(szName, adapter_str.c_str(), adapter_str.size() + 1);

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DISP_GetGDIPrimaryDisplayId(NvU32 *displayId) {
  if (!displayId)
    return NVAPI_INVALID_ARGUMENT;
  *displayId = WMTGetPrimaryDisplayId();
  return NVAPI_OK;
}

namespace {

inline uint64_t
QpcNowUs() {
  static uint64_t freq = []() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart > 0 ? uint64_t(f.QuadPart) : 1000000ULL;
  }();
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  uint64_t q = uint64_t(now.QuadPart);
  uint64_t sec = q / freq;
  uint64_t rem = q % freq;
  return sec * 1000000ULL + (rem * 1000000ULL) / freq;
}

inline void *
CanonicalDeviceKey(IUnknown *obj) {
  if (!obj)
    return nullptr;
  Com<IUnknown> canonical;
  if (SUCCEEDED(obj->QueryInterface(IID_IUnknown, reinterpret_cast<void **>(&canonical))) && canonical)
    return canonical.ptr();
  return obj;
}

inline void *
DeviceKeyFromQueue(ID3D12CommandQueue *queue) {
  if (!queue)
    return nullptr;
  Com<ID3D12Device> dev;
  if (SUCCEEDED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void **>(&dev))) && dev)
    return CanonicalDeviceKey(dev.ptr());
  return CanonicalDeviceKey(queue);
}

struct ReflexDeviceState {
  bool low_latency_mode = false;
  bool low_latency_boost = false;
  uint32_t minimum_interval_us = 0;
  bool use_markers_to_optimize = false;
  bool use_game_sleep = false;
  bool reflex_sync_enabled = false;
  uint32_t vblank_interval_us = 0;
  int32_t time_in_queue_us = 0;
  uint32_t time_in_queue_target_us = 0;
  uint64_t last_sleep_us = 0;
  uint64_t last_gpu_end_us = 0;
  std::unordered_map<void *, NV_OUT_OF_BAND_CQ_TYPE> oob_queues;
  std::array<NV_LATENCY_RESULT_PARAMS::FrameReport, 64> frames{};
  uint64_t latest_frame_id = 0;
  uint32_t valid_frames = 0;
};

struct ReflexTracker {
  std::mutex mutex;
  std::unordered_map<void *, ReflexDeviceState> devices;

  ReflexDeviceState &
  GetOrCreateLocked(void *key) {
    return devices[key];
  }

  void
  RecordMarkerLocked(ReflexDeviceState &st, uint64_t frame_id, NV_LATENCY_MARKER_TYPE marker, uint64_t now_us) {
    auto &slot = st.frames[frame_id % 64];
    if (slot.frameID != frame_id || st.valid_frames == 0) {
      slot = {};
      slot.frameID = frame_id;
      if (frame_id > st.latest_frame_id)
        st.latest_frame_id = frame_id;
      if (st.valid_frames < 64)
        st.valid_frames++;
    }
    switch (marker) {
    case INPUT_SAMPLE:
      slot.inputSampleTime = now_us;
      break;
    case SIMULATION_START:
      slot.simStartTime = now_us;
      break;
    case SIMULATION_END:
      slot.simEndTime = now_us;
      break;
    case RENDERSUBMIT_START:
    case OUT_OF_BAND_RENDERSUBMIT_START:
      slot.renderSubmitStartTime = now_us;
      slot.driverStartTime = now_us;
      break;
    case RENDERSUBMIT_END:
    case OUT_OF_BAND_RENDERSUBMIT_END:
      slot.renderSubmitEndTime = now_us;
      slot.driverEndTime = now_us;
      break;
    case PRESENT_START:
    case OUT_OF_BAND_PRESENT_START:
      slot.presentStartTime = now_us;
      slot.osRenderQueueStartTime = now_us;
      slot.gpuRenderStartTime = slot.renderSubmitStartTime ? slot.renderSubmitStartTime : now_us;
      break;
    case PRESENT_END:
    case OUT_OF_BAND_PRESENT_END:
      slot.presentEndTime = now_us;
      slot.osRenderQueueEndTime = now_us;
      slot.gpuRenderEndTime = now_us;
      if (slot.gpuRenderStartTime && now_us >= slot.gpuRenderStartTime)
        slot.gpuActiveRenderTimeUs = NvU32(std::min<uint64_t>(now_us - slot.gpuRenderStartTime, UINT32_MAX));
      if (st.last_gpu_end_us && now_us >= st.last_gpu_end_us)
        slot.gpuFrameTimeUs = NvU32(std::min<uint64_t>(now_us - st.last_gpu_end_us, UINT32_MAX));
      st.last_gpu_end_us = now_us;
      break;
    case TRIGGER_FLASH:
    case PC_LATENCY_PING:
      break;
    }
  }
};

ReflexTracker &
GetReflexTracker() {
  static ReflexTracker tracker;
  return tracker;
}

} // namespace

NVAPI_INTERFACE
NvAPI_D3D_GetSleepStatus(IUnknown *pDev, NV_GET_SLEEP_STATUS_PARAMS *pGetSleepStatusParams) {
  if (!pDev || !pGetSleepStatusParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pGetSleepStatusParams->version != NV_GET_SLEEP_STATUS_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  const auto &st = tracker.GetOrCreateLocked(CanonicalDeviceKey(pDev));
  pGetSleepStatusParams->bLowLatencyMode = st.low_latency_mode;
  pGetSleepStatusParams->bFsVrr = false;
  pGetSleepStatusParams->bCplVsyncOn = false;
  pGetSleepStatusParams->sleepIntervalUs = st.minimum_interval_us;
  pGetSleepStatusParams->bUseGameSleep = st.use_game_sleep;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetSleepMode(IUnknown *pDev, NV_SET_SLEEP_MODE_PARAMS *pSetSleepModeParams) {
  if (!pDev || !pSetSleepModeParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pSetSleepModeParams->version != NV_SET_SLEEP_MODE_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  auto &st = tracker.GetOrCreateLocked(CanonicalDeviceKey(pDev));
  st.low_latency_mode = pSetSleepModeParams->bLowLatencyMode != 0;
  st.low_latency_boost = pSetSleepModeParams->bLowLatencyBoost != 0;
  st.minimum_interval_us = pSetSleepModeParams->minimumIntervalUs;
  st.use_markers_to_optimize = pSetSleepModeParams->bUseMarkersToOptimize != 0;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetLatencyMarker(IUnknown *pDev, NV_LATENCY_MARKER_PARAMS *pSetLatencyMarkerParams) {
  if (!pDev || !pSetLatencyMarkerParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pSetLatencyMarkerParams->version != NV_LATENCY_MARKER_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  uint64_t now_us = QpcNowUs();
  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  auto &st = tracker.GetOrCreateLocked(CanonicalDeviceKey(pDev));
  tracker.RecordMarkerLocked(st, pSetLatencyMarkerParams->frameID, pSetLatencyMarkerParams->markerType, now_us);

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_Sleep(IUnknown *pDev) {
  if (!pDev)
    return NVAPI_INVALID_ARGUMENT;

  void *key = CanonicalDeviceKey(pDev);
  uint32_t min_interval_us = 0;
  bool sync_enabled = false;
  uint32_t vblank_us = 0;
  int32_t time_in_queue_us = 0;
  uint32_t target_in_queue_us = 0;
  uint64_t last_sleep_us = 0;

  auto &tracker = GetReflexTracker();
  {
    std::lock_guard<std::mutex> lock(tracker.mutex);
    auto &st = tracker.GetOrCreateLocked(key);
    st.use_game_sleep = true;
    min_interval_us = st.minimum_interval_us;
    sync_enabled = st.reflex_sync_enabled;
    vblank_us = st.vblank_interval_us;
    time_in_queue_us = st.time_in_queue_us;
    target_in_queue_us = st.time_in_queue_target_us;
    last_sleep_us = st.last_sleep_us;
  }

  uint64_t now_us = QpcNowUs();
  uint64_t target_us = now_us;
  if (min_interval_us > 0 && last_sleep_us > 0)
    target_us = std::max(target_us, last_sleep_us + uint64_t(min_interval_us));
  if (sync_enabled && time_in_queue_us > int32_t(target_in_queue_us)) {
    int64_t excess = int64_t(time_in_queue_us) - int64_t(target_in_queue_us);
    int64_t max_delay = vblank_us ? int64_t(vblank_us) : 16667LL;
    uint64_t adj_us = uint64_t(std::clamp<int64_t>(excess, 0, max_delay));
    target_us = std::max(target_us, now_us + adj_us);
  }

  if (target_us > now_us) {
    uint64_t rem_us = target_us - now_us;
    if (rem_us > 2000ULL)
      Sleep(DWORD((rem_us - 1500ULL) / 1000ULL));
    while (QpcNowUs() < target_us)
      YieldProcessor();
  }

  uint64_t wake_us = QpcNowUs();
  {
    std::lock_guard<std::mutex> lock(tracker.mutex);
    tracker.GetOrCreateLocked(key).last_sleep_us = wake_us;
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetReflexSync(IUnknown *pDev, NV_SET_REFLEX_SYNC_PARAMS *pSetReflexSyncParams) {
  if (!pDev || !pSetReflexSyncParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pSetReflexSyncParams->version != NV_SET_REFLEX_SYNC_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  auto &st = tracker.GetOrCreateLocked(CanonicalDeviceKey(pDev));
  if (pSetReflexSyncParams->bDisable)
    st.reflex_sync_enabled = false;
  else if (pSetReflexSyncParams->bEnable)
    st.reflex_sync_enabled = true;
  st.vblank_interval_us = pSetReflexSyncParams->vblankIntervalUs;
  st.time_in_queue_us = pSetReflexSyncParams->timeInQueueUs;
  st.time_in_queue_target_us = pSetReflexSyncParams->timeInQueueUsTarget;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D12_SetAsyncFrameMarker(ID3D12CommandQueue *pCommandQueue, NV_ASYNC_FRAME_MARKER_PARAMS *pSetAsyncFrameMarkerParams) {
  if (!pCommandQueue || !pSetAsyncFrameMarkerParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pSetAsyncFrameMarkerParams->version != NV_ASYNC_FRAME_MARKER_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  uint64_t now_us = QpcNowUs();
  void *key = DeviceKeyFromQueue(pCommandQueue);
  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  auto &st = tracker.GetOrCreateLocked(key);
  tracker.RecordMarkerLocked(st, pSetAsyncFrameMarkerParams->frameID, pSetAsyncFrameMarkerParams->markerType, now_us);

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D11_SetAsyncFrameMarker(IUnknown *pDevice, NV_ASYNC_FRAME_MARKER_PARAMS *pSetAsyncFrameMarkerParams) {
  if (!pDevice || !pSetAsyncFrameMarkerParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pSetAsyncFrameMarkerParams->version != NV_ASYNC_FRAME_MARKER_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  uint64_t now_us = QpcNowUs();
  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  auto &st = tracker.GetOrCreateLocked(CanonicalDeviceKey(pDevice));
  tracker.RecordMarkerLocked(st, pSetAsyncFrameMarkerParams->frameID, pSetAsyncFrameMarkerParams->markerType, now_us);

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D12_NotifyOutOfBandCommandQueue(ID3D12CommandQueue *pCommandQueue, NV_OUT_OF_BAND_CQ_TYPE cqType) {
  if (!pCommandQueue)
    return NVAPI_INVALID_ARGUMENT;

  void *key = DeviceKeyFromQueue(pCommandQueue);
  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  auto &st = tracker.GetOrCreateLocked(key);
  st.oob_queues[pCommandQueue] = cqType;

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_GetLatency(IUnknown *pDev, NV_LATENCY_RESULT_PARAMS *pGetLatencyParams) {
  if (!pDev || !pGetLatencyParams)
    return NVAPI_INVALID_ARGUMENT;

  if (pGetLatencyParams->version != NV_LATENCY_RESULT_PARAMS_VER1)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;

  memset(pGetLatencyParams->frameReport, 0, sizeof(pGetLatencyParams->frameReport));

  auto &tracker = GetReflexTracker();
  std::lock_guard<std::mutex> lock(tracker.mutex);
  const auto &st = tracker.GetOrCreateLocked(CanonicalDeviceKey(pDev));
  if (st.valid_frames == 0)
    return NVAPI_OK;

  /* Collect non-empty frame reports ordered oldest -> newest with newest at index 63 */
  std::array<NV_LATENCY_RESULT_PARAMS::FrameReport, 64> sorted{};
  size_t count = 0;
  for (const auto &fr : st.frames) {
    if (fr.frameID != 0 || fr.simStartTime != 0 || fr.presentEndTime != 0)
      sorted[count++] = fr;
  }
  std::sort(sorted.begin(), sorted.begin() + count, [](const auto &a, const auto &b) {
    return a.frameID < b.frameID;
  });
  for (size_t i = 0; i < count; i++) {
    pGetLatencyParams->frameReport[64 - count + i] = sorted[i];
  }

  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_D3D_SetVerticalSyncMode(IUnknown *pDev, NVAPI_VSYNC_MODE vsyncMode) {
  if (!pDev)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NO_IMPLEMENTATION;
}

NVAPI_INTERFACE
NvAPI_GPU_GetPstates20(NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_PERF_PSTATES20_INFO *pPstatesInfo) {
  if (!hPhysicalGpu || !pPstatesInfo)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_NO_IMPLEMENTATION;
}

NVAPI_INTERFACE
NvAPI_Mosaic_GetDisplayViewportsByResolution(NvU32 displayId, NvU32 srcWidth, NvU32 srcHeight, NV_RECT viewports[NV_MOSAIC_MAX_DISPLAYS], NvU8 *bezelCorrected) {
  return NVAPI_MOSAIC_NOT_ACTIVE;
}

NVAPI_INTERFACE
NvAPI_Stereo_IsEnabled(NvU8 *pIsStereoEnabled) {
  if (!pIsStereoEnabled)
    return NVAPI_INVALID_ARGUMENT;

  return NVAPI_STEREO_NOT_INITIALIZED;
}

NVAPI_INTERFACE
NvAPI_Stereo_SetDriverMode(NV_STEREO_DRIVER_MODE mode) {
  return NVAPI_STEREO_NOT_INITIALIZED;
}

/* Driver settings (DRS): a settings store of this process with the base (global) profile and the profiles and
 * applications created in it. There are no predefined profiles, so every setting reads as the driver default
 * (NVAPI_SETTING_NOT_FOUND) until it is set. NVIDIA Streamline needs a working session for DLSS Frame Generation
 * ("Failed to initialize DRS"). */
namespace drs {
struct Profile {
  NVDRS_PROFILE info{};
  std::vector<NVDRS_APPLICATION> apps;
  std::vector<NVDRS_SETTING> settings;
};
struct Store {
  std::mutex mutex;
  std::vector<std::unique_ptr<Profile>> profiles; /* [0] is the base profile */
  Profile *global = nullptr;
  Store() {
    auto base = std::make_unique<Profile>();
    base->info.version = NVDRS_PROFILE_VER;
    const char *name = "Base Profile";
    for (size_t i = 0; name[i]; i++)
      base->info.profileName[i] = NvU16(name[i]);
    base->info.isPredefined = 1;
    base->info.gpuSupport.geforce = 1;
    global = base.get();
    profiles.push_back(std::move(base));
  }
  Profile *
  find(NvDRSProfileHandle h) {
    for (auto &p : profiles)
      if ((void *)p.get() == (void *)h)
        return p.get();
    return nullptr;
  }
};
Store &
store() {
  static Store s;
  return s;
}
bool
same_name(const NvU16 *a, const NvU16 *b) {
  for (size_t i = 0; i < NVAPI_UNICODE_STRING_MAX; i++) {
    NvU16 ca = a[i] < 128 ? NvU16(tolower(a[i])) : a[i], cb = b[i] < 128 ? NvU16(tolower(b[i])) : b[i];
    if (ca != cb)
      return false;
    if (!ca)
      return true;
  }
  return true;
}
/* the file name of a path: applications are matched by executable name */
const NvU16 *
base_name(const NvU16 *s) {
  const NvU16 *b = s;
  for (size_t i = 0; i < NVAPI_UNICODE_STRING_MAX && s[i]; i++)
    if (s[i] == '\\' || s[i] == '/')
      b = s + i + 1;
  return b;
}
std::atomic<uintptr_t> next_session{0x5e550000};
} // namespace drs

NVAPI_INTERFACE
NvAPI_DRS_CreateSession(NvDRSSessionHandle *phSession) {
  if (!phSession)
    return NVAPI_INVALID_ARGUMENT;
  drs::store();
  *phSession = (NvDRSSessionHandle)(drs::next_session.fetch_add(0x10));
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_DestroySession(NvDRSSessionHandle hSession) {
  return hSession ? NVAPI_OK : NVAPI_INVALID_HANDLE;
}

NVAPI_INTERFACE
NvAPI_DRS_LoadSettings(NvDRSSessionHandle hSession) {
  return hSession ? NVAPI_OK : NVAPI_INVALID_HANDLE;
}

NVAPI_INTERFACE
NvAPI_DRS_SaveSettings(NvDRSSessionHandle hSession) {
  return hSession ? NVAPI_OK : NVAPI_INVALID_HANDLE;
}

NVAPI_INTERFACE
NvAPI_DRS_GetBaseProfile(NvDRSSessionHandle hSession, NvDRSProfileHandle *phProfile) {
  if (!hSession || !phProfile)
    return NVAPI_INVALID_ARGUMENT;
  *phProfile = (NvDRSProfileHandle)drs::store().profiles[0].get();
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_GetCurrentGlobalProfile(NvDRSSessionHandle hSession, NvDRSProfileHandle *phProfile) {
  if (!hSession || !phProfile)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  *phProfile = (NvDRSProfileHandle)st.global;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_SetCurrentGlobalProfile(NvDRSSessionHandle hSession, NvAPI_UnicodeString wszGlobalProfileName) {
  if (!hSession)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  for (auto &p : st.profiles)
    if (drs::same_name(p->info.profileName, wszGlobalProfileName)) {
      st.global = p.get();
      return NVAPI_OK;
    }
  return NVAPI_PROFILE_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_GetProfileInfo(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NVDRS_PROFILE *pProfileInfo) {
  if (!hSession || !pProfileInfo)
    return NVAPI_INVALID_ARGUMENT;
  if (pProfileInfo->version != NVDRS_PROFILE_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  *pProfileInfo = p->info;
  pProfileInfo->numOfApps = NvU32(p->apps.size());
  pProfileInfo->numOfSettings = NvU32(p->settings.size());
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_GetNumProfiles(NvDRSSessionHandle hSession, NvU32 *numOfProfiles) {
  if (!hSession || !numOfProfiles)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  *numOfProfiles = NvU32(st.profiles.size());
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_EnumProfiles(NvDRSSessionHandle hSession, NvU32 index, NvDRSProfileHandle *phProfile) {
  if (!hSession || !phProfile)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  if (index >= st.profiles.size())
    return NVAPI_END_ENUMERATION;
  *phProfile = (NvDRSProfileHandle)st.profiles[index].get();
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_FindProfileByName(NvDRSSessionHandle hSession, NvAPI_UnicodeString profileName, NvDRSProfileHandle *phProfile) {
  if (!hSession || !phProfile)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  for (auto &p : st.profiles)
    if (drs::same_name(p->info.profileName, profileName)) {
      *phProfile = (NvDRSProfileHandle)p.get();
      return NVAPI_OK;
    }
  return NVAPI_PROFILE_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_CreateProfile(NvDRSSessionHandle hSession, NVDRS_PROFILE *pProfileInfo, NvDRSProfileHandle *phProfile) {
  if (!hSession || !pProfileInfo || !phProfile)
    return NVAPI_INVALID_ARGUMENT;
  if (pProfileInfo->version != NVDRS_PROFILE_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  for (auto &p : st.profiles)
    if (drs::same_name(p->info.profileName, pProfileInfo->profileName))
      return NVAPI_PROFILE_NAME_IN_USE;
  auto p = std::make_unique<drs::Profile>();
  p->info = *pProfileInfo;
  p->info.isPredefined = 0;
  *phProfile = (NvDRSProfileHandle)p.get();
  st.profiles.push_back(std::move(p));
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_DeleteProfile(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile) {
  if (!hSession)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  for (size_t i = 1; i < st.profiles.size(); i++)
    if ((void *)st.profiles[i].get() == (void *)hProfile) {
      if (st.global == st.profiles[i].get())
        st.global = st.profiles[0].get();
      st.profiles.erase(st.profiles.begin() + i);
      return NVAPI_OK;
    }
  return NVAPI_INVALID_HANDLE;
}

NVAPI_INTERFACE
NvAPI_DRS_CreateApplication(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NVDRS_APPLICATION *pApplication) {
  if (!hSession || !pApplication)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  for (auto &q : st.profiles)
    for (auto &a : q->apps)
      if (drs::same_name(a.appName, pApplication->appName))
        return NVAPI_EXECUTABLE_ALREADY_IN_USE;
  NVDRS_APPLICATION app{};
  memcpy(&app, pApplication, std::min<size_t>(sizeof(app), sizeof(*pApplication)));
  app.version = NVDRS_APPLICATION_VER;
  app.isPredefined = 0;
  p->apps.push_back(app);
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_FindApplicationByName(NvDRSSessionHandle hSession, NvAPI_UnicodeString appName, NvDRSProfileHandle *phProfile,
                                NVDRS_APPLICATION *pApplication) {
  if (!hSession || !phProfile || !pApplication)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  const NvU16 *want = drs::base_name(appName);
  for (auto &p : st.profiles)
    for (auto &a : p->apps)
      if (drs::same_name(drs::base_name(a.appName), want)) {
        *phProfile = (NvDRSProfileHandle)p.get();
        NvU32 version = pApplication->version;
        memcpy(pApplication, &a, version == NVDRS_APPLICATION_VER ? sizeof(a) : sizeof(NVDRS_APPLICATION_V1));
        pApplication->version = version;
        return NVAPI_OK;
      }
  return NVAPI_EXECUTABLE_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_SetSetting(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NVDRS_SETTING *pSetting) {
  if (!hSession || !pSetting)
    return NVAPI_INVALID_ARGUMENT;
  if (pSetting->version != NVDRS_SETTING_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  NVDRS_SETTING s = *pSetting;
  s.settingLocation = p == st.profiles[0].get() ? NVDRS_BASE_PROFILE_LOCATION : NVDRS_CURRENT_PROFILE_LOCATION;
  s.isCurrentPredefined = 0;
  for (auto &e : p->settings)
    if (e.settingId == s.settingId) {
      e = s;
      return NVAPI_OK;
    }
  p->settings.push_back(s);
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_GetSetting(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NvU32 settingId, NVDRS_SETTING *pSetting) {
  if (!hSession || !pSetting)
    return NVAPI_INVALID_ARGUMENT;
  if (pSetting->version != NVDRS_SETTING_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  /* a profile inherits what the base profile sets */
  for (auto *q : {p, st.profiles[0].get()})
    for (auto &e : q->settings)
      if (e.settingId == settingId) {
        *pSetting = e;
        if (q != p)
          pSetting->settingLocation = NVDRS_BASE_PROFILE_LOCATION;
        return NVAPI_OK;
      }
  return NVAPI_SETTING_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_EnumSettings(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NvU32 startIndex, NvU32 *settingsCount,
                       NVDRS_SETTING *pSetting) {
  if (!hSession || !settingsCount || !pSetting)
    return NVAPI_INVALID_ARGUMENT;
  if (pSetting->version != NVDRS_SETTING_VER)
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  if (startIndex >= p->settings.size()) {
    *settingsCount = 0;
    return NVAPI_END_ENUMERATION;
  }
  NvU32 n = std::min<NvU32>(*settingsCount, NvU32(p->settings.size() - startIndex));
  for (NvU32 i = 0; i < n; i++)
    pSetting[i] = p->settings[startIndex + i];
  *settingsCount = n;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_DeleteProfileSetting(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile, NvU32 settingId) {
  if (!hSession)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  for (size_t i = 0; i < p->settings.size(); i++)
    if (p->settings[i].settingId == settingId) {
      p->settings.erase(p->settings.begin() + i);
      return NVAPI_OK;
    }
  return NVAPI_SETTING_NOT_FOUND;
}

NVAPI_INTERFACE
NvAPI_DRS_RestoreProfileDefault(NvDRSSessionHandle hSession, NvDRSProfileHandle hProfile) {
  if (!hSession)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  auto *p = st.find(hProfile);
  if (!p)
    return NVAPI_INVALID_HANDLE;
  p->settings.clear();
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_DRS_RestoreAllDefaults(NvDRSSessionHandle hSession) {
  if (!hSession)
    return NVAPI_INVALID_ARGUMENT;
  auto &st = drs::store();
  std::lock_guard<std::mutex> lock(st.mutex);
  for (auto &p : st.profiles)
    p->settings.clear();
  return NVAPI_OK;
}

LUID
GetAdapterLuid(WMT::Device device) {
  /**
  TODO: duplicated impl in `dxgi_adapter.cpp`
  */
  return WineAdapterLuid(device.registryID());
}

NVAPI_INTERFACE
NvAPI_GPU_GetAdapterIdFromPhysicalGpu(NvPhysicalGpuHandle hPhysicalGpu, void *pOSAdapterId) {
  if (!pOSAdapterId)
    return NVAPI_INVALID_ARGUMENT;

  auto registry_id = uint64_t(hPhysicalGpu);
  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  if (adapter_count == 0)
    return NVAPI_INVALID_ARGUMENT;

  WMT::Device target_device{};
  for (unsigned i = 0; i < adapter_count; i++) {
    if (registry_id == devices.object(i).registryID()) {
      target_device = devices.object(i);
      break;
    }
  }
  if (!target_device)
    return NVAPI_INVALID_ARGUMENT;

  *reinterpret_cast<LUID *>(pOSAdapterId) = GetAdapterLuid(target_device);
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GetLogicalGPUFromPhysicalGPU(NvPhysicalGpuHandle hPhysicalGPU, NvLogicalGpuHandle *pLogicalGPU) {
  if (!hPhysicalGPU || !pLogicalGPU)
    return NVAPI_INVALID_ARGUMENT;
  /* one Metal device = one logical GPU; both handles are the Metal registry id */
  *pLogicalGPU = (NvLogicalGpuHandle)hPhysicalGPU;
  return NVAPI_OK;
}

NVAPI_INTERFACE
NvAPI_GPU_GetLogicalGpuInfo(NvLogicalGpuHandle hLogicalGpu, NV_LOGICAL_GPU_DATA *pLogicalGpuData) {
  if (!pLogicalGpuData)
    return NVAPI_INVALID_ARGUMENT;

  auto registry_id = uint64_t(hLogicalGpu);
  auto devices = WMT::CopyAllDevices();
  auto adapter_count = devices.count();
  if (adapter_count == 0)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  WMT::Device target_device{};
  for (unsigned i = 0; i < adapter_count; i++) {
    if (registry_id == devices.object(i).registryID()) {
      target_device = devices.object(i);
      break;
    }
  }
  if (!target_device)
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;

  switch (pLogicalGpuData->version) {
  case NV_LOGICAL_GPU_DATA_VER1:
    pLogicalGpuData->physicalGpuCount = 1;
    memset(pLogicalGpuData->physicalGpuHandles, 0, sizeof(pLogicalGpuData->physicalGpuHandles));
    pLogicalGpuData->physicalGpuHandles[0] = (NvPhysicalGpuHandle)registry_id;
    *reinterpret_cast<LUID *>(pLogicalGpuData->pOSAdapterId) = GetAdapterLuid(target_device);
    break;
  default:
    return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  }

  return NVAPI_OK;
}

static const char *
nvapi_name_of(NvU32 id) {
  for (auto &iface : nvapi_interface_table)
    if (iface.id == id)
      return iface.func;
  switch (id) { /* driver-internal entry points the public SDK header does not list */
  case 0xad298d3f: return "NvAPI_InitializeEx";
  case 0x33c7358c: return "NvAPI_Diag_ReportCallStart";
  case 0x593e8644: return "NvAPI_Diag_ReportCallReturn";
  case 0xf3148c42: return "NvAPI_D3D12_SetFlipConfig";
  case 0x6194b19d: return "NvAPI_D3D12_GetFlipConfigCaps";
  }
  return "?";
}

extern "C" __cdecl void *nvapi_QueryInterface_impl(NvU32 id);

extern "C" __cdecl void *nvapi_QueryInterface(NvU32 id) {
  void *fn = nvapi_QueryInterface_impl(id);
  static std::mutex m;
  static std::unordered_set<NvU32> seen;
  {
    std::lock_guard<std::mutex> lock(m);
    if (seen.insert(id).second)
      WARN("nvapi_QueryInterface ", std::hex, id, std::dec, " ", nvapi_name_of(id), fn ? " -> ok" : " -> NULL");
  }
  return fn;
}

extern "C" __cdecl void *nvapi_QueryInterface_impl(NvU32 id) {
  switch (id) {
  case 0x0150e828:
    return (void *)&NvAPI_Initialize;
  case 0xad298d3f:
    return (void *)&NvAPI_InitializeEx;
  case 0x33c7358c:
    return (void *)&NvAPI_Diag_ReportCallStart;
  case 0x593e8644:
    return (void *)&NvAPI_Diag_ReportCallReturn;
  case 0xf3148c42:
    return (void *)&NvAPI_D3D12_SetFlipConfig;
  case 0x6194b19d:
    return (void *)&NvAPI_D3D12_GetFlipConfigCaps;
  case 0xd7c61344:
  case 0xd44d3c4e:
  case 0x6d67533c:
  case 0xb7fbdbfa:
  case 0xc99f4a67:
    // unknown functions
    return nullptr;
  case 0x2926aaad:
    return (void *)&NvAPI_SYS_GetDriverAndBranchVersion;
  case 0xf951a4d1:
    return (void *)&NvAPI_GetDisplayDriverVersion;
  case 0x01053fa5:
    return (void *)&NvAPI_GetInterfaceVersionString;
  case 0x4b708b54:
    return (void *)&NvAPI_D3D_GetCurrentSLIState;
  case 0xd22bdd7e:
    return (void *)&NvAPI_Unload;
  case 0x6c2d048c:
    return (void *)&NvAPI_GetErrorMessage;
  case 0x65b93ca8:
    return (void *)&NvAPI_D3D11_BeginUAVOverlap;
  case 0x2216a357:
    return (void *)&NvAPI_D3D11_EndUAVOverlap;
  case 0x7aaf7a04:
    return (void *)&NvAPI_D3D11_SetDepthBoundsTest;
  case 0x5f68da40:
    return (void *)&NvAPI_D3D11_IsNvShaderExtnOpCodeSupported;
  case 0x8e90bb9f:
    return (void *)&NvAPI_D3D11_SetNvShaderExtnSlot;
  case 0xae457190:
    return (void *)&NvAPI_DISP_GetDisplayIdByDisplayName;
  case 0xfceac864:
    return (void *)&NvAPI_D3D_GetObjectHandleForResource;
  case 0x6c0ed98c:
    return (void *)&NvAPI_D3D_SetResourceHint;
  case 0xe5ac921f:
    return (void *)&NvAPI_EnumPhysicalGPUs;
  case 0x48b3ea59:
    return (void *)&NvAPI_EnumLogicalGPUs;
  case 0x34ef9506:
    return (void *)&NvAPI_GetPhysicalGPUsFromDisplay;
  case 0x351da224:
    return (void *)&NvAPI_Disp_HdrColorControl;
  case 0x84f2a8df:
    return (void *)&NvAPI_Disp_GetHdrCapabilities;
  case 0x3b05c7e1:
    return (void *)&NvAPI_DISP_GetMonitorCapabilities;
  case 0x9abdd40d:
    return (void *)&NvAPI_EnumNvidiaDisplayHandle;
  case 0x0078dba2:
    return (void *)&NvAPI_GPU_GetConnectedDisplayIds;
  case 0x1e9d8a31:
    return (void *)&NvAPI_DISP_GetGDIPrimaryDisplayId;
  case 0xd8265d24:
    return (void *)&NvAPI_GPU_GetArchInfo;
  case 0xdcb616c3:
    return (void *)&NvAPI_GPU_GetAllClockFrequencies;
  case 0xc7026a87:
    return (void *)&NvAPI_GPU_GetGpuCoreCount;
  case 0x1be0b8e5:
    return (void *)&NvAPI_GPU_GetBusId;
  case 0x1bb18724:
    return (void *)&NvAPI_GPU_GetBusType;
  case 0x07f9b368:
    return (void *)&NvAPI_GPU_GetMemoryInfo;
  case 0xc0599498:
    return (void *)&NvAPI_GPU_GetMemoryInfoEx;
  case 0xceee8e9f:
    return (void *)&NvAPI_GPU_GetFullName;
  case 0x6ff81213:
    return (void *)&NvAPI_GPU_GetPstates20;
  case 0xaef96ca1:
    return (void *)&NvAPI_D3D_GetSleepStatus;
  case 0xac1ca9e0:
    return (void *)&NvAPI_D3D_SetSleepMode;
  case 0xd9984c05:
    return (void *)&NvAPI_D3D_SetLatencyMarker;
  case 0x852cd1d2:
    return (void *)&NvAPI_D3D_Sleep;
  case 0x1a587f9c:
    return (void *)&NvAPI_D3D_GetLatency;
  case 0xb9f6faff:
    return (void *)&NvAPI_D3D_SetReflexSync;
  case 0x13c98f73:
    return (void *)&NvAPI_D3D12_SetAsyncFrameMarker;
  case 0x59c2c510:
    return (void *)&NvAPI_D3D11_SetAsyncFrameMarker;
  case 0x03d6e8cb:
    return (void *)&NvAPI_D3D12_NotifyOutOfBandCommandQueue;
  case 0x5526cfd1:
    return (void *)&NvAPI_D3D_SetVerticalSyncMode;
  case 0xdc6dc8d3:
    return (void *)&NvAPI_Mosaic_GetDisplayViewportsByResolution;
  case 0x348ff8e1:
    return (void *)&NvAPI_Stereo_IsEnabled;
  case 0x5e8f0bec:
    return (void *)&NvAPI_Stereo_SetDriverMode;
  case 0x0694d52e:
    return (void *)&NvAPI_DRS_CreateSession;
  case 0x375dbd6b:
    return (void *)&NvAPI_DRS_LoadSettings;
  case 0xdad9cff8:
    return (void *)&NvAPI_DRS_DestroySession;
  case 0xfcbc7e14:
    return (void *)&NvAPI_DRS_SaveSettings;
  case 0xda8466a0:
    return (void *)&NvAPI_DRS_GetBaseProfile;
  case 0x617bff9f:
    return (void *)&NvAPI_DRS_GetCurrentGlobalProfile;
  case 0x1c89c5df:
    return (void *)&NvAPI_DRS_SetCurrentGlobalProfile;
  case 0x61cd6fd6:
    return (void *)&NvAPI_DRS_GetProfileInfo;
  case 0x1dae4fbc:
    return (void *)&NvAPI_DRS_GetNumProfiles;
  case 0xbc371ee0:
    return (void *)&NvAPI_DRS_EnumProfiles;
  case 0x7e4a9a0b:
    return (void *)&NvAPI_DRS_FindProfileByName;
  case 0xcc176068:
    return (void *)&NvAPI_DRS_CreateProfile;
  case 0x17093206:
    return (void *)&NvAPI_DRS_DeleteProfile;
  case 0x4347a9de:
    return (void *)&NvAPI_DRS_CreateApplication;
  case 0xeee566b2:
    return (void *)&NvAPI_DRS_FindApplicationByName;
  case 0x577dd202:
    return (void *)&NvAPI_DRS_SetSetting;
  case 0x73bf8338:
    return (void *)&NvAPI_DRS_GetSetting;
  case 0xae3039da:
    return (void *)&NvAPI_DRS_EnumSettings;
  case 0xe4a26362:
    return (void *)&NvAPI_DRS_DeleteProfileSetting;
  case 0xfa5f6134:
    return (void *)&NvAPI_DRS_RestoreProfileDefault;
  case 0x5927b094:
    return (void *)&NvAPI_DRS_RestoreAllDefaults;
  case 0x0ff07fde:
    return (void *)&NvAPI_GPU_GetAdapterIdFromPhysicalGpu;
  case 0x842b066e:
    return (void *)&NvAPI_GPU_GetLogicalGpuInfo;
  case 0xadd604d1:
    return (void *)&NvAPI_GetLogicalGPUFromPhysicalGPU;
  default:
    break;
  }

  for (auto &iface : nvapi_interface_table) {
    if (iface.id == id) {
      ERR("nvapi: function ", iface.func, " not implemented");
      return nullptr;
    }
  }
  ERR("nvapi: function id ", id, " not implemented");
  return nullptr;
}

}; // namespace dxmt