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
#include <optional>
#include <string>

namespace av2_obu {

class OBUParser;
class TemporalUnit;

// CICP color metadata for the ISOBMFF 'colr' / nclx box.
struct ColrInfo {
  uint32_t colour_primaries;
  uint32_t transfer_characteristics;
  uint32_t matrix_coefficients;
  uint32_t full_range_flag;  // 0 or 1
};

// Search order: CI OBU > LCR (lowest xlayer with color info) > OPS.
// Returns nullopt if no source carries color metadata.
std::optional<ColrInfo> extract_colr_info(const OBUParser& parser);

// Same search order as extract_colr_info(), scoped to a single TU's OBUs.
// Used to pick colr for a new sample entry created at a CVS boundary.
std::optional<ColrInfo> extract_colr_info_from_tu(const TemporalUnit& tu);

// Content light level for the ISOBMFF 'clli' box, copied verbatim from METADATA_TYPE_HDR_CLL.
struct ClliInfo {
  uint16_t max_content_light_level;
  uint16_t max_pic_average_light_level;
};

// Mastering display colour volume for the ISOBMFF 'mdcv' box, copied verbatim from
// METADATA_TYPE_HDR_MDCV (already in SMPTE ST 2086 integer units). The order of the primaries is
// not normative in AV2 and is not changed.
struct MdcvInfo {
  uint16_t primary_chromaticity_x[3];
  uint16_t primary_chromaticity_y[3];
  uint16_t white_point_chromaticity_x;
  uint16_t white_point_chromaticity_y;
  uint32_t luminance_max;
  uint32_t luminance_min;
};

inline bool operator==(const ClliInfo& a, const ClliInfo& b) {
  return a.max_content_light_level == b.max_content_light_level &&
         a.max_pic_average_light_level == b.max_pic_average_light_level;
}

inline bool operator!=(const ClliInfo& a, const ClliInfo& b) { return !(a == b); }

inline bool operator==(const MdcvInfo& a, const MdcvInfo& b) {
  for (int i = 0; i < 3; i++) {
    if (a.primary_chromaticity_x[i] != b.primary_chromaticity_x[i] ||
        a.primary_chromaticity_y[i] != b.primary_chromaticity_y[i]) {
      return false;
    }
  }
  return a.white_point_chromaticity_x == b.white_point_chromaticity_x &&
         a.white_point_chromaticity_y == b.white_point_chromaticity_y &&
         a.luminance_max == b.luminance_max && a.luminance_min == b.luminance_min;
}

inline bool operator!=(const MdcvInfo& a, const MdcvInfo& b) { return !(a == b); }

// The HDR_CLL / HDR_MDCV unit in effect at the end of the stream, or nullopt if none is. A
// later unit of the same type supersedes an earlier one, and a cancelling unit clears it.
std::optional<ClliInfo> extract_clli_info(const OBUParser& parser);
std::optional<MdcvInfo> extract_mdcv_info(const OBUParser& parser);

// Same, scoped to a single TU's OBUs. Used at a CVS boundary, where the metadata belongs to
// that CVS rather than to whatever the file happened to carry first.
std::optional<ClliInfo> extract_clli_info_from_tu(const TemporalUnit& tu);
std::optional<MdcvInfo> extract_mdcv_info_from_tu(const TemporalUnit& tu);

// Resolves a CICP profile name (e.g. "bt709") to its ColrInfo. nullopt for unknown names
std::optional<ColrInfo> colr_profile_by_name(const std::string& name);

// Comma-separated list of profile names recognised by colr_profile_by_name().
std::string supported_colr_profile_names();

}  // namespace av2_obu
