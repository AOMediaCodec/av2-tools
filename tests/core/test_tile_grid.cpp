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

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include <av2_obu/core/av2_math.h>
#include <av2_obu/core/av2_sequence_header.h>
#include <av2_obu/core/bitstream_reader.h>
#include <av2_obu/core/bitstream_writer.h>
#include <av2_obu/core/tile_grid.h>

namespace av2_obu {
namespace {

using Starts = std::vector<uint32_t>;

// ns(n) encoder, the inverse of BitstreamReader::read_ns().
void write_ns(BitstreamWriter& w, uint32_t n, uint32_t value) {
  uint32_t width = 1;
  while ((2u << (width - 1)) <= n)
    ++width;  // FloorLog2(n) + 1
  const uint32_t m = (1u << width) - n;
  if (value < m) {
    if (width > 1)
      w.write_bits(value, width - 1);
    return;
  }
  const uint32_t t = value + m;
  w.write_bits(t >> 1, width - 1);
  w.write_bit(t & 1);
}

// Reads from the bits written to `w`, and reports how many bits the parser consumed.
struct Bits {
  explicit Bits(BitstreamWriter& w)
    : total(w.bit_count()), data((w.byte_align(), w.bytes())), reader(data) {}
  size_t total;
  std::vector<uint8_t> data;
  BitstreamReader reader;
  size_t consumed() const { return reader.bits_read(); }
};

// 1920x1080 with 128x128 superblocks: 15 x 9 superblocks, 480 x 270 mode info units.
constexpr uint32_t kWidth = 1920;
constexpr uint32_t kHeight = 1080;
constexpr uint32_t kMiCols = 480;
constexpr uint32_t kMiRows = 270;

TileInfoContext hd_context() {
  TileInfoContext ctx;
  ctx.mi_cols = kMiCols;
  ctx.mi_rows = kMiRows;
  ctx.frame_width = kWidth;
  ctx.frame_height = kHeight;
  ctx.sb_size = BLOCK_128X128;
  ctx.seq_sb_size = BLOCK_128X128;
  return ctx;
}

}  // namespace

TEST(TileGrid, UniformSpacingDistributesTheExtraSuperblocksToTheFirstTiles) {
  EXPECT_EQ(uniform_spacing(0, kMiCols, BLOCK_128X128), (Starts{0}));
  EXPECT_EQ(uniform_spacing(1, kMiCols, BLOCK_128X128), (Starts{0, 8}));
  EXPECT_EQ(uniform_spacing(2, kMiCols, BLOCK_128X128), (Starts{0, 4, 8, 12}));
  EXPECT_EQ(uniform_spacing(1, kMiRows, BLOCK_128X128), (Starts{0, 4}));
}

TEST(TileGrid, UniformSpacingStopsWhenSuperblocksRunOut) {
  // 64 mode info units hold 2 superblocks of 128x128, so 4 requested tiles collapse to 2.
  EXPECT_EQ(uniform_spacing(2, 64, BLOCK_128X128), (Starts{0, 1}));
}

TEST(TileGrid, UniformEligibleNeedsEveryTileToHoldASuperblock) {
  EXPECT_TRUE(uniform_eligible(0, 1));
  EXPECT_TRUE(uniform_eligible(2, 4));
  EXPECT_FALSE(uniform_eligible(2, 3));
  EXPECT_FALSE(uniform_eligible(1, 1));
}

TEST(TileGrid, TileParamsUniform) {
  BitstreamWriter w;
  w.write_bit(1);  // uniform_tile_spacing_flag
  for (uint32_t b : {1u, 1u, 0u})
    w.write_bit(b);  // increment_tile_cols_log2: 0 -> 2
  for (uint32_t b : {1u, 0u})
    w.write_bit(b);  // increment_tile_rows_log2: 0 -> 1
  Bits bits(w);

  TileGrid g;
  ASSERT_TRUE(parse_tile_params(bits.reader, kWidth, kHeight, BLOCK_128X128, BLOCK_128X128, false,
                                TileLimits{}, g));
  EXPECT_EQ(bits.consumed(), 6u);
  EXPECT_TRUE(g.uniform_spacing);
  EXPECT_EQ(g.sb_cols, 15u);
  EXPECT_EQ(g.sb_rows, 9u);
  EXPECT_EQ(g.tile_cols, 4u);
  EXPECT_EQ(g.tile_rows, 2u);
  EXPECT_EQ(g.tile_cols_log2, 2u);
  EXPECT_EQ(g.tile_rows_log2, 1u);
  EXPECT_EQ(g.sb_col_starts, (Starts{0, 4, 8, 12}));
  EXPECT_EQ(g.sb_row_starts, (Starts{0, 4}));
  EXPECT_EQ(g.sb_shift, 5u);
}

TEST(TileGrid, TileParamsSingleTile) {
  BitstreamWriter w;
  w.write_bit(1);  // uniform_tile_spacing_flag
  w.write_bit(0);  // no more tile columns
  w.write_bit(0);  // no more tile rows
  Bits bits(w);

  TileGrid g;
  ASSERT_TRUE(parse_tile_params(bits.reader, kWidth, kHeight, BLOCK_128X128, BLOCK_128X128, false,
                                TileLimits{}, g));
  EXPECT_EQ(bits.consumed(), 3u);
  EXPECT_EQ(g.tile_cols, 1u);
  EXPECT_EQ(g.tile_rows, 1u);
}

TEST(TileGrid, TileParamsNonUniform) {
  BitstreamWriter w;
  w.write_bit(0);      // uniform_tile_spacing_flag
  write_ns(w, 15, 5);  // column 0: 6 superblocks
  write_ns(w, 9, 4);   // column 1: 5 superblocks
  write_ns(w, 4, 3);   // column 2: the remaining 4
  write_ns(w, 9, 3);   // row 0: 4 superblocks
  write_ns(w, 5, 4);   // row 1: the remaining 5
  Bits bits(w);

  TileGrid g;
  ASSERT_TRUE(parse_tile_params(bits.reader, kWidth, kHeight, BLOCK_128X128, BLOCK_128X128, false,
                                TileLimits{}, g));
  EXPECT_EQ(bits.consumed(), bits.total);
  EXPECT_FALSE(g.uniform_spacing);
  EXPECT_EQ(g.sb_col_starts, (Starts{0, 6, 11}));
  EXPECT_EQ(g.sb_row_starts, (Starts{0, 4}));
  EXPECT_EQ(g.tile_cols, 3u);
  EXPECT_EQ(g.tile_rows, 2u);
  EXPECT_EQ(g.tile_cols_log2, 2u);
  EXPECT_EQ(g.tile_rows_log2, 1u);
}

TEST(TileGrid, TileParamsLevelLimitForcesMoreTileColumns) {
  // 8192x1024 with 64x64 superblocks is 128 superblocks wide; level 0 allows 64 per tile.
  BitstreamWriter w;
  w.write_bit(1);  // uniform_tile_spacing_flag
  w.write_bit(0);  // no extra column increment: log2 stays at the minimum of 1
  w.write_bit(0);  // no tile rows
  Bits bits(w);

  TileLimits limits;
  limits.seq_level_idx = 0;
  limits.seq_tier = 0;
  TileGrid g;
  ASSERT_TRUE(
    parse_tile_params(bits.reader, 8192, 1024, BLOCK_64X64, BLOCK_64X64, false, limits, g));
  EXPECT_EQ(bits.consumed(), 3u);
  EXPECT_EQ(g.sb_cols, 128u);
  EXPECT_EQ(g.tile_cols, 2u);
  EXPECT_EQ(g.tile_rows, 1u);
  EXPECT_EQ(g.sb_col_starts, (Starts{0, 64}));
}

TEST(TileGrid, TileParamsBridgeReadsNothing) {
  BitstreamWriter w;
  Bits bits(w);
  TileGrid g;
  ASSERT_TRUE(parse_tile_params(bits.reader, kWidth, kHeight, BLOCK_128X128, BLOCK_128X128, true,
                                TileLimits{}, g));
  EXPECT_EQ(bits.consumed(), 0u);
  EXPECT_EQ(g.tile_cols, 1u);
  EXPECT_EQ(g.tile_rows, 1u);
}

TEST(TileGrid, ReuseTileParamsUniformRederivesFromTheFrameSize) {
  TileGrid seq;
  seq.uniform_spacing = true;
  seq.tile_cols_log2 = 1;
  seq.tile_rows_log2 = 1;
  seq.tile_cols = 2;
  seq.tile_rows = 2;
  const TileGrid g = reuse_tile_params(seq, kMiCols, kMiRows, BLOCK_128X128, BLOCK_64X64);
  EXPECT_EQ(g.sb_col_starts, (Starts{0, 8}));
  EXPECT_EQ(g.sb_row_starts, (Starts{0, 4}));
  EXPECT_EQ(g.sb_shift, 5u);  // the sequence superblock size, not the frame's
}

TEST(TileGrid, ReuseTileParamsNonUniformKeepsTheSequenceStarts) {
  TileGrid seq;
  seq.uniform_spacing = false;
  seq.sb_col_starts = {0, 6, 11};
  seq.sb_row_starts = {0, 4};
  seq.tile_cols = 3;
  seq.tile_rows = 2;
  const TileGrid g = reuse_tile_params(seq, kMiCols, kMiRows, BLOCK_128X128, BLOCK_64X64);
  EXPECT_EQ(g.sb_col_starts, (Starts{0, 6, 11}));
  EXPECT_EQ(g.sb_row_starts, (Starts{0, 4}));
  EXPECT_EQ(g.tile_cols_log2, 2u);
  EXPECT_EQ(g.sb_shift, 4u);  // the frame's superblock size
}

TEST(TileInfo, MultipleTilesReadContextTileIdAndSizeBytes) {
  BitstreamWriter w;
  w.write_bit(1);  // uniform_tile_spacing_flag
  for (uint32_t b : {1u, 1u, 0u})
    w.write_bit(b);  // 4 tile columns
  for (uint32_t b : {1u, 0u})
    w.write_bit(b);    // 2 tile rows
  w.write_bits(5, 3);  // context_update_tile_id (rows+cols log2 = 3)
  w.write_bits(1, 2);  // tile_size_bytes_minus_1
  Bits bits(w);

  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, SeqTileInfo{}, hd_context(), ti));
  EXPECT_EQ(bits.consumed(), 11u);
  EXPECT_EQ(ti.num_tiles(), 8u);
  EXPECT_EQ(ti.context_update_tile_id, 5u);
  EXPECT_EQ(ti.tile_size_bytes, 2u);
  EXPECT_EQ(ti.mi_col_starts, (Starts{0, 128, 256, 384, 480}));
  EXPECT_EQ(ti.mi_row_starts, (Starts{0, 128, 270}));
}

TEST(TileInfo, SingleTileReadsNoTileSizeBytes) {
  BitstreamWriter w;
  w.write_bit(1);
  w.write_bit(0);
  w.write_bit(0);
  Bits bits(w);

  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, SeqTileInfo{}, hd_context(), ti));
  EXPECT_EQ(bits.consumed(), 3u);
  EXPECT_EQ(ti.num_tiles(), 1u);
  EXPECT_EQ(ti.tile_size_bytes, 4u);
  EXPECT_EQ(ti.context_update_tile_id, 0u);
  EXPECT_EQ(ti.mi_col_starts, (Starts{0, 480}));
  EXPECT_EQ(ti.mi_row_starts, (Starts{0, 270}));
}

TEST(TileInfo, AverageCdfWithTypeSkipsTheContextTileId) {
  BitstreamWriter w;
  w.write_bit(1);
  for (uint32_t b : {1u, 1u, 0u})
    w.write_bit(b);
  for (uint32_t b : {1u, 0u})
    w.write_bit(b);
  w.write_bits(3, 2);  // tile_size_bytes_minus_1 only
  Bits bits(w);

  TileInfoContext ctx = hd_context();
  ctx.enable_avg_cdf = true;
  ctx.avg_cdf_type = true;
  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, SeqTileInfo{}, ctx, ti));
  EXPECT_EQ(bits.consumed(), 8u);
  EXPECT_EQ(ti.context_update_tile_id, 0u);
  EXPECT_EQ(ti.tile_size_bytes, 4u);
}

TEST(TileInfo, TipFrameAsOutputReadsNoTileFields) {
  BitstreamWriter w;
  w.write_bit(1);
  for (uint32_t b : {1u, 1u, 0u})
    w.write_bit(b);
  for (uint32_t b : {1u, 0u})
    w.write_bit(b);
  Bits bits(w);

  TileInfoContext ctx = hd_context();
  ctx.tip_frame_mode = TIP_FRAME_AS_OUTPUT;
  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, SeqTileInfo{}, ctx, ti));
  EXPECT_EQ(bits.consumed(), 6u);
  EXPECT_EQ(ti.num_tiles(), 8u);
  EXPECT_EQ(ti.tile_size_bytes, 4u);
}

TEST(TileInfo, BridgeFramesHaveASingleTileAndNoBits) {
  BitstreamWriter w;
  Bits bits(w);
  TileInfoContext ctx = hd_context();
  ctx.is_bridge = true;
  SeqTileInfo seq;
  seq.seq_tile_info_present_flag = true;  // ignored for bridge frames
  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, seq, ctx, ti));
  EXPECT_EQ(bits.consumed(), 0u);
  EXPECT_EQ(ti.num_tiles(), 1u);
}

namespace {

SeqTileInfo uniform_2x2_sequence(bool allow_change) {
  SeqTileInfo seq;
  seq.seq_tile_info_present_flag = true;
  seq.allow_tile_info_change = allow_change;
  seq.grid.uniform_spacing = true;
  seq.grid.tile_cols_log2 = 1;
  seq.grid.tile_rows_log2 = 1;
  seq.grid.tile_cols = 2;
  seq.grid.tile_rows = 2;
  seq.grid.sb_cols = 15;
  seq.grid.sb_rows = 9;
  return seq;
}

}  // namespace

TEST(TileInfo, ReusesTheSequenceGridWhenAllowedAndSignalled) {
  BitstreamWriter w;
  w.write_bit(1);      // reuse_tile_info
  w.write_bits(2, 2);  // context_update_tile_id (1 + 1 bits)
  w.write_bits(3, 2);  // tile_size_bytes_minus_1
  Bits bits(w);

  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, uniform_2x2_sequence(true), hd_context(), ti));
  EXPECT_EQ(bits.consumed(), 5u);
  EXPECT_EQ(ti.num_tiles(), 4u);
  EXPECT_EQ(ti.context_update_tile_id, 2u);
  EXPECT_EQ(ti.tile_size_bytes, 4u);
  EXPECT_EQ(ti.grid.sb_col_starts, (Starts{0, 8}));
  EXPECT_EQ(ti.mi_col_starts, (Starts{0, 256, 480}));
}

TEST(TileInfo, ReuseIsImpliedWhenTheSequenceDisallowsChanges) {
  BitstreamWriter w;
  w.write_bits(0, 2);  // context_update_tile_id
  w.write_bits(0, 2);  // tile_size_bytes_minus_1
  Bits bits(w);

  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, uniform_2x2_sequence(false), hd_context(), ti));
  EXPECT_EQ(bits.consumed(), 4u);
  EXPECT_EQ(ti.num_tiles(), 4u);
  EXPECT_EQ(ti.tile_size_bytes, 1u);
}

TEST(TileInfo, ExplicitTileParamsFollowAClearReuseFlag) {
  BitstreamWriter w;
  w.write_bit(0);  // reuse_tile_info = 0
  w.write_bit(1);  // uniform_tile_spacing_flag
  w.write_bit(0);  // single column
  w.write_bit(0);  // single row
  Bits bits(w);

  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, uniform_2x2_sequence(true), hd_context(), ti));
  EXPECT_EQ(bits.consumed(), 4u);
  EXPECT_EQ(ti.num_tiles(), 1u);
}

TEST(TileInfo, SequenceGridIsNotReusedWhenTheFrameCannotHoldIt) {
  // A 4 x 4 uniform grid does not fit a frame that is only 3 superblocks tall: no reuse bit.
  SeqTileInfo seq = uniform_2x2_sequence(true);
  seq.grid.tile_rows_log2 = 2;
  seq.grid.tile_rows = 4;
  TileInfoContext ctx = hd_context();
  ctx.frame_height = 320;
  ctx.mi_rows = 80;  // 3 superblocks of 128x128

  BitstreamWriter w;
  w.write_bit(1);  // uniform_tile_spacing_flag (read directly, not a reuse flag)
  w.write_bit(0);
  w.write_bit(0);
  Bits bits(w);
  TileInfo ti;
  ASSERT_TRUE(parse_tile_info(bits.reader, seq, ctx, ti));
  EXPECT_EQ(bits.consumed(), 3u);
  EXPECT_EQ(ti.num_tiles(), 1u);
}

TEST(SequenceTileConfig, KeepsTheParsedGridForFrameLevelTileInfo) {
  BitstreamWriter w;
  w.write_bit(1);  // seq_tile_info_present_flag
  w.write_bit(1);  // allow_tile_info_change
  w.write_bit(1);  // uniform_tile_spacing_flag
  for (uint32_t b : {1u, 1u, 0u})
    w.write_bit(b);  // 4 tile columns
  for (uint32_t b : {1u, 0u})
    w.write_bit(b);  // 2 tile rows
  Bits bits(w);

  SequenceTileConfig config;
  ASSERT_TRUE(config.parse(bits.reader, kWidth, kHeight, /*use_256x256_superblock=*/false,
                           /*use_128x128_superblock=*/true, /*seq_level_idx=*/31, /*seq_tier=*/0));
  EXPECT_EQ(bits.consumed(), 8u);
  EXPECT_EQ(config.seq_tile_info_present_flag, 1u);
  EXPECT_EQ(config.allow_tile_info_change, 1u);
  EXPECT_EQ(config.grid.tile_cols, 4u);
  EXPECT_EQ(config.grid.tile_rows, 2u);
  EXPECT_EQ(config.grid.sb_col_starts, (Starts{0, 4, 8, 12}));
  EXPECT_TRUE(config.grid.uniform_spacing);
}

TEST(SequenceTileConfig, AbsentTileInfoReadsOneBitAndLeavesTheGridEmpty) {
  BitstreamWriter w;
  w.write_bit(0);
  Bits bits(w);

  SequenceTileConfig config;
  ASSERT_TRUE(config.parse(bits.reader, kWidth, kHeight, false, true, 31, 0));
  EXPECT_EQ(bits.consumed(), 1u);
  EXPECT_EQ(config.seq_tile_info_present_flag, 0u);
  EXPECT_TRUE(config.grid.sb_col_starts.empty());
}

}  // namespace av2_obu
