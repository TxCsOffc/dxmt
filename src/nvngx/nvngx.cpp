#include "com/com_pointer.hpp"
#include "d3d11.h"
#include "nvngx.hpp"
#include "log/log.hpp"
#include "nvngx_feature.hpp"
#include "nvngx_parameter.hpp"
#include "../d3d11/d3d11_interfaces.hpp"
#include "d3d12.h"
#include "../d3d12/d3d12_interfaces_ext.hpp"
#include "../dxgi/dxgi_interfaces.h"
#include <cmath>
#include <algorithm>

namespace dxmt {
Logger Logger::s_instance("nvngx.log");

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init_Ext(
    unsigned long long id, const wchar_t *path, ID3D11Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init(
    unsigned long long id, const wchar_t *path, ID3D11Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D11Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init_with_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D11Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_CreateFeature(
    ID3D11DeviceContext *context, unsigned int feature, NVNGXParameter *params, unsigned int **out_handle
) {
  auto parameters = static_cast<ParametersImpl *>(params);
  Com<IMTLD3D11ContextExt1> pCtxExt = nullptr;
  if (FAILED(context->QueryInterface(IID_PPV_ARGS(&pCtxExt))))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (feature == NVNGX_FEATURE_SUPERSAMPLING) {
    BOOL feature_supported = false;
    if (FAILED(pCtxExt->CheckFeatureSupport(MTL_FEATURE_METALFX_TEMPORAL_SCALER, &feature_supported, sizeof(feature_supported))))
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    if (!feature_supported)
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;

    auto dlss = std::make_unique<DLSSFeature>();
    dlss->feature = NVNGX_FEATURE_SUPERSAMPLING;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Width, &dlss->width)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Height, &dlss->height)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutWidth, &dlss->target_width)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutHeight, &dlss->target_height)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_PerfQualityValue, &dlss->quality)))
      dlss->quality = 0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Feature_Create_Flags, &dlss->flag)))
      dlss->flag = 0;
    if (NVNGX_FAILED(parameters->Get("DLSS.Enable.Output.Subrects", &dlss->enable_output_subrects)))
      dlss->enable_output_subrects = 0;

    *out_handle = &dlss.release()->handle;
    return NVNGX_RESULT_OK;
  }

  ERR("NVSDK_NGX_D3D11_CreateFeature: feature ", feature, " not handled");
  return NVNGX_RESULT_FAIL;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_EvaluateFeature(
    ID3D11DeviceContext *context, const unsigned int *handle, NVNGXParameter *params, void *callback
) {
  auto parameters = static_cast<ParametersImpl *>(params);
  switch (static_cast<CommonFeature *>((void *)handle)->feature) {
  case NVNGX_FEATURE_SUPERSAMPLING: {
    auto dlss = static_cast<DLSSFeature *>((void *)handle);

    IMTLD3D11ContextExt *pCtxExt = nullptr;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&pCtxExt))))
      return NVNGX_RESULT_INVALID_PARAMETER;

    ID3D11Texture2D *input, *output, *depth, *mv, *exposure = nullptr;

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Color, (ID3D11Resource **)&input)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Output, (ID3D11Resource **)&output)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Depth, (ID3D11Resource **)&depth)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MotionVectors, (ID3D11Resource **)&mv)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    parameters->Get(NVNGX_Parameter_ExposureTexture, (ID3D11Resource **)&exposure);

    uint32_t width = 0, height = 0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &width)))
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &height)))
      return NVNGX_RESULT_INVALID_PARAMETER;

    MTL_TEMPORAL_UPSCALE_D3D11_DESC desc = {};
    desc.InputContentWidth = width;
    desc.InputContentHeight = height;

    desc.Color = input;
    desc.Output = output;
    desc.Depth = depth;
    desc.MotionVector = mv;
    desc.ExposureTexture = exposure;
    desc.DepthReversed = bool(dlss->flag & NVNGX_DLSS_FLAG_DEPTH_INVERTED);
    desc.AutoExposure = bool(dlss->flag & NVNGX_DLSS_FLAG_AUTO_EXPOSURE);
    desc.MotionVectorInDisplayRes = !bool(dlss->flag & NVNGX_DLSS_FLAG_MV_LOWRES);

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_X, &desc.JitterOffsetX)))
      desc.JitterOffsetX = 0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_Y, &desc.JitterOffsetY)))
      desc.JitterOffsetY = 0;

    int reset = 0;
    parameters->Get(NVNGX_Parameter_Reset, &reset);
    desc.InReset = reset;

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_X, &desc.MotionVectorScaleX)))
      desc.MotionVectorScaleX = 1.0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_Y, &desc.MotionVectorScaleY)))
      desc.MotionVectorScaleY = 1.0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Pre_Exposure, &desc.PreExposure)))
      desc.PreExposure = 1.0;

    pCtxExt->TemporalUpscale(&desc);

    pCtxExt->Release();

    return NVNGX_RESULT_OK;
    break;
  }
  default:
    break;
  }
  return NVNGX_RESULT_FAIL;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Shutdown() {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Shutdown1(ID3D11Device *device) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetScratchBufferSize(unsigned int feature, const NVNGXParameter *params, size_t *out_size) {
  if (out_size)
    *out_size = 0;
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_ReleaseFeature(unsigned int *handle) {
  switch (static_cast<CommonFeature *>((void *)handle)->feature) {
  case NVNGX_FEATURE_SUPERSAMPLING:
    delete static_cast<DLSSFeature *>((void *)handle);
    break;
  case NVNGX_FEATURE_FRAMEGENERATION:
    delete static_cast<DLSSGFeature *>((void *)handle);
    break;
  case NVNGX_FEATURE_RAYRECONSTRUCTION:
    delete static_cast<DLSSDFeature *>((void *)handle);
    break;
  default:
    break;
  }
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_DestroyParameters(NVNGXParameter *params) {
  delete static_cast<ParametersImpl *>(params);
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_AllocateParameters(NVNGXParameter **out_params) {
  *out_params = new ParametersImpl();
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_UpdateFeature(const void *app_id, const unsigned int feature) {
  // do nothing
  return NVNGX_RESULT_OK;
}

inline static NVNGX_RESULT
NVNGX_DLSS_GetOptimalSettingsCallback(NVNGXParameter *params) {
  unsigned int width;
  unsigned int height;
  unsigned int out_width;
  unsigned int out_height;
  float scale = 0.0f;
  NVNGX_PERFQUALITY perf_quality_value;

  if (params->Get(NVNGX_Parameter_Width, &width) != NVNGX_RESULT_OK ||
      params->Get(NVNGX_Parameter_Height, &height) != NVNGX_RESULT_OK ||
      params->Get(NVNGX_Parameter_PerfQualityValue, (int *)&perf_quality_value) != NVNGX_RESULT_OK)
    return NVNGX_RESULT_FAIL;

  switch (perf_quality_value) {
  case NVNGX_PERFQUALITY_ULTRA_PERFORMANCE:
    scale = 1.0f / 3.0f;
    break;
  case NVNGX_PERFQUALITY_MAXPERF:
    scale = 0.5f;
    break;
  case NVNGX_PERFQUALITY_MAXQUALITY:
    scale = 1.0f / 1.5f;
    break;
  case NVNGX_PERFQUALITY_ULTRA_QUALITY:
    scale = 1.0f / 1.3f;
    break;
  case NVNGX_PERFQUALITY_DLAA:
    scale = 1.0f;
    break;
  default:
    scale = 58.0f / 100.0f;
    break;
  }

  out_width = std::ceil(width * scale);
  out_height = std::ceil(height * scale);

  params->Set(NVNGX_Parameter_Scale, scale);
  params->Set(NVNGX_Parameter_SuperSampling_ScaleFactor, scale);
  params->Set(NVNGX_Parameter_OutWidth, out_width);
  params->Set(NVNGX_Parameter_OutHeight, out_height);
  params->Set(NVNGX_Parameter_Sharpness, 0.0f);

  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, (unsigned int)std::ceil(width / 3));
  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, (unsigned int)std::ceil(height / 3));

  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, width);
  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, height);

  params->Set("DLSSMode", 1);

  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_Quality, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_Balanced, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_Performance, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, (unsigned int)0);

  return NVNGX_RESULT_OK;
}

inline static NVNGX_RESULT
NVNGX_DLSS_GetStatsCallback(NVNGXParameter *params) {
  params->Set("SizeInBytes", 0ull);
  return NVNGX_RESULT_OK;
}

static NVNGX_RESULT
NVNGX_DLSSG_GetCurrentSettings(unsigned int *handle, NVNGXParameter *params) {
  if (!params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  params->Set("DLSSG.MustCallEval", 1u);
  params->Set("DLSSG.BurstCaptureRunning", 0u);
  return NVNGX_RESULT_OK;
}

static NVNGX_RESULT
NVNGX_DLSSG_EstimateVRAM(
    unsigned int width, unsigned int height, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int,
    unsigned int, unsigned int, size_t *bytes
) {
  /* the interpolator keeps a few frames of history at the output size */
  if (bytes)
    *bytes = size_t(std::max(width, 1u)) * std::max(height, 1u) * 4 * 8 + (64 << 20);
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetCapabilityParameters(NVNGXParameter **out_params) {
  auto out_parameters = new ParametersImpl();

  out_parameters->Set("SuperSampling.Available", 1u);
  out_parameters->Set(NVSDK_NGX_EParameter_SuperSampling_Available, 1u);
  out_parameters->Set("SuperSampling.MinDriverVersionMajor", 0);
  out_parameters->Set("SuperSampling.MinDriverVersionMinor", 0);

  out_parameters->Set("SuperSampling.NeedsUpdatedDriver", 0);
  out_parameters->Set("SuperSampling.FeatureInitResult", 1u);
  out_parameters->Set("Snippet.OptLevel", 0);
  out_parameters->Set("Snippet.IsDevBranch", 0);
  out_parameters->Set(NVNGX_Parameter_DLSSOptimalSettingsCallback, (void *)&NVNGX_DLSS_GetOptimalSettingsCallback);
  out_parameters->Set("DLSSGetStatsCallback", (void *)&NVNGX_DLSS_GetStatsCallback);
  out_parameters->Set(NVNGX_Parameter_Sharpness, 0.0f);
  out_parameters->Set(NVNGX_Parameter_MV_Scale_X, 1.0f);
  out_parameters->Set(NVNGX_Parameter_MV_Scale_Y, 1.0f);
  out_parameters->Set("MV.Offset.X", 0.0f);
  out_parameters->Set("MV.Offset.Y", 0.0f);
  out_parameters->Set("DLSS.Exposure.Scale", 1.0f);
  out_parameters->Set(NVNGX_Parameter_PerfQualityValue, 2);

  out_parameters->Set("CreationNodeMask", 1);
  out_parameters->Set("VisibilityNodeMask", 1);
  out_parameters->Set("DLSS.Enable.Output.Subrects", 1);
  out_parameters->Set("RTXValue", 0);

  /* DLSS Frame Generation on MetalFX's frame interpolator; Streamline (sl.dlss_g) paces and presents the frames */
  out_parameters->Set("FrameGeneration.Available", 1u);
  out_parameters->Set("FrameInterpolation.Available", 1u);
  out_parameters->Set("FrameGeneration.NeedsUpdatedDriver", 0);
  out_parameters->Set("FrameGeneration.MinDriverVersionMajor", 0);
  out_parameters->Set("FrameGeneration.MinDriverVersionMinor", 0);
  out_parameters->Set("FrameGeneration.FeatureInitResult", 1u);
  out_parameters->Set("DLSSG.GetCurrentSettingsCallback", (void *)&NVNGX_DLSSG_GetCurrentSettings);
  out_parameters->Set("DLSSG.EstimateVRAMCallback", (void *)&NVNGX_DLSSG_EstimateVRAM);
  out_parameters->Set("DLSSG.MultiFrameCountMax", 1u);
  out_parameters->Set("DLSSG.ReflexWarp.Available", 0u);

  /* DLSS Ray Reconstruction on MetalFX TemporalDenoisedScaler (both RayReconstruction.* and Streamline SuperSamplingDenoising.*) */
  out_parameters->Set("RayReconstruction.Available", 1u);
  out_parameters->Set("RayReconstruction.NeedsUpdatedDriver", 0);
  out_parameters->Set("RayReconstruction.MinDriverVersionMajor", 0);
  out_parameters->Set("RayReconstruction.MinDriverVersionMinor", 0);
  out_parameters->Set("RayReconstruction.FeatureInitResult", 1u);
  out_parameters->Set("SuperSamplingDenoising.Available", 1u);
  out_parameters->Set("SuperSamplingDenoising.NeedsUpdatedDriver", 0);
  out_parameters->Set("SuperSamplingDenoising.MinDriverVersionMajor", 0);
  out_parameters->Set("SuperSamplingDenoising.MinDriverVersionMinor", 0);
  out_parameters->Set("SuperSamplingDenoising.FeatureInitResult", 1u);
  out_parameters->Set("DLSSD.Enable.Output.Subrects", 1u);
  out_parameters->Set("DLSSDOptimalSettingsCallback", (void *)&NVNGX_DLSS_GetOptimalSettingsCallback);
  out_parameters->Set("DLSSDGetStatsCallback", (void *)&NVNGX_DLSS_GetStatsCallback);

  *out_params = out_parameters;

  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetParameters(NVNGXParameter **out_params) {
  // FIXME: leak!
  return NVSDK_NGX_D3D11_GetCapabilityParameters(out_params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetFeatureRequirements(
    IDXGIAdapter *adapter, const NVNGX_FeatureDiscoveryInfo *discovery_info,
    NVNGX_FeatureRequirement *requirement
) {
  if (!requirement)
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (discovery_info->FeatureID == NVNGX_FEATURE_SUPERSAMPLING ||
      discovery_info->FeatureID == NVNGX_FEATURE_FRAMEGENERATION ||
      discovery_info->FeatureID == NVNGX_FEATURE_RAYRECONSTRUCTION) {
    requirement->FeatureSupported = NVNGX_FEATURE_SUPPORT_RESULT_SUPPORTED;
    requirement->MinHWArchitecture = 0;
    strcpy_s(requirement->MinOSVersion, "10.0.16299.0"); // v1709
    return NVNGX_RESULT_OK;
  }
  WARN("NVSDK_NGX_D3D11_GetFeatureRequirements: unsupported feature ", discovery_info->FeatureID);
  requirement->FeatureSupported = NVNGX_FEATURE_SUPPORT_RESULT_UNSUPPORTED;
  return NVNGX_RESULT_FAIL;
}

/* ---- D3D12: DLSS super resolution -> MetalFX temporal scaler (IMTLD3D12CommandListExt) ---- */

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init_Ext(
    unsigned long long id, const wchar_t *path, ID3D12Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init(
    unsigned long long id, const wchar_t *path, ID3D12Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D12Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init_with_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D12Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_CreateFeature(
    ID3D12GraphicsCommandList *cmdlist, unsigned int feature, NVNGXParameter *params, unsigned int **out_handle
) {
  auto parameters = static_cast<ParametersImpl *>(params);
  Com<IMTLD3D12CommandListExt> ext = nullptr;
  if (!cmdlist || FAILED(cmdlist->QueryInterface(IID_PPV_ARGS(&ext))))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (feature == NVNGX_FEATURE_FRAMEGENERATION) {
    BOOL supported = FALSE;
    if (FAILED(ext->CheckFeatureSupport(1, &supported, sizeof(supported))) || !supported) {
      WARN("NVSDK_NGX_D3D12_CreateFeature: MetalFX frame interpolation is not available");
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    }
    auto dlssg = std::make_unique<DLSSGFeature>();
    dlssg->feature = NVNGX_FEATURE_FRAMEGENERATION;
    dlssg->width = 0;
    dlssg->height = 0;
    dlssg->last_counter = 0;
    parameters->Get(NVNGX_Parameter_Width, &dlssg->width);
    parameters->Get(NVNGX_Parameter_Height, &dlssg->height);
    parameters->Set("DLSSG.MustCallEval", 1u);
    WARN("NVSDK_NGX_D3D12_CreateFeature: Frame Generation ", dlssg->width, "x", dlssg->height,
         " on MetalFX's frame interpolator");
    *out_handle = &dlssg.release()->handle;
    return NVNGX_RESULT_OK;
  }
  if (feature == NVNGX_FEATURE_RAYRECONSTRUCTION) {
    BOOL supported = FALSE;
    if (FAILED(ext->CheckFeatureSupport(2, &supported, sizeof(supported))) || !supported) {
      WARN("NVSDK_NGX_D3D12_CreateFeature: MetalFX temporal denoised scaler is not available");
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    }
    auto dlssd = std::make_unique<DLSSDFeature>();
    dlssd->feature = NVNGX_FEATURE_RAYRECONSTRUCTION;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Width, &dlssd->width)))
      dlssd->width = 0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Height, &dlssd->height)))
      dlssd->height = 0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutWidth, &dlssd->target_width)))
      dlssd->target_width = dlssd->width;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutHeight, &dlssd->target_height)))
      dlssd->target_height = dlssd->height;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_PerfQualityValue, &dlssd->quality)))
      dlssd->quality = 0;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Feature_Create_Flags, &dlssd->flag)))
      dlssd->flag = 0;
    WARN("NVSDK_NGX_D3D12_CreateFeature: Ray Reconstruction ", dlssd->width, "x", dlssd->height, " -> ",
         dlssd->target_width, "x", dlssd->target_height, " flags ", dlssd->flag);
    *out_handle = &dlssd.release()->handle;
    return NVNGX_RESULT_OK;
  }
  if (feature != NVNGX_FEATURE_SUPERSAMPLING) {
    ERR("NVSDK_NGX_D3D12_CreateFeature: feature ", feature, " not handled");
    return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
  }
  BOOL supported = FALSE;
  if (FAILED(ext->CheckFeatureSupport(0, &supported, sizeof(supported))) || !supported)
    return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;

  auto dlss = std::make_unique<DLSSFeature>();
  dlss->feature = NVNGX_FEATURE_SUPERSAMPLING;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Width, &dlss->width)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Height, &dlss->height)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutWidth, &dlss->target_width)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutHeight, &dlss->target_height)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_PerfQualityValue, &dlss->quality)))
    dlss->quality = 0;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Feature_Create_Flags, &dlss->flag)))
    dlss->flag = 0;
  if (NVNGX_FAILED(parameters->Get("DLSS.Enable.Output.Subrects", &dlss->enable_output_subrects)))
    dlss->enable_output_subrects = 0;
  WARN("NVSDK_NGX_D3D12_CreateFeature: DLSS ", dlss->width, "x", dlss->height, " -> ", dlss->target_width, "x",
       dlss->target_height, " flags ", dlss->flag);
  *out_handle = &dlss.release()->handle;
  return NVNGX_RESULT_OK;
}

template <typename T>
static T
GetOr(ParametersImpl *params, const char *name, T fallback) {
  T value;
  return NVNGX_FAILED(params->Get(name, &value)) ? fallback : value;
}

static ID3D12Resource *
GetResource(ParametersImpl *params, const char *name) {
  ID3D12Resource *r = nullptr;
  if (NVNGX_FAILED(params->Get(name, &r)))
    return nullptr;
  return r;
}

static void
CopyResourceSafe(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src) {
  if (!list || !dst || !src || dst == src)
    return;
  auto dd = dst->GetDesc(), sd = src->GetDesc();
  if (sd.Width == dd.Width && sd.Height == dd.Height && sd.Format == dd.Format) {
    list->CopyResource(dst, src);
  } else {
    D3D12_TEXTURE_COPY_LOCATION dloc{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_TEXTURE_COPY_LOCATION sloc{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_BOX box{0, 0, 0, (UINT)std::min(sd.Width, dd.Width), std::min(sd.Height, dd.Height), 1};
    list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, &box);
  }
}

/* Streamline's DLSS-G: interpolate the frame between the previous and this one into OutputInterpolated and copy
   this one to OutputReal; sl.dlss_g presents the interpolated frame, then the real one */
static NVNGX_RESULT
EvaluateFrameGeneration(ID3D12GraphicsCommandList *list, DLSSGFeature *dlssg, ParametersImpl *params) {
  params->Set("DLSSG.FlushRequired", 0u);
  bool recording = GetOr(params, "DLSSG.IsRecording", 0u) != 0;
  if (!recording) {
    void *allocator = nullptr;
    params->Get("DLSSG.CmdAlloc", &allocator);
    if (!allocator || FAILED(list->Reset(static_cast<ID3D12CommandAllocator *>(allocator), nullptr))) {
      ERR("EvaluateFeature: Frame Generation without a command allocator");
      return NVNGX_RESULT_INVALID_PARAMETER;
    }
  }
  Com<IMTLD3D12CommandListExt> ext = nullptr;
  if (!list || FAILED(list->QueryInterface(IID_PPV_ARGS(&ext))))
    return NVNGX_RESULT_INVALID_PARAMETER;

  auto backbuffer = GetResource(params, "DLSSG.Backbuffer");
  auto real = GetResource(params, "DLSSG.OutputReal");
  auto hudless = GetResource(params, "DLSSG.HUDLess");
  auto output_interp = GetResource(params, "DLSSG.OutputInterpolated");
  NVNGX_RESULT result = NVNGX_RESULT_OK;
  if (GetOr(params, "DLSSG.EnableInterp", 0u)) {
    if (GetOr(params, "DLSSG.NotRenderingGameFrames", 0u) != 0) {
      CopyResourceSafe(list, output_interp, backbuffer ? backbuffer : hudless);
      dlssg->last_counter = 0;
    } else {
      MTL_FRAME_INTERPOLATE_D3D12_DESC desc = {};
      auto ui = GetResource(params, "DLSSG.UI");
      bool ui_low_alpha = false;
      if (ui) {
        auto ufmt = ui->GetDesc().Format;
        ui_low_alpha = (ufmt == DXGI_FORMAT_R10G10B10A2_UNORM || ufmt == DXGI_FORMAT_R10G10B10A2_TYPELESS);
      }
      if (hudless && ui && !(ui_low_alpha && backbuffer && hudless != backbuffer)) {
        desc.Color = hudless;
        desc.UI = ui;
        desc.UIComposited = FALSE;
      } else if (hudless && backbuffer && hudless != backbuffer) {
        desc.Color = hudless;
        desc.UI = backbuffer;
        desc.UIComposited = TRUE;
      } else {
        desc.Color = backbuffer;
        desc.UI = nullptr;
        desc.UIComposited = FALSE;
      }
      desc.Depth = GetResource(params, "DLSSG.Depth");
      desc.MotionVector = GetResource(params, "DLSSG.MVecs");
      desc.Output = output_interp;
      if (!desc.Color || !desc.Depth || !desc.MotionVector || !desc.Output) {
        ERR("EvaluateFeature: Frame Generation without ", !desc.Color ? "color " : "", !desc.Depth ? "depth " : "",
            !desc.MotionVector ? "motion vectors " : "", !desc.Output ? "an output" : "");
        result = NVNGX_RESULT_INVALID_PARAMETER;
      } else {
        desc.MotionVectorScaleX = GetOr(params, "DLSSG.MvecScaleX", 1.0f);
        desc.MotionVectorScaleY = GetOr(params, "DLSSG.MvecScaleY", 1.0f);
        desc.JitterOffsetX = GetOr(params, "DLSSG.JitterOffsetX", 0.0f);
        desc.JitterOffsetY = GetOr(params, "DLSSG.JitterOffsetY", 0.0f);
        desc.DepthReversed = GetOr(params, "DLSSG.DepthInverted", 1u) != 0;
        desc.InReset = GetOr(params, "DLSSG.Reset", 0u) != 0 ||
                       GetOr(params, "DLSSG.AutomodeOverrideReset", 0u) != 0 || !dlssg->last_counter;

      D3D12_RESOURCE_DESC depth_desc = desc.Depth->GetDesc();
      D3D12_RESOURCE_DESC color_desc = desc.Color->GetDesc();
      D3D12_RESOURCE_DESC output = desc.Output->GetDesc();

      /* Optional subrect / render dimensions from Streamline (sl.dlss_g uses *SubrectBaseX/Y and *SubrectWidth/Height) */
      auto get_u32_any = [&](std::initializer_list<const char *> keys, UINT def = 0u) -> UINT {
        for (const char *k : keys) {
          UINT v = 0;
          if (!NVNGX_FAILED(params->Get(k, &v)))
            return v;
        }
        return def;
      };
      UINT cw = 0, ch = 0;
      if (hudless && desc.Color == hudless) {
        cw = get_u32_any({"DLSSG.HUDLessSubrectWidth", "DLSSG.HUDLessSubrect.ExtentX"});
        ch = get_u32_any({"DLSSG.HUDLessSubrectHeight", "DLSSG.HUDLessSubrect.ExtentY"});
      }
      if (!cw)
        cw = get_u32_any({"DLSSG.ColorSubrect.ExtentX", "DLSSG.BackbufferSubrectWidth", "DLSSG.BackbufferSubrect.ExtentX",
                          "DLSSG.HUDLessSubrectWidth", "DLSSG.HUDLessSubrect.ExtentX"});
      if (!ch)
        ch = get_u32_any({"DLSSG.ColorSubrect.ExtentY", "DLSSG.BackbufferSubrectHeight", "DLSSG.BackbufferSubrect.ExtentY",
                          "DLSSG.HUDLessSubrectHeight", "DLSSG.HUDLessSubrect.ExtentY"});
      desc.ContentWidth = cw;
      desc.ContentHeight = ch;
      desc.DepthOffsetX = get_u32_any({"DLSSG.DepthSubrectBaseX", "DLSSG.DepthSubrect.Left"});
      desc.DepthOffsetY = get_u32_any({"DLSSG.DepthSubrectBaseY", "DLSSG.DepthSubrect.Top"});
      desc.MotionOffsetX = get_u32_any({"DLSSG.MVecsSubrectBaseX", "DLSSG.MvecSubrect.Left"});
      desc.MotionOffsetY = get_u32_any({"DLSSG.MVecsSubrectBaseY", "DLSSG.MvecSubrect.Top"});
      desc.OutputOffsetX = get_u32_any({"DLSSG.OutputInterpolatedSubrectBaseX", "DLSSG.OutputInterpolatedSubrect.Left"});
      desc.OutputOffsetY = get_u32_any({"DLSSG.OutputInterpolatedSubrectBaseY", "DLSSG.OutputInterpolatedSubrect.Top"});

      /* camera: near/far, vertical FOV (radians from Streamline, degrees for MetalFX), else from the projection */
      desc.Near = GetOr(params, "DLSSG.CameraNear", 0.0f);
      desc.Far = GetOr(params, "DLSSG.CameraFar", 0.0f);
      float fov = GetOr(params, "DLSSG.CameraFOV", 0.0f);
      void *view_to_clip = nullptr;
      void *world_to_view = nullptr;
      params->Get("DLSSG.CameraViewToClip", &view_to_clip);
      params->Get("DLSSG.CameraWorldToView", &world_to_view);
      if (view_to_clip && world_to_view) {
        desc.HasCameraMatrices = TRUE;
        memcpy(desc.WorldToView, world_to_view, sizeof(desc.WorldToView));
        memcpy(desc.ViewToClip, view_to_clip, sizeof(desc.ViewToClip));
      } else if (view_to_clip) {
        float px = 0, py = 0, pz = 0, rx = 0, ry = 0, rz = 0, ux = 0, uy = 0, uz = 0, fx = 0, fy = 0, fz = 0;
        if (!NVNGX_FAILED(params->Get("DLSSG.CameraPosX", &px)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraPosY", &py)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraPosZ", &pz)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraRightX", &rx)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraRightY", &ry)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraRightZ", &rz)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraUpX", &ux)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraUpY", &uy)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraUpZ", &uz)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraFwdX", &fx)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraFwdY", &fy)) &&
            !NVNGX_FAILED(params->Get("DLSSG.CameraFwdZ", &fz))) {
          float r2 = rx * rx + ry * ry + rz * rz;
          float u2 = ux * ux + uy * uy + uz * uz;
          float f2 = fx * fx + fy * fy + fz * fz;
          if (r2 > 0.0f && u2 > 0.0f && f2 > 0.0f) {
            const float *v2c = static_cast<const float *>(view_to_clip);
            float s = (v2c[11] < 0.0f) ? -1.0f : 1.0f;
            float pr = px * rx + py * ry + pz * rz;
            float pu = px * ux + py * uy + pz * uz;
            float pf = px * fx + py * fy + pz * fz;
            float w2v[16] = {
                rx, ux, s * fx, 0.0f,
                ry, uy, s * fy, 0.0f,
                rz, uz, s * fz, 0.0f,
                -pr, -pu, -s * pf, 1.0f,
            };
            desc.HasCameraMatrices = TRUE;
            memcpy(desc.WorldToView, w2v, sizeof(desc.WorldToView));
            memcpy(desc.ViewToClip, view_to_clip, sizeof(desc.ViewToClip));
          }
        }
      }
      /* DLSS-G: invalid motion vector marker and the clip-space reprojection for those pixels */
      float invalid_mv = 0.0f;
      if (!NVNGX_FAILED(params->Get("DLSSG.MvecInvalidValue", &invalid_mv)) && invalid_mv != 0.0f) {
        desc.HasMotionVectorInvalidValue = TRUE;
        desc.MotionVectorInvalidValue = invalid_mv;
      }
      void *clip_to_prev = nullptr;
      params->Get("DLSSG.ClipToPrevClip", &clip_to_prev);
      if (clip_to_prev) {
        desc.HasClipToPrevClip = TRUE;
        memcpy(desc.ClipToPrevClip, clip_to_prev, sizeof(desc.ClipToPrevClip));
      }
      if (!(fov > 0.0f) && view_to_clip && static_cast<float *>(view_to_clip)[5] > 0.0f)
        fov = 2.0f * std::atan(1.0f / static_cast<float *>(view_to_clip)[5]);
      if (!(fov > 0.0f))
        fov = 1.0f;
      desc.FieldOfView = fov > 10.0f ? fov : fov * 180.0f / 3.14159265f;
      if (!(desc.Far > 0.0f) || !std::isfinite(desc.Far))
        desc.Far = std::max(desc.Near, 0.1f) * 1.0e5f;
      if (!(desc.Near > 0.0f))
        desc.Near = 0.1f;
      desc.AspectRatio = GetOr(params, "DLSSG.CameraAspectRatio", 0.0f);
      if (!(desc.AspectRatio > 0.0f))
        desc.AspectRatio = float(output.Width) / float(std::max(output.Height, 1u));
      LARGE_INTEGER now, frequency;
      QueryPerformanceCounter(&now);
      QueryPerformanceFrequency(&frequency);
      desc.DeltaTime = dlssg->last_counter ? float(now.QuadPart - dlssg->last_counter) / float(frequency.QuadPart)
                                           : 1.0f / 60.0f;
      if (!(desc.DeltaTime > 0.0f) || desc.DeltaTime > 0.25f)
        desc.DeltaTime = 1.0f / 60.0f;
      dlssg->last_counter = now.QuadPart;

      static bool logged_once = false;
      if (!logged_once) {
        logged_once = true;
        WARN("DLSSG first eval: color=", color_desc.Width, "x", color_desc.Height, " fmt=", color_desc.Format,
             " depth=", depth_desc.Width, "x", depth_desc.Height, " fmt=", depth_desc.Format,
             " out=", output.Width, "x", output.Height, " fmt=", output.Format,
             " hudless=", hudless ? 1 : 0, " ui=", desc.UI ? 1 : 0, " uiComp=", desc.UIComposited,
             " subrect=", desc.ContentWidth, "x", desc.ContentHeight,
             " depthRev=", desc.DepthReversed,
             " mvScale=(", desc.MotionVectorScaleX, ",", desc.MotionVectorScaleY, ")",
             " jitter=(", desc.JitterOffsetX, ",", desc.JitterOffsetY, ")",
             " fov=", desc.FieldOfView, " near=", desc.Near, " far=", desc.Far, " mats=", desc.HasCameraMatrices);
      }

      ext->FrameInterpolate(&desc);
    }
    }
  }
  CopyResourceSafe(list, real, backbuffer);
  if (!recording)
    list->Close();
  return result;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_EvaluateFeature(
    ID3D12GraphicsCommandList *cmdlist, const unsigned int *handle, NVNGXParameter *params, void *callback
) {
  auto parameters = static_cast<ParametersImpl *>(params);
  if (handle && static_cast<CommonFeature *>((void *)handle)->feature == NVNGX_FEATURE_FRAMEGENERATION)
    return EvaluateFrameGeneration(cmdlist, static_cast<DLSSGFeature *>((void *)handle), parameters);
  if (handle && static_cast<CommonFeature *>((void *)handle)->feature == NVNGX_FEATURE_RAYRECONSTRUCTION) {
    auto dlssd = static_cast<DLSSDFeature *>((void *)handle);
    Com<IMTLD3D12CommandListExt> ext = nullptr;
    if (!cmdlist || FAILED(cmdlist->QueryInterface(IID_PPV_ARGS(&ext))))
      return NVNGX_RESULT_INVALID_PARAMETER;
    MTL_TEMPORAL_DENOISED_UPSCALE_D3D12_DESC desc = {};
    desc.Color = GetResource(parameters, NVNGX_Parameter_Color);
    desc.Output = GetResource(parameters, NVNGX_Parameter_Output);
    desc.Depth = GetResource(parameters, NVNGX_Parameter_Depth);
    desc.MotionVector = GetResource(parameters, NVNGX_Parameter_MotionVectors);
    auto get_res_any = [&](std::initializer_list<const char *> keys) -> ID3D12Resource * {
      for (const char *k : keys) {
        if (auto *r = GetResource(parameters, k))
          return r;
      }
      return nullptr;
    };
    desc.DiffuseAlbedo = get_res_any({"DLSS.Input.DiffuseAlbedo", "DiffuseAlbedo"});
    desc.SpecularAlbedo = get_res_any({"DLSS.Input.SpecularAlbedo", "SpecularAlbedo"});
    desc.Normal = get_res_any({"GBuffer.Normals", "Normals", "WorldNormals"});
    desc.Roughness = get_res_any({"GBuffer.Roughness", "Roughness"});
    desc.SpecularHitDistance = get_res_any({"DLSSD.SpecularHitDistance", "SpecularHitDistance", "HitDistance"});
    desc.ReactiveMask = get_res_any({"DLSS.Input.Reactive", "Reactive", "ReactiveMask"});
    desc.ExposureTexture = GetResource(parameters, NVNGX_Parameter_ExposureTexture);
    if (!desc.Color || !desc.Output || !desc.Depth || !desc.MotionVector || !desc.DiffuseAlbedo ||
        !desc.SpecularAlbedo || !desc.Normal || !desc.Roughness) {
      ERR("DLSSD EvaluateFeature missing required buffer: color=", desc.Color ? 1 : 0, " out=", desc.Output ? 1 : 0,
          " depth=", desc.Depth ? 1 : 0, " mv=", desc.MotionVector ? 1 : 0,
          " diff=", desc.DiffuseAlbedo ? 1 : 0, " spec=", desc.SpecularAlbedo ? 1 : 0,
          " norm=", desc.Normal ? 1 : 0, " rough=", desc.Roughness ? 1 : 0);
      return NVNGX_RESULT_INVALID_PARAMETER;
    }
    parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &desc.InputContentWidth);
    parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &desc.InputContentHeight);
    desc.DepthReversed = bool(dlssd->flag & NVNGX_DLSS_FLAG_DEPTH_INVERTED);
    desc.AutoExposure = bool(dlssd->flag & NVNGX_DLSS_FLAG_AUTO_EXPOSURE);
    desc.JitterOffsetX = GetOr(parameters, NVNGX_Parameter_Jitter_Offset_X, 0.0f);
    desc.JitterOffsetY = GetOr(parameters, NVNGX_Parameter_Jitter_Offset_Y, 0.0f);
    desc.InReset = GetOr(parameters, NVNGX_Parameter_Reset, 0) != 0;
    desc.MotionVectorScaleX = GetOr(parameters, NVNGX_Parameter_MV_Scale_X, 1.0f);
    desc.MotionVectorScaleY = GetOr(parameters, NVNGX_Parameter_MV_Scale_Y, 1.0f);
    desc.PreExposure = GetOr(parameters, NVNGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    void *w2v = nullptr, *v2c = nullptr;
    parameters->Get("WorldToViewMatrix", &w2v);
    parameters->Get("ViewToClipMatrix", &v2c);
    if (w2v && v2c) {
      desc.HasCameraMatrices = TRUE;
      memcpy(desc.WorldToView, w2v, sizeof(desc.WorldToView));
      memcpy(desc.ViewToClip, v2c, sizeof(desc.ViewToClip));
    }
    static bool logged_dlssd = false;
    if (!logged_dlssd) {
      logged_dlssd = true;
      auto cd = desc.Color->GetDesc(), dd = desc.Depth->GetDesc(), od = desc.Output->GetDesc(),
           nd = desc.Normal->GetDesc(), rd = desc.Roughness->GetDesc();
      WARN("DLSSD first eval: color=", cd.Width, "x", cd.Height, " fmt=", cd.Format,
           " depth=", dd.Width, "x", dd.Height, " fmt=", dd.Format,
           " out=", od.Width, "x", od.Height, " fmt=", od.Format,
           " normFmt=", nd.Format, " roughFmt=", rd.Format,
           " hitDist=", desc.SpecularHitDistance ? 1 : 0, " flags=", dlssd->flag,
           " mats=", desc.HasCameraMatrices);
    }
    ext->TemporalDenoisedUpscale(&desc);
    return NVNGX_RESULT_OK;
  }
  if (!handle || static_cast<CommonFeature *>((void *)handle)->feature != NVNGX_FEATURE_SUPERSAMPLING)
    return NVNGX_RESULT_FAIL;
  auto dlss = static_cast<DLSSFeature *>((void *)handle);
  Com<IMTLD3D12CommandListExt> ext = nullptr;
  if (!cmdlist || FAILED(cmdlist->QueryInterface(IID_PPV_ARGS(&ext))))
    return NVNGX_RESULT_INVALID_PARAMETER;

  ID3D12Resource *input = nullptr, *output = nullptr, *depth = nullptr, *mv = nullptr, *exposure = nullptr;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Color, &input)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Output, &output)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Depth, &depth)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MotionVectors, &mv)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  parameters->Get(NVNGX_Parameter_ExposureTexture, &exposure);

  uint32_t width = 0, height = 0;
  parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &width);
  parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &height);

  MTL_TEMPORAL_UPSCALE_D3D12_DESC desc = {};
  desc.InputContentWidth = width;
  desc.InputContentHeight = height;
  desc.Color = input;
  desc.Output = output;
  desc.Depth = depth;
  desc.MotionVector = mv;
  desc.ExposureTexture = exposure;
  desc.DepthReversed = bool(dlss->flag & NVNGX_DLSS_FLAG_DEPTH_INVERTED);
  desc.AutoExposure = bool(dlss->flag & NVNGX_DLSS_FLAG_AUTO_EXPOSURE);
  desc.MotionVectorInDisplayRes = !bool(dlss->flag & NVNGX_DLSS_FLAG_MV_LOWRES);
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_X, &desc.JitterOffsetX)))
    desc.JitterOffsetX = 0;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_Y, &desc.JitterOffsetY)))
    desc.JitterOffsetY = 0;
  int reset = 0;
  parameters->Get(NVNGX_Parameter_Reset, &reset);
  desc.InReset = reset || !dlss->evaluated;
  /* zero means "not set" for these three, as in NVIDIA's helper functions */
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_X, &desc.MotionVectorScaleX)) || desc.MotionVectorScaleX == 0.0f)
    desc.MotionVectorScaleX = 1.0;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_Y, &desc.MotionVectorScaleY)) || desc.MotionVectorScaleY == 0.0f)
    desc.MotionVectorScaleY = 1.0;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Pre_Exposure, &desc.PreExposure)) || !(desc.PreExposure > 0.0f))
    desc.PreExposure = 1.0;

  if (!dlss->evaluated) {
    dlss->evaluated = true;
    auto cd = input->GetDesc(), md = mv->GetDesc();
    WARN("DLSS first eval: render=", width, "x", height, " color=", cd.Width, "x", cd.Height, " fmt=", cd.Format,
         " mv=", md.Width, "x", md.Height, " mvScale=(", desc.MotionVectorScaleX, ",", desc.MotionVectorScaleY,
         ") preExposure=", desc.PreExposure, " exposureTex=", exposure ? 1 : 0, " biasMask=",
         GetResource(parameters, "DLSS.Input.Bias.Current.Color.Mask") ? 1 : 0, " subrectColor=(",
         GetOr(parameters, "DLSS.Input.Color.Subrect.Base.X", 0u), ",",
         GetOr(parameters, "DLSS.Input.Color.Subrect.Base.Y", 0u), ") subrectMV=(",
         GetOr(parameters, "DLSS.Input.MV.Subrect.Base.X", 0u), ",",
         GetOr(parameters, "DLSS.Input.MV.Subrect.Base.Y", 0u), ")");
  }

  ext->TemporalUpscale(&desc);
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Shutdown() {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Shutdown1(ID3D12Device *device) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetScratchBufferSize(unsigned int feature, const NVNGXParameter *params, size_t *out_size) {
  return NVSDK_NGX_D3D11_GetScratchBufferSize(feature, params, out_size);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_ReleaseFeature(unsigned int *handle) {
  return NVSDK_NGX_D3D11_ReleaseFeature(handle);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_DestroyParameters(NVNGXParameter *params) {
  return NVSDK_NGX_D3D11_DestroyParameters(params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_AllocateParameters(NVNGXParameter **out_params) {
  return NVSDK_NGX_D3D11_AllocateParameters(out_params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetCapabilityParameters(NVNGXParameter **out_params) {
  return NVSDK_NGX_D3D11_GetCapabilityParameters(out_params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetParameters(NVNGXParameter **out_params) {
  return NVSDK_NGX_D3D11_GetCapabilityParameters(out_params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetFeatureRequirements(
    IDXGIAdapter *adapter, const NVNGX_FeatureDiscoveryInfo *discovery_info, NVNGX_FeatureRequirement *requirement
) {
  return NVSDK_NGX_D3D11_GetFeatureRequirements(adapter, discovery_info, requirement);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason,
                               LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);

  if (FAILED(DXGIGetDebugInterface1(0, DXMT_NVEXT_GUID, nullptr))) {
    return FALSE;
  }

  return TRUE;
}

}; // namespace dxmt