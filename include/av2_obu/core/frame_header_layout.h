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

#include <cstddef>
#include <cstdint>
#include <string>

#include <av2_obu/core/av2_types.h>
#include <av2_obu/core/frame_header_info.h>
#include <av2_obu/core/ref_state.h>
#include <av2_obu/core/tile_grid.h>

namespace av2_obu {

class BitstreamReader;
struct AV2SequenceHeader;

// Where a frame header ends and the tile layout it declares. Only the fields needed to locate the
// tile data are kept, not the full decoder state.
struct FrameHeaderLayout {
  FrameHeaderInfo info;
  uint32_t mi_cols = 0;
  uint32_t mi_rows = 0;
  BlockSize sb_size = BLOCK_64X64;  // per-frame SbSize
  TileInfo tile_info;
  int32_t order_hint = 0;  // OrderHint, the lifted display order hint
  uint32_t base_q_idx = 0;
  bool has_tile_data = true;  // false for a BRU-inactive or TIP output frame
  RefSlotState slot;          // what the reference frame update process stores for this frame
  bool coded_lossless = false;
  size_t end_bit = 0;  // reader position after the last frame_header_info() field
};

// Layer ids of the OBU carrying the frame header.
struct FrameHeaderContext {
  uint32_t mlayer_id = 0;
  uint32_t tlayer_id = 0;
};

// Parses frame_header_info() of a KEY, INTRA_ONLY or INTER frame through film_grain_config().
// `refs` is the decoder reference state before this frame; after a successful parse the caller
// applies `refs.refresh(out.info.refresh_frame_flags, out.slot)`. Not supported, with `error`
// set: show-existing-frame, bridge, TIP and switch frames, multi-frame header ids above 0, and
// the AllowedFrames restriction of open-loop key streams.
bool parse_frame_header_layout(BitstreamReader& br, OBUType obu_type, const FrameHeaderContext& ids,
                               const AV2SequenceHeader& sh, const DecoderRefState& refs,
                               FrameHeaderLayout& out, std::string* error = nullptr);

// Parses frame_header_info() of a KEY or INTRA_ONLY frame through film_grain_config(). `br` must
// be at the start of the frame header. Returns false, with `error` set, for a malformed header or
// a feature this parser does not cover (multi-frame headers with an id above 0).
bool parse_intra_frame_header_layout(BitstreamReader& br, OBUType obu_type,
                                     const AV2SequenceHeader& sh, FrameHeaderLayout& out,
                                     std::string* error = nullptr);

}  // namespace av2_obu
