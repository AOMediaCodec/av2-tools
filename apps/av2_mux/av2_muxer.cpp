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

#include "av2_muxer.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <set>
#include <vector>

#include "av2_codec_config.h"
#include "colr_info.h"
#include "frame_header_helpers.h"
#include "mux_log.h"
#include <av2_obu/core/base_obu.h>
#include <av2_obu/core/frame_header_info.h>
#include <av2_obu/core/obu_parser.h>
#include <av2_obu/core/temporal_unit.h>
#include <av2_obu/obus/atlas_segment_obu.h>
#include <av2_obu/obus/content_interpretation_obu.h>
#include <av2_obu/obus/layer_configuration_record_obu.h>
#include <av2_obu/obus/msdo_obu.h>
#include <av2_obu/obus/sequence_header_obu.h>

namespace av2_obu {

Av2Muxer::Av2Muxer(const std::string& input_path, const MuxStrategy& strategy)
    : input_path_(input_path), strategy_(strategy) {}

bool Av2Muxer::package(const OBUParser& parser, const std::string& output_path) {
  input_ifs_.open(input_path_, std::ios::binary);
  if (!input_ifs_) {
    MUX_ERROR("Failed to open {} for byte extraction", input_path_);
    return false;
  }

  compute_sync_flags(parser);
  if (!setup_video_track(parser)) return false;

  const auto& tus = parser.temporal_units();
  if (strategy_.start_tu >= tus.size()) {
    MUX_ERROR("--start-tu {} out of range (have {} TUs)", strategy_.start_tu, tus.size());
    return false;
  }
  if (strategy_.start_tu > 0 && !is_sync(strategy_.start_tu)) {
    MUX_WARN("--start-tu {} is not a sync sample; output may not be cleanly decodable",
             strategy_.start_tu);
  }
  const uint32_t end_tu =
    strategy_.num_samples == 0
      ? static_cast<uint32_t>(tus.size())
      : std::min<uint32_t>(strategy_.start_tu + strategy_.num_samples,
                           static_cast<uint32_t>(tus.size()));
  MUX_DEBUG("Writing TUs [{}, {}) of {} total", strategy_.start_tu, end_tu, tus.size());

  // ISOBMFF §8.6.1.3 forbids ctts when CTS == DTS for every sample, so emit it
  // only after computing offsets and observing at least one non-zero.
  std::vector<int32_t> ctts_offsets = compute_composition_offsets(parser, tus,
                                                                  strategy_.start_tu, end_tu);
  bool need_ctts = std::any_of(ctts_offsets.begin(), ctts_offsets.end(),
                               [](int32_t v) { return v != 0; });
  if (need_ctts) {
    MUX_DEBUG("ctts: enabling signed composition offsets ({} non-zero)",
              std::count_if(ctts_offsets.begin(), ctts_offsets.end(),
                            [](int32_t v) { return v != 0; }));
    if (!writer_.enable_signed_composition_offsets()) return false;
  } else if (doh_lifter_) {
    MUX_DEBUG("ctts: omitted (non-monotonic SH but all CTS == DTS)");
  } else {
    MUX_DEBUG("ctts: omitted (monotonic_output_order_flag=1)");
  }

  if (strategy_.fragmentation.enabled) {
    uint64_t max_frag_ticks =
      (static_cast<uint64_t>(strategy_.fragmentation.fragment_duration_ms) * strategy_.timescale) /
      1000;
    MUX_DEBUG("fMP4: enabling movie fragments (fragment_duration_ms={}, max_frag_ticks={})",
              strategy_.fragmentation.fragment_duration_ms, max_frag_ticks);
    if (!writer_.enable_fragmentation(strategy_.default_sample_duration, max_frag_ticks)) {
      return false;
    }
  }

  uint32_t num_samples = 0;
  uint32_t sync_samples = 0;
  for (uint32_t i = strategy_.start_tu; i < end_tu; ++i) {
    int32_t ctts = need_ctts ? ctts_offsets[i - strategy_.start_tu] : 0;
    if (!write_tu(tus[i], i, ctts)) {
      MUX_ERROR("Failed to write TU {}", i);
      return false;
    }
    ++num_samples;
    if (is_sync(i)) ++sync_samples;
  }

  if (!writer_.finalize(output_path)) return false;

  std::string ctts_str = need_ctts ? "ctts=present" : "ctts=absent";
  std::string colr_str =
    last_colr_ ? fmt::format("colr=nclx {}/{}/{}/{}", last_colr_->colour_primaries,
                             last_colr_->transfer_characteristics,
                             last_colr_->matrix_coefficients,
                             last_colr_->full_range_flag)
               : "colr=absent";
  std::string frag_str =
    strategy_.fragmentation.enabled
      ? fmt::format(", fragmented={} moof(s)", writer_.fragment_count())
      : "";
  MUX_INFO("Wrote {} ({} samples, {} sync, {:.3f} fps, timescale={}, {}, {}{})", output_path,
           num_samples, sync_samples, strategy_.frame_rate, strategy_.timescale, ctts_str,
           colr_str, frag_str);
  return true;
}

bool Av2Muxer::setup_video_track(const OBUParser& parser) {
  if (parser.temporal_units().empty()) {
    MUX_ERROR("No temporal units found");
    return false;
  }

  // All extended layers of a temporal unit share the same timing info.
  // The base layer's frames can drive the CTS computation.
  base_xlayer_id_ = GLOBAL_XLAYER_ID;
  for (const auto& o : parser.obus()) {
    if (!frame_header_of(o.get())) continue;
    const uint32_t x = o->header().get_xlayer_id();
    if (x == GLOBAL_XLAYER_ID) continue;
    if (base_xlayer_id_ == GLOBAL_XLAYER_ID || x < base_xlayer_id_) base_xlayer_id_ = x;
  }

  const auto& tus = parser.temporal_units();
  tu_desc_idx_.assign(tus.size(), 1);

  const SequenceHeaderOBU* first_sh = find_first_sequence_header(parser);
  if (!first_sh) {
    MUX_ERROR("No Sequence Header OBU found");
    return false;
  }

  // Per av2-isobmff #av2-sample-entry: An AV2SampleEntry SHALL contain at least one 'pixi' box
  // with the least significant bit of 'px_flags' enabled.
  const PixiBox pixi = PixiBox::from_parser(parser);

  // Extract optional aspect ratio ('pasp') from ContentInterpretationOBU (replacing forbidden CI OBU).
  uint32_t pasp_h = 0;
  uint32_t pasp_v = 0;
  for (const auto& obu_ptr : parser.obus()) {
    if (obu_ptr->type() != OBUType::CONTENT_INTERPRETATION) continue;
    const auto* ci = dynamic_cast<const ContentInterpretationOBU*>(obu_ptr.get());
    if (!ci || !ci->has_aspect_ratio_info()) continue;
    if (ci->aspect_ratio_idc() == 255) {
      pasp_h = static_cast<uint32_t>(ci->sar_width());
      pasp_v = static_cast<uint32_t>(ci->sar_height());
    } else if (ci->aspect_ratio_idc() <= 16) {
      pasp_h = ASPECT_RATIO_WIDTH[ci->aspect_ratio_idc()];
      pasp_v = ASPECT_RATIO_HEIGHT[ci->aspect_ratio_idc()];
    }
    break;
  }
  const bool has_pasp = (pasp_h > 0 && pasp_v > 0 && (pasp_h != 1 || pasp_v != 1));

  // tkhd width is the presentation width, so apply the pixel aspect ratio to the coded width.
  auto tkhd_width_for = [&](uint32_t w) -> uint32_t {
    if (!has_pasp) return w;
    const uint64_t scaled = (static_cast<uint64_t>(w) * pasp_h + pasp_v / 2) / pasp_v;
    return static_cast<uint32_t>(std::min<uint64_t>(scaled, 0xFFFF));
  };

  use_inband_ = strategy_.inband_config;
  if (use_inband_) {
    const AV2SequenceHeader& sh = first_sh->sequence_header();
    strategy_.any_non_monotonic = (sh.monotonic_output_order_flag == 0);
    if (strategy_.any_non_monotonic) {
      if (!check_doh_lifter_supported(parser)) return false;
      doh_lifter_ = std::make_unique<DisplayOrderLifter>(sh.inter_config.OrderHintBits);
    }

    uint32_t w_full = static_cast<uint32_t>(sh.max_frame_width_minus_1) + 1;
    uint32_t h_full = static_cast<uint32_t>(sh.max_frame_height_minus_1) + 1;
    if (w_full > 0xFFFF || h_full > 0xFFFF) {
      MUX_WARN("Frame dimensions {}x{} exceed 16-bit VisualSampleEntry field; truncating",
               w_full, h_full);
    }
    uint16_t width = static_cast<uint16_t>(w_full & 0xFFFF);
    uint16_t height = static_cast<uint16_t>(h_full & 0xFFFF);

    InBandAV2CodecConfigurationBox au2c_inband =
        InBandAV2CodecConfigurationBox::from_parser(parser);
    if (!writer_.add_video_track_inband(strategy_.timescale, width, height, au2c_inband,
                                        tkhd_width_for(width), height)) {
      return false;
    }
    writer_.set_samples_per_chunk(strategy_.samples_per_chunk);

    std::optional<ColrInfo> extracted_colr =
        strategy_.colr_override ? strategy_.colr_override : extract_colr_info(parser);
    ColrInfo colr = extracted_colr.value_or(ColrInfo{2, 2, 2, 0});
    if (!writer_.add_colr_nclx(colr, 1)) return false;
    if (!writer_.add_pixi(pixi, 1)) return false;
    if (!add_alpha_info(parser, 1)) return false;
    if (has_pasp && !writer_.add_pasp(pasp_h, pasp_v, 1)) return false;
    // The single in-band entry describes the first CVS; later CVSs are checked against it.
    const auto& all_tus = parser.temporal_units();
    uint32_t first_sync = 0;
    while (first_sync < all_tus.size() && !is_sync(first_sync)) ++first_sync;
    if (!attach_hdr_static_metadata(parser, 1,
                                    first_sync < all_tus.size() ? &all_tus[first_sync] : nullptr)) {
      return false;
    }
    for (uint32_t i = first_sync + 1; i < all_tus.size(); ++i) {
      if (is_sync(i)) warn_if_hdr_differs_from_entry(all_tus[i], i, 1);
    }
    last_colr_ = colr;
    return true;
  }

  std::vector<uint8_t> last_config_bytes;
  uint32_t active_desc_idx = 0;

  bool has_atlas_dims = false;
  bool atlas_dims_change_over_time = false;
  uint32_t max_atlas_w = 0;
  uint32_t max_atlas_h = 0;
  std::pair<uint32_t, uint32_t> prev_atlas_dims{0, 0};

  const MSDOOBU* active_msdo = nullptr;
  std::vector<const LayerConfigurationRecordOBU*> active_lcrs;

  auto matches_msdo = [](const AtlasSegmentOBU* atlas, const MSDOOBU* msdo) {
    if (!atlas || !msdo || atlas->header().get_xlayer_id() != GLOBAL_XLAYER_ID)
      return false;
    const auto mode = atlas->mode_idc();
    const bool has_stream_ids =
      (mode == AtlasSegmentOBU::ModeIdc::MULTISTREAM_ATLAS ||
       mode == AtlasSegmentOBU::ModeIdc::MULTISTREAM_ALPHA_ATLAS ||
       (mode == AtlasSegmentOBU::ModeIdc::BASIC_ATLAS && atlas->basic_stream_id_present()));
    if (!has_stream_ids || atlas->segments().empty())
      return false;
    std::set<uint32_t> msdo_xlayers;
    for (const auto& s : msdo->streams()) {
      msdo_xlayers.insert(s.sub_xlayer_id);
    }
    if (msdo_xlayers.empty())
      return false;
    for (const auto& seg : atlas->segments()) {
      if (msdo_xlayers.find(seg.input_stream_id) == msdo_xlayers.end())
        return false;
    }
    return true;
  };

  auto matches_lcr = [](const AtlasSegmentOBU* atlas,
                        const std::vector<const LayerConfigurationRecordOBU*>& lcrs) {
    if (!atlas)
      return false;
    for (const auto* lcr : lcrs) {
      if (!lcr)
        continue;
      if (lcr->is_global() && lcr->has_global_atlas_id() &&
          atlas->atlas_segment_id() == lcr->global_atlas_id()) {
        return true;
      }
      if (!lcr->is_global() && lcr->has_local_atlas_id() &&
          atlas->atlas_segment_id() == lcr->local_atlas_id()) {
        return true;
      }
    }
    return false;
  };

  for (const auto& tu : tus) {
    const MSDOOBU* tu_msdo = nullptr;
    std::vector<const LayerConfigurationRecordOBU*> tu_lcrs;
    std::vector<const AtlasSegmentOBU*> tu_atlases;

    for (const BaseOBU* p : tu) {
      if (p->type() == OBUType::MSDO) {
        if (const auto* msdo = dynamic_cast<const MSDOOBU*>(p))
          tu_msdo = msdo;
      } else if (p->type() == OBUType::LAYER_CONFIGURATION_RECORD) {
        if (const auto* lcr = dynamic_cast<const LayerConfigurationRecordOBU*>(p)) {
          tu_lcrs.push_back(lcr);
        }
      } else if (p->type() == OBUType::ATLAS_SEGMENT) {
        if (const auto* atlas = dynamic_cast<const AtlasSegmentOBU*>(p)) {
          tu_atlases.push_back(atlas);
        }
      }
    }

    if (tu_msdo)
      active_msdo = tu_msdo;
    if (!tu_lcrs.empty())
      active_lcrs = tu_lcrs;

    if (tu_atlases.empty())
      continue;

    const MSDOOBU* msdo = tu_msdo ? tu_msdo : active_msdo;
    const auto& lcrs = !tu_lcrs.empty() ? tu_lcrs : active_lcrs;
    if (!msdo && lcrs.empty())
      continue;

    const AtlasSegmentOBU* selected_atlas = nullptr;
    for (const auto* atlas : tu_atlases) {
      if ((msdo && matches_msdo(atlas, msdo)) || (!lcrs.empty() && matches_lcr(atlas, lcrs))) {
        selected_atlas = atlas;
        break;
      }
    }
    // Fallback when MSDO or LCR is present and only one ATLAS_SEGMENT exists in the TU.
    if (!selected_atlas && tu_atlases.size() == 1) {
      selected_atlas = tu_atlases.front();
    }

    if (selected_atlas) {
      if (auto dims = selected_atlas->canvas_dimensions()) {
        if (!has_atlas_dims) {
          has_atlas_dims = true;
          prev_atlas_dims = *dims;
          max_atlas_w = dims->first;
          max_atlas_h = dims->second;
        } else {
          if (*dims != prev_atlas_dims) {
            atlas_dims_change_over_time = true;
            prev_atlas_dims = *dims;
          }
          max_atlas_w = std::max(max_atlas_w, dims->first);
          max_atlas_h = std::max(max_atlas_h, dims->second);
        }
      }
    }
  }

  if (atlas_dims_change_over_time) {
    MUX_WARN("Atlas canvas dimensions change over the course of the track; using maximum canvas "
             "dimensions {}x{} for track header and sample entry.",
             max_atlas_w, max_atlas_h);
  }

  for (uint32_t i = 0; i < tus.size(); ++i) {
    if (!is_sync(i)) {
      tu_desc_idx_[i] = active_desc_idx;
      continue;
    }

    OutOfBandAV2CodecConfigurationBox av2c(input_ifs_);
    const SequenceHeaderOBU* sh = nullptr;
    size_t config_count = 0;

    for (const BaseOBU* p : tus[i]) {
      if (!is_config_obu_instance(*p)) continue;
      if (p->type() == OBUType::SEQUENCE_HEADER && !sh) {
        sh = dynamic_cast<const SequenceHeaderOBU*>(p);
      }
      ++config_count;
      if (!av2c.append_config_obu(*p)) {
        MUX_ERROR("Failed to append config OBU (type {}) to av2C configOBUs",
                  static_cast<int>(p->type()));
        return false;
      }
    }

    if (!sh) {
      MUX_ERROR("Sync sample TU {} has no Sequence Header OBU", i);
      return false;
    }
    const AV2SequenceHeader& sequence_header = sh->sequence_header();
    av2c.sort_in_tu_order();
    std::vector<uint8_t> config_bytes = av2c.concatenated_config_obus();

    if (!config_bytes.empty() && config_bytes == last_config_bytes) {
      tu_desc_idx_[i] = active_desc_idx;
      warn_if_hdr_differs_from_entry(tus[i], i, active_desc_idx);
      continue;
    }
    last_config_bytes = config_bytes;

    // Per av2-isobmff #av2-sample-entry: An AV2SampleEntry SHALL contain at least one 'colr' box
    // with the 'nclx' colour_type. Fall back to CICP 2/2/2/0 when no CICP is present.
    std::optional<ColrInfo> extracted_colr =
        strategy_.colr_override ? strategy_.colr_override : extract_colr_info_from_tu(tus[i]);
    if (!extracted_colr) extracted_colr = extract_colr_info(parser);
    ColrInfo colr = extracted_colr.value_or(ColrInfo{2, 2, 2, 0});

    uint32_t w_full = static_cast<uint32_t>(sequence_header.max_frame_width_minus_1) + 1;
    uint32_t h_full = static_cast<uint32_t>(sequence_header.max_frame_height_minus_1) + 1;
    if (has_atlas_dims) {
      w_full = max_atlas_w;
      h_full = max_atlas_h;
    }
    if (w_full > 0xFFFF || h_full > 0xFFFF) {
      MUX_WARN("Frame dimensions {}x{} exceed 16-bit VisualSampleEntry field; truncating",
               w_full, h_full);
    }
    uint16_t width = static_cast<uint16_t>(w_full & 0xFFFF);
    uint16_t height = static_cast<uint16_t>(h_full & 0xFFFF);

    uint32_t new_desc_idx;
    if (sample_entries_.empty()) {
      strategy_.any_non_monotonic = (sequence_header.monotonic_output_order_flag == 0);
      if (strategy_.any_non_monotonic) {
        if (!check_doh_lifter_supported(parser)) return false;
        doh_lifter_ =
          std::make_unique<DisplayOrderLifter>(sequence_header.inter_config.OrderHintBits);
      }

      if (!writer_.add_video_track_outofband(strategy_.timescale, width, height, av2c,
                                             tkhd_width_for(width), height)) {
        return false;
      }
      writer_.set_samples_per_chunk(strategy_.samples_per_chunk);
      if (!writer_.add_colr_nclx(colr, 1)) return false;
      new_desc_idx = 1;
    } else {
      new_desc_idx = writer_.add_sample_entry(av2c, width, height, colr);
      if (new_desc_idx == 0) return false;
      MUX_INFO("CVS boundary at TU {}: new sample entry (desc_idx={})", i, new_desc_idx);
    }

    if (!writer_.add_pixi(pixi, new_desc_idx)) return false;
    if (!add_alpha_info(parser, new_desc_idx)) return false;
    if (has_pasp && !writer_.add_pasp(pasp_h, pasp_v, new_desc_idx)) return false;
    if (!attach_hdr_static_metadata(parser, new_desc_idx, &tus[i])) return false;

    MUX_DEBUG("configOBUs (desc_idx={}): {} OBU(s)", new_desc_idx, config_count);
    MUX_DEBUG("colr/nclx ({}): cp={} tc={} mc={} full_range={}",
              strategy_.colr_override ? "override"
                                      : (extracted_colr ? "extracted from bitstream" : "default 2/2/2/0"),
              colr.colour_primaries, colr.transfer_characteristics, colr.matrix_coefficients,
              colr.full_range_flag);
    last_colr_ = colr;

    sample_entries_.push_back({av2c, sequence_header, colr, new_desc_idx, config_bytes});
    active_desc_idx = new_desc_idx;
    tu_desc_idx_[i] = active_desc_idx;
  }

  if (sample_entries_.empty()) {
    MUX_ERROR("No sync sample found in stream");
    return false;
  }

  if (sample_entries_.size() > 1) {
    MUX_DEBUG("Multi-CVS stream: {} sample entries", sample_entries_.size());
    check_cmaf_invariants(sample_entries_);
  }

  return true;
}

bool Av2Muxer::attach_hdr_static_metadata(const OBUParser& parser, uint32_t desc_idx,
                                          const TemporalUnit* tu) {
  // clli/mdcv are optional, so unlike colr there is no fallback: a CVS whose own TU carries no
  // such metadata gets no box, rather than inheriting the one from another CVS.
  auto clli = tu ? extract_clli_info_from_tu(*tu) : extract_clli_info(parser);
  hdr_by_desc_[desc_idx].clli = clli;
  if (clli) {
    if (!writer_.add_clli(*clli, desc_idx)) return false;
    MUX_DEBUG("clli: max_cll={} max_fall={}", clli->max_content_light_level,
              clli->max_pic_average_light_level);
  } else {
    MUX_DEBUG("No HDR_CLL metadata found; omitting clli box");
  }
  auto mdcv = tu ? extract_mdcv_info_from_tu(*tu) : extract_mdcv_info(parser);
  hdr_by_desc_[desc_idx].mdcv = mdcv;
  if (mdcv) {
    if (!writer_.add_mdcv(*mdcv, desc_idx)) return false;
    MUX_DEBUG("mdcv: luminance {}..{}", mdcv->luminance_min, mdcv->luminance_max);
  } else {
    MUX_DEBUG("No HDR_MDCV metadata found; omitting mdcv box");
  }
  return true;
}

namespace {

std::string describe(const std::optional<ClliInfo>& c) {
  if (!c) return "none";
  return fmt::format("max_cll={} max_fall={}", c->max_content_light_level,
                     c->max_pic_average_light_level);
}

std::string describe(const std::optional<MdcvInfo>& m) {
  if (!m) return "none";
  return fmt::format("luminance {}..{}, white point ({}, {})", m->luminance_min, m->luminance_max,
                     m->white_point_chromaticity_x, m->white_point_chromaticity_y);
}

}  // namespace

void Av2Muxer::warn_if_hdr_differs_from_entry(const TemporalUnit& tu, uint32_t tu_index,
                                              uint32_t desc_idx) const {
  const auto it = hdr_by_desc_.find(desc_idx);
  if (it == hdr_by_desc_.end()) return;
  const auto clli = extract_clli_info_from_tu(tu);
  if (clli != it->second.clli) {
    MUX_WARN("TU {}: HDR_CLL metadata differs from the 'clli' box of sample entry {}, which this "
             "CVS shares (entry: {}; this CVS: {}). Keeping the entry's box.",
             tu_index, desc_idx, describe(it->second.clli), describe(clli));
  }
  const auto mdcv = extract_mdcv_info_from_tu(tu);
  if (mdcv != it->second.mdcv) {
    MUX_WARN("TU {}: HDR_MDCV metadata differs from the 'mdcv' box of sample entry {}, which this "
             "CVS shares (entry: {}; this CVS: {}). Keeping the entry's box.",
             tu_index, desc_idx, describe(it->second.mdcv), describe(mdcv));
  }
}

bool Av2Muxer::check_doh_lifter_supported(const OBUParser& parser) {
  // For multi-layer streams the lifter runs on the base extended layer only.
  // Multi-CVS non-monotonic streams are supported: the lifter is reset at each
  // CVS boundary (see compute_composition_offsets()).
  for (const auto& obu : parser.obus()) {
    if (obu->header().get_xlayer_id() != base_xlayer_id_) continue;
    if (obu->type() == OBUType::BRIDGE_FRAME) {
      MUX_ERROR("Non-monotonic stream contains a Bridge frame at OBU offset {}; its "
                "DispOrderHint is RefOrderHint[bridge_frame_ref_idx], which the v1 lifter "
                "cannot resolve without reference-state tracking.",
                static_cast<long long>(obu->position().start_pos));
      return false;
    }
    const FrameHeaderInfo* fh = frame_header_of(obu.get());
    if (!fh) continue;
    if (is_sef(obu->type()) && fh->derive_sef_order_hint == 1) {
      MUX_ERROR("Non-monotonic stream contains a derived-DOH SEF at OBU offset {} "
                "(derive_sef_order_hint=1); its order_hint comes from the reference "
                "buffer, which the v1 lifter cannot resolve.",
                static_cast<long long>(obu->position().start_pos));
      return false;
    }
  }
  return true;
}

bool Av2Muxer::write_tu(const TemporalUnit& tu, uint32_t tu_index, int32_t composition_offset) {
  std::vector<uint8_t> bytes;
  if (!assemble_sample_bytes(tu, bytes)) return false;
  uint32_t desc_idx = tu_desc_idx_[tu_index];
  return writer_.add_sample(bytes, strategy_.default_sample_duration, is_sync(tu_index),
                            composition_offset, desc_idx);
}

std::vector<int32_t> Av2Muxer::compute_composition_offsets(
    const OBUParser& parser, const std::vector<TemporalUnit>& tus, uint32_t start, uint32_t end) {
  std::vector<int32_t> offsets;
  if (!doh_lifter_) return offsets;
  offsets.reserve(end - start);
  const int64_t dur = static_cast<int64_t>(strategy_.default_sample_duration);
  const SequenceHeaderOBU* first_sh = find_first_sequence_header(parser);
  const AV2SequenceHeader* sh = &first_sh->sequence_header();

  for (uint32_t i = start; i < end; ++i) {
    int32_t off = 0;
    int64_t output_doh = -1;

    if (is_sync(i) && i > start) {
      if (const SequenceHeaderOBU* cvs_sh = find_sh_in_tu(tus[i], base_xlayer_id_)) {
        doh_lifter_->set_order_hint_bits(cvs_sh->sequence_header().inter_config.OrderHintBits);
        sh = &cvs_sh->sequence_header();
      }
    }

    // Feed only the base extended layer's frames to the lifter (sample has shared timing for all layers)
    for (const auto* obu : tus[i].obus()) {
      if (obu->header().get_xlayer_id() != base_xlayer_id_) continue;
      const FrameHeaderInfo* fh = frame_header_of(obu);
      if (!fh) continue;
      const int64_t doh = doh_lifter_->process(*obu, *fh, *sh, ref_buffer_);
      if (fh->is_output_frame) output_doh = doh;
    }

    if (output_doh >= 0) {
      const int64_t cts = output_doh * dur;
      const int64_t dts = static_cast<int64_t>(i - start) * dur;
      off = static_cast<int32_t>(cts - dts);
    }
    // Hidden-only TUs: leave CTS == DTS (off stays 0).
    offsets.push_back(off);
  }
  return offsets;
}

bool Av2Muxer::assemble_sample_bytes(const TemporalUnit& tu, std::vector<uint8_t>& out) {
  out.clear();
  const bool keep_td = !strategy_.drop_temporal_delimiters;
  const bool strip_config = !use_inband_;
  for (const auto* obu : tu.sample_obus(keep_td, strip_config)) {
    const auto& pos = obu->position();
    size_t total = pos.size_field_len + pos.header_len + pos.payload_size;
    size_t prev = out.size();
    out.resize(prev + total);

    input_ifs_.clear();
    input_ifs_.seekg(pos.start_pos);
    if (!input_ifs_.read(reinterpret_cast<char*>(out.data() + prev),
                         static_cast<std::streamsize>(total))) {
      MUX_ERROR("Failed to read {} bytes for OBU at offset {}", total,
                static_cast<long long>(pos.start_pos));
      return false;
    }
  }
  return true;
}

// A TU is a sync sample only if every extended layer of the active configuration (sub_xlayer_ids
// of the latest MSDO, else xlayers of the latest global LCR) has a coded frame in the TU and each
// layer present starts with a CLK (TemporalUnit::is_sync_sample). Without MSDO/global LCR the
// layers present in the TU define the set.
void Av2Muxer::compute_sync_flags(const OBUParser& parser) {
  std::set<uint8_t> required;
  const auto& tus = parser.temporal_units();
  sync_flags_.assign(tus.size(), false);
  for (size_t i = 0; i < tus.size(); ++i) {
    std::set<uint8_t> present;
    for (const BaseOBU* p : tus[i]) {
      if (p->type() == OBUType::MSDO) {
        if (const auto* msdo = dynamic_cast<const MSDOOBU*>(p)) {
          required.clear();
          for (const auto& s : msdo->streams()) required.insert(static_cast<uint8_t>(s.sub_xlayer_id));
        }
      } else if (p->type() == OBUType::LAYER_CONFIGURATION_RECORD) {
        const auto* lcr = dynamic_cast<const LayerConfigurationRecordOBU*>(p);
        if (lcr && lcr->is_global()) {
          required.clear();
          for (uint32_t x : lcr->xlayer_ids()) required.insert(static_cast<uint8_t>(x));
        }
      }
      if (is_tile_group(p->type()) || is_tip_frame(p->type()) || is_sef(p->type()) ||
          p->type() == OBUType::BRIDGE_FRAME) {
        present.insert(p->header().get_xlayer_id());
      }
    }
    bool all_present = true;
    for (uint8_t x : required) all_present = all_present && present.count(x) > 0;
    sync_flags_[i] = tus[i].is_sync_sample() && all_present;
    if (tus[i].is_sync_sample() && !all_present) {
      MUX_WARN("TU {} has a CLK but not every layer of the active configuration is present; "
               "not a sync sample", i);
    }
  }
}

// TODO: once the AV2 alpha information metadata OBU (METADATA_TYPE_ALPHA_INFORMATION) is defined
// and parsed, derive premultiplication mode and opaque/transparent values from that metadata and
// let --alpha-mode (and possible value options) only force or override them. Until then the CLI
// option is the only source of the premultiplication mode.
// No alpx is needed for in-place alpha (MSDO + atlas streams): their alpha is straight as defined
// in the AV2 spec. alpx is only for application-alpha streams.
bool Av2Muxer::add_alpha_info(const OBUParser& parser, uint32_t desc_idx) {
  if (strategy_.alpha_mode < 0) return true;

  // The alpha layer of the default pair (same view and atlas segment as the default texture layer).
  const DefaultPair dp = select_default_pair(collect_lcr_layers(parser));
  if (dp.alpha.empty()) {
    MUX_ERROR("--alpha-mode given but the default texture layer has no alpha layer "
              "(LCR auxiliary_type == ALPHA_AUX with the same view and atlas segment)");
    return false;
  }
  if (dp.alpha.size() > 1) {
    MUX_WARN("{} alpha layers in the default pair; alpx describes x{}", dp.alpha.size(),
             dp.alpha.front().first);
  }
  struct AlphaLayer {
    uint8_t xlayer_id;
    std::optional<uint32_t> full_range;
  };
  AlphaLayer alpha_layer{dp.alpha.front().first, std::nullopt};
  auto find_color = [&](uint8_t xid, const LayerConfigurationRecordOBU::XLayerInfo& xi) {
    if (xid == alpha_layer.xlayer_id && xi.color_info_present && !alpha_layer.full_range) {
      alpha_layer.full_range = xi.color_info.full_range_flag;
    }
  };
  for (const auto& obu : parser.obus()) {
    if (obu->type() != OBUType::LAYER_CONFIGURATION_RECORD) continue;
    const auto* lcr = dynamic_cast<const LayerConfigurationRecordOBU*>(obu.get());
    if (!lcr) continue;
    if (lcr->is_global()) {
      for (const auto& gp : lcr->global_payloads())
        find_color(static_cast<uint8_t>(gp.xlayer_id), gp.xlayer_info);
    } else {
      find_color(obu->header().get_xlayer_id(), lcr->local_xlayer_info());
    }
  }
  const std::optional<AlphaLayer> alpha = alpha_layer;

  // Layer-specific full_range: LCR colour info, else the layer's Content Interpretation OBU.
  std::optional<uint32_t> full_range = alpha->full_range;
  const AV2SequenceHeader* sh = nullptr;
  for (const auto& obu : parser.obus()) {
    if (obu->header().get_xlayer_id() != alpha->xlayer_id) continue;
    if (obu->type() == OBUType::SEQUENCE_HEADER && !sh) {
      if (const auto* p = dynamic_cast<const SequenceHeaderOBU*>(obu.get())) sh = &p->sequence_header();
    } else if (obu->type() == OBUType::CONTENT_INTERPRETATION && !full_range) {
      if (const auto* ci = dynamic_cast<const ContentInterpretationOBU*>(obu.get()))
        full_range = ci->full_range_flag();
    }
  }
  if (!sh) {
    MUX_ERROR("alpha layer x{} has no Sequence Header; cannot derive its bit depth",
              alpha->xlayer_id);
    return false;
  }
  if (!full_range) {
    MUX_ERROR("alpha layer x{}: full_range flag not signalled; refusing to guess", alpha->xlayer_id);
    return false;
  }
  if (*full_range == 0) {
    MUX_ERROR("alpha layer x{} is limited range; opaque/transparent values are not derived "
              "automatically. Not writing alpx.", alpha->xlayer_id);
    return false;
  }
  const uint32_t bit_depth = sh->BitDepth;
  if (bit_depth == 0 || bit_depth > 16) {
    MUX_ERROR("alpha layer x{}: unsupported BitDepth {}", alpha->xlayer_id, bit_depth);
    return false;
  }
  const uint16_t opaque = static_cast<uint16_t>((1u << bit_depth) - 1);
  return writer_.add_alpx(static_cast<uint8_t>(strategy_.alpha_mode), opaque, 0, desc_idx);
}

const SequenceHeaderOBU* Av2Muxer::find_first_sequence_header(const OBUParser& parser) {
  for (const auto& obu : parser.obus()) {
    if (obu->type() == OBUType::SEQUENCE_HEADER) {
      if (auto* sh = dynamic_cast<const SequenceHeaderOBU*>(obu.get())) return sh;
    }
  }
  return nullptr;
}

const SequenceHeaderOBU* Av2Muxer::find_sh_in_tu(const TemporalUnit& tu, uint32_t xlayer_id) {
  for (const BaseOBU* obu : tu.obus()) {
    if (obu->type() != OBUType::SEQUENCE_HEADER) continue;
    if (obu->header().get_xlayer_id() != xlayer_id) continue;
    if (auto* sh = dynamic_cast<const SequenceHeaderOBU*>(obu)) return sh;
  }
  return nullptr;
}

void Av2Muxer::check_cmaf_invariants(const std::vector<SampleEntryRecord>& entries) {
  const auto& first = entries.front().sh;
  bool color_warned = false;
  for (size_t i = 1; i < entries.size(); ++i) {
    const auto& e = entries[i].sh;
    if (e.seq_profile_idc != first.seq_profile_idc) {
      MUX_WARN("Sample entry {} has seq_profile_idc={} (first={}); players may not support "
               "switching profiles mid-stream.",
               i, e.seq_profile_idc, first.seq_profile_idc);
    }
    if (e.still_picture != first.still_picture) {
      MUX_WARN("Sample entry {} has still_picture={} (first={})", i, e.still_picture,
                first.still_picture);
    }
    if (e.seq_level_idx != first.seq_level_idx) {
      MUX_WARN("Sample entry {} has seq_level_idx={} (first={})", i, e.seq_level_idx,
                first.seq_level_idx);
    }
    if (e.seq_tier != first.seq_tier) {
      MUX_WARN("Sample entry {} has seq_tier={} (first={})", i, e.seq_tier, first.seq_tier);
    }
    if (e.seq_initial_display_delay_minus_1 != first.seq_initial_display_delay_minus_1) {
      MUX_WARN("Sample entry {} has seq_initial_display_delay_minus_1={} (first={})", i,
                e.seq_initial_display_delay_minus_1, first.seq_initial_display_delay_minus_1);
    }
    if (!color_warned && entries[i].colr.has_value() != entries.front().colr.has_value()) {
      MUX_WARN("Sample entry {} colr presence differs from first sample entry", i);
      color_warned = true;
    } else if (!color_warned && entries[i].colr && entries.front().colr) {
      const auto& c0 = *entries.front().colr;
      const auto& ci = *entries[i].colr;
      if (c0.colour_primaries != ci.colour_primaries ||
          c0.transfer_characteristics != ci.transfer_characteristics ||
          c0.matrix_coefficients != ci.matrix_coefficients ||
          c0.full_range_flag != ci.full_range_flag) {
        MUX_WARN("Sample entry {} colr/nclx differs from first sample entry", i);
        color_warned = true;
      }
    }
  }
}

void log_stream_summary(const OBUParser& parser) {
  const auto stats = parser.get_statistics();
  MUX_DEBUG("Stream summary:");
  MUX_DEBUG("  OBUs: {} ({} bytes)", stats.total_obus, stats.total_bytes);
  MUX_DEBUG("  Sequence headers: {}{}", stats.sequence_headers.count,
            stats.sequence_headers.has_changes ? " (with changes)" : " (identical)");
  MUX_DEBUG("  TDs: {}", stats.temporal.td_count);
  MUX_DEBUG("  Frames: {} ({} key)", stats.frames.total_frames, stats.frames.keyframe_count);
  MUX_DEBUG("  Single layer: {}", stats.layers.is_single_layer ? "yes" : "no");
  MUX_DEBUG("  CI timing_info: {}",
            stats.content_interpretation.has_timing_info ? "present" : "absent");

  size_t sync_count = 0;
  for (const auto& tu : parser.temporal_units()) {
    if (tu.is_sync_sample()) sync_count++;
  }
  MUX_DEBUG("  TUs: {} ({} sync samples)", parser.temporal_units().size(), sync_count);
}

}  // namespace av2_obu
