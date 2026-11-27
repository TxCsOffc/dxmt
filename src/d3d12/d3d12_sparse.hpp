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

#pragma once

#include "d3d12.h"
#include "util_math.hpp"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace dxmt {

constexpr uint64_t kD3D12TileSize = 65536;
constexpr UINT kInvalidTileIndex = std::numeric_limits<UINT>::max();

struct SparseTileDesc {
  uint64_t buffer_tile_index = 0;
  uint32_t mtl_level = 0;
  uint32_t d3d_mip = 0;
  uint32_t array_slice = 0;
  uint32_t tile_x = 0;
  uint32_t tile_y = 0;
  uint32_t tile_z = 0;
  uint32_t pixel_x = 0;
  uint32_t pixel_y = 0;
  uint32_t pixel_z = 0;
  uint32_t pixel_w = 0;
  uint32_t pixel_h = 0;
  uint32_t pixel_d = 0;
  bool is_mtl_tail = false;
};

struct SparseTilingInfo {
  bool is_buffer = false;
  UINT total_tile_count = 0;
  UINT mip_levels = 1;
  UINT array_length = 1;
  UINT packed_tiles_per_slice = 0;
  D3D12_PACKED_MIP_INFO packed_mips{};
  D3D12_TILE_SHAPE tile_shape{};
  std::vector<D3D12_SUBRESOURCE_TILING> tilings;
  std::vector<SparseTileDesc> tiles;

  UINT
  getTileIndexFromCoordinate(const D3D12_TILED_RESOURCE_COORDINATE &coord) const {
    if (coord.Subresource >= tilings.size())
      return kInvalidTileIndex;

    const auto &t = tilings[coord.Subresource];
    if (t.StartTileIndexInOverallResource == D3D12_PACKED_TILE) {
      if (packed_mips.NumTilesForPackedMips == 0)
        return kInvalidTileIndex;
      UINT slice = mip_levels ? (coord.Subresource / mip_levels) : 0;
      UINT idx = packed_mips.StartTileIndexInOverallResource + coord.X;
      if (slice > 0 && packed_tiles_per_slice > 0 && coord.X < packed_tiles_per_slice) {
        idx = packed_mips.StartTileIndexInOverallResource + slice * packed_tiles_per_slice + coord.X;
      }
      return idx < total_tile_count ? idx : kInvalidTileIndex;
    }

    UINT idx = t.StartTileIndexInOverallResource + coord.X +
               t.WidthInTiles * (coord.Y + t.HeightInTiles * coord.Z);
    return idx < total_tile_count ? idx : kInvalidTileIndex;
  }

  UINT
  getTileIndexFromRegion(
      const D3D12_TILED_RESOURCE_COORDINATE &coord, const D3D12_TILE_REGION_SIZE &size, UINT tile_index_in_region
  ) const {
    if (coord.Subresource >= tilings.size())
      return kInvalidTileIndex;

    if (!size.UseBox) {
      UINT base = getTileIndexFromCoordinate(coord);
      if (base == kInvalidTileIndex)
        return kInvalidTileIndex;
      UINT idx = base + tile_index_in_region;
      return idx < total_tile_count ? idx : kInvalidTileIndex;
    }

    if (size.Width == 0 || size.Height == 0)
      return kInvalidTileIndex;

    D3D12_TILED_RESOURCE_COORDINATE box_coord = coord;
    box_coord.X += (tile_index_in_region % size.Width);
    box_coord.Y += (tile_index_in_region / size.Width) % size.Height;
    box_coord.Z += (tile_index_in_region / (size.Width * size.Height));
    return getTileIndexFromCoordinate(box_coord);
  }

  void
  fillGetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) const {
    if (TotalTileCount)
      *TotalTileCount = total_tile_count;
    if (PackedMipInfo)
      *PackedMipInfo = packed_mips;
    if (StandardTileShape)
      *StandardTileShape = tile_shape;
    if (SubresourceTilingCount) {
      UINT avail = static_cast<UINT>(tilings.size());
      UINT count = avail - std::min(FirstSubresourceTiling, avail);
      count = std::min(count, *SubresourceTilingCount);
      if (SubresourceTilings) {
        for (UINT i = 0; i < count; i++)
          SubresourceTilings[i] = tilings[FirstSubresourceTiling + i];
      }
      *SubresourceTilingCount = count;
    }
  }
};

} // namespace dxmt
