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
#include <vector>

#include <av2_obu/core/av2_sequence_header.h>
#include <av2_obu/core/frame_header_layout.h>
#include <av2_obu/core/ref_state.h>

namespace av2_obu {

// Bytes of one tile (the decode_tile() data, without its tile_size_minus_1 field), relative to
// the first byte of the OBU payload.
struct TileRange {
  size_t off = 0;
  size_t len = 0;
};

// What one tile group OBU contains.
struct TileGroupLayout {
  bool is_first_tile_group = false;
  bool has_tile_data = true;  // false for a BRU-inactive frame
  uint32_t tg_start = 0;
  uint32_t tg_end = 0;
  std::vector<TileRange> tiles;  // tg_start..tg_end
  bool frame_complete = false;   // the last tile of the frame is in this OBU
};

// Follows the tile group OBUs of a stream in decoding order. It keeps the frame header layout of
// the current frame, so tile groups after the first can be read, and the reference state the
// next frame header needs.
class TileGroupParser {
public:
  explicit TileGroupParser(const AV2SequenceHeader& sh) : sh_(sh) {}

  void set_sequence_header(const AV2SequenceHeader& sh) { sh_ = sh; }

  // Parses one tile_group_obu() payload (the bytes after the OBU header). Returns false, with
  // `error` set, for a malformed OBU or an unsupported frame; the parser state is then undefined
  // and the stream cannot be followed further.
  bool parse(const std::vector<uint8_t>& payload, OBUType obu_type, const FrameHeaderContext& ids,
             TileGroupLayout& out, std::string* error = nullptr);

  // Parses one TIP frame OBU (a bare frame_header(1)) and applies its reference update. TIP
  // frames carry no tile data.
  bool parse_tip(const std::vector<uint8_t>& payload, OBUType obu_type,
                 const FrameHeaderContext& ids, std::string* error = nullptr);

  const DecoderRefState& refs() const { return refs_; }
  const FrameHeaderLayout& frame() const { return frame_; }

private:
  AV2SequenceHeader sh_;
  DecoderRefState refs_;
  FrameHeaderLayout frame_;
  size_t frame_header_bits_ = 0;  // NumFrameHeaderBits
  bool in_frame_ = false;
};

}  // namespace av2_obu
