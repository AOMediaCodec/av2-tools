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
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "av2_codec_config.h"
#include "colr_info.h"
#include "display_order_lifter.h"
#include "mp4_writer.h"
#include "mux_strategy.h"
#include "ref_frame_buffer.h"

namespace av2_obu {

class OBUParser;
class TemporalUnit;
class SequenceHeaderOBU;
class BaseOBU;

// One entry per distinct av2C configuration (CVS) observed in the stream.
struct SampleEntryRecord {
  OutOfBandAV2CodecConfigurationBox av2c;
  AV2SequenceHeader sh{};
  std::optional<ColrInfo> colr;
  uint32_t desc_idx = 0;  // 1-based index assigned by Mp4Writer
  std::vector<uint8_t> config_obu_bytes;  // serialized, for equality checks
};

// Drives mux of one elementary AV2 bitstream into one ISOBMFF .mp4.
class Av2Muxer {
public:
  Av2Muxer(const std::string& input_path, const MuxStrategy& strategy);

  bool package(const OBUParser& parser, const std::string& output_path);

private:
  bool setup_video_track(const OBUParser& parser);
  // Attaches 'clli' / 'mdcv' to a sample entry. With tu (the first TU of a CVS) only that TU is
  // searched, so the entry describes that CVS; without it the whole stream is searched.
  // Absent metadata is not an error; the boxes are simply omitted.
  bool attach_hdr_static_metadata(const OBUParser& parser, uint32_t desc_idx,
                                  const TemporalUnit* tu = nullptr);
  // Warns when the CVS starting at this TU carries clli/mdcv metadata that differs from the boxes
  // already written to the sample entry it shares. The entry is kept as is.
  void warn_if_hdr_differs_from_entry(const TemporalUnit& tu, uint32_t tu_index,
                                      uint32_t desc_idx) const;
  bool check_doh_lifter_supported(const OBUParser& parser);
  bool write_tu(const TemporalUnit& tu, uint32_t tu_index, int32_t composition_offset);
  bool assemble_sample_bytes(const TemporalUnit& tu, std::vector<uint8_t>& out);
  std::vector<int32_t> compute_composition_offsets(const OBUParser& parser,
                                                   const std::vector<TemporalUnit>& tus,
                                                   uint32_t start, uint32_t end);

  static const SequenceHeaderOBU* find_first_sequence_header(const OBUParser& parser);
  // Writes 'alpx' when --alpha-mode is set. Returns false on error (e.g. no alpha layer,
  // limited-range alpha).
  void compute_sync_flags(const OBUParser& parser);
  bool is_sync(size_t tu_index) const { return tu_index < sync_flags_.size() && sync_flags_[tu_index]; }
  bool add_alpha_info(const OBUParser& parser, uint32_t desc_idx);
  static const SequenceHeaderOBU* find_sh_in_tu(const TemporalUnit& tu, uint32_t xlayer_id);
  static void check_cmaf_invariants(const std::vector<SampleEntryRecord>& entries);

  std::string input_path_;
  MuxStrategy strategy_;
  std::ifstream input_ifs_;
  Mp4Writer writer_;
  std::unique_ptr<DisplayOrderLifter> doh_lifter_;
  RefFrameBuffer ref_buffer_;
  std::optional<ColrInfo> last_colr_;

  // One entry per distinct av2C configuration (CVS) registered with the writer.
  std::vector<SampleEntryRecord> sample_entries_;

  // The clli/mdcv values written to each sample entry, by desc_idx.
  struct HdrBoxes {
    std::optional<ClliInfo> clli;
    std::optional<MdcvInfo> mdcv;
  };
  std::map<uint32_t, HdrBoxes> hdr_by_desc_;

  // Maps TU index -> desc_idx, populated during setup_video_track().
  std::vector<uint32_t> tu_desc_idx_;

  // Sync sample decision per TU (see compute_sync_flags).
  std::vector<bool> sync_flags_;

  bool use_inband_ = false;

  // Lowest non-global obu_xlayer_id among frame OBUs (all layers share timing info)
  uint32_t base_xlayer_id_ = 0;
};

void log_stream_summary(const class OBUParser& parser);

}  // namespace av2_obu
