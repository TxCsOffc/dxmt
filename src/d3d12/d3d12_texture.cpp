#include <set>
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

#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "dxmt_format.hpp"
#include "com/com_pointer.hpp"
#include "util_env.hpp"

namespace dxmt {

namespace {
bool
IsTypelessDXGIFormat(DXGI_FORMAT f) {
  switch (f) {
  case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
  case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
  case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R32_TYPELESS:
  case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R16_TYPELESS:
  case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC3_TYPELESS:
  case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC7_TYPELESS:
    return true;
  default:
    return false;
  }
}
} // namespace

HRESULT
PopulateWMTTextureInfo(WMT::Device Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc) {
  MTL_DXGI_FORMAT_DESC Format;
  HRESULT hr = MTLQueryDXGIFormat(Device, Desc.Format, Format);
  if (FAILED(hr))
    return hr;

  InfoOut.pixel_format = Format.PixelFormat;

  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    switch (Format.PixelFormat) {
    case WMTPixelFormatR32Uint:
    case WMTPixelFormatR32Sint:
    case WMTPixelFormatR32Float:
      InfoOut.pixel_format = WMTPixelFormatDepth32Float;
      break;
    case WMTPixelFormatR16Uint:
    case WMTPixelFormatR16Sint:
    case WMTPixelFormatR16Float:
    case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Snorm:
      InfoOut.pixel_format = WMTPixelFormatDepth16Unorm;
      break;
    default:
      break;
    }
  }

  switch (Desc.Dimension) {
  default:
    return E_INVALIDARG;
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D: {
    /* depth-stencil formats are valid for 1D textures (FC 27 creates a 1x1 D32_FLOAT one), block compressed ones
       are not */
    if (Format.Flag & MTL_DXGI_FORMAT_BC)
      return E_INVALIDARG;
    InfoOut.width = Desc.Width;
    InfoOut.height = 1;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.DepthOrArraySize > 1)
      InfoOut.type = WMTTextureType2DArray;
    else
      InfoOut.type = WMTTextureType2D;
    InfoOut.sample_count = 1;
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.SampleDesc.Count == 0)
      return E_INVALIDARG;
    if (Desc.SampleDesc.Count > 1) {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DMultisampleArray;
      else
        InfoOut.type = WMTTextureType2DMultisample;
      InfoOut.sample_count = Desc.SampleDesc.Count;
    } else {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DArray;
      else
        InfoOut.type = WMTTextureType2D;
      InfoOut.sample_count = 1;
    }
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = Desc.DepthOrArraySize;
    InfoOut.array_length = 1;
    InfoOut.type = WMTTextureType3D;
    InfoOut.sample_count = 1;
    break;
  }
  }

  InfoOut.mipmap_level_count = 32 - __builtin_clz(InfoOut.width | InfoOut.height | InfoOut.depth);
  if (Desc.MipLevels)
    InfoOut.mipmap_level_count = std::min<uint32_t>(InfoOut.mipmap_level_count, Desc.MipLevels);

  WMTTextureUsage Usage = WMTTextureUsagePixelFormatView;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
    Usage |= WMTTextureUsageRenderTarget;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    Usage |= WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead; /* read by the depth bounds emulation */
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
    Usage |= WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
    if (Format.PixelFormat == WMTPixelFormatR32Uint || Format.PixelFormat == WMTPixelFormatR32Sint ||
        (Format.PixelFormat == WMTPixelFormatRG32Uint && Device.supportsFamily(WMTGPUFamilyApple8)))
      Usage |= WMTTextureUsageShaderAtomic;
  }
  if (!(Desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    Usage |= WMTTextureUsageShaderRead;
  /* PixelFormatView turns off lossless compression (dxmtbench: gbuffer 0.51 -> 0.48 ms, PCF light 0.20 -> 0.18 ms),
     so only textures that can get a view of another format keep it: typeless ones, UAVs (uint views for clears) and
     depth-stencil ones (stencil views). Swizzled and sRGB views need no PixelFormatView (checked under the Metal
     validation layer, same results on a compressed texture), and a depth-only texture is always viewed in its own
     format (Texture::createView). DXMT_TEX_COMPRESS=0 keeps PixelFormatView everywhere. */
  static bool compress_env = env::getEnvVar("DXMT_TEX_COMPRESS") != "0";
  bool depth_only = InfoOut.pixel_format == WMTPixelFormatDepth32Float || InfoOut.pixel_format == WMTPixelFormatDepth16Unorm;
  bool needs_pfv = depth_only ? false
                              : (IsTypelessDXGIFormat(Desc.Format) || (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
                                 (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
  /* compression does not keep every bit pattern of the packed float formats (copies of such data came back changed);
     textures the GPU renders into only ever hold canonical values, so those stay compressed */
  if (InfoOut.pixel_format == WMTPixelFormatRGB9E5Float ||
      (InfoOut.pixel_format == WMTPixelFormatRG11B10Float && !(Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)))
    needs_pfv = true;
  if (compress_env && !needs_pfv)
    Usage = WMTTextureUsage(Usage & ~WMTTextureUsagePixelFormatView);
  InfoOut.usage = Usage;

  // TODO: decide storage mode
  InfoOut.options = WMTResourceHazardTrackingModeUntracked;

  if (Desc.Alignment) {
    if (Desc.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
        Desc.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        (Desc.SampleDesc.Count == 1 || Desc.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT))
      return E_INVALIDARG;

    if (Desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      // Textures with UNKNOWN layout without MSAA and without render-target nor depth-stencil flags may be created with
      // 4KB Alignment
      if (Desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN)
        return E_INVALIDARG;
      if (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return E_INVALIDARG;
      if (Desc.SampleDesc.Count > 1)
        return E_INVALIDARG;

      WMTTextureInfo info_one_slice = InfoOut;
      info_one_slice.mipmap_level_count = 1;
      info_one_slice.array_length = 1;
      auto size_and_align = Device.heapTextureSizeAndAlign(info_one_slice);
      // Applications can create smaller aligned resources when the estimated size of the most-detailed mip level is a
      // total of the larger alignment restriction or less.
      if (size_and_align.size > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        return E_INVALIDARG;
    }
  }

  return S_OK;
};

WMTPixelFormat
EncodeComponentMapping(UINT Shader4ComponentMapping, WMTPixelFormat Format) {

#define DX2MTL_SWIZZLE(x) ((x) + 2) % 6

  auto MappingR = DX2MTL_SWIZZLE(Shader4ComponentMapping & 0x7);
  auto MappingG = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 3) & 0x7);
  auto MappingB = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 6) & 0x7);
  auto MappingA = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 9) & 0x7);
  auto DecodedR = GET_SWIZZLE_RED(Format);
  auto DecodedG = GET_SWIZZLE_GREEN(Format);
  auto DecodedB = GET_SWIZZLE_BLUE(Format);
  auto DecodedA = GET_SWIZZLE_ALPHA(Format);
  uint32_t Map[6] = {0, 1, DecodedR, DecodedG, DecodedB, DecodedA};
  return WMTPixelFormat(ENCODE_FORMAT_SWIZZLE(Format, Map[MappingR], Map[MappingG], Map[MappingB], Map[MappingA]));
}

static D3D12_TILE_SHAPE
SynthesizeStandardTileShape(const D3D12_RESOURCE_DESC &desc, const MTL_DXGI_FORMAT_DESC &fmt) {
  UINT block_w = (fmt.Flag & MTL_DXGI_FORMAT_BC) ? 4u : 1u;
  UINT block_h = block_w;
  UINT block_bytes = fmt.BytesPerTexel ? fmt.BytesPerTexel : 4u;
  UINT samples = std::max<UINT>(1u, desc.SampleDesc.Count);

  if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
    UINT w = std::max<UINT>(1u, static_cast<UINT>(kD3D12TileSize) / block_bytes);
    return {w * block_w, 1, 1};
  }

  if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
    UINT w = 32, h = 32, d = 16;
    switch (block_bytes) {
    case 1:  w = 64; h = 32; d = 32; break;
    case 2:  w = 32; h = 32; d = 32; break;
    case 4:  w = 32; h = 32; d = 16; break;
    case 8:  w = 32; h = 16; d = 16; break;
    case 16: w = 16; h = 16; d = 16; break;
    default: break;
    }
    return {w * block_w, h * block_h, d};
  }

  UINT w = 128, h = 128;
  switch (block_bytes) {
  case 1:
    switch (samples) {
    case 1: w = 256; h = 256; break;
    case 2: w = 128; h = 128; break;
    case 4: w = 128; h = 256; break;
    case 8: w = 64;  h = 128; break;
    default: w = 64; h = 64;  break;
    }
    break;
  case 2:
    switch (samples) {
    case 1: w = 256; h = 128; break;
    case 2: w = 128; h = 128; break;
    case 4: w = 128; h = 64;  break;
    case 8: w = 64;  h = 64;  break;
    default: w = 64; h = 32;  break;
    }
    break;
  case 4:
    switch (samples) {
    case 1: w = 128; h = 128; break;
    case 2: w = 64;  h = 128; break;
    case 4: w = 64;  h = 64;  break;
    case 8: w = 32;  h = 64;  break;
    default: w = 32; h = 32;  break;
    }
    break;
  case 8:
    switch (samples) {
    case 1: w = 128; h = 64; break;
    case 2: w = 64;  h = 64; break;
    case 4: w = 64;  h = 32; break;
    case 8: w = 32;  h = 32; break;
    default: w = 32; h = 16; break;
    }
    break;
  case 16:
  default:
    switch (samples) {
    case 1: w = 64; h = 64; break;
    case 2: w = 32; h = 64; break;
    case 4: w = 32; h = 32; break;
    case 8: w = 16; h = 32; break;
    default: w = 16; h = 16; break;
    }
    break;
  }
  return {w * block_w, h * block_h, 1};
}

std::vector<DebugDrawRecord> g_debug_draws;
uint32_t g_debug_draw_next = 0;
std::atomic<int> g_trace_dispatch{0};
std::vector<Rc<Buffer>> g_small_buffers;
std::vector<Rc<Texture>> g_output_size_textures;
std::vector<Rc<Texture>> g_tiny_textures;
dxmt::mutex g_tiny_textures_lock;

class MTLD3D12Texture : public MTLD3D12Pageable<MTLD3D12Resource> {
  D3D12_RESOURCE_DESC desc_;
  D3D12_HEAP_PROPERTIES heap_props_;
  D3D12_HEAP_FLAGS heap_flags_;

public:
  MTLD3D12Texture(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12Resource>(pDevice) {}

  HRESULT
  Initialize(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, MTLD3D12Heap *pHeap, UINT64 HeapOffset, bool reserved = false
  ) {
    // TODO: validate and normalize
    desc_ = *pDesc;
    if (pHeapProps)
      heap_props_ = *pHeapProps;
    else
      heap_props_ = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    heap_flags_ = HeapFlags;
    is_reserved = reserved;

    switch (InitialState) {
    case D3D12_RESOURCE_STATE_RENDER_TARGET: {
      if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        break;
      return E_INVALIDARG;
    }
    default:
      break;
    }

    WMTTextureInfo texture_info;
    HRESULT hr = PopulateWMTTextureInfo(device_->GetMTLDevice(), texture_info, desc_);
    if (FAILED(hr))
      return hr;

    if (!desc_.MipLevels)
      desc_.MipLevels = texture_info.mipmap_level_count;

    if (!desc_.Alignment) {
      desc_.Alignment = desc_.SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                   : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    }

    if (pHeap) {
      auto size_and_align = device_->GetMTLDevice().heapTextureSizeAndAlign(texture_info);
      if (size_and_align.size + HeapOffset > pHeap->GetDesc().SizeInBytes)
        return E_INVALIDARG;
    }

    texture = new Texture(texture_info, device_->GetMTLDevice());
    {
      static const bool track_tiny = !env::getEnvVar("DXMT_DLSS_DUMP").empty();
      if (track_tiny && desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc_.Width <= 64 && desc_.Height <= 2 &&
          desc_.MipLevels == 1 && desc_.DepthOrArraySize == 1) {
        std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
        g_tiny_textures.push_back(texture);
      }
      if (track_tiny && desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc_.Width >= 2 && desc_.Width <= 1280 &&
          uint64_t(desc_.Width) * desc_.Height <= 300000 && desc_.MipLevels == 1 && desc_.DepthOrArraySize == 1 &&
          (desc_.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS || desc_.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
           desc_.Format == DXGI_FORMAT_R32G32_TYPELESS || desc_.Format == DXGI_FORMAT_R32G32_FLOAT) &&
          (desc_.Width > 64 || desc_.Height > 2)) {
        std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
        g_tiny_textures.push_back(texture);
      }
      if (track_tiny && desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.Width <= 64 && desc_.Width >= 8 &&
          desc_.DepthOrArraySize >= 8) {
        std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
        g_tiny_textures.push_back(texture);
      }
      if (track_tiny && desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && ((desc_.Width == 1280 && desc_.Height == 720) || (desc_.Width == 640 && desc_.Height == 360) || (desc_.Width == 320 && desc_.Height == 180) || (desc_.Width == 160 && desc_.Height == 90) || (desc_.Width == 80 && desc_.Height == 45) || (desc_.Width == 40 && (desc_.Height == 23 || desc_.Height == 22))) &&
          desc_.DepthOrArraySize == 1 && desc_.SampleDesc.Count == 1) {
        std::lock_guard<dxmt::mutex> lock(g_tiny_textures_lock);
        g_output_size_textures.push_back(texture);
      }
    }
    Flags<TextureAllocationFlag> flags = {};
    if (reserved) {
      MTL_DXGI_FORMAT_DESC fmt_desc{};
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, fmt_desc)))
        return E_INVALIDARG;

      uint32_t depth_0 = (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? desc_.DepthOrArraySize : 1u;
      bool quirk_exclude =
          (desc_.SampleDesc.Count > 1) || (fmt_desc.Flag & MTL_DXGI_FORMAT_STENCIL_PLANER) ||
          (fmt_desc.PlanarCount > 1) || (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ||
          ((fmt_desc.Flag & MTL_DXGI_FORMAT_BC) && desc_.Width <= 4 && depth_0 == 1);

      uint32_t mtl_first_mip_in_tail = desc_.MipLevels;
      uint64_t mtl_tail_size_bytes = 0;
      Rc<TextureAllocation> sparse_alloc;
      if (!quirk_exclude && device_->GetMTLDevice().supportsPlacementSparse()) {
        sparse_alloc = texture->allocateSparse(
            flags, WMTSparsePageSize64, mtl_first_mip_in_tail, mtl_tail_size_bytes
        );
      }
      if (!sparse_alloc) {
        WARN("CreateReservedTexture: using fallback private texture for format=", desc_.Format,
             " dim=", desc_.Dimension, " ", desc_.Width, "x", desc_.Height, "x", desc_.DepthOrArraySize);
        is_sparse_fallback = true;
        flags.set(TextureAllocationFlag::GpuPrivate);
        sparse_alloc = texture->allocate(flags);
        mtl_first_mip_in_tail = desc_.MipLevels;
        mtl_tail_size_bytes = 0;
      }
      texture->rename(std::move(sparse_alloc));
      device_->RegisterResidency(texture->current()->texture());

      auto mtl_dev = device_->GetMTLDevice();
      D3D12_TILE_SHAPE shape{};
      if (!is_sparse_fallback) {
        WMTSize ts = mtl_dev.sparseTileSize(
            texture_info.type, texture_info.pixel_format, texture_info.sample_count, WMTSparsePageSize64
        );
        shape = {static_cast<UINT>(ts.width), static_cast<UINT>(ts.height), static_cast<UINT>(ts.depth)};
      }
      if (shape.WidthInTexels == 0 || shape.HeightInTexels == 0 || shape.DepthInTexels == 0) {
        shape = SynthesizeStandardTileShape(desc_, fmt_desc);
      }

      UINT mips = desc_.MipLevels;
      UINT array_len = (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 1u : desc_.DepthOrArraySize;
      UINT mtl_tail = std::min<UINT>(mtl_first_mip_in_tail, mips);

      UINT d3d_standard_mips = 0;
      if (!is_sparse_fallback) {
        for (UINT m = 0; m < mtl_tail; m++) {
          UINT mw = std::max<UINT>(1u, static_cast<UINT>(desc_.Width >> m));
          UINT mh = std::max<UINT>(1u, desc_.Height >> m);
          UINT md = std::max<UINT>(1u, depth_0 >> m);
          if (mw < shape.WidthInTexels || mh < shape.HeightInTexels || md < shape.DepthInTexels)
            break;
          d3d_standard_mips++;
        }
      } else {
        d3d_standard_mips = mips;
      }

      auto info = std::make_unique<SparseTilingInfo>();
      info->is_buffer = false;
      info->mip_levels = mips;
      info->array_length = array_len;
      info->tile_shape = shape;
      info->tilings.resize(mips * array_len);

      UINT running_tiles = 0;
      for (UINT s = 0; s < array_len; s++) {
        for (UINT m = 0; m < mips; m++) {
          UINT sub = s * mips + m;
          if (m < d3d_standard_mips) {
            UINT mw = std::max<UINT>(1u, static_cast<UINT>(desc_.Width >> m));
            UINT mh = std::max<UINT>(1u, desc_.Height >> m);
            UINT md = std::max<UINT>(1u, depth_0 >> m);
            UINT tw = align(mw, shape.WidthInTexels) / shape.WidthInTexels;
            UINT th = align(mh, shape.HeightInTexels) / shape.HeightInTexels;
            UINT td = align(md, shape.DepthInTexels) / shape.DepthInTexels;

            info->tilings[sub].WidthInTiles = tw;
            info->tilings[sub].HeightInTiles = static_cast<UINT16>(th);
            info->tilings[sub].DepthInTiles = static_cast<UINT16>(td);
            info->tilings[sub].StartTileIndexInOverallResource = running_tiles;

            for (UINT tz = 0; tz < td; tz++) {
              for (UINT ty = 0; ty < th; ty++) {
                for (UINT tx = 0; tx < tw; tx++) {
                  SparseTileDesc td_desc;
                  td_desc.mtl_level = m;
                  td_desc.d3d_mip = m;
                  td_desc.array_slice = s;
                  td_desc.tile_x = tx;
                  td_desc.tile_y = ty;
                  td_desc.tile_z = tz;
                  td_desc.pixel_x = tx * shape.WidthInTexels;
                  td_desc.pixel_y = ty * shape.HeightInTexels;
                  td_desc.pixel_z = tz * shape.DepthInTexels;
                  td_desc.pixel_w = std::min(shape.WidthInTexels, mw - td_desc.pixel_x);
                  td_desc.pixel_h = std::min(shape.HeightInTexels, mh - td_desc.pixel_y);
                  td_desc.pixel_d = std::min(shape.DepthInTexels, md - td_desc.pixel_z);
                  td_desc.is_mtl_tail = false;
                  info->tiles.push_back(td_desc);
                  running_tiles++;
                }
              }
            }
          } else {
            info->tilings[sub].WidthInTiles = 0;
            info->tilings[sub].HeightInTiles = 0;
            info->tilings[sub].DepthInTiles = 0;
            info->tilings[sub].StartTileIndexInOverallResource = D3D12_PACKED_TILE;
          }
        }
      }

      if (d3d_standard_mips < mips) {
        info->packed_mips.NumStandardMips = static_cast<UINT8>(d3d_standard_mips);
        info->packed_mips.NumPackedMips = static_cast<UINT8>(mips - d3d_standard_mips);
        info->packed_mips.StartTileIndexInOverallResource = running_tiles;

        UINT mtl_tail_pages = 0;
        if (mtl_tail < mips) {
          mtl_tail_pages = mtl_tail_size_bytes
                               ? static_cast<UINT>(align<uint64_t>(mtl_tail_size_bytes, kD3D12TileSize) / kD3D12TileSize)
                               : 1u;
        }

        for (UINT s = 0; s < array_len; s++) {
          UINT slice_start = running_tiles;
          for (UINT m = d3d_standard_mips; m < mtl_tail; m++) {
            UINT mw = std::max<UINT>(1u, static_cast<UINT>(desc_.Width >> m));
            UINT mh = std::max<UINT>(1u, desc_.Height >> m);
            UINT md = std::max<UINT>(1u, depth_0 >> m);
            UINT tw = align(mw, shape.WidthInTexels) / shape.WidthInTexels;
            UINT th = align(mh, shape.HeightInTexels) / shape.HeightInTexels;
            UINT td = align(md, shape.DepthInTexels) / shape.DepthInTexels;
            for (UINT tz = 0; tz < td; tz++) {
              for (UINT ty = 0; ty < th; ty++) {
                for (UINT tx = 0; tx < tw; tx++) {
                  SparseTileDesc td_desc;
                  td_desc.mtl_level = m;
                  td_desc.d3d_mip = m;
                  td_desc.array_slice = s;
                  td_desc.tile_x = tx;
                  td_desc.tile_y = ty;
                  td_desc.tile_z = tz;
                  td_desc.pixel_x = tx * shape.WidthInTexels;
                  td_desc.pixel_y = ty * shape.HeightInTexels;
                  td_desc.pixel_z = tz * shape.DepthInTexels;
                  td_desc.pixel_w = std::min(shape.WidthInTexels, mw - td_desc.pixel_x);
                  td_desc.pixel_h = std::min(shape.HeightInTexels, mh - td_desc.pixel_y);
                  td_desc.pixel_d = std::min(shape.DepthInTexels, md - td_desc.pixel_z);
                  td_desc.is_mtl_tail = false;
                  info->tiles.push_back(td_desc);
                  running_tiles++;
                }
              }
            }
          }
          for (UINT k = 0; k < mtl_tail_pages; k++) {
            SparseTileDesc td_desc;
            td_desc.mtl_level = mtl_tail;
            td_desc.d3d_mip = mtl_tail;
            td_desc.array_slice = s;
            td_desc.tile_x = k;
            td_desc.tile_y = 0;
            td_desc.tile_z = 0;
            td_desc.is_mtl_tail = true;
            info->tiles.push_back(td_desc);
            running_tiles++;
          }
          if (s == 0)
            info->packed_tiles_per_slice = running_tiles - slice_start;
        }
        info->packed_mips.NumTilesForPackedMips = running_tiles - info->packed_mips.StartTileIndexInOverallResource;
      } else {
        info->packed_mips.NumStandardMips = static_cast<UINT8>(mips);
        info->packed_mips.NumPackedMips = 0;
        info->packed_mips.NumTilesForPackedMips = 0;
        info->packed_mips.StartTileIndexInOverallResource = 0;
      }

      info->total_tile_count = running_tiles;
      sparse_info = std::move(info);
    } else if (pHeap) {
      texture->rename(texture->allocate(flags, pHeap->heap, HeapOffset));
    } else {
      texture->rename(texture->allocate(flags));
      device_->RegisterResidency(texture->current()->texture());
    }

    return S_OK;
  };

  ~MTLD3D12Texture() {
    if (texture && texture->current() && !texture->current()->flags().test(TextureAllocationFlag::AllocatedOnHeap))
      device_->UnregisterResidency(texture->current()->texture());
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12Resource)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12Resource), riid)) {
      WARN("D3D12Texture: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) {
    if (is_reserved)
      return E_INVALIDARG;
    if (!IsCpuVisibleHeap(&heap_props_))
      return E_INVALIDARG;
    UINT subresource_count = desc_.MipLevels;
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      subresource_count *= desc_.DepthOrArraySize;
    if (Subresource >= subresource_count)
      return E_INVALIDARG;
    if (ppData || (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1))
      return E_INVALIDARG;
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) {};

  virtual D3D12_RESOURCE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_RESOURCE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  virtual D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE
  GetGPUVirtualAddress() {
    return 0;
  };

  virtual HRESULT STDMETHODCALLTYPE
  WriteToSubresource(
      UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcSlicePitch
  ) {
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      SrcSlicePitch = 0;
    if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
      return E_INVALIDARG;
    uint32_t Level = 0, Slice = 0, Plane = 0;
    DecomposeSubresource(desc_, DstSubresource, &Level, &Slice, &Plane);
    if (Plane)
      return E_INVALIDARG;
    D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    D3D12_BOX box = pDstBox ? *pDstBox : full_box;

    if (!IsD3D12BoxInBounds(box, full_box))
      return E_INVALIDARG;

    if (box.left == box.right || box.top == box.bottom || box.front == box.back)
      return S_OK;

    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)))
      return E_INVALIDARG;

    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      if ((box.left | box.right | box.top | box.bottom) & (Format.BlockSize - 1))
        return E_INVALIDARG;
    }

    texture->current()->texture().replaceRegion(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, Level,
        Slice, pSrcData, SrcRowPitch, SrcSlicePitch
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstSlicePitch, UINT SrcSubresource, const D3D12_BOX *pSrcBox
  ) {
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      DstSlicePitch = 0;
    if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
      return E_INVALIDARG;
    uint32_t Level = 0, Slice = 0, Plane = 0;
    DecomposeSubresource(desc_, SrcSubresource, &Level, &Slice, &Plane);
    if (Plane)
      return E_INVALIDARG;
    D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    D3D12_BOX box = pSrcBox ? *pSrcBox : full_box;

    if (!IsD3D12BoxInBounds(box, full_box))
      return E_INVALIDARG;

    if (box.left == box.right || box.top == box.bottom || box.front == box.back)
      return S_OK;

    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)))
      return E_INVALIDARG;

    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      if ((box.left | box.right | box.top | box.bottom) & (Format.BlockSize - 1))
        return E_INVALIDARG;
    }

    texture->current()->texture().getBytes(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, Level,
        Slice, pDstData, DstRowPitch, DstSlicePitch
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS *pFlags) {
    if (is_reserved)
      return E_INVALIDARG;
    if (pHeapProps)
      *pHeapProps = heap_props_;
    if (pFlags)
      *pFlags = heap_flags_;
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, metal_format.PixelFormat);
    {
      /* debugging: report each distinct SRV whose format or component mapping differs from the resource's */
      static dxmt::mutex seen_mutex;
      static std::set<uint64_t> seen;
      UINT mapping = ViewDesc.Shader4ComponentMapping & 0xfff;
      if (mapping != (D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING & 0xfff) || ViewDesc.Format != desc_.Format) {
        uint64_t key = (uint64_t(desc_.Format) << 40) | (uint64_t(ViewDesc.Format) << 24) | (uint64_t(mapping) << 8) |
                       uint64_t(ViewDesc.ViewDimension);
        std::lock_guard<dxmt::mutex> lock(seen_mutex);
        if (seen.size() < 256 && seen.insert(key).second)
          WARN("SRV view: resource format ", desc_.Format, " view format ", ViewDesc.Format, " dimension ",
               ViewDesc.ViewDimension, " mapping r", mapping & 7, " g", (mapping >> 3) & 7, " b", (mapping >> 6) & 7,
               " a", (mapping >> 9) & 7, " size ", desc_.Width, "x", desc_.Height, " -> metal ", uint32_t(view_descriptor.format));
      }
    }

    if (texture->pixelFormat() == WMTPixelFormatDepth32Float || texture->pixelFormat() == WMTPixelFormatDepth16Unorm) {
      view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, texture->pixelFormat());
    }

    FLOAT ResourceMinLODClamp = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MostDetailedMip;
      if (ViewDesc.Texture1D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MostDetailedMip;
      if (ViewDesc.Texture1DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MostDetailedMip;
      if (ViewDesc.Texture2D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture2D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MostDetailedMip;
      if (ViewDesc.Texture2DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture2DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBE: {
      view_descriptor.type = WMTTextureTypeCube; // FIXME: lowering to cube array
      view_descriptor.firstMiplevel = ViewDesc.TextureCube.MostDetailedMip;
      if (ViewDesc.TextureCube.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCube.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCube.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 6;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCube.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
      view_descriptor.type = WMTTextureTypeCubeArray;
      view_descriptor.firstMiplevel = ViewDesc.TextureCubeArray.MostDetailedMip;
      if (ViewDesc.TextureCubeArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCubeArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCubeArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.TextureCubeArray.First2DArrayFace;
      if (ViewDesc.TextureCubeArray.NumCubes == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.TextureCubeArray.First2DArrayFace;
      else
        view_descriptor.arraySize = ViewDesc.TextureCubeArray.NumCubes * 6;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCubeArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      if (ViewDesc.Texture2DMSArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DMSArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MostDetailedMip;
      if (ViewDesc.Texture3D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture3D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture3D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture3D.ResourceMinLODClamp;
      break;
    }
    default:
      return E_INVALIDARG;
    }

    ResourceMinLODClamp = std::max(0.0f, ResourceMinLODClamp - static_cast<float>(view_descriptor.firstMiplevel));

    return Heap->AddShaderResourceView(Index, texture.ptr(), View, ResourceMinLODClamp);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    HRESULT hr;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = metal_format.PixelFormat;

    switch (ViewDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      if (ViewDesc.Texture3D.FirstWSlice > 0) {
        ERR("3D UAV with WSlice unsupported");
      }
      break;
    }
    default:
      return E_INVALIDARG;
    }

    return Heap->AddUnorderedAccessView(Index, texture.ptr(), View);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_RENDER_TARGET_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture1DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture1DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2D: {
      if (ViewDesc.Texture2D.PlaneSlice)
        return E_INVALIDARG;
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: {
      if (ViewDesc.Texture2DArray.PlaneSlice)
        return E_INVALIDARG;
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DMSArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DMSArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      auto ArraySize = std::max<UINT16>(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      RenderTargetDesc.DepthPlane = ViewDesc.Texture3D.FirstWSlice;
      RenderTargetDesc.RenderTargetArrayLength = ViewDesc.Texture3D.WSize == ~0u ? ArraySize : ViewDesc.Texture3D.WSize;
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    RenderTargetDesc.Texture = texture.ptr();
    RenderTargetDesc.View = View;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_DEPTH_STENCIL_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;
    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = ViewDesc.Flags;

    switch (ViewDesc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture1DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture1DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DMSArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DMSArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    RenderTargetDesc.Texture = texture.ptr();
    RenderTargetDesc.View = View;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) {
    if (sparse_info) {
      sparse_info->fillGetResourceTiling(
          TotalTileCount, PackedMipInfo, StandardTileShape, SubresourceTilingCount, FirstSubresourceTiling,
          SubresourceTilings
      );
      return;
    }
    if (TotalTileCount)
      *TotalTileCount = 0;
    if (PackedMipInfo)
      *PackedMipInfo = {};
    if (StandardTileShape)
      *StandardTileShape = {};
    if (SubresourceTilingCount)
      *SubresourceTilingCount = 0;
  };
};

HRESULT
CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->Initialize(pHeapProps, HeapFlags, pDesc, InitialState, nullptr, 0);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  D3D12_HEAP_DESC heap_desc = pHeap->GetDesc();

  if (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES)
      return E_INVALIDARG;
  } else {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES)
      return E_INVALIDARG;
  }

  HRESULT hr = texture->Initialize(&heap_desc.Properties, heap_desc.Flags, pDesc, InitialState, pHeap, HeapOffset);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

HRESULT
CreateReservedTexture(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
) {
  if (pDesc->Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE &&
      pDesc->Layout != D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
    return E_INVALIDARG;

  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->Initialize(nullptr, D3D12_HEAP_FLAG_NONE, pDesc, InitialState, nullptr, 0, true);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

} // namespace dxmt