/*
 * Copyright (c) 2025, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License and the Alliance for
 * Open Media Patent License 1.0. If the BSD 3-Clause Clear License was not distributed with this
 * source code in the LICENSE file, you can obtain it at
 * aomedia.org/license/software-license/bsd-3-c-c/. If the Alliance for Open Media Patent
 * License 1.0 was not distributed with this source code in the PATENTS file, you can obtain it at
 * aomedia.org/license/patent-license/.
 */

#pragma once

#include <cstdint>
#include <vector>

#include <av2_obu/core/av2_types.h>

namespace av2_obu {

class BitstreamReader;

// Result of tile_params() / reuse_tile_params(): the tile grid in superblock units.
struct TileGrid {
  std::vector<uint32_t> sb_row_starts;
  std::vector<uint32_t> sb_col_starts;
  uint32_t sb_rows = 0;
  uint32_t sb_cols = 0;
  uint32_t tile_rows = 1;
  uint32_t tile_cols = 1;
  uint32_t tile_rows_log2 = 0;
  uint32_t tile_cols_log2 = 0;
  bool uniform_spacing = true;
  uint32_t sb_shift = 0;  // Mi_Width_Log2 of the superblock size the starts are expressed in
};

// Level limits used by tile_params(); seq_level_idx 31 means unconstrained.
struct TileLimits {
  uint32_t seq_level_idx = 31;
  uint32_t seq_tier = 0;
};

// uniform_spacing( tileLog2, mis, sbSize ): the superblock start of each tile.
std::vector<uint32_t> uniform_spacing(uint32_t tile_log2, uint32_t mis, BlockSize sb_size);

// uniform_eligible( tileLog2, sbNum )
bool uniform_eligible(uint32_t tile_log2, uint32_t sb_num);

// tile_params( frameWidth, frameHeight, uniformSbSize, sbSize, isBridge ). Returns false for a
// grid the spec does not allow.
bool parse_tile_params(BitstreamReader& br, uint32_t frame_width, uint32_t frame_height,
                       BlockSize uniform_sb_size, BlockSize sb_size, bool is_bridge,
                       const TileLimits& limits, TileGrid& out);

// reuse_tile_params(): the sequence-level grid re-derived for this frame size and superblock size.
TileGrid reuse_tile_params(const TileGrid& seq_grid, uint32_t mi_cols, uint32_t mi_rows,
                           BlockSize seq_sb_size, BlockSize sb_size);

// What tile_info() needs from the sequence header (sequence_tile_config()).
struct SeqTileInfo {
  bool seq_tile_info_present_flag = false;
  bool allow_tile_info_change = false;
  TileGrid grid;  // valid iff seq_tile_info_present_flag
};

// Frame-level inputs of tile_info().
struct TileInfoContext {
  uint32_t mi_cols = 0;
  uint32_t mi_rows = 0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  BlockSize sb_size = BLOCK_64X64;      // per-frame SbSize
  BlockSize seq_sb_size = BLOCK_64X64;  // get_seq_sb_size()
  bool is_bridge = false;
  uint32_t tip_frame_mode = TIP_FRAME_DISABLED;
  bool enable_avg_cdf = false;
  bool avg_cdf_type = false;
  TileLimits limits;
};

// Result of tile_info().
struct TileInfo {
  TileGrid grid;
  std::vector<uint32_t> mi_col_starts;  // MiColStarts, tile_cols + 1 entries
  std::vector<uint32_t> mi_row_starts;  // MiRowStarts, tile_rows + 1 entries
  uint32_t context_update_tile_id = 0;
  uint32_t tile_size_bytes = 4;  // TileSizeBytes; only coded when there is more than one tile

  uint32_t num_tiles() const { return grid.tile_cols * grid.tile_rows; }
};

// tile_info() syntax. Returns false for an invalid grid.
bool parse_tile_info(BitstreamReader& br, const SeqTileInfo& seq, const TileInfoContext& ctx,
                     TileInfo& out);

}  // namespace av2_obu
