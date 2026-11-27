#pragma once
#include "com/com_guid.hpp"
#include "d3d12.h"

/* DLSS -> MetalFX temporal scaler for D3D12 (used by nvngx.dll) */
struct MTL_TEMPORAL_UPSCALE_D3D12_DESC {
  UINT InputContentWidth;  // 0 = full width
  UINT InputContentHeight; // 0 = full height
  BOOL AutoExposure;
  BOOL InReset;
  BOOL DepthReversed;
  BOOL MotionVectorInDisplayRes;
  ID3D12Resource *Color;
  ID3D12Resource *Depth;
  ID3D12Resource *MotionVector;
  ID3D12Resource *Output;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT PreExposure;
  ID3D12Resource *ExposureTexture;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
};

/* DLSS Frame Generation -> MetalFX frame interpolator (used by nvngx.dll) */
struct MTL_FRAME_INTERPOLATE_D3D12_DESC {
  ID3D12Resource *Color;        // the frame (without UI when UI is given separately)
  ID3D12Resource *Depth;
  ID3D12Resource *MotionVector;
  ID3D12Resource *Output;       // the generated frame between the previous and this one
  ID3D12Resource *UI;           // optional
  BOOL UIComposited;            // Color already contains the UI
  BOOL DepthReversed;
  BOOL InReset;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
  FLOAT DeltaTime;              // seconds since the previous frame
  FLOAT Near;
  FLOAT Far;
  FLOAT FieldOfView;            // vertical, degrees
  FLOAT AspectRatio;
  UINT ContentWidth;            // 0 = full texture width
  UINT ContentHeight;           // 0 = full texture height
  UINT DepthOffsetX;
  UINT DepthOffsetY;
  UINT MotionOffsetX;
  UINT MotionOffsetY;
  UINT OutputOffsetX;
  UINT OutputOffsetY;
  BOOL HasCameraMatrices;
  FLOAT WorldToView[16];
  FLOAT ViewToClip[16];
  /* DLSS-G: pixels whose motion vector equals MotionVectorInvalidValue get the camera motion that the depth and
   * ClipToPrevClip (row-major, row vector * matrix) give */
  BOOL HasMotionVectorInvalidValue;
  FLOAT MotionVectorInvalidValue;
  BOOL HasClipToPrevClip;
  FLOAT ClipToPrevClip[16];
};

/* DLSS Ray Reconstruction -> MetalFX temporal denoised scaler (used by nvngx.dll) */
struct MTL_TEMPORAL_DENOISED_UPSCALE_D3D12_DESC {
  UINT InputContentWidth;  // 0 = full width
  UINT InputContentHeight; // 0 = full height
  BOOL AutoExposure;
  BOOL InReset;
  BOOL DepthReversed;
  ID3D12Resource *Color;
  ID3D12Resource *Depth;
  ID3D12Resource *MotionVector;
  ID3D12Resource *Output;
  ID3D12Resource *DiffuseAlbedo;
  ID3D12Resource *SpecularAlbedo;
  ID3D12Resource *Normal;
  ID3D12Resource *Roughness;
  ID3D12Resource *SpecularHitDistance;
  ID3D12Resource *ReactiveMask;
  ID3D12Resource *ExposureTexture;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
  FLOAT PreExposure;
  BOOL HasCameraMatrices;
  FLOAT WorldToView[16];
  FLOAT ViewToClip[16];
};

DEFINE_COM_INTERFACE("6a1f3d52-8c4e-4b7a-9e2d-5f0c7a3b9e11", IMTLD3D12CommandListExt) : public IUnknown {
  /* Feature 0: MetalFX temporal scaler, 1: MetalFX frame interpolator, 2: MetalFX temporal denoised scaler */
  virtual HRESULT STDMETHODCALLTYPE CheckFeatureSupport(UINT Feature, void *pData, UINT DataSize) = 0;
  virtual void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D12_DESC *pDesc) = 0;
  virtual void STDMETHODCALLTYPE FrameInterpolate(const MTL_FRAME_INTERPOLATE_D3D12_DESC *pDesc) = 0;
  virtual void STDMETHODCALLTYPE TemporalDenoisedUpscale(const MTL_TEMPORAL_DENOISED_UPSCALE_D3D12_DESC *pDesc) = 0;
};
