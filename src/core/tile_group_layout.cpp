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

#include <exception>

#include <av2_obu/core/bitstream_reader.h>
#include <av2_obu/core/tile_group_layout.h>

namespace av2_obu {

bool TileGroupParser::parse(const std::vector<uint8_t>& payload, OBUType obu_type,
                            const FrameHeaderContext& ids, TileGroupLayout& out,
                            std::string* error) {
  auto fail = [&](const char* msg) {
    if (error)
      *error = msg;
    return false;
  };
  try {
    out = TileGroupLayout{};
    BitstreamReader br(payload);
    out.is_first_tile_group = br.read_bit() != 0;
    const bool header_present = out.is_first_tile_group || br.read_bit() != 0;

    if (out.is_first_tile_group) {
      const size_t start = br.bits_read();
      if (!parse_frame_header_layout(br, obu_type, ids, sh_, refs_, frame_, error))
        return false;
      frame_header_bits_ = frame_.end_bit - start;
      in_frame_ = true;
    } else {
      if (!in_frame_)
        return fail("tile group without a preceding first tile group");
      if (header_present)
        br.skip_bits(frame_header_bits_);  // frame_header_copy()
    }

    if (!frame_.has_tile_data) {
      out.has_tile_data = false;
      out.frame_complete = true;
      refs_.refresh(frame_.info.refresh_frame_flags, frame_.slot);
      in_frame_ = false;
      return true;
    }

    const TileInfo& ti = frame_.tile_info;
    const uint32_t num_tiles = ti.num_tiles();
    bool start_end_present = false;
    if (num_tiles > 1)
      start_end_present = br.read_bit() != 0;
    if (num_tiles == 1 || !start_end_present) {
      out.tg_start = 0;
      out.tg_end = num_tiles - 1;
    } else {
      const uint32_t tile_bits = ti.grid.tile_cols_log2 + ti.grid.tile_rows_log2;
      out.tg_start = static_cast<uint32_t>(br.read_bits(tile_bits));
      out.tg_end = static_cast<uint32_t>(br.read_bits(tile_bits));
    }
    if (out.tg_start > out.tg_end || out.tg_end >= num_tiles)
      return fail("tile group covers tiles outside the frame");

    if (frame_.info.use_bru && num_tiles > 1) {
      for (uint32_t t = out.tg_start; t <= out.tg_end; ++t)
        br.read_bit();  // bru_tile_active
    }
    while (br.bits_read() & 7)  // byte_alignment()
      br.read_bit();

    size_t pos = br.bits_read() / 8;
    for (uint32_t t = out.tg_start; t <= out.tg_end; ++t) {
      size_t size;
      if (t == out.tg_end) {
        size = payload.size() - pos;
      } else {
        const uint32_t n = ti.tile_size_bytes;
        if (payload.size() - pos < n)
          return fail("tile size field runs past the OBU");
        uint64_t minus_1 = 0;
        for (uint32_t i = 0; i < n; ++i)
          minus_1 |= static_cast<uint64_t>(payload[pos + i]) << (8 * i);
        pos += n;
        size = static_cast<size_t>(minus_1) + 1;
        if (size > payload.size() - pos)
          return fail("tile data runs past the OBU");
      }
      out.tiles.push_back({pos, size});
      pos += size;
    }

    out.frame_complete = out.tg_end == num_tiles - 1;
    if (out.frame_complete) {
      refs_.refresh(frame_.info.refresh_frame_flags, frame_.slot);
      in_frame_ = false;
    }
    return true;
  } catch (const std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }
}

bool TileGroupParser::parse_tip(const std::vector<uint8_t>& payload, OBUType obu_type,
                                const FrameHeaderContext& ids, std::string* error) {
  try {
    BitstreamReader br(payload);
    FrameHeaderLayout layout;
    if (!parse_frame_header_layout(br, obu_type, ids, sh_, refs_, layout, error))
      return false;
    refs_.refresh(layout.info.refresh_frame_flags, layout.slot);
    in_frame_ = false;
    return true;
  } catch (const std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }
}

}  // namespace av2_obu
