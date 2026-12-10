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

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <stdexcept>

#include <av2_obu/core/av2_math.h>
#include <av2_obu/core/av2_sequence_header.h>
#include <av2_obu/core/av2_tables.h>
#include <av2_obu/core/bitstream_reader.h>
#include <av2_obu/core/frame_header_layout.h>
#include <av2_obu/core/ref_state.h>

namespace av2_obu {
namespace {

constexpr uint32_t kGdfMinSize = 128;
constexpr uint32_t kMiSize = 4;
constexpr uint32_t kWienerNsShortCoeffs = 6;
constexpr uint32_t kWienerNsLumaCoeffs = 16;
constexpr uint32_t kWienerNsChromaCoeffs = 18;

// Wiener_Ns_Taps_K[ plane != 0 ][ j ]
constexpr uint32_t kTapsK[2][18] = {{6, 6, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4},
                                    {6, 6, 5, 5, 5, 5, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4}};

// Wiener_Ns_Taps_Present[ plane != 0 ][ subset ][ j ]
constexpr uint8_t kTapsPresent[2][4][18] = {
  {{1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
   {1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0},
   {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0},
   {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0}},
  {{1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
   {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
   {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
   {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}};

constexpr uint32_t kDecodeNumFilterClasses[8] = {1, 2, 3, 4, 6, 8, 12, 16};

// ccso_quant_idx / ccso_scale_idx -> CCSO_Quant_Sz
constexpr uint32_t kCcsoQuantSz[4][4] = {
  {16, 8, 32, 0}, {56, 40, 64, 128}, {48, 24, 96, 192}, {80, 112, 160, 256}};
constexpr uint32_t kCcsoInputInterval = 3;
constexpr uint32_t kGmTransMax = (1u << 14) - 1;  // GM_TRANS_MAX
constexpr uint32_t kGmAlphaMax = (1u << 9) - 1;   // GM_ALPHA_MAX

uint32_t block_width(BlockSize sb) {
  return Num_4x4_Blocks_Wide[sb] * kMiSize;
}

// Per-frame SbSize: a 256x256 sequence superblock only applies to non-intra frames.
BlockSize frame_sb_size(const AV2SequenceHeader& sh, bool frame_is_intra) {
  const auto& p = sh.partition_config;
  if (p.use_256x256_superblock)
    return frame_is_intra ? BLOCK_128X128 : BLOCK_256X256;
  if (p.use_128x128_superblock)
    return BLOCK_128X128;
  return BLOCK_64X64;
}

// decode_subexp( numSyms, k ): only the bits are consumed, the value is not needed to find the
// end of the header.
void skip_subexp(BitstreamReader& br, uint32_t num_syms, uint32_t k) {
  uint32_t i = 0;
  uint32_t mk = 0;
  for (;;) {
    const uint32_t b2 = i ? k + i - 1 : k;
    const uint32_t a = 1u << b2;
    if (num_syms <= mk + 3 * a) {
      br.read_ns(num_syms - mk);
      return;
    }
    if (br.read_bit()) {
      ++i;
      mk += a;
    } else {
      br.read_bits(b2);
      return;
    }
  }
}

uint32_t predict_group(const uint32_t counts[3]) {
  uint32_t pred = 0;
  for (uint32_t i = 1; i <= 2; ++i) {
    if (counts[i] > counts[pred])
      pred = i;
  }
  return pred;
}

// read_wienerns_filter( plane, 0, 0, 1 ) for an intra frame: no reference filters exist, so
// numRefFilters is 0. None of the coded values change how many bits follow, so they are skipped.
void skip_frame_wienerns_filter(BitstreamReader& br, const AV2SequenceHeader& sh, uint32_t plane,
                                uint32_t num_filter_classes, uint32_t num_ref_filters) {
  const uint32_t num_classes = plane == 0 ? num_filter_classes : 1;
  const bool nopcw = sh.filter_config.lr_tools_disable[0][RESTORE_PC_WIENER] != 0;
  uint32_t group_counts[3] = {num_classes, num_ref_filters,
                              (plane > 0 || nopcw) ? 0 : 64 - num_classes - num_ref_filters};
  uint32_t group_hits[3] = {0, 0, 0};
  uint32_t group_base[3] = {0, 0, 0};
  for (uint32_t i = 1; i < 3; ++i)
    group_base[i] = group_base[i - 1] + group_counts[i - 1];

  for (uint32_t c = 0; c < num_classes; ++c) {
    group_counts[0] = c + 1;
    const uint32_t pred =
      c == 0 ? (group_counts[1] > 2 ? 1 : predict_group(group_counts)) : predict_group(group_hits);
    uint32_t num_zeros = 0;
    uint32_t alt_group = 0;
    for (uint32_t i = 0; i < 3; ++i) {
      if (i == pred)
        continue;
      if (group_counts[i] == 0) {
        ++num_zeros;
      } else {
        alt_group = i;
      }
    }
    uint32_t group = pred;
    if (num_zeros != 2 && br.read_bit()) {
      if (num_zeros == 1) {
        group = alt_group;
      } else {
        const uint32_t group_bit = br.read_bit();
        group = pred <= group_bit ? group_bit + 1 : group_bit;
      }
    }
    const uint32_t n = group_counts[group];
    if (n != 1)
      skip_subexp(br, n, 4);
    ++group_hits[group];
  }

  bool merged[16] = {};
  for (uint32_t c = 0; c < num_classes; ++c)
    merged[c] = br.read_bit() != 0;

  const uint32_t chroma = plane != 0;
  const uint32_t n_coeffs = plane > 0 ? kWienerNsChromaCoeffs : kWienerNsLumaCoeffs;
  for (uint32_t c = 0; c < num_classes; ++c) {
    if (merged[c])
      continue;
    const uint32_t num_subsets = plane == 0 ? 4 : 3;
    uint32_t subset = 0;
    for (; subset < num_subsets - 1; ++subset) {
      if (br.read_bit() == 0)
        break;
    }
    const bool uv_sym = plane > 0 && subset > 0 && br.read_bit();
    for (uint32_t j = 0; j < n_coeffs; ++j) {
      if (kTapsPresent[chroma][subset][j]) {
        const uint32_t k = kTapsK[chroma][j];
        skip_subexp(br, 1u << k, k - 3);
      }
      if (plane > 0 && j >= kWienerNsShortCoeffs && uv_sym)
        ++j;
    }
  }
}

struct Parser {
  BitstreamReader& br;
  const AV2SequenceHeader& sh;
  const DecoderRefState& refs;
  FrameHeaderLayout& out;

  bool intra = true;
  int32_t order_hint = 0;                    // OrderHint
  int32_t order_hints[NUM_REF_FRAMES] = {};  // OrderHints[ ref ]
  uint32_t derived_primary_ref = PRIMARY_REF_NONE;
  bool frame_filters_on[3] = {};
  uint32_t num_filter_classes = 1;
  uint32_t num_total_refs = 0;
  uint32_t ref_idx[NUM_REF_FRAMES] = {};
  PastFutureRefs past_future;
  bool force_integer_mv = false;
  bool frame_motion_modes[MOTION_MODES] = {};
  bool tip_frame = false;   // the OBU is a TIP frame OBU
  bool tip_output = false;  // TipFrameMode is TIP_FRAME_AS_OUTPUT

  void screen_content_and_intrabc() {
    const auto& scc = sh.scc_config;
    uint32_t allow_sct = scc.seq_force_screen_content_tools;
    if (allow_sct == SELECT_SCREEN_CONTENT_TOOLS)
      allow_sct = br.read_bit();
    force_integer_mv = false;
    if (allow_sct) {
      force_integer_mv = scc.seq_force_integer_mv == SELECT_INTEGER_MV
                           ? br.read_bit() != 0
                           : scc.seq_force_integer_mv != 0;
    }

    if (!br.read_bit())
      return;  // allow_intrabc
    if (intra && br.read_bit())
      br.read_bit();  // allow_global_intrabc, allow_local_intrabc
    if (sh.inter_config.allow_frame_max_bvp_drl_bits && br.read_bit())
      br.read_ns(2);
  }

  int32_t read_delta_q() { return br.read_bit() ? br.read_su(7) : 0; }

  struct Quant {
    uint32_t base_q_idx = 0;
    int32_t dc_y = 0, dc_u = 0, ac_u = 0, dc_v = 0, ac_v = 0;
  };

  Quant quantization_params() {
    const auto& t = sh.tqe_config;
    Quant q;
    q.base_q_idx = static_cast<uint32_t>(br.read_bits(sh.BitDepth == 8 ? 8 : 9));
    if (t.y_dc_delta_q_enabled)
      q.dc_y = read_delta_q();
    if (sh.NumPlanes > 1 && (t.uv_ac_delta_q_enabled || t.uv_dc_delta_q_enabled)) {
      const bool diff_uv_delta = t.separate_uv_delta_q ? br.read_bit() != 0 : false;
      if (t.uv_dc_delta_q_enabled)
        q.dc_u = read_delta_q();
      if (t.uv_ac_delta_q_enabled)
        q.ac_u = read_delta_q();
      if (t.equal_ac_dc_q)
        q.dc_u = q.ac_u;
      if (diff_uv_delta) {
        if (t.uv_dc_delta_q_enabled)
          q.dc_v = read_delta_q();
        if (t.uv_ac_delta_q_enabled)
          q.ac_v = read_delta_q();
        if (t.equal_ac_dc_q)
          q.dc_v = q.ac_v;
      } else {
        q.dc_v = q.dc_u;
        q.ac_v = q.ac_u;
      }
    }
    return q;
  }

  // segmentation_params() of a frame with no primary reference (DerivedPrimaryRefFrame is NONE).
  SegFeatures segmentation_params(bool& enabled) {
    SegFeatures f;
    enabled = br.read_bit() != 0;
    if (!enabled)
      return f;
    const auto& sc = sh.segment_config;
    const bool have = sc.seq_seg_info_present_flag != 0;
    const bool allow_change = have && sc.seq_allow_seg_info_change;
    const bool reuse = allow_change ? br.read_bit() != 0 : have;
    if (reuse) {
      f = sc.seq_features;
    } else {
      parse_seg_info(br, sc.MaxSegments, f);
    }
    if (derived_primary_ref != PRIMARY_REF_NONE && br.read_bit()) {  // segmentation_update_map
      if (out.info.FrameType != SWITCH_FRAME)
        br.read_bit();  // segmentation_temporal_update
    }
    return f;
  }

  // setup_qm_params(); returns the number of quantizer matrix sets, or 0 when not in use.
  uint32_t setup_qm_params(bool segmentation_enabled) {
    if (!br.read_bit())
      return 0;  // using_qmatrix
    const uint32_t qm_num = (segmentation_enabled ? br.read_bits(2) : 0) + 1;
    for (uint32_t i = 0; i < qm_num; ++i) {
      br.read_bits(4);  // qm_y
      if (sh.NumPlanes > 1) {
        if (!br.read_bit()) {  // qm_uv_same_as_y
          br.read_bits(4);     // qm_u
          if (sh.tqe_config.separate_uv_delta_q)
            br.read_bits(4);
        }
      }
    }
    return qm_num;
  }

  bool deblocking_filter_params(bool coded_lossless) {
    if (coded_lossless)
      return true;
    if (sh.inter_config.enable_lf_sub_pu && out.info.FrameType == INTER_FRAME)
      br.read_bit();  // allow_df_sub_pu
    bool any = false;
    bool apply[4] = {};
    apply[0] = br.read_bit() != 0;
    apply[1] = br.read_bit() != 0;
    any = apply[0] || apply[1];
    if (sh.NumPlanes > 1 && any) {
      apply[2] = br.read_bit() != 0;
      apply[3] = br.read_bit() != 0;
    }
    const uint32_t par_bits = sh.filter_config.df_par_bits_minus_2 + 2;
    for (bool on : apply) {
      if (on && br.read_bit())
        br.read_bits(par_bits);  // df_delta_q_present, df_delta_q
    }
    return true;
  }

  void gdf_params(bool coded_lossless, BlockSize sb_size) {
    const auto& fc = sh.filter_config;
    if (coded_lossless || !fc.enable_gdf)
      return;
    if (!sh.single_picture_header_flag && !br.read_bit())
      return;  // gdf_frame_enable
    uint32_t blk = std::max(block_width(sb_size), kGdfMinSize);
    if (fc.gdf_unit_matches_sb_size) {
      blk = block_width(sb_size);
    } else if (sb_size == BLOCK_64X64) {
      if (tile_starts_or() & 16)
        blk = 64;
    }
    const bool across = fc.disable_loopfilters_across_tiles &&
                        (out.tile_info.grid.tile_rows > 1 || out.tile_info.grid.tile_cols > 1);
    if (out.mi_cols * kMiSize > blk || out.mi_rows * kMiSize > blk || across)
      br.read_bit();
    br.read_bits(2);  // gdf_pic_qc_idx
    br.read_bits(2);  // gdf_pic_scale_idx
  }

  uint32_t tile_starts_or() const {
    uint32_t a = 0;
    const auto& t = out.tile_info;
    for (uint32_t i = 0; i < t.grid.tile_cols; ++i)
      a |= t.mi_col_starts[i];
    for (uint32_t i = 0; i < t.grid.tile_rows; ++i)
      a |= t.mi_row_starts[i];
    return a;
  }

  void cdef_params(bool coded_lossless) {
    const auto& fc = sh.filter_config;
    if (coded_lossless || !fc.enable_cdef)
      return;
    if (!sh.single_picture_header_flag && !br.read_bit())
      return;         // cdef_frame_enable
    br.read_bits(2);  // cdef_damping_minus_3
    const uint32_t strengths = br.read_bits(3) + 1;
    if (fc.CdefOnSkipTxfm == CDEF_ON_SKIP_TXFM_ADAPTIVE)
      br.read_bit();
    for (uint32_t i = 0; i < strengths; ++i) {
      if (!br.read_bit())
        br.read_bits(4);  // cdef_y_pri_zero, cdef_y_pri_strength
      br.read_bits(2);    // cdef_y_sec_strength
      if (sh.NumPlanes > 1) {
        if (!br.read_bit())
          br.read_bits(4);
        br.read_bits(2);
      }
    }
  }

  // search_frame_filters(): how many filters the reference frames can contribute.
  uint32_t count_ref_filters(uint32_t plane, uint32_t classes) const {
    const bool nopcw = sh.filter_config.lr_tools_disable[0][RESTORE_PC_WIENER] != 0;
    const uint32_t min_pc_wiener = (plane > 0 || nopcw) ? 0 : 16;
    const uint32_t max_ref_filters = (nopcw ? 16 : 64) - classes - min_pc_wiener;
    const uint32_t check_planes = plane > 0 ? 2 : 1;
    uint32_t n = 0;
    for (uint32_t ref = 0; ref < num_total_refs; ++ref) {
      if (order_hints[ref] == RESTRICTED_OH)
        continue;
      const RefSlotState& slot = refs.slot(ref_idx[ref]);
      for (uint32_t check = 0; check < check_planes; ++check) {
        const uint32_t check_plane = check == 0 ? plane : (plane == 1 ? 2 : 1);
        if (!slot.filters_on[check_plane])
          continue;
        const uint32_t ref_classes = plane == 0 ? slot.num_filter_classes : 1;
        for (uint32_t i = 0; i < ref_classes && n < max_ref_filters; ++i)
          ++n;
      }
    }
    return n;
  }

  void lr_params(bool coded_lossless, BlockSize sb_size) {
    const auto& fc = sh.filter_config;
    if (coded_lossless || !fc.enable_restoration)
      return;
    bool uses_luma = false;
    bool uses_chroma = false;
    bool temporal_pred[3] = {};
    num_filter_classes = 1;
    for (uint32_t plane = 0; plane < sh.NumPlanes; ++plane) {
      uint32_t index_to_tool[4] = {RESTORE_NONE};
      uint32_t tools_count = 1;
      for (uint32_t i = 1; i < RESTORE_SWITCHABLE; ++i) {
        if (!fc.lr_tools_disable[plane > 0][i])
          index_to_tool[tools_count++] = i;
      }
      index_to_tool[tools_count] = RESTORE_SWITCHABLE;
      const bool allow_switchable = tools_count > 2;
      const uint32_t type = index_to_tool[br.read_ns(tools_count + (allow_switchable ? 1 : 0))];
      if (type != RESTORE_NONE)
        (plane == 0 ? uses_luma : uses_chroma) = true;
      if (type == RESTORE_WIENER_NONSEP || type == RESTORE_SWITCHABLE) {
        frame_filters_on[plane] = br.read_bit() != 0;
        if (frame_filters_on[plane]) {
          const uint32_t num_refs = intra ? 0 : num_total_refs;
          uint32_t rst_ref_pic_idx = 0;
          if (num_refs > 0)
            temporal_pred[plane] = br.read_bit() != 0;
          if (temporal_pred[plane] && num_refs > 1)
            rst_ref_pic_idx = br.read_bits(CeilLog2(num_refs));
          if (temporal_pred[plane] && plane == 0)
            num_filter_classes = refs.slot(ref_idx[rst_ref_pic_idx]).num_filter_classes;
        }
        if (plane == 0 && frame_filters_on[0] && !temporal_pred[0])
          num_filter_classes = kDecodeNumFilterClasses[br.read_bits(3)];
      }
    }
    for (const bool uses : {uses_luma, uses_chroma}) {
      if (!uses)
        continue;
      if (br.read_bit())
        continue;  // use_half_size
      if (sb_size == BLOCK_256X256)
        continue;
      if (br.read_bit())
        continue;  // use_max_size
      if (sb_size != BLOCK_128X128)
        br.read_bit();  // use_quarter_size
    }
    for (uint32_t plane = 0; plane < sh.NumPlanes; ++plane) {
      if (!frame_filters_on[plane] || temporal_pred[plane])
        continue;
      const uint32_t classes = plane == 0 ? num_filter_classes : 1;
      skip_frame_wienerns_filter(br, sh, plane, num_filter_classes,
                                 count_ref_filters(plane, classes));
    }
  }

  void ccso_params(bool coded_lossless) {
    if (coded_lossless || !sh.filter_config.enable_ccso)
      return;
    if (!sh.single_picture_header_flag && !br.read_bit())
      return;  // ccso_frame_flag
    for (uint32_t plane = 0; plane < sh.NumPlanes; ++plane) {
      if (!br.read_bit())
        continue;  // ccso_planes
      bool reuse = false;
      if (!intra) {
        reuse = br.read_bit() != 0;
        const bool sb_reuse = br.read_bit() != 0;
        if (reuse || sb_reuse)
          br.read_bits(CeilLog2(num_total_refs));  // ccso_ref_idx
      }
      if (reuse)
        continue;
      const bool bo_only = br.read_bit() != 0;
      const uint32_t scale_idx = br.read_bits(2);
      uint32_t edge_clf = 0;
      if (!bo_only) {
        const uint32_t quant_idx = br.read_bits(2);
        br.read_bits(3);  // ccso_ext_filter
        if (kCcsoQuantSz[scale_idx][quant_idx] != 0)
          edge_clf = br.read_bit();
      }
      const uint32_t max_band_log2 = br.read_bits(2 + (bo_only ? 1 : 0));
      const uint32_t max_edge = bo_only ? 1 : kCcsoInputInterval - edge_clf;
      const uint64_t offsets = static_cast<uint64_t>(max_edge) * max_edge << max_band_log2;
      for (uint64_t i = 0; i < offsets; ++i)
        br.read_tu(7);
    }
  }

  void read_frame_size() {
    FrameHeaderInfo& info = out.info;
    if (info.frame_size_override_flag) {
      info.FrameWidth = br.read_bits(sh.frame_width_bits_minus_1 + 1) + 1;
      info.FrameHeight = br.read_bits(sh.frame_height_bits_minus_1 + 1) + 1;
    } else {
      info.FrameWidth = static_cast<uint32_t>(sh.max_frame_width_minus_1) + 1;
      info.FrameHeight = static_cast<uint32_t>(sh.max_frame_height_minus_1) + 1;
    }
  }

  // frame_opfl_refine_type() outside of TIP output frames.
  uint32_t opfl_refine_type() {
    const uint32_t seq = sh.inter_config.enable_opfl_refine;
    if (seq != REFINE_AUTO)
      return seq;
    uint32_t type = br.read_bit();
    if (type != REFINE_SWITCHABLE)
      type = br.read_bit() ? REFINE_ALL : REFINE_NONE;
    return type;
  }

  // choose_primary_secondary_ref_frame(): the primary reference, which decides whether the
  // segmentation map is predicted.
  uint32_t derive_primary_ref(uint32_t base_q_idx) const {
    if (intra)
      return PRIMARY_REF_NONE;
    const FrameHeaderInfo& info = out.info;
    auto better = [&](int32_t d, int32_t best_d, uint32_t ratio, uint32_t best_ratio) {
      const int32_t d0 =
        std::abs(get_relative_dist(order_hint, d)) - static_cast<int32_t>(ratio << 1);
      const int32_t d1 =
        std::abs(get_relative_dist(order_hint, best_d)) - static_cast<int32_t>(best_ratio << 1);
      return d0 < d1 || (d0 == d1 && get_relative_dist(d, best_d) > 0);
    };
    uint32_t primary = PRIMARY_REF_NONE, secondary = PRIMARY_REF_NONE;
    int32_t primary_diff = 512, secondary_diff = 512, primary_d = 0, secondary_d = 0;
    uint32_t primary_ratio = 0, secondary_ratio = 0;
    for (uint32_t i = 0; i < num_total_refs; ++i) {
      const RefSlotState& s = refs.slot(ref_idx[i]);
      if (s.frame_type != INTER_FRAME || !is_first_slot_with_ref(refs, ref_idx[i]) ||
          s.order_hint == RESTRICTED_OH)
        continue;
      const int32_t d = s.order_hint;
      const uint32_t ratio = FloorLog2(s.frame_width * s.frame_height);
      const int32_t diff =
        std::abs(static_cast<int32_t>(s.base_q_idx) - static_cast<int32_t>(base_q_idx));
      if (diff < primary_diff ||
          (diff == primary_diff && better(d, primary_d, ratio, primary_ratio))) {
        secondary = primary;
        secondary_diff = primary_diff;
        secondary_d = primary_d;
        secondary_ratio = primary_ratio;
        primary = i;
        primary_diff = diff;
        primary_d = d;
        primary_ratio = ratio;
      } else if (diff < secondary_diff ||
                 (diff == secondary_diff && better(d, secondary_d, ratio, secondary_ratio))) {
        secondary = i;
        secondary_diff = diff;
        secondary_d = d;
        secondary_ratio = ratio;
      }
    }
    if (info.signal_primary_ref_frame) {
      if (info.primary_ref_frame == PRIMARY_REF_NONE) {
        primary = PRIMARY_REF_NONE;
      } else if (info.primary_ref_frame != primary) {
        primary = info.primary_ref_frame;
      }
    }
    (void)secondary;
    return primary;
  }

  // Everything between refresh_frame_flags and disable_cdf_update for an inter frame. Returns
  // false when the frame is a BRU-inactive frame, which has no tile data.
  bool inter_header(const FrameHeaderContext& ids) {
    FrameHeaderInfo& info = out.info;
    const auto& ic = sh.inter_config;
    const bool explicit_map = ic.explicit_ref_frame_map ? br.read_bit() != 0 : false;

    RefSelectionInput in;
    in.obu_mlayer_id = ids.mlayer_id;
    in.obu_tlayer_id = ids.tlayer_id;
    in.order_hint = order_hint;
    RefSelection sel;
    if (explicit_map) {
      sel.num_total_refs = br.read_bits(3);
    } else {
      sel = get_ref_frames(refs, sh, in, false);
    }
    num_total_refs = sel.num_total_refs;
    if (explicit_map) {
      for (uint32_t i = 0; i < num_total_refs; ++i)
        sel.ref_frame_idx[i] = br.read_bits(CeilLog2(ic.NumRefFrames));
    }

    bool found = false;
    if (info.frame_size_override_flag) {
      for (uint32_t i = 0; i < num_total_refs && !found; ++i) {
        found = br.read_bit() != 0;
        if (found) {
          const RefSlotState& s = refs.slot(sel.ref_frame_idx[i]);
          info.FrameWidth = s.frame_width;
          info.FrameHeight = s.frame_height;
        }
      }
    }
    if (!found)
      read_frame_size();
    if (!explicit_map) {
      in.frame_width = info.FrameWidth;
      in.frame_height = info.FrameHeight;
      sel = get_ref_frames(refs, sh, in, true);
      num_total_refs = sel.num_total_refs;
    }
    for (uint32_t i = 0; i < num_total_refs; ++i) {
      ref_idx[i] = sel.ref_frame_idx[i];
      order_hints[i] = refs.slot(ref_idx[i]).order_hint;
      sel.score_distance[i] = get_relative_dist(order_hint, order_hints[i]);
    }

    bool bru_inactive = false;
    if (ic.enable_bru && info.FrameType == INTER_FRAME && br.read_bit()) {  // use_bru
      br.read_bits(CeilLog2(num_total_refs));                               // bru_ref
      bru_inactive = br.read_bit() != 0;
      info.use_bru = 1;
      info.bru_inactive = bru_inactive;
    }
    past_future = get_past_future_cur_ref_lists(refs, sel);

    bool use_ref_frame_mvs = false;
    if (ic.enable_ref_frame_mvs && !bru_inactive)
      use_ref_frame_mvs = br.read_bit() != 0;
    if (use_ref_frame_mvs && num_total_refs > 1 && frame_sb_size(sh, false) != BLOCK_64X64)
      br.read_bit();  // tmvp_sample_step_minus1

    if (ic.enable_tip && use_ref_frame_mvs && num_total_refs >= 2 && !bru_inactive) {
      tip_output = tip_frame && sh.inter_config.EnableTipOutput;
      const uint32_t tip_frame_mode = tip_output ? TIP_FRAME_AS_OUTPUT : br.read_bit();
      const uint32_t refine = opfl_refine_type();
      if (tip_frame_mode != TIP_FRAME_DISABLED && ic.enable_tip_hole_fill)
        br.read_bit();  // allow_tip_hole_fill
      const bool equal_weight = ic.enable_tip_refinemv && past_future.num_future_refs > 0 &&
                                past_future.num_past_refs > 0 &&
                                (refine != REFINE_NONE || ic.enable_refinemv);
      if (tip_frame_mode != TIP_FRAME_DISABLED && !equal_weight)
        br.read_bits(3);  // tip_global_wtd_index
      if (tip_output) {
        if (!br.read_bit()) {  // tip_mv_zero
          const uint32_t row = br.read_bits(4);
          const uint32_t col = br.read_bits(4);
          if (row)
            br.read_bit();  // tip_mv_row_sign
          if (col)
            br.read_bit();  // tip_mv_col_sign
        }
        if (!br.read_bit())  // tip_sharp
          br.read_bit();     // tip_regular
        return false;
      }
    } else if (tip_frame) {
      throw std::runtime_error("TIP frame without the TIP tools enabled");
    } else if (!bru_inactive) {
      opfl_refine_type();
    }
    if (bru_inactive)
      return false;

    screen_content_and_intrabc();
    if (ic.allow_frame_max_drl_bits && br.read_bit())  // change_drl
      br.read_ns(MAX_REF_MV_STACK_SIZE - 2);
    if (!force_integer_mv) {
      if (!br.read_bit())  // use_qtr_precision_mv
        br.read_bit();     // allow_high_precision_mv
    }
    if (!br.read_bit())  // is_filter_switchable
      br.read_bits(2);   // interpolation_filter
    for (uint32_t mode = INTERINTRA; mode < MOTION_MODES; ++mode) {
      const bool seq =
        mode < ic.seq_enabled_motion_modes.size() && ic.seq_enabled_motion_modes[mode];
      if (!ic.seq_frame_motion_modes_present_flag) {
        frame_motion_modes[mode] = seq;
      } else if (seq) {
        frame_motion_modes[mode] = br.read_bit() != 0;
      }
    }
    return true;
  }

  void skip_mode_and_motion_flags() {
    br.read_bit();  // skip_mode_present (skipModeAllowed for every non-intra, non-switch frame)
  }

  // global_motion_params() of an inter frame. Only the number of coded bits is followed.
  void global_motion_params() {
    if (!sh.inter_config.enable_global_motion || !br.read_bit())  // use_global_motion
      return;
    const uint32_t our_ref = br.read_ns(num_total_refs + 1);
    if (our_ref != num_total_refs) {
      const uint32_t their_total = refs.slot(ref_idx[our_ref]).num_total_refs;
      if (their_total > 0)
        br.read_ns(their_total);  // their_ref
    }
    for (uint32_t ref = 0; ref < num_total_refs; ++ref) {
      if (get_relative_dist(order_hint, order_hints[ref]) == 0 || order_hints[ref] == RESTRICTED_OH)
        continue;
      if (!br.read_bit())  // is_global
        continue;
      const bool rot_zoom = br.read_bit() != 0;
      const uint32_t params = rot_zoom ? 4 : 6;  // idx 2,3 [,4,5] then 0,1
      for (uint32_t n = 0; n < params; ++n) {
        const uint32_t idx = n < params - 2 ? n + 2 : n - (params - 2);
        const uint32_t mx = idx < 2 ? kGmTransMax : kGmAlphaMax;
        skip_subexp(br, 2 * mx + 1, 3);
      }
    }
  }

  void run(const FrameHeaderContext& ids) {
    FrameHeaderInfo& info = out.info;
    intra = info.FrameIsIntra;
    order_hint =
      get_disp_order_hint(refs, sh, ids.mlayer_id, ids.tlayer_id, info.order_hint, false);
    out.order_hint = order_hint;

    bool has_tile_data = true;
    if (intra) {
      read_frame_size();
      screen_content_and_intrabc();
    } else {
      has_tile_data = inter_header(ids);
    }
    const bool bru_inactive = !has_tile_data && !tip_output;

    uint32_t base_q_idx = 0;
    if (tip_output) {
      base_q_idx = tip_output_header();
      out.has_tile_data = false;
    } else if (bru_inactive) {
      parse_film_grain_config(br, sh, info);
      base_q_idx = refs.slot(ref_idx[0]).base_q_idx;
      out.has_tile_data = false;
    } else {
      br.read_bit();  // disable_cdf_update
      body(base_q_idx);
    }
    out.base_q_idx = base_q_idx;
    out.end_bit = br.bits_read();

    RefSlotState& slot = out.slot;
    slot.valid = true;
    slot.order_hint = order_hint;
    slot.order_hint_lsbs = info.order_hint;
    slot.frame_type = info.FrameType;
    slot.mlayer_id = ids.mlayer_id;
    slot.tlayer_id = ids.tlayer_id;
    slot.long_term_id = info.LongTermId;
    slot.frame_width = info.FrameWidth;
    slot.frame_height = info.FrameHeight;
    slot.base_q_idx = base_q_idx;
    slot.implicit_output_frame = info.implicit_output_frame != 0;
    slot.immediate_output_frame = info.immediate_output_frame != 0;
    for (uint32_t p = 0; p < 3; ++p)
      slot.filters_on[p] = frame_filters_on[p];
    slot.num_filter_classes = num_filter_classes;
    slot.num_total_refs = num_total_refs;
  }

  // The rest of a TIP output frame header; returns its base_q_idx.
  uint32_t tip_output_header() {
    uint32_t base_q_idx = 0;
    if (sh.inter_config.enable_tip_explicit_qp) {
      base_q_idx = quantization_params().base_q_idx;
    } else {
      if (past_future.closest_past == kNoRef || past_future.closest_future == kNoRef)
        throw std::runtime_error("TIP frame needs a past and a future reference");
      const uint32_t q0 = refs.slot(ref_idx[past_future.closest_past]).base_q_idx;
      const uint32_t q1 = refs.slot(ref_idx[past_future.closest_future]).base_q_idx;
      base_q_idx = (q0 + q1 + 1) >> 1;
    }
    const bool allow_df_sub_pu = sh.inter_config.enable_lf_sub_pu && br.read_bit() != 0;
    if (allow_df_sub_pu && br.read_bit())  // apply_deblocking_filter_tip
      read_tile_info();
    parse_film_grain_config(br, sh, out.info);
    return base_q_idx;
  }

  void read_tile_info() {
    FrameHeaderInfo& info = out.info;
    out.mi_cols = 2 * ((info.FrameWidth + 7) >> 3);
    out.mi_rows = 2 * ((info.FrameHeight + 7) >> 3);
    out.sb_size = frame_sb_size(sh, intra);

    SeqTileInfo seq_tile;
    seq_tile.seq_tile_info_present_flag = sh.tile_config.seq_tile_info_present_flag != 0;
    seq_tile.allow_tile_info_change = sh.tile_config.allow_tile_info_change != 0;
    seq_tile.grid = sh.tile_config.grid;
    TileInfoContext tc;
    tc.mi_cols = out.mi_cols;
    tc.mi_rows = out.mi_rows;
    tc.frame_width = info.FrameWidth;
    tc.frame_height = info.FrameHeight;
    tc.sb_size = out.sb_size;
    tc.seq_sb_size = sh.get_seq_sb_size();
    tc.enable_avg_cdf = sh.tqe_config.enable_avg_cdf != 0;
    tc.avg_cdf_type = sh.tqe_config.avg_cdf_type != 0;
    tc.limits.seq_level_idx = sh.seq_level_idx;
    tc.limits.seq_tier = sh.seq_tier;
    if (!parse_tile_info(br, seq_tile, tc, out.tile_info)) {
      throw std::runtime_error("tile_info() describes a grid the spec does not allow");
    }
  }

  // tile_info() through film_grain_config() of a frame that has tile data.
  void body(uint32_t& out_base_q_idx) {
    FrameHeaderInfo& info = out.info;
    read_tile_info();

    const Quant q = quantization_params();
    out_base_q_idx = q.base_q_idx;
    derived_primary_ref = derive_primary_ref(q.base_q_idx);
    bool seg_enabled = false;
    const SegFeatures seg = segmentation_params(seg_enabled);
    const uint32_t qm_num = setup_qm_params(seg_enabled);

    uint32_t delta_q_present = 0;
    if (q.base_q_idx > 0)
      delta_q_present = br.read_bit();
    if (delta_q_present)
      br.read_bits(2);  // delta_q_res

    const auto& t = sh.tqe_config;
    bool coded_lossless = true;
    for (uint32_t s = 0; s < sh.segment_config.MaxSegments; ++s) {
      int32_t qindex = static_cast<int32_t>(q.base_q_idx);
      if (seg_enabled && seg.enabled[s][SEG_LVL_ALT_Q]) {
        qindex = Clip3(0, static_cast<int32_t>(sh.MaxQ), qindex + seg.data[s][SEG_LVL_ALT_Q]);
      }
      const bool lossless = qindex == 0 && delta_q_present == 0 && q.dc_y + t.BaseYDcDeltaQ <= 0 &&
                            q.dc_u + t.BaseUVDcDeltaQ <= 0 && q.dc_v + t.BaseUVDcDeltaQ <= 0 &&
                            q.ac_u + t.BaseUVAcDeltaQ <= 0 && q.ac_v + t.BaseUVAcDeltaQ <= 0;
      if (!lossless)
        coded_lossless = false;
      if (qm_num > 0 && !lossless)
        br.read_bits(CeilLog2(qm_num));  // qm_index
    }
    out.coded_lossless = coded_lossless;

    bool allow_tcq = false;
    if (coded_lossless) {
      allow_tcq = false;
    } else if (t.choose_tcq_per_frame) {
      allow_tcq = br.read_bit() != 0;
    } else {
      allow_tcq = t.enable_tcq != 0;
    }
    if (!(coded_lossless || !t.enable_parity_hiding || allow_tcq))
      br.read_bit();

    deblocking_filter_params(coded_lossless);
    gdf_params(coded_lossless, out.sb_size);
    cdef_params(coded_lossless);
    lr_params(coded_lossless, out.sb_size);
    ccso_params(coded_lossless);
    if (!coded_lossless)
      br.read_bit();  // tx_mode_select
    if (!intra) {
      br.read_bit();  // reference_select
      skip_mode_and_motion_flags();
      if (sh.inter_config.enable_bawp)
        br.read_bit();  // allow_bawp
      if (frame_motion_modes[DELTAWARP])
        br.read_bit();  // allow_warpmv_mode
    }
    br.read_bits(2);  // reduced_tx_set
    if (!intra)
      global_motion_params();
    parse_film_grain_config(br, sh, info);
  }
};

}  // namespace

namespace {
bool parse_layout(BitstreamReader& br, OBUType obu_type, const FrameHeaderContext& ids,
                  const AV2SequenceHeader& sh, const DecoderRefState& refs, bool intra_only,
                  FrameHeaderLayout& out, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error)
      *error = msg;
    return false;
  };
  try {
    out = FrameHeaderLayout{};
    bool finished = false;
    if (!out.info.parse_prefix(br, obu_type, sh, finished))
      return fail("frame header not parsable");
    if (finished || out.info.ShowExistingFrame)
      return fail("show_existing_frame has no tile data");
    if (intra_only && !out.info.FrameIsIntra)
      return fail("not an intra frame");
    if (out.info.IsBridge)
      return fail("bridge frames have no tile data");
    if (is_tip_frame(obu_type) && !sh.inter_config.EnableTipOutput)
      return fail("TIP frame OBU with TIP output disabled");
    if (out.info.FrameType == SWITCH_FRAME)
      return fail("switch frames are not supported");
    if (out.info.cur_mfh_id != 0)
      return fail("multi-frame header id above 0 is not supported");
    Parser p{br, sh, refs, out};
    p.tip_frame = is_tip_frame(obu_type);
    p.run(ids);
    return true;
  } catch (const std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }
}

}  // namespace

bool parse_frame_header_layout(BitstreamReader& br, OBUType obu_type, const FrameHeaderContext& ids,
                               const AV2SequenceHeader& sh, const DecoderRefState& refs,
                               FrameHeaderLayout& out, std::string* error) {
  return parse_layout(br, obu_type, ids, sh, refs, false, out, error);
}

bool parse_intra_frame_header_layout(BitstreamReader& br, OBUType obu_type,
                                     const AV2SequenceHeader& sh, FrameHeaderLayout& out,
                                     std::string* error) {
  const DecoderRefState no_refs;
  return parse_layout(br, obu_type, FrameHeaderContext{}, sh, no_refs, true, out, error);
}

}  // namespace av2_obu
