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

#include <av2_obu/core/av2_math.h>
#include <av2_obu/core/av2_tables.h>
#include <av2_obu/core/bitstream_reader.h>
#include <av2_obu/core/logging.h>
#include <av2_obu/core/tile_grid.h>

namespace av2_obu {

bool uniform_eligible(uint32_t tile_log2, uint32_t sb_num) {
  const int64_t tile_num = int64_t{1} << tile_log2;
  const int64_t tile_width = (sb_num + tile_num - 1) >> tile_log2;
  const int64_t last_tile_width = sb_num - (tile_num - 1) * tile_width;
  return tile_width >= 1 && last_tile_width >= 1;
}

std::vector<uint32_t> uniform_spacing(uint32_t tile_log2, uint32_t mis, BlockSize sb_size) {
  const uint32_t sb4x4 = Num_4x4_Blocks_Wide[sb_size];
  const uint32_t sb_shift = Mi_Width_Log2[sb_size];
  const uint32_t sbs = (mis + sb4x4 - 1) >> sb_shift;
  const uint32_t full_sbs = mis >> sb_shift;
  const uint32_t tile_sb = full_sbs >> tile_log2;
  const uint32_t extra_sbs = (tile_sb == 0) ? sbs : full_sbs - (tile_sb << tile_log2);
  std::vector<uint32_t> starts;
  uint32_t start_sb = 0;
  for (uint32_t i = 0; i < (1u << tile_log2) && start_sb < sbs; i++) {
    starts.push_back(start_sb);
    start_sb += tile_sb;
    if (i < extra_sbs)
      start_sb += 1;
  }
  return starts;
}

bool parse_tile_params(BitstreamReader& br, uint32_t frame_width, uint32_t frame_height,
                       BlockSize uniform_sb_size, BlockSize sb_size, bool is_bridge,
                       const TileLimits& limits, TileGrid& out) {
  const uint32_t mi_cols = 2 * ((frame_width + 7) >> 3);
  const uint32_t mi_rows = 2 * ((frame_height + 7) >> 3);
  const uint32_t sb4x4 = Num_4x4_Blocks_Wide[sb_size];
  uint32_t sb_shift = Mi_Width_Log2[sb_size];
  const uint32_t sb_cols = (mi_cols + sb4x4 - 1) >> sb_shift;
  const uint32_t sb_rows = (mi_rows + sb4x4 - 1) >> sb_shift;

  uint32_t max_tile_width_sb, max_tile_area_sb;
  if (limits.seq_level_idx != 31) {
    max_tile_width_sb =
      (Tile_Width_Scaling_Factor[limits.seq_tier][limits.seq_level_idx] * MAX_TILE_WIDTH) >>
      (sb_shift + 4);
    max_tile_area_sb =
      (Tile_Area_Scaling_Factor[limits.seq_tier][limits.seq_level_idx] * MAX_TILE_AREA) >>
      (2 * (sb_shift + 2) + 2);
  } else {
    max_tile_width_sb = sb_cols;
    max_tile_area_sb = sb_cols * sb_rows;
  }
  if (max_tile_width_sb == 0 || sb_cols == 0 || sb_rows == 0) {
    LIB_ERROR("tile_params: frame or level limits leave no room for a tile");
    return false;
  }

  const uint32_t min_log2_tile_cols = tile_log2(max_tile_width_sb, sb_cols);
  const uint32_t max_log2_tile_cols = tile_log2(1, Min(sb_cols, MAX_TILE_COLS));
  const uint32_t max_log2_tile_rows = tile_log2(1, Min(sb_rows, MAX_TILE_ROWS));
  const uint32_t min_log2_tiles =
    Max(min_log2_tile_cols, tile_log2(max_tile_area_sb, sb_rows * sb_cols));

  TileGrid g;
  g.sb_rows = sb_rows;
  g.sb_cols = sb_cols;
  g.uniform_spacing = is_bridge ? true : br.read_bit() != 0;

  if (g.uniform_spacing) {
    sb_shift = Mi_Width_Log2[uniform_sb_size];
    uint32_t tile_cols_log2 = min_log2_tile_cols;
    if (!is_bridge) {
      while (tile_cols_log2 < max_log2_tile_cols && br.read_bit() == 1)
        tile_cols_log2++;
    }
    g.sb_col_starts = uniform_spacing(tile_cols_log2, mi_cols, uniform_sb_size);
    g.tile_cols = static_cast<uint32_t>(g.sb_col_starts.size());
    g.tile_cols_log2 = tile_log2(1, g.tile_cols);

    uint32_t tile_rows_log2 =
      (min_log2_tiles > g.tile_cols_log2) ? min_log2_tiles - g.tile_cols_log2 : 0;
    if (!is_bridge) {
      while (tile_rows_log2 < max_log2_tile_rows && br.read_bit() == 1)
        tile_rows_log2++;
    }
    g.sb_row_starts = uniform_spacing(tile_rows_log2, mi_rows, uniform_sb_size);
    g.tile_rows = static_cast<uint32_t>(g.sb_row_starts.size());
  } else {
    uint32_t widest_tile_sb = 1;
    uint32_t start_sb = 0;
    while (start_sb < sb_cols) {
      if (g.sb_col_starts.size() >= MAX_TILE_COLS) {
        LIB_ERROR("tile_params: more than {} tile columns", MAX_TILE_COLS);
        return false;
      }
      g.sb_col_starts.push_back(start_sb);
      const uint32_t size_sb = br.read_ns(Min(sb_cols - start_sb, max_tile_width_sb)) + 1;
      widest_tile_sb = Max(size_sb, widest_tile_sb);
      start_sb += size_sb;
    }
    g.tile_cols = static_cast<uint32_t>(g.sb_col_starts.size());
    g.tile_cols_log2 = tile_log2(1, g.tile_cols);

    max_tile_area_sb =
      (min_log2_tiles > 0) ? (sb_rows * sb_cols) >> (min_log2_tiles + 1) : sb_rows * sb_cols;
    const uint32_t max_tile_height_sb = Max(max_tile_area_sb / widest_tile_sb, 1u);

    start_sb = 0;
    while (start_sb < sb_rows) {
      if (g.sb_row_starts.size() >= MAX_TILE_ROWS) {
        LIB_ERROR("tile_params: more than {} tile rows", MAX_TILE_ROWS);
        return false;
      }
      g.sb_row_starts.push_back(start_sb);
      start_sb += br.read_ns(Min(sb_rows - start_sb, max_tile_height_sb)) + 1;
    }
    g.tile_rows = static_cast<uint32_t>(g.sb_row_starts.size());
  }
  g.tile_rows_log2 = tile_log2(1, g.tile_rows);
  g.sb_shift = sb_shift;

  if (g.tile_cols == 0 || g.tile_rows == 0 || g.tile_cols > MAX_TILE_COLS ||
      g.tile_rows > MAX_TILE_ROWS) {
    LIB_ERROR("tile_params: invalid tile grid {}x{}", g.tile_cols, g.tile_rows);
    return false;
  }
  out = std::move(g);
  return true;
}

TileGrid reuse_tile_params(const TileGrid& seq_grid, uint32_t mi_cols, uint32_t mi_rows,
                           BlockSize seq_sb_size, BlockSize sb_size) {
  TileGrid g = seq_grid;
  if (seq_grid.uniform_spacing) {
    g.sb_shift = Mi_Width_Log2[seq_sb_size];
    g.sb_col_starts = uniform_spacing(seq_grid.tile_cols_log2, mi_cols, seq_sb_size);
    g.sb_row_starts = uniform_spacing(seq_grid.tile_rows_log2, mi_rows, seq_sb_size);
    g.tile_cols = static_cast<uint32_t>(g.sb_col_starts.size());
    g.tile_rows = static_cast<uint32_t>(g.sb_row_starts.size());
  } else {
    g.sb_shift = Mi_Width_Log2[sb_size];
  }
  g.tile_cols_log2 = tile_log2(1, g.tile_cols);
  g.tile_rows_log2 = tile_log2(1, g.tile_rows);
  return g;
}

bool parse_tile_info(BitstreamReader& br, const SeqTileInfo& seq, const TileInfoContext& ctx,
                     TileInfo& out) {
  const uint32_t sb4x4 = Num_4x4_Blocks_Wide[ctx.sb_size];
  const uint32_t sb_shift = Mi_Width_Log2[ctx.sb_size];
  const uint32_t sb_cols = (ctx.mi_cols + sb4x4 - 1) >> sb_shift;
  const uint32_t sb_rows = (ctx.mi_rows + sb4x4 - 1) >> sb_shift;

  const bool have_tile_params = !ctx.is_bridge && seq.seq_tile_info_present_flag;
  bool reuse = false;
  if (have_tile_params) {
    const TileGrid& sg = seq.grid;
    const bool eligible = sg.uniform_spacing ? (uniform_eligible(sg.tile_rows_log2, sb_rows) &&
                                                uniform_eligible(sg.tile_cols_log2, sb_cols))
                                             : (sg.sb_cols == sb_cols && sg.sb_rows == sb_rows);
    if (eligible)
      reuse = seq.allow_tile_info_change ? br.read_bit() != 0 : true;
  }

  TileInfo ti;
  if (reuse) {
    ti.grid = reuse_tile_params(seq.grid, ctx.mi_cols, ctx.mi_rows, ctx.seq_sb_size, ctx.sb_size);
  } else if (!parse_tile_params(br, ctx.frame_width, ctx.frame_height, ctx.seq_sb_size, ctx.sb_size,
                                ctx.is_bridge, ctx.limits, ti.grid)) {
    return false;
  }

  for (uint32_t c : ti.grid.sb_col_starts)
    ti.mi_col_starts.push_back(c << ti.grid.sb_shift);
  for (uint32_t r : ti.grid.sb_row_starts)
    ti.mi_row_starts.push_back(r << ti.grid.sb_shift);
  ti.mi_col_starts.push_back(ctx.mi_cols);
  ti.mi_row_starts.push_back(ctx.mi_rows);

  if ((ti.grid.tile_cols > 1 || ti.grid.tile_rows > 1) && !ctx.is_bridge &&
      ctx.tip_frame_mode != TIP_FRAME_AS_OUTPUT) {
    if (!ctx.enable_avg_cdf || !ctx.avg_cdf_type) {
      ti.context_update_tile_id =
        static_cast<uint32_t>(br.read_bits(ti.grid.tile_rows_log2 + ti.grid.tile_cols_log2));
    }
    ti.tile_size_bytes = static_cast<uint32_t>(br.read_bits(2)) + 1;
  }
  out = std::move(ti);
  return true;
}

}  // namespace av2_obu
