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
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <av2_obu/core/av2_types.h>
#include <av2_obu/core/bitstream_reader.h>

namespace av2_obu {

// Metadata Unit that contains metadata unit header and payload
// This class is used by both MetadataOBU and MetadataGroupOBU
class MetadataUnit {
public:
  MetadataUnit() = default;

  // Parse simple metadata unit header. obu_xlayer_id / obu_mlayer_id come from the OBU header and
  // are needed for layer addressing (muh_layer_idc).
  bool parse_simple_header(BitstreamReader& br, uint32_t obu_xlayer_id, uint32_t obu_mlayer_id);

  // Parse metadata group unit header
  bool parse_group_header(BitstreamReader& br, uint32_t obu_xlayer_id, uint32_t obu_mlayer_id);

  // Parse metadata_unit payload.
  // short_payload_size is metadataPayloadSize of an OBU_METADATA_SHORT; 0 for
  // OBU_METADATA_GROUP, which signals it in muh_payload_size.
  bool parse_payload(BitstreamReader& br, uint32_t short_payload_size = 0);

  void dump() const;
  nlohmann::ordered_json to_json() const;

  // Getters
  MetadataType get_metadata_type() const { return to_metadata_type(metadata_type_); }
  uint32_t get_header_size() const { return muh_header_size_; }
  bool is_cancelled() const { return muh_cancel_flag_ != 0; }
  uint32_t get_payload_size() const { return muh_payload_size_; }
  uint32_t get_layer_idc() const { return muh_layer_idc_; }
  uint32_t get_persistence_idc() const { return muh_persistence_idc_; }
  uint32_t get_priority() const { return muh_priority_; }

  // HDR_CLL payload
  uint16_t get_max_cll() const { return max_cll_; }
  uint16_t get_max_fall() const { return max_fall_; }

  // HDR_MDCV payload
  uint16_t get_primary_chromaticity_x(int i) const { return primary_chromaticity_x_[i]; }
  uint16_t get_primary_chromaticity_y(int i) const { return primary_chromaticity_y_[i]; }
  uint16_t get_white_point_chromaticity_x() const { return white_point_chromaticity_x_; }
  uint16_t get_white_point_chromaticity_y() const { return white_point_chromaticity_y_; }
  uint32_t get_luminance_max() const { return luminance_max_; }
  uint32_t get_luminance_min() const { return luminance_min_; }

  // True when the unit is addressed to extended layer x / embedded layer m by muh_layer_idc,
  // muh_xlayer_map and muh_mlayer_map. Persistence and the operating point are not considered;
  // LAYER_UNSPECIFIED is never addressed (it is determined by external means).
  bool applies_to_layer(uint32_t x, uint32_t m) const;

  // Metadata alpha information (valid for ALPHA_INFORMATION units that are not cancelled)
  struct AlphaInformation {
    uint32_t use_idc = 0;  // ai_alpha_use_idc
    // False when use_idc is reserved (> ALPHA_UNSPECIFIED): nothing else is parsed then
    bool parsed_params = false;
    bool simple_flag = false;
    uint32_t value_length_minus_1 = 0;
    bool bitdepth_msb_align_flag = false;
    uint32_t clip_idc = 0;
    bool incr_flag = false;
    uint32_t transparent_value = 0;
    uint32_t signaled_opaque_value = 0;  // only meaningful when !simple_flag
    bool native_color_domain_flag = false;
    uint32_t color_range = 0;
    uint32_t color_primaries = 0;
    uint32_t transfer_characteristics = 0;
    uint32_t matrix_coefficients = 0;

    // ai_alpha_opaque_value; in simple mode it is inferred from the bit depth of the alpha layer
    uint32_t opaque_value(uint32_t alpha_bit_depth) const {
      return simple_flag ? ((1u << alpha_bit_depth) - 1) : signaled_opaque_value;
    }
  };
  const AlphaInformation& get_alpha_information() const { return alpha_; }

  // USER_DATA_UNREGISTERED payload
  const std::array<uint8_t, 16>& get_user_data_uuid() const { return uuid_iso_iec_11578_; }
  const std::vector<uint8_t>& get_user_data_payload_bytes() const {
    return user_data_payload_bytes_;
  }

private:
  // Metadata unit header fields
  uint32_t metadata_type_ = 0;
  uint32_t muh_header_size_ = 0;  // 1 for simple, actual size for group
  uint32_t muh_cancel_flag_ = 0;
  uint32_t muh_payload_size_ = 0;  // 0 for simple (not signaled)
  uint32_t obu_xlayer_id_ = 0;  // from the enclosing OBU header
  uint32_t obu_mlayer_id_ = 0;
  uint32_t muh_layer_idc_ = 0;
  uint32_t muh_persistence_idc_ = 0;
  uint32_t muh_priority_ = 0;  // 0 for simple
  uint32_t muh_reserved_zero_2bits_ = 0;
  uint32_t muh_xlayer_map_ = 0;  // 0 for simple
  std::vector<uint8_t> muh_mlayer_maps_;
  std::vector<uint8_t> muh_header_extension_bytes_;

  // metadataPayloadSize used to bound the payload parse (group or short OBU)
  uint32_t metadata_payload_size_ = 0;

  // Metadata payload fields
  // HDR_CLL (Content Light Level)
  uint16_t max_cll_ = 0;
  uint16_t max_fall_ = 0;

  // HDR_MDCV (Mastering Display Color Volume)
  std::array<uint16_t, 3> primary_chromaticity_x_ = {0, 0, 0};
  std::array<uint16_t, 3> primary_chromaticity_y_ = {0, 0, 0};
  uint16_t white_point_chromaticity_x_ = 0;
  uint16_t white_point_chromaticity_y_ = 0;
  uint32_t luminance_max_ = 0;
  uint32_t luminance_min_ = 0;

  // ITUT_T35
  uint8_t itu_t_t35_country_code_ = 0;
  uint8_t itu_t_t35_country_code_extension_byte_ = 0;
  uint16_t itu_t_t35_terminal_provider_code_ = 0;  // For USA/Canada
  std::vector<uint8_t> itu_t_t35_payload_bytes_;

  // TIMECODE
  uint8_t counting_type_ = 0;
  uint8_t full_timestamp_flag_ = 0;
  uint8_t discontinuity_flag_ = 0;
  uint8_t cnt_dropped_flag_ = 0;
  uint16_t n_frames_ = 0;
  uint8_t seconds_value_ = 0;
  uint8_t minutes_value_ = 0;
  uint8_t hours_value_ = 0;
  uint8_t seconds_flag_ = 0;
  uint8_t minutes_flag_ = 0;
  uint8_t hours_flag_ = 0;
  uint8_t time_offset_length_ = 0;
  uint32_t time_offset_value_ = 0;

  // HASH (decoded frame hash)
  uint8_t hash_type_ = 0;
  uint8_t per_plane_ = 0;
  uint8_t has_grain_ = 0;
  uint8_t is_monochrome_ = 0;
  uint8_t hash_reserved_ = 0;
  std::vector<std::array<uint8_t, 16>> hashes_;  // Each hash is 16 bytes (frame_hash or plane_hash)

  // ICC_PROFILE
  std::vector<uint8_t> icc_profile_data_payload_bytes_;

  // SCAN_TYPE
  uint8_t mps_pic_struct_type_ = 0;
  uint8_t mps_source_scan_type_idc_ = 0;
  uint8_t mps_duplicate_flag_ = 0;

  // ALPHA_INFORMATION
  AlphaInformation alpha_;

  // USER_DATA_UNREGISTERED
  bool user_data_uuid_present_ = false;  // false when the payload was too short for the UUID
  std::array<uint8_t, 16> uuid_iso_iec_11578_ = {};
  std::vector<uint8_t> user_data_payload_bytes_;

  // TEMPORAL_POINT_INFO
  uint8_t frame_presentation_time_length_minus_1_ = 0;
  uint32_t frame_presentation_time_ = 0;

  // BANDING_HINTS
  struct BandingComponentInfo {
    uint8_t banding_in_component_present_flag = 0;
    uint8_t max_band_width_minus_4 = 0;
    uint8_t max_band_step_minus_1 = 0;
  };

  uint8_t coding_banding_present_flag_ = 0;
  uint8_t source_banding_present_flag_ = 0;
  uint8_t banding_hints_flag_ = 0;
  uint8_t three_color_components_ = 0;
  std::vector<BandingComponentInfo> banding_components_;
  uint8_t band_units_information_present_flag_ = 0;
  uint8_t num_band_units_rows_minus_1_ = 0;
  uint8_t num_band_units_cols_minus_1_ = 0;
  uint8_t varying_size_band_units_flag_ = 0;
  uint8_t band_block_in_luma_samples_ = 0;
  std::vector<uint8_t> vert_size_in_band_blocks_minus_1_;
  std::vector<uint8_t> horz_size_in_band_blocks_minus_1_;
  std::vector<std::vector<uint8_t>> banding_in_band_unit_present_flags_;  // 2D array [rows][cols]
};

}  // namespace av2_obu
