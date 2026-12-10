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
#include <string>
#include <vector>

#include <av2_obu/core/av2_sequence_header.h>
#include <av2_obu/core/bitstream_reader.h>
#include <av2_obu/core/bitstream_writer.h>
#include <av2_obu/core/frame_header_layout.h>
#include <av2_obu/core/tile_group_layout.h>

namespace av2_obu {
namespace {

// The bit layouts below are written out from the syntax tables of frame_header_info() and the
// functions it calls, so they check that the parser follows the spec order and conditions.

void write_ns(BitstreamWriter& w, uint32_t n, uint32_t value) {
  uint32_t width = 1;
  while ((2u << (width - 1)) <= n)
    ++width;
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

void write_su(BitstreamWriter& w, int32_t value, uint32_t n) {
  w.write_bits(static_cast<uint32_t>(value) & ((1u << n) - 1), n);
}

// decode_subexp() taking the "no more bits" branch: only valid when numSyms > 3 << k.
void write_subexp_short(BitstreamWriter& w, uint32_t k, uint32_t value) {
  w.write_bit(0);
  w.write_bits(value, k);
}

// 64x64 frame, 64x64 superblocks (a single tile), 10-bit 4:4:4, every coding tool off.
AV2SequenceHeader base_sequence() {
  AV2SequenceHeader sh;
  sh.BitDepth = 10;
  sh.MaxQ = MAXQ_10_BITS;
  sh.NumPlanes = 3;
  sh.seq_level_idx = 31;
  sh.max_frame_width_minus_1 = 63;
  sh.max_frame_height_minus_1 = 63;
  sh.frame_width_bits_minus_1 = 15;
  sh.frame_height_bits_minus_1 = 15;
  sh.inter_config.NumRefFrames = 8;
  sh.inter_config.ActiveNumRefFrames = 7;
  sh.inter_config.OrderHintBits = 7;
  sh.segment_config.MaxSegments = 8;
  sh.inter_config.seq_enabled_motion_modes.assign(MOTION_MODES, 0);
  sh.TLayerDependencyMap[0][0][0] = 1;
  sh.MLayerDependencyMap[0][0] = 1;
  return sh;
}

// cur_mfh_id, seq_header_id_in_frame_header, immediate_output_frame, frame_size_override_flag
// and order_hint of a CLK frame, then allow_intrabc, disable_cdf_update and the tile_info bit.
void write_clk_prefix(BitstreamWriter& w) {
  w.write_bit(1);      // cur_mfh_id = 0 (uvlc)
  w.write_bit(1);      // seq_header_id_in_frame_header = 0 (uvlc)
  w.write_bit(1);      // immediate_output_frame
  w.write_bit(0);      // frame_size_override_flag
  w.write_bits(5, 7);  // order_hint
  w.write_bit(0);      // allow_intrabc
  w.write_bit(0);      // disable_cdf_update
  w.write_bit(1);      // uniform_tile_spacing_flag (one 64x64 superblock, nothing else coded)
}

struct Result {
  bool ok = false;
  std::string error;
  FrameHeaderLayout layout;
  size_t total_bits = 0;
  size_t consumed = 0;
};

Result parse(BitstreamWriter& w, const AV2SequenceHeader& sh, OBUType type = OBUType::CLK) {
  Result r;
  r.total_bits = w.bit_count();
  w.byte_align();
  std::vector<uint8_t> data = w.bytes();
  BitstreamReader br(data);
  r.ok = parse_intra_frame_header_layout(br, type, sh, r.layout, &r.error);
  r.consumed = br.bits_read();
  return r;
}

// Quantization params with every delta disabled, then segmentation off, no matrices and no
// delta_q: the common middle of a lossy frame.
void write_plain_quant(BitstreamWriter& w, uint32_t base_q_idx) {
  w.write_bits(base_q_idx, 9);  // base_q_idx (10-bit)
  w.write_bit(0);               // segmentation_enabled
  w.write_bit(0);               // using_qmatrix
  w.write_bit(0);               // delta_q_present
}

TEST(IntraFrameHeaderLayout, MinimalKeyFrameEndsAfterReducedTxSet) {
  const AV2SequenceHeader sh = base_sequence();
  BitstreamWriter w;
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bit(0);      // apply_deblocking_filter[0]
  w.write_bit(0);      // apply_deblocking_filter[1]
  w.write_bit(1);      // tx_mode_select
  w.write_bits(0, 2);  // reduced_tx_set
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
  EXPECT_EQ(r.layout.base_q_idx, 100u);
  EXPECT_FALSE(r.layout.coded_lossless);
  EXPECT_EQ(r.layout.mi_cols, 16u);
  EXPECT_EQ(r.layout.tile_info.num_tiles(), 1u);
}

TEST(IntraFrameHeaderLayout, FilmGrainConfigIsTheLastField) {
  AV2SequenceHeader sh = base_sequence();
  sh.film_grain_params_present = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bits(0, 2);        // both deblocking flags off
  w.write_bit(1);            // tx_mode_select
  w.write_bits(0, 2);        // reduced_tx_set
  w.write_bit(1);            // apply_grain
  w.write_bits(3, 3);        // fgm_id
  w.write_bits(0xBEEF, 16);  // grain_seed
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
  EXPECT_EQ(r.layout.info.grain_seed, 0xBEEFu);
  EXPECT_EQ(r.layout.info.fgm_id, 3u);
}

TEST(IntraFrameHeaderLayout, LosslessFrameSkipsTheLoopFiltersAndTxMode) {
  AV2SequenceHeader sh = base_sequence();
  sh.filter_config.enable_cdef = 1;
  sh.filter_config.enable_gdf = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  w.write_bits(0, 9);  // base_q_idx = 0
  w.write_bit(0);      // segmentation_enabled
  w.write_bit(0);      // using_qmatrix
  w.write_bits(0, 2);  // reduced_tx_set: the only field left after the lossless skips
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_TRUE(r.layout.coded_lossless);
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, DeltaQuantizersAreCodedPerEnabledComponent) {
  AV2SequenceHeader sh = base_sequence();
  sh.tqe_config.y_dc_delta_q_enabled = 1;
  sh.tqe_config.uv_ac_delta_q_enabled = 1;
  sh.tqe_config.separate_uv_delta_q = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  w.write_bits(100, 9);
  w.write_bit(1);
  w.write_bits(5, 7);  // DeltaQYDc: delta_coded, su(7)
  w.write_bit(1);      // diff_uv_delta
  w.write_bit(0);      // DeltaQUAc: not coded
  w.write_bit(1);
  w.write_bits(0x7B, 7);  // DeltaQVAc: coded, -5
  w.write_bit(0);         // segmentation_enabled
  w.write_bit(0);         // using_qmatrix
  w.write_bit(0);         // delta_q_present
  w.write_bits(0, 2);     // deblocking off
  w.write_bit(0);         // tx_mode_select
  w.write_bits(0, 2);     // reduced_tx_set
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, SequenceSegmentationIsReusedAndEverySegmentReadsAQmIndex) {
  AV2SequenceHeader sh = base_sequence();
  sh.segment_config.seq_seg_info_present_flag = 1;
  sh.segment_config.seq_allow_seg_info_change = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  w.write_bits(100, 9);
  w.write_bit(1);      // segmentation_enabled
  w.write_bit(1);      // reuse_seg_info
  w.write_bit(1);      // using_qmatrix
  w.write_bits(1, 2);  // pic_qm_num_minus1 -> two matrix sets
  for (int i = 0; i < 2; ++i) {
    w.write_bits(3, 4);  // qm_y
    w.write_bit(1);      // qm_uv_same_as_y
  }
  w.write_bit(0);  // delta_q_present
  for (int s = 0; s < 8; ++s)
    w.write_bit(s & 1);  // qm_index, CeilLog2(2) = 1 bit
  w.write_bits(0, 2);    // deblocking off
  w.write_bit(1);        // tx_mode_select
  w.write_bits(0, 2);    // reduced_tx_set
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, ALosslessSegmentSkipsItsQmIndexButNotTheFrameTools) {
  AV2SequenceHeader sh = base_sequence();
  sh.filter_config.enable_cdef = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  w.write_bits(10, 9);  // base_q_idx
  w.write_bit(1);       // segmentation_enabled; no sequence info, so seg_info() is coded
  for (int s = 0; s < 8; ++s) {
    w.write_bit(s == 0);  // feature_enabled[s][SEG_LVL_ALT_Q]
    if (s == 0)
      write_su(w, -10, 10);
    w.write_bit(0);  // SEG_LVL_SKIP
    w.write_bit(0);  // SEG_LVL_GLOBALMV
  }
  w.write_bit(1);      // using_qmatrix
  w.write_bits(1, 2);  // two matrix sets
  for (int i = 0; i < 2; ++i) {
    w.write_bits(2, 4);
    w.write_bit(1);
  }
  w.write_bit(0);  // delta_q_present
  for (int s = 1; s < 8; ++s)
    w.write_bit(1);    // qm_index for the seven lossy segments only
  w.write_bits(0, 2);  // deblocking off
  w.write_bit(0);      // cdef_frame_enable
  w.write_bit(1);      // tx_mode_select
  w.write_bits(0, 2);  // reduced_tx_set
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_FALSE(r.layout.coded_lossless);
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, DeblockingDeltasUseTheSequenceParameterWidth) {
  AV2SequenceHeader sh = base_sequence();
  sh.filter_config.df_par_bits_minus_2 = 3;  // 5-bit df_delta_q
  BitstreamWriter w;
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bit(1);  // apply_deblocking_filter[0]
  w.write_bit(0);  // apply_deblocking_filter[1]
  w.write_bit(1);
  w.write_bit(0);  // [2] on, [3] off
  w.write_bit(1);
  w.write_bits(9, 5);  // df_delta_q_present[0], df_delta_q[0]
  w.write_bit(0);      // df_delta_q_present[2]
  w.write_bit(1);      // tx_mode_select
  w.write_bits(0, 2);
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, GdfAndCdefParameters) {
  AV2SequenceHeader sh = base_sequence();
  sh.filter_config.enable_gdf = 1;
  sh.filter_config.enable_cdef = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bits(0, 2);  // deblocking off
  w.write_bit(1);      // gdf_frame_enable; a 64x64 frame is not above the 128 sample block
  w.write_bits(2, 2);  // gdf_pic_qc_idx
  w.write_bits(1, 2);  // gdf_pic_scale_idx
  w.write_bit(1);      // cdef_frame_enable
  w.write_bits(2, 2);  // cdef_damping_minus_3
  w.write_bits(1, 3);  // cdef_strengths_minus1 -> two strengths
  w.write_bit(1);      // cdef_on_skip_txfm_frame_enable (adaptive by default)
  for (int i = 0; i < 2; ++i) {
    w.write_bit(0);
    w.write_bits(9, 4);  // y primary
    w.write_bits(1, 2);  // y secondary
    w.write_bit(1);      // uv primary zero
    w.write_bits(3, 2);  // uv secondary
  }
  w.write_bit(1);  // tx_mode_select
  w.write_bits(0, 2);
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, FrameLevelWienerNonSeparableFilter) {
  AV2SequenceHeader sh = base_sequence();
  sh.filter_config.enable_restoration = 1;
  sh.filter_config.lr_tools_disable = {{0, 0, 0}, {0, 1, 1}};  // luma: PC and NS; chroma: none
  BitstreamWriter w;
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bits(0, 2);  // deblocking off
  // luma: tools NONE, PC, NS and switchable -> ns(4); pick RESTORE_WIENER_NONSEP (index 2)
  write_ns(w, 4, 2);
  w.write_bit(1);      // frame_filters_on[0]
  w.write_bits(0, 3);  // num_filter_classes_idx -> one class
  // chroma planes: only RESTORE_NONE is enabled, ns(1) reads nothing
  w.write_bit(0);  // lr_luma_use_half_size
  w.write_bit(0);  // lr_luma_use_max_size
  w.write_bit(1);  // lr_luma_use_quarter_size (64x64 superblock)
  // read_wienerns_filter(0, 0, 0, 1): groups {1, 0, 63}; the pixel-classified group is predicted
  w.write_bit(0);      // use_alt_group (one empty group left, so the flag is coded)
  w.write_bit(1);      // decode_subexp(63, 4): more bits
  write_ns(w, 47, 3);  // final bits of the second interval
  w.write_bit(0);      // merged_param
  w.write_bit(1);
  w.write_bit(0);  // wiener_ns_length: subset 1
  // Wiener_Ns_Taps_Present[0][1]: taps 0,1 (k=6) and 6..11 (k=4)
  for (int j : {0, 1})
    write_subexp_short(w, 3, 5 + j);
  for (int j = 6; j < 12; ++j)
    write_subexp_short(w, 1, 1);
  w.write_bit(1);  // tx_mode_select
  w.write_bits(0, 2);
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, CcsoOffsetsAreTruncatedUnary) {
  AV2SequenceHeader sh = base_sequence();
  sh.filter_config.enable_ccso = 1;
  BitstreamWriter w;
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bits(0, 2);  // deblocking off
  w.write_bit(1);      // ccso_frame_flag
  w.write_bit(1);      // ccso_planes[0]
  w.write_bit(0);      // ccso_bo_only
  w.write_bits(0, 2);  // ccso_scale_idx
  w.write_bits(0, 2);  // ccso_quant_idx -> CCSO_Quant_Sz = 16, so the edge classifier is coded
  w.write_bits(4, 3);  // ccso_ext_filter
  w.write_bit(1);      // ccso_edge_clf
  w.write_bits(1, 2);  // ccso_max_band_log2 -> 2 bands
  // 2 x 2 edge intervals x 2 bands = 8 offsets
  for (int i = 0; i < 7; ++i)
    w.write_bit(1);  // tu(7) = 7 has no terminating zero
  for (int i = 0; i < 6; ++i)
    w.write_bit(0);  // six offsets of 0
  w.write_bit(1);
  w.write_bit(0);  // the last offset: value 1
  w.write_bit(0);  // ccso_planes[1]
  w.write_bit(0);  // ccso_planes[2]
  w.write_bit(1);  // tx_mode_select
  w.write_bits(0, 2);
  const Result r = parse(w, sh);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, IntraOnlyFrameCarriesItsOwnRefreshFlags) {
  const AV2SequenceHeader sh = base_sequence();
  BitstreamWriter w;
  w.write_bit(1);         // cur_mfh_id
  w.write_bit(1);         // seq_header_id_in_frame_header
  w.write_bit(0);         // frame_is_inter
  w.write_bit(1);         // immediate_output_frame
  w.write_bit(0);         // frame_size_override_flag
  w.write_bits(9, 7);     // order_hint
  w.write_bits(0x0F, 8);  // refresh_frame_flags
  w.write_bit(0);         // allow_intrabc
  w.write_bit(0);         // disable_cdf_update
  w.write_bit(1);         // uniform_tile_spacing_flag
  write_plain_quant(w, 60);
  w.write_bits(0, 2);
  w.write_bit(1);
  w.write_bits(0, 2);
  const Result r = parse(w, sh, OBUType::REGULAR_TILE_GROUP);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.info.FrameType, INTRA_ONLY_FRAME);
  EXPECT_EQ(r.layout.info.refresh_frame_flags, 0x0Fu);
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(IntraFrameHeaderLayout, RejectsWhatItCannotLayOut) {
  const AV2SequenceHeader sh = base_sequence();
  {
    BitstreamWriter w;  // cur_mfh_id = 1 (uvlc 010)
    w.write_bits(2, 3);
    w.write_bits(0, 32);
    const Result r = parse(w, sh);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("multi-frame header"), std::string::npos) << r.error;
  }
  {
    BitstreamWriter w;  // an inter frame in a regular tile group
    w.write_bit(1);
    w.write_bit(1);
    w.write_bit(1);  // frame_is_inter
    w.write_bits(0, 32);
    const Result r = parse(w, sh, OBUType::REGULAR_TILE_GROUP);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("not an intra frame"), std::string::npos) << r.error;
  }
  {
    BitstreamWriter w;  // truncated after the tile_info bit
    write_clk_prefix(w);
    const Result r = parse(w, sh);
    EXPECT_FALSE(r.ok);
  }
}

// ---- inter frames ----

RefSlotState ref_slot(uint32_t type, int32_t order_hint, uint32_t w, uint32_t h, uint32_t q) {
  RefSlotState s;
  s.frame_type = type;
  s.order_hint = order_hint;
  s.order_hint_lsbs = static_cast<uint32_t>(order_hint);
  s.frame_width = w;
  s.frame_height = h;
  s.base_q_idx = q;
  return s;
}

// Slot 0: a 64x64 key frame at order hint 0. Slot 1: a 64x64 inter frame at order hint 4.
DecoderRefState two_refs() {
  DecoderRefState refs;
  refs.refresh(1u << 0, ref_slot(KEY_FRAME, 0, 64, 64, 80));
  refs.refresh(1u << 1, ref_slot(INTER_FRAME, 4, 64, 64, 90));
  return refs;
}

AV2SequenceHeader inter_sequence() {
  AV2SequenceHeader sh = base_sequence();
  sh.inter_config.explicit_ref_frame_map = 1;
  return sh;
}

// Regular tile group, inter frame at order hint 8 with an explicit two-entry reference list.
void write_inter_prefix(BitstreamWriter& w, bool signal_primary = false, uint32_t primary = 0,
                        uint32_t override_flag = 0) {
  w.write_bit(1);               // cur_mfh_id
  w.write_bit(1);               // seq_header_id_in_frame_header
  w.write_bit(1);               // frame_is_inter
  w.write_bit(1);               // immediate_output_frame
  w.write_bit(override_flag);   // frame_size_override_flag
  w.write_bits(8, 7);           // order_hint
  w.write_bit(signal_primary);  // signal_primary_ref_frame
  w.write_bit(0);               // disable_cross_frame_cdf_init
  if (signal_primary)
    w.write_bits(primary, 3);
  w.write_bits(0x04, 8);  // refresh_frame_flags
  w.write_bit(1);         // frame_explicit_ref_frame_map
  w.write_bits(2, 3);     // num_total_refs
  w.write_bits(0, 3);     // ref_frame_idx[0]
  w.write_bits(1, 3);     // ref_frame_idx[1]
}

Result parse_inter(BitstreamWriter& w, const AV2SequenceHeader& sh, const DecoderRefState& refs) {
  Result r;
  r.total_bits = w.bit_count();
  w.byte_align();
  std::vector<uint8_t> data = w.bytes();
  BitstreamReader br(data);
  r.ok = parse_frame_header_layout(br, OBUType::REGULAR_TILE_GROUP, FrameHeaderContext{}, sh, refs,
                                   r.layout, &r.error);
  r.consumed = br.bits_read();
  return r;
}

// use_qtr_precision_mv, is_filter_switchable, disable_cdf_update and the tile_info bit.
void write_inter_motion_and_tile(BitstreamWriter& w) {
  w.write_bit(0);  // allow_intrabc
  w.write_bit(1);  // use_qtr_precision_mv
  w.write_bit(1);  // is_filter_switchable
  w.write_bit(0);  // disable_cdf_update
  w.write_bit(1);  // uniform_tile_spacing_flag
}

// tx_mode_select, reference_select, skip_mode_present and reduced_tx_set.
void write_inter_tail(BitstreamWriter& w) {
  w.write_bits(0, 2);  // deblocking off
  w.write_bit(1);      // tx_mode_select
  w.write_bit(1);      // reference_select
  w.write_bit(0);      // skip_mode_present
  w.write_bits(0, 2);  // reduced_tx_set
}

TEST(InterFrameHeaderLayout, ExplicitReferencesThroughReducedTxSet) {
  const AV2SequenceHeader sh = inter_sequence();
  BitstreamWriter w;
  write_inter_prefix(w);
  write_inter_motion_and_tile(w);
  write_plain_quant(w, 120);
  write_inter_tail(w);
  const Result r = parse_inter(w, sh, two_refs());
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
  EXPECT_EQ(r.layout.order_hint, 8);
  EXPECT_EQ(r.layout.slot.num_total_refs, 2u);
  EXPECT_EQ(r.layout.slot.frame_type, static_cast<uint32_t>(INTER_FRAME));
  EXPECT_EQ(r.layout.base_q_idx, 120u);
  EXPECT_TRUE(r.layout.has_tile_data);
}

TEST(InterFrameHeaderLayout, ImplicitReferencesAndFrameSizeFromAReference) {
  AV2SequenceHeader sh = base_sequence();  // explicit_ref_frame_map stays 0
  DecoderRefState refs;
  refs.refresh(1u << 0, ref_slot(KEY_FRAME, 0, 32, 32, 80));
  BitstreamWriter w;
  w.write_bit(1);
  w.write_bit(1);      // cur_mfh_id, seq_header_id_in_frame_header
  w.write_bit(1);      // frame_is_inter
  w.write_bit(1);      // immediate_output_frame
  w.write_bit(1);      // frame_size_override_flag
  w.write_bits(8, 7);  // order_hint
  w.write_bit(0);
  w.write_bit(0);         // signal_primary_ref_frame, disable_cross_frame_cdf_init
  w.write_bits(0x02, 8);  // refresh_frame_flags
  w.write_bit(1);         // found_ref: the one implicit reference
  write_inter_motion_and_tile(w);
  write_plain_quant(w, 120);
  write_inter_tail(w);
  const Result r = parse_inter(w, sh, refs);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.slot.num_total_refs, 1u);
  EXPECT_EQ(r.layout.info.FrameWidth, 32u);
  EXPECT_EQ(r.layout.mi_cols, 8u);
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(InterFrameHeaderLayout, BruInactiveFrameEndsAfterFilmGrain) {
  AV2SequenceHeader sh = inter_sequence();
  sh.inter_config.enable_bru = 1;
  BitstreamWriter w;
  w.write_bit(1);
  w.write_bit(1);
  w.write_bit(1);  // frame_is_inter
  w.write_bit(1);  // immediate_output_frame
  w.write_bit(0);  // frame_size_override_flag
  w.write_bits(8, 7);
  w.write_bit(0);
  w.write_bit(0);
  w.write_bits(0x04, 8);
  w.write_bit(1);      // frame_explicit_ref_frame_map
  w.write_bits(1, 3);  // num_total_refs
  w.write_bits(1, 3);  // ref_frame_idx[0]
  w.write_bit(1);      // use_bru; bru_ref has CeilLog2(1) = 0 bits
  w.write_bit(1);      // bru_inactive
  const Result r = parse_inter(w, sh, two_refs());
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_FALSE(r.layout.has_tile_data);
  EXPECT_EQ(r.layout.base_q_idx, 90u);  // inherited from the reference
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(InterFrameHeaderLayout, PredictedSegmentationMapReadsUpdateAndTemporalFlags) {
  const AV2SequenceHeader sh = inter_sequence();
  BitstreamWriter w;
  write_inter_prefix(w, true, 1);
  write_inter_motion_and_tile(w);
  w.write_bits(120, 9);  // base_q_idx
  w.write_bit(1);        // segmentation_enabled
  w.write_bits(0, 24);   // seg_info(): eight segments, no feature enabled
  w.write_bit(1);        // segmentation_update_map
  w.write_bit(0);        // segmentation_temporal_update
  w.write_bit(0);        // using_qmatrix
  w.write_bit(0);        // delta_q_present
  write_inter_tail(w);
  const Result r = parse_inter(w, sh, two_refs());
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(InterFrameHeaderLayout, LoopRestorationCopiesTheReferenceFilterClasses) {
  AV2SequenceHeader sh = inter_sequence();
  sh.filter_config.enable_restoration = 1;
  sh.filter_config.lr_tools_disable = {{1, 1, 0}, {1, 1, 1}};  // luma: Wiener non-separable only
  DecoderRefState refs = two_refs();
  refs.slot(0).filters_on[0] = true;
  refs.slot(0).num_filter_classes = 3;
  BitstreamWriter w;
  write_inter_prefix(w);
  write_inter_motion_and_tile(w);
  write_plain_quant(w, 120);
  w.write_bits(0, 2);  // deblocking off
  write_ns(w, 2, 1);   // luma tool_index: RESTORE_WIENER_NONSEP
  w.write_bit(1);      // frame_filters_on[0]
  w.write_bit(1);      // temporal_pred_flag
  w.write_bit(0);      // rst_ref_pic_idx: CeilLog2(2) = 1 bit
  w.write_bit(1);      // lr_luma_use_half_size
  w.write_bit(1);      // tx_mode_select
  w.write_bit(1);      // reference_select
  w.write_bit(0);      // skip_mode_present
  w.write_bits(0, 2);
  const Result r = parse_inter(w, sh, refs);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
  EXPECT_EQ(r.layout.slot.num_filter_classes, 3u);
  EXPECT_TRUE(r.layout.slot.filters_on[0]);
}

TEST(InterFrameHeaderLayout, ReferenceFiltersEnlargeTheFrameLevelFilterGroups) {
  AV2SequenceHeader sh = inter_sequence();
  sh.filter_config.enable_restoration = 1;
  sh.filter_config.lr_tools_disable = {{1, 1, 0}, {1, 1, 1}};
  DecoderRefState refs = two_refs();
  refs.slot(0).filters_on[0] = true;
  refs.slot(0).num_filter_classes = 3;
  BitstreamWriter w;
  write_inter_prefix(w);
  write_inter_motion_and_tile(w);
  write_plain_quant(w, 120);
  w.write_bits(0, 2);
  write_ns(w, 2, 1);   // RESTORE_WIENER_NONSEP
  w.write_bit(1);      // frame_filters_on[0]
  w.write_bit(0);      // temporal_pred_flag
  w.write_bits(0, 3);  // num_filter_classes_idx -> one class
  w.write_bit(1);      // lr_luma_use_half_size
  // groups {1 class, 3 reference filters, 0}: the reference group is predicted
  w.write_bit(0);     // use_alt_group
  write_ns(w, 3, 1);  // decode_subexp(3, 4): final bits
  w.write_bit(0);     // merged_param
  w.write_bit(0);     // wiener_ns_length -> subset 0
  for (int j : {0, 1})
    write_subexp_short(w, 3, j);  // taps 0 and 1, k = 6
  for (int j = 2; j < 6; ++j)
    write_subexp_short(w, 2, j);  // taps 2..5, k = 5
  w.write_bit(1);                 // tx_mode_select
  w.write_bit(1);                 // reference_select
  w.write_bit(0);                 // skip_mode_present
  w.write_bits(0, 2);
  const Result r = parse_inter(w, sh, refs);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(InterFrameHeaderLayout, GlobalMotionFollowsTheReferenceChain) {
  AV2SequenceHeader sh = inter_sequence();
  sh.inter_config.enable_global_motion = 1;
  DecoderRefState refs = two_refs();
  refs.slot(0).num_total_refs = 2;
  BitstreamWriter w;
  write_inter_prefix(w);
  write_inter_motion_and_tile(w);
  write_plain_quant(w, 120);
  w.write_bits(0, 2);  // deblocking off
  w.write_bit(1);      // tx_mode_select
  w.write_bit(1);      // reference_select
  w.write_bit(0);      // skip_mode_present
  w.write_bits(0, 2);  // reduced_tx_set
  w.write_bit(1);      // use_global_motion
  write_ns(w, 3, 0);   // our_ref = 0
  write_ns(w, 2, 1);   // their_ref: the reference itself used two references
  w.write_bit(1);      // is_global, reference 0
  w.write_bit(1);      // is_rot_zoom
  for (int i = 0; i < 4; ++i)
    write_subexp_short(w, 3, 5);  // idx 2, 3, 0, 1
  w.write_bit(0);                 // is_global, reference 1
  const Result r = parse_inter(w, sh, refs);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layout.end_bit, r.total_bits);
}

TEST(InterFrameHeaderLayout, RejectsFramesWithoutTileData) {
  const AV2SequenceHeader sh = inter_sequence();
  const DecoderRefState refs = two_refs();
  BitstreamWriter w;
  w.write_bit(1);  // cur_mfh_id
  w.write_bit(1);  // seq_header_id_in_frame_header
  w.write_bits(0, 32);
  w.byte_align();
  std::vector<uint8_t> data = w.bytes();
  BitstreamReader br(data);
  FrameHeaderLayout layout;
  std::string error;
  EXPECT_FALSE(parse_frame_header_layout(br, OBUType::REGULAR_TIP, FrameHeaderContext{}, sh, refs,
                                         layout, &error));
  EXPECT_NE(error.find("TIP"), std::string::npos) << error;
}

// ---- tile groups ----

void write_bytes(BitstreamWriter& w, size_t n, uint8_t value) {
  for (size_t i = 0; i < n; ++i)
    w.write_bits(value, 8);
}

// is_first_tile_group and a CLK frame header for a 128x64 frame: two 64x64 superblocks, split
// into two tile columns with 2-byte tile sizes, then base_q_idx and the lossy tail.
void write_two_tile_key_header(BitstreamWriter& w) {
  w.write_bit(1);      // is_first_tile_group
  w.write_bit(1);      // cur_mfh_id
  w.write_bit(1);      // seq_header_id_in_frame_header
  w.write_bit(1);      // immediate_output_frame
  w.write_bit(0);      // frame_size_override_flag
  w.write_bits(5, 7);  // order_hint
  w.write_bit(0);      // allow_intrabc
  w.write_bit(0);      // disable_cdf_update
  w.write_bit(1);      // uniform_tile_spacing_flag
  w.write_bit(1);      // increment_tile_cols_log2
  w.write_bit(0);      // context_update_tile_id (one bit)
  w.write_bits(1, 2);  // tile_size_bytes_minus_1
  write_plain_quant(w, 100);
  w.write_bits(0, 2);  // deblocking off
  w.write_bit(1);      // tx_mode_select
  w.write_bits(0, 2);  // reduced_tx_set
}

AV2SequenceHeader wide_sequence() {
  AV2SequenceHeader sh = base_sequence();
  sh.max_frame_width_minus_1 = 127;
  return sh;
}

std::vector<uint8_t> finish(BitstreamWriter& w) {
  w.byte_align();
  return w.bytes();
}

TEST(TileGroupLayout, SingleTileFrameTakesTheRestOfTheObuAsTileData) {
  TileGroupParser parser(base_sequence());
  BitstreamWriter w;
  w.write_bit(1);  // is_first_tile_group
  write_clk_prefix(w);
  write_plain_quant(w, 100);
  w.write_bits(0, 2);
  w.write_bit(1);
  w.write_bits(0, 2);
  w.byte_align();
  const size_t header_bytes = w.bytes().size();
  write_bytes(w, 10, 0xAA);
  TileGroupLayout tg;
  std::string error;
  ASSERT_TRUE(parser.parse(finish(w), OBUType::CLK, FrameHeaderContext{}, tg, &error)) << error;
  ASSERT_EQ(tg.tiles.size(), 1u);
  EXPECT_EQ(tg.tiles[0].off, header_bytes);
  EXPECT_EQ(tg.tiles[0].len, 10u);
  EXPECT_TRUE(tg.frame_complete);
  EXPECT_TRUE(parser.refs().slot(0).valid);  // the key frame refreshed the reference slots
  EXPECT_EQ(parser.refs().slot(0).order_hint, 5);
}

TEST(TileGroupLayout, TileSizeFieldsSplitTheTilesOfOneGroup) {
  TileGroupParser parser(wide_sequence());
  BitstreamWriter w;
  write_two_tile_key_header(w);
  w.write_bit(0);  // tile_start_and_end_present_flag
  w.byte_align();
  const size_t header_bytes = w.bytes().size();
  w.write_bits(4, 8);  // tile_size_minus_1 = 4, little endian over two bytes
  w.write_bits(0, 8);
  write_bytes(w, 5, 0x11);
  write_bytes(w, 7, 0x22);
  TileGroupLayout tg;
  std::string error;
  ASSERT_TRUE(parser.parse(finish(w), OBUType::CLK, FrameHeaderContext{}, tg, &error)) << error;
  ASSERT_EQ(tg.tiles.size(), 2u);
  EXPECT_EQ(tg.tiles[0].off, header_bytes + 2);
  EXPECT_EQ(tg.tiles[0].len, 5u);
  EXPECT_EQ(tg.tiles[1].off, header_bytes + 2 + 5);
  EXPECT_EQ(tg.tiles[1].len, 7u);
  EXPECT_TRUE(tg.frame_complete);
}

TEST(TileGroupLayout, ALaterTileGroupSkipsTheFrameHeaderCopy) {
  TileGroupParser parser(wide_sequence());
  BitstreamWriter first;
  write_two_tile_key_header(first);
  first.write_bit(1);  // tile_start_and_end_present_flag
  first.write_bit(0);  // tg_start
  first.write_bit(0);  // tg_end
  first.byte_align();
  const size_t first_header_bytes = first.bytes().size();
  write_bytes(first, 6, 0x33);
  TileGroupLayout tg;
  std::string error;
  ASSERT_TRUE(parser.parse(finish(first), OBUType::CLK, FrameHeaderContext{}, tg, &error)) << error;
  EXPECT_FALSE(tg.frame_complete);
  EXPECT_EQ(tg.tg_end, 0u);
  ASSERT_EQ(tg.tiles.size(), 1u);
  EXPECT_EQ(tg.tiles[0].off, first_header_bytes);
  EXPECT_FALSE(parser.refs().slot(0).valid);  // the frame is not finished yet

  const size_t copy_bits = parser.frame().end_bit - 1;  // NumFrameHeaderBits
  BitstreamWriter second;
  second.write_bit(0);  // is_first_tile_group
  second.write_bit(1);  // frame_header_present_flag
  for (size_t i = 0; i < copy_bits; ++i)
    second.write_bit(i & 1);  // frame_header_copy(): the content is not interpreted
  second.write_bit(1);        // tile_start_and_end_present_flag
  second.write_bit(1);        // tg_start
  second.write_bit(1);        // tg_end
  second.byte_align();
  const size_t second_header_bytes = second.bytes().size();
  write_bytes(second, 4, 0x44);
  ASSERT_TRUE(
    parser.parse(finish(second), OBUType::REGULAR_TILE_GROUP, FrameHeaderContext{}, tg, &error))
    << error;
  EXPECT_TRUE(tg.frame_complete);
  EXPECT_EQ(tg.tg_start, 1u);
  ASSERT_EQ(tg.tiles.size(), 1u);
  EXPECT_EQ(tg.tiles[0].off, second_header_bytes);
  EXPECT_EQ(tg.tiles[0].len, 4u);
  EXPECT_TRUE(parser.refs().slot(0).valid);
}

TEST(TileGroupLayout, BruInactiveFrameHasNoTilesAndStillUpdatesTheReferences) {
  AV2SequenceHeader sh = inter_sequence();
  sh.inter_config.enable_bru = 1;
  TileGroupParser parser(sh);
  // Seed the reference slots with a key frame so the inactive frame has something to point at.
  BitstreamWriter key;
  key.write_bit(1);
  write_clk_prefix(key);
  write_plain_quant(key, 100);
  key.write_bits(0, 2);
  key.write_bit(1);
  key.write_bits(0, 2);
  TileGroupLayout tg;
  std::string error;
  ASSERT_TRUE(parser.parse(finish(key), OBUType::CLK, FrameHeaderContext{}, tg, &error)) << error;

  BitstreamWriter w;
  w.write_bit(1);  // is_first_tile_group
  w.write_bit(1);
  w.write_bit(1);
  w.write_bit(1);  // frame_is_inter
  w.write_bit(1);  // immediate_output_frame
  w.write_bit(0);  // frame_size_override_flag
  w.write_bits(8, 7);
  w.write_bit(0);
  w.write_bit(0);
  w.write_bits(0x02, 8);  // refresh_frame_flags
  w.write_bit(1);         // frame_explicit_ref_frame_map
  w.write_bits(1, 3);     // num_total_refs
  w.write_bits(0, 3);     // ref_frame_idx[0]
  w.write_bit(1);         // use_bru
  w.write_bit(1);         // bru_inactive
  ASSERT_TRUE(
    parser.parse(finish(w), OBUType::REGULAR_TILE_GROUP, FrameHeaderContext{}, tg, &error))
    << error;
  EXPECT_FALSE(tg.has_tile_data);
  EXPECT_TRUE(tg.tiles.empty());
  EXPECT_TRUE(tg.frame_complete);
  EXPECT_EQ(parser.refs().slot(1).order_hint, 8);
}

TEST(TileGroupLayout, RejectsBrokenTileGroups) {
  TileGroupLayout tg;
  std::string error;
  {
    TileGroupParser parser(wide_sequence());
    BitstreamWriter w;  // not a first tile group, and no frame is open
    w.write_bit(0);
    w.write_bit(0);
    w.write_bits(0, 14);
    EXPECT_FALSE(
      parser.parse(finish(w), OBUType::REGULAR_TILE_GROUP, FrameHeaderContext{}, tg, &error));
    EXPECT_NE(error.find("first tile group"), std::string::npos) << error;
  }
  {
    TileGroupParser parser(wide_sequence());
    BitstreamWriter w;  // a tile size that runs past the end of the OBU
    write_two_tile_key_header(w);
    w.write_bit(0);
    w.byte_align();
    w.write_bits(200, 8);
    w.write_bits(0, 8);
    write_bytes(w, 5, 0x11);
    EXPECT_FALSE(parser.parse(finish(w), OBUType::CLK, FrameHeaderContext{}, tg, &error));
    EXPECT_NE(error.find("past the OBU"), std::string::npos) << error;
  }
}

}  // namespace
}  // namespace av2_obu
