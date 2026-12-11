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

#include <spdlog/spdlog.h>
#include <av2_obu/core/logging.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>

#include <av2_obu/obus/metadata_unit.h>

namespace av2_obu {

namespace {
// 8-4-4-4-12 hex form of a UUID
std::string uuid_to_string(const std::array<uint8_t, 16>& u) {
  char buf[37];
  snprintf(buf, sizeof(buf),
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2],
           u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
  return buf;
}
}  // namespace

bool MetadataUnit::parse_simple_header(BitstreamReader& br, uint32_t obu_xlayer_id,
                                       uint32_t obu_mlayer_id) {
  obu_xlayer_id_ = obu_xlayer_id;
  obu_mlayer_id_ = obu_mlayer_id;

  // Parse short metadata unit header
  muh_layer_idc_ = static_cast<uint8_t>(br.read_bits(3));
  muh_cancel_flag_ = static_cast<uint8_t>(br.read_bits(1));
  muh_persistence_idc_ = static_cast<uint8_t>(br.read_bits(3));
  metadata_type_ = br.read_leb128();

  // Simple header has implicit values
  muh_header_size_ = 1;
  muh_payload_size_ = 0;  // Not signaled
  muh_priority_ = 0;      // Default

  LIB_DEBUG("  MetadataUnit (simple header):");
  LIB_DEBUG("    muh_layer_idc: {}", muh_layer_idc_);
  LIB_DEBUG("    muh_cancel_flag: {}", muh_cancel_flag_);
  LIB_DEBUG("    muh_persistence_idc: {}", muh_persistence_idc_);
  LIB_DEBUG("    metadata_type: {} ({})", metadata_type_, to_string(get_metadata_type()));

  return true;
}

bool MetadataUnit::applies_to_layer(uint32_t x, uint32_t m) const {
  const bool global_obu = (obu_xlayer_id_ == 31);  // GLOBAL_XLAYER_ID
  switch (muh_layer_idc_) {
    case static_cast<uint32_t>(LayerIdc::LAYER_GLOBAL):
      // all layers if obu_xlayer_id is GLOBAL_XLAYER_ID, else layers with matching obu_xlayer_id
      return global_obu || x == obu_xlayer_id_;
    case static_cast<uint32_t>(LayerIdc::LAYER_CURRENT):
      return x == obu_xlayer_id_ && m == obu_mlayer_id_;
    case static_cast<uint32_t>(LayerIdc::LAYER_VALUES): {
      if (m > 7) {
        return false;  // muh_mlayer_map is 8 bits
      }
      if (!global_obu) {
        return x == obu_xlayer_id_ && !muh_mlayer_maps_.empty() &&
               ((muh_mlayer_maps_[0] >> m) & 1);
      }
      if (x >= 31 || !((muh_xlayer_map_ >> x) & 1)) {
        return false;
      }
      // One muh_mlayer_map per set bit of muh_xlayer_map, in increasing order of x
      size_t idx = 0;
      for (uint32_t n = 0; n < x; n++) {
        if ((muh_xlayer_map_ >> n) & 1) {
          idx++;
        }
      }
      return idx < muh_mlayer_maps_.size() && ((muh_mlayer_maps_[idx] >> m) & 1);
    }
    default:  // LAYER_UNSPECIFIED and reserved values
      return false;
  }
}

bool MetadataUnit::parse_group_header(BitstreamReader& br, uint32_t obu_xlayer_id,
                                      uint32_t obu_mlayer_id) {
  obu_xlayer_id_ = obu_xlayer_id;
  obu_mlayer_id_ = obu_mlayer_id;

  // Parse metadata group unit header
  metadata_type_ = br.read_leb128();

  uint8_t header_byte = static_cast<uint8_t>(br.read_bits(8));
  muh_header_size_ = (header_byte >> 1) & 0x7F;
  muh_cancel_flag_ = header_byte & 0x1;

  uint32_t headerRemainingBytes = muh_header_size_;

  LIB_DEBUG("  MetadataUnit (group header):");
  LIB_DEBUG("    metadata_type: {} ({})", metadata_type_, to_string(get_metadata_type()));
  LIB_DEBUG("    muh_header_size: {}", muh_header_size_);
  LIB_DEBUG("    muh_cancel_flag: {}", muh_cancel_flag_);

  if (!muh_cancel_flag_) {
    // Read muh_payload_size
    uint32_t payload_size_start = br.bits_read();
    muh_payload_size_ = br.read_leb128();
    uint32_t payload_size_end = br.bits_read();
    uint32_t leb128Bytes = (payload_size_end - payload_size_start) / 8;
    headerRemainingBytes -= leb128Bytes;

    // Read layer_idc (3), persistence_idc (3), priority high (2)
    uint8_t byte2 = static_cast<uint8_t>(br.read_bits(8));
    muh_layer_idc_ = (byte2 >> 5) & 0x7;
    muh_persistence_idc_ = (byte2 >> 2) & 0x7;
    uint32_t priority_high = byte2 & 0x3;

    // Read priority low (6), reserved (2)
    uint8_t byte3 = static_cast<uint8_t>(br.read_bits(8));
    uint32_t priority_low = (byte3 >> 2) & 0x3F;
    muh_priority_ = (priority_high << 6) | priority_low;
    muh_reserved_zero_2bits_ = byte3 & 0x3;

    headerRemainingBytes -= 2;

    LIB_DEBUG("    muh_payload_size: {}", muh_payload_size_);
    LIB_DEBUG("    muh_layer_idc: {}", muh_layer_idc_);
    LIB_DEBUG("    muh_persistence_idc: {}", muh_persistence_idc_);
    LIB_DEBUG("    muh_priority: {}", muh_priority_);

    // Handle layer mapping
    if (muh_layer_idc_ == static_cast<uint32_t>(LayerIdc::LAYER_VALUES)) {
      if (obu_xlayer_id == 31) {
        muh_xlayer_map_ = static_cast<uint32_t>(br.read_bits(32));
        headerRemainingBytes -= 4;

        LIB_DEBUG("    muh_xlayer_map: 0x{:08X}", muh_xlayer_map_);

        for (uint32_t n = 0; n < 31; n++) {
          if (muh_xlayer_map_ & (0x1 << n)) {
            uint8_t mlayer_map = static_cast<uint8_t>(br.read_bits(8));
            muh_mlayer_maps_.push_back(mlayer_map);
            headerRemainingBytes -= 1;
          }
        }
      } else {
        uint8_t mlayer_map = static_cast<uint8_t>(br.read_bits(8));
        muh_mlayer_maps_.push_back(mlayer_map);
        headerRemainingBytes -= 1;
      }
    }
  }

  // Read remaining header extension bytes
  for (uint32_t j = 0; j < headerRemainingBytes; j++) {
    uint8_t ext_byte = static_cast<uint8_t>(br.read_bits(8));
    muh_header_extension_bytes_.push_back(ext_byte);
  }

  if (!muh_header_extension_bytes_.empty()) {
    LIB_DEBUG("    Read {} header extension bytes", muh_header_extension_bytes_.size());
  }

  return true;
}

bool MetadataUnit::parse_payload(BitstreamReader& br, uint32_t short_payload_size) {
  MetadataType type = get_metadata_type();
  LIB_DEBUG("  Parsing metadata_unit payload for type: {}", to_string(type));

  // Group OBU: signalled as muh_payload_size. Short OBU: derived by the caller.
  metadata_payload_size_ = (muh_payload_size_ > 0) ? muh_payload_size_ : short_payload_size;

  // Track position to consume metadata_unit_remaining_bit later
  uint32_t start_bit_pos = 0;
  bool has_payload_size = (metadata_payload_size_ > 0);

  if (has_payload_size) {
    start_bit_pos = static_cast<uint32_t>(br.bits_read());
    LIB_DEBUG("    Payload size: {} bytes ({} bits)", metadata_payload_size_,
              metadata_payload_size_ * 8);
  }

  switch (type) {
    case MetadataType::HDR_CLL:
      LIB_DEBUG("    Parsing HDR_CLL metadata");
      max_cll_ = static_cast<uint16_t>(br.read_bits(16));
      max_fall_ = static_cast<uint16_t>(br.read_bits(16));
      LIB_DEBUG("      max_cll: {}", max_cll_);
      LIB_DEBUG("      max_fall: {}", max_fall_);
      break;

    case MetadataType::HDR_MDCV:
      LIB_DEBUG("    Parsing HDR_MDCV metadata");
      for (int i = 0; i < 3; i++) {
        primary_chromaticity_x_[i] = static_cast<uint16_t>(br.read_bits(16));
        primary_chromaticity_y_[i] = static_cast<uint16_t>(br.read_bits(16));
      }
      white_point_chromaticity_x_ = static_cast<uint16_t>(br.read_bits(16));
      white_point_chromaticity_y_ = static_cast<uint16_t>(br.read_bits(16));
      luminance_max_ = static_cast<uint32_t>(br.read_bits(32));
      luminance_min_ = static_cast<uint32_t>(br.read_bits(32));

      LIB_DEBUG("      primary_chromaticity (G): ({}, {})", primary_chromaticity_x_[0],
                    primary_chromaticity_y_[0]);
      LIB_DEBUG("      primary_chromaticity (B): ({}, {})", primary_chromaticity_x_[1],
                    primary_chromaticity_y_[1]);
      LIB_DEBUG("      primary_chromaticity (R): ({}, {})", primary_chromaticity_x_[2],
                    primary_chromaticity_y_[2]);
      LIB_DEBUG("      white_point_chromaticity: ({}, {})", white_point_chromaticity_x_,
                    white_point_chromaticity_y_);
      LIB_DEBUG("      luminance_max: {}", luminance_max_);
      LIB_DEBUG("      luminance_min: {}", luminance_min_);

      // Out-of-range values mean unknown or unspecified, not non-conformant: warn only.
      for (int i = 0; i < 3; i++) {
        if (primary_chromaticity_x_[i] < 5 || primary_chromaticity_x_[i] > 37000) {
          LIB_WARN("    primary_chromaticity_x[{}] = {} is outside the valid range 5..37000; "
                   "treated as unknown or unspecified",
                   i, primary_chromaticity_x_[i]);
        }
        if (primary_chromaticity_y_[i] < 5 || primary_chromaticity_y_[i] > 42000) {
          LIB_WARN("    primary_chromaticity_y[{}] = {} is outside the valid range 5..42000; "
                   "treated as unknown or unspecified",
                   i, primary_chromaticity_y_[i]);
        }
      }
      if (white_point_chromaticity_x_ < 5 || white_point_chromaticity_x_ > 37000) {
        LIB_WARN("    white_point_chromaticity_x = {} is outside the valid range 5..37000; "
                 "treated as unknown or unspecified",
                 white_point_chromaticity_x_);
      }
      if (white_point_chromaticity_y_ < 5 || white_point_chromaticity_y_ > 42000) {
        LIB_WARN("    white_point_chromaticity_y = {} is outside the valid range 5..42000; "
                 "treated as unknown or unspecified",
                 white_point_chromaticity_y_);
      }
      if (luminance_max_ < 50000 || luminance_max_ > 100000000) {
        LIB_WARN("    luminance_max = {} is outside the valid range 50000..100000000; "
                 "treated as unknown or unspecified",
                 luminance_max_);
      }
      if (luminance_min_ < 1 || luminance_min_ > 50000) {
        LIB_WARN("    luminance_min = {} is outside the valid range 1..50000; "
                 "treated as unknown or unspecified",
                 luminance_min_);
      }
      // Conformance requires luminance_min != 50000 when luminance_max == 50000.
      if (luminance_max_ == 50000 && luminance_min_ == 50000) {
        LIB_WARN("    luminance_max and luminance_min are both 50000, which the spec forbids "
                 "as a requirement of bitstream conformance");
      }
      break;

    case MetadataType::ITUT_T35:
      LIB_DEBUG("    Parsing ITUT_T35 metadata");
      {
        itu_t_t35_country_code_ = static_cast<uint8_t>(br.read_bits(8));
        LIB_DEBUG("      itu_t_t35_country_code: 0x{:02x}", itu_t_t35_country_code_);

        uint32_t payload_bytes_remaining = 0;
        if (has_payload_size) {
          payload_bytes_remaining = metadata_payload_size_ - 1;  // Minus country_code byte
        }

        if (itu_t_t35_country_code_ == 0xFF) {
          itu_t_t35_country_code_extension_byte_ = static_cast<uint8_t>(br.read_bits(8));
          LIB_DEBUG("      itu_t_t35_country_code_extension_byte: 0x{:02x}",
                        itu_t_t35_country_code_extension_byte_);
          if (payload_bytes_remaining > 0) {
            payload_bytes_remaining--;
          }
        }

        // For USA (0xB5) and Canada (0x20), parse terminal_provider_code
        if ((itu_t_t35_country_code_ == 0xB5 || itu_t_t35_country_code_ == 0x20) &&
            payload_bytes_remaining >= 2) {
          uint8_t provider_high = static_cast<uint8_t>(br.read_bits(8));
          uint8_t provider_low = static_cast<uint8_t>(br.read_bits(8));
          itu_t_t35_terminal_provider_code_ =
            (static_cast<uint16_t>(provider_high) << 8) | provider_low;
          LIB_DEBUG("      itu_t_t35_terminal_provider_code: 0x{:04x}",
                        itu_t_t35_terminal_provider_code_);
          payload_bytes_remaining -= 2;
        }

        // Read remaining payload bytes
        if (has_payload_size && payload_bytes_remaining > 0) {
          itu_t_t35_payload_bytes_.clear();
          for (uint32_t i = 0; i < payload_bytes_remaining; i++) {
            itu_t_t35_payload_bytes_.push_back(static_cast<uint8_t>(br.read_bits(8)));
          }
          LIB_DEBUG("      itu_t_t35_payload_bytes: {} bytes", itu_t_t35_payload_bytes_.size());
        } else if (!has_payload_size) {
          // Without known payload size, we can't safely read the rest
          LIB_DEBUG("      itu_t_t35_payload_bytes: (size unknown, not parsed)");
        }
      }
      break;

    case MetadataType::TIMECODE:
      LIB_DEBUG("    Parsing TIMECODE metadata");
      counting_type_ = static_cast<uint8_t>(br.read_bits(5));
      full_timestamp_flag_ = static_cast<uint8_t>(br.read_bits(1));
      discontinuity_flag_ = static_cast<uint8_t>(br.read_bits(1));
      cnt_dropped_flag_ = static_cast<uint8_t>(br.read_bits(1));
      n_frames_ = static_cast<uint16_t>(br.read_bits(9));

      LIB_DEBUG("      counting_type: {}", int(counting_type_));
      LIB_DEBUG("      full_timestamp_flag: {}", int(full_timestamp_flag_));
      LIB_DEBUG("      discontinuity_flag: {}", int(discontinuity_flag_));
      LIB_DEBUG("      cnt_dropped_flag: {}", int(cnt_dropped_flag_));
      LIB_DEBUG("      n_frames: {}", n_frames_);

      if (full_timestamp_flag_) {
        seconds_value_ = static_cast<uint8_t>(br.read_bits(6));
        minutes_value_ = static_cast<uint8_t>(br.read_bits(6));
        hours_value_ = static_cast<uint8_t>(br.read_bits(5));
        LIB_DEBUG("      seconds_value: {}", int(seconds_value_));
        LIB_DEBUG("      minutes_value: {}", int(minutes_value_));
        LIB_DEBUG("      hours_value: {}", int(hours_value_));
      } else {
        seconds_flag_ = static_cast<uint8_t>(br.read_bits(1));
        LIB_DEBUG("      seconds_flag: {}", int(seconds_flag_));
        if (seconds_flag_) {
          seconds_value_ = static_cast<uint8_t>(br.read_bits(6));
          minutes_flag_ = static_cast<uint8_t>(br.read_bits(1));
          LIB_DEBUG("      seconds_value: {}", int(seconds_value_));
          LIB_DEBUG("      minutes_flag: {}", int(minutes_flag_));
          if (minutes_flag_) {
            minutes_value_ = static_cast<uint8_t>(br.read_bits(6));
            hours_flag_ = static_cast<uint8_t>(br.read_bits(1));
            LIB_DEBUG("      minutes_value: {}", int(minutes_value_));
            LIB_DEBUG("      hours_flag: {}", int(hours_flag_));
            if (hours_flag_) {
              hours_value_ = static_cast<uint8_t>(br.read_bits(5));
              LIB_DEBUG("      hours_value: {}", int(hours_value_));
            }
          }
        }
      }

      time_offset_length_ = static_cast<uint8_t>(br.read_bits(5));
      LIB_DEBUG("      time_offset_length: {}", int(time_offset_length_));
      if (time_offset_length_ > 0) {
        time_offset_value_ = static_cast<uint32_t>(br.read_bits(time_offset_length_));
        LIB_DEBUG("      time_offset_value: {}", time_offset_value_);
      }
      break;

    case MetadataType::BANDING_HINTS:
      LIB_DEBUG("    Parsing BANDING_HINTS metadata");
      {
        coding_banding_present_flag_ = static_cast<uint8_t>(br.read_bits(1));
        source_banding_present_flag_ = static_cast<uint8_t>(br.read_bits(1));

        LIB_DEBUG("      coding_banding_present_flag: {}", int(coding_banding_present_flag_));
        LIB_DEBUG("      source_banding_present_flag: {}", int(source_banding_present_flag_));

        if (coding_banding_present_flag_) {
          banding_hints_flag_ = static_cast<uint8_t>(br.read_bits(1));
          LIB_DEBUG("      banding_hints_flag: {}", int(banding_hints_flag_));

          if (banding_hints_flag_) {
            three_color_components_ = static_cast<uint8_t>(br.read_bits(1));
            uint32_t numComponents = three_color_components_ ? 3 : 1;
            LIB_DEBUG("      three_color_components: {} ({} components)",
                          int(three_color_components_), numComponents);

            banding_components_.clear();
            for (uint32_t plane = 0; plane < numComponents; plane++) {
              BandingComponentInfo comp;
              comp.banding_in_component_present_flag = static_cast<uint8_t>(br.read_bits(1));

              if (comp.banding_in_component_present_flag) {
                comp.max_band_width_minus_4 = static_cast<uint8_t>(br.read_bits(6));
                comp.max_band_step_minus_1 = static_cast<uint8_t>(br.read_bits(4));
                LIB_DEBUG("      component[{}]: present, width={}, step={}", plane,
                              comp.max_band_width_minus_4, comp.max_band_step_minus_1);
              } else {
                LIB_DEBUG("      component[{}]: not present", plane);
              }

              banding_components_.push_back(comp);
            }

            band_units_information_present_flag_ = static_cast<uint8_t>(br.read_bits(1));
            LIB_DEBUG("      band_units_information_present_flag: {}",
                          int(band_units_information_present_flag_));

            if (band_units_information_present_flag_) {
              num_band_units_rows_minus_1_ = static_cast<uint8_t>(br.read_bits(5));
              num_band_units_cols_minus_1_ = static_cast<uint8_t>(br.read_bits(5));
              varying_size_band_units_flag_ = static_cast<uint8_t>(br.read_bits(1));

              LIB_DEBUG("      num_band_units_rows_minus_1: {}",
                            int(num_band_units_rows_minus_1_));
              LIB_DEBUG("      num_band_units_cols_minus_1: {}",
                            int(num_band_units_cols_minus_1_));
              LIB_DEBUG("      varying_size_band_units_flag: {}",
                            int(varying_size_band_units_flag_));

              if (varying_size_band_units_flag_) {
                band_block_in_luma_samples_ = static_cast<uint8_t>(br.read_bits(3));
                LIB_DEBUG("      band_block_in_luma_samples: {}",
                              int(band_block_in_luma_samples_));

                // Read vertical sizes
                vert_size_in_band_blocks_minus_1_.clear();
                for (uint32_t r = 0; r <= num_band_units_rows_minus_1_; r++) {
                  uint8_t vert_size = static_cast<uint8_t>(br.read_bits(5));
                  vert_size_in_band_blocks_minus_1_.push_back(vert_size);
                }

                // Read horizontal sizes
                horz_size_in_band_blocks_minus_1_.clear();
                for (uint32_t c = 0; c <= num_band_units_cols_minus_1_; c++) {
                  uint8_t horz_size = static_cast<uint8_t>(br.read_bits(5));
                  horz_size_in_band_blocks_minus_1_.push_back(horz_size);
                }

                LIB_DEBUG("      Read {} vertical and {} horizontal band block sizes",
                              vert_size_in_band_blocks_minus_1_.size(),
                              horz_size_in_band_blocks_minus_1_.size());
              }

              // Read banding flags for each band unit
              banding_in_band_unit_present_flags_.clear();
              for (uint32_t r = 0; r <= num_band_units_rows_minus_1_; r++) {
                std::vector<uint8_t> row;
                for (uint32_t c = 0; c <= num_band_units_cols_minus_1_; c++) {
                  uint8_t flag = static_cast<uint8_t>(br.read_bits(1));
                  row.push_back(flag);
                }
                banding_in_band_unit_present_flags_.push_back(row);
              }

              uint32_t total_units =
                (num_band_units_rows_minus_1_ + 1) * (num_band_units_cols_minus_1_ + 1);
              LIB_DEBUG("      Read banding flags for {} band units ({} rows x {} cols)",
                            total_units, num_band_units_rows_minus_1_ + 1,
                            num_band_units_cols_minus_1_ + 1);
            }
          }
        }
      }
      break;

    case MetadataType::ICC_PROFILE:
      LIB_DEBUG("    Parsing ICC_PROFILE metadata");
      {
        // ICC profile is just raw payload bytes
        // For group OBUs, we know the exact size
        if (has_payload_size) {
          icc_profile_data_payload_bytes_.clear();
          for (uint32_t i = 0; i < metadata_payload_size_; i++) {
            icc_profile_data_payload_bytes_.push_back(static_cast<uint8_t>(br.read_bits(8)));
          }
          LIB_DEBUG("      icc_profile_data: {} bytes", icc_profile_data_payload_bytes_.size());
        } else {
          // Without known payload size, we can't safely read the profile
          LIB_DEBUG("      icc_profile_data: (size unknown, not parsed)");
        }
      }
      break;

    case MetadataType::SCAN_TYPE:
      LIB_DEBUG("    Parsing SCAN_TYPE metadata");
      mps_pic_struct_type_ = static_cast<uint8_t>(br.read_bits(5));
      mps_source_scan_type_idc_ = static_cast<uint8_t>(br.read_bits(2));
      mps_duplicate_flag_ = static_cast<uint8_t>(br.read_bits(1));
      LIB_DEBUG("      mps_pic_struct_type: {}", int(mps_pic_struct_type_));
      LIB_DEBUG("      mps_source_scan_type_idc: {}", int(mps_source_scan_type_idc_));
      LIB_DEBUG("      mps_duplicate_flag: {}", int(mps_duplicate_flag_));
      break;

    case MetadataType::HASH:
      LIB_DEBUG("    Parsing HASH metadata (decoded frame hash)");
      {
        // Parse header byte
        hash_type_ = static_cast<uint8_t>(br.read_bits(4));
        per_plane_ = static_cast<uint8_t>(br.read_bits(1));
        has_grain_ = static_cast<uint8_t>(br.read_bits(1));
        is_monochrome_ = static_cast<uint8_t>(br.read_bits(1));
        hash_reserved_ = static_cast<uint8_t>(br.read_bits(1));

        LIB_DEBUG("      hash_type: {}", int(hash_type_));
        LIB_DEBUG("      per_plane: {}", int(per_plane_));
        LIB_DEBUG("      has_grain: {}", int(has_grain_));
        LIB_DEBUG("      is_monochrome: {}", int(is_monochrome_));
        LIB_DEBUG("      reserved: {}", int(hash_reserved_));

        // Determine number of hashes to read
        uint32_t num_hashes = 1;  // Default: single frame_hash
        if (per_plane_) {
          // Per-plane hashes: numPlanes = is_monochrome ? 1 : 3
          uint32_t num_planes = is_monochrome_ ? 1 : 3;
          num_hashes = num_planes;
          LIB_DEBUG("      num_planes: {}", num_planes);
        } else {
          LIB_DEBUG("      Single frame_hash (all planes combined)");
        }

        // Read hashes (16 bytes each, little-endian)
        hashes_.clear();
        for (uint32_t i = 0; i < num_hashes; i++) {
          std::array<uint8_t, 16> hash;
          for (int j = 0; j < 16; j++) {
            hash[j] = static_cast<uint8_t>(br.read_bits(8));
          }
          hashes_.push_back(hash);

          // Log hash in hex format
          const char* hash_label = per_plane_ ? "plane_hash" : "frame_hash";
          LIB_DEBUG(
            "      {}[{}]: "
            "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:"
            "02x}{:02x}",
            hash_label, i, hash[0], hash[1], hash[2], hash[3], hash[4], hash[5], hash[6], hash[7],
            hash[8], hash[9], hash[10], hash[11], hash[12], hash[13], hash[14], hash[15]);
        }
      }
      break;

    case MetadataType::TEMPORAL_POINT_INFO:
      LIB_DEBUG("    Parsing TEMPORAL_POINT_INFO metadata");
      frame_presentation_time_length_minus_1_ = static_cast<uint8_t>(br.read_bits(5));
      {
        uint32_t n = frame_presentation_time_length_minus_1_ + 1;
        frame_presentation_time_ = static_cast<uint32_t>(br.read_bits(n));
        LIB_DEBUG("      frame_presentation_time_length_minus_1: {}",
                      int(frame_presentation_time_length_minus_1_));
        LIB_DEBUG("      frame_presentation_time: {} ({} bits)", frame_presentation_time_, n);
      }
      break;

    case MetadataType::USER_DATA_UNREGISTERED:
      LIB_DEBUG("    Parsing USER_DATA_UNREGISTERED metadata");
      {
        uuid_iso_iec_11578_ = {};
        user_data_payload_bytes_.clear();
        user_data_uuid_present_ = false;
        if (!has_payload_size) {
          // Without metadataPayloadSize the end of the unit is unknown
          LIB_DEBUG("      (payload size unknown, not parsed)");
          break;
        }
        if (metadata_payload_size_ < 16) {
          // The UUID does not fit; the payload is skipped below
          LIB_WARN("    USER_DATA_UNREGISTERED payload is {} bytes, shorter than the 16-byte UUID",
                   metadata_payload_size_);
          break;
        }
        for (int i = 0; i < 16; i++) {
          uuid_iso_iec_11578_[i] = static_cast<uint8_t>(br.read_bits(8));
        }
        user_data_uuid_present_ = true;
        LIB_DEBUG("      uuid_iso_iec_11578: {}", uuid_to_string(uuid_iso_iec_11578_));

        for (uint32_t i = 16; i < metadata_payload_size_; i++) {
          user_data_payload_bytes_.push_back(static_cast<uint8_t>(br.read_bits(8)));
        }
        LIB_DEBUG("      user_data_payload_byte: {} bytes", user_data_payload_bytes_.size());
      }
      break;

    case MetadataType::ALPHA_INFORMATION:
      LIB_DEBUG("    Parsing ALPHA_INFORMATION metadata");
      alpha_ = AlphaInformation{};
      alpha_.use_idc = static_cast<uint32_t>(br.read_bits(3));
      LIB_DEBUG("      ai_alpha_use_idc: {}", alpha_.use_idc);
      // Reserved use_idc values define no further syntax; the rest is skipped as remaining bits.
      if (alpha_.use_idc <= static_cast<uint32_t>(AlphaUseIdc::ALPHA_UNSPECIFIED)) {
        alpha_.parsed_params = true;
        alpha_.simple_flag = br.read_bits(1) != 0;
        if (!alpha_.simple_flag) {
          alpha_.value_length_minus_1 = static_cast<uint32_t>(br.read_bits(5));
          uint32_t n = alpha_.value_length_minus_1 + 1;
          alpha_.bitdepth_msb_align_flag = br.read_bits(1) != 0;
          alpha_.clip_idc = static_cast<uint32_t>(br.read_bits(2));
          alpha_.incr_flag = br.read_bits(1) != 0;
          alpha_.transparent_value = static_cast<uint32_t>(br.read_bits(n));
          alpha_.signaled_opaque_value = static_cast<uint32_t>(br.read_bits(n));
          alpha_.native_color_domain_flag = br.read_bits(1) != 0;
          if (alpha_.native_color_domain_flag) {
            alpha_.color_range = static_cast<uint32_t>(br.read_bits(1));
            alpha_.color_primaries = static_cast<uint32_t>(br.read_bits(8));
            alpha_.transfer_characteristics = static_cast<uint32_t>(br.read_bits(8));
            alpha_.matrix_coefficients = static_cast<uint32_t>(br.read_bits(8));
          }
        }
      }
      break;

    default:
      // Unknown or reserved types are ignored: the remaining-bits loop below skips the payload.
      LIB_WARN("    Unknown or reserved metadata_type {}; skipping its {} byte payload",
               metadata_type_, metadata_payload_size_);
      break;
  }

  // Consume metadata_unit_remaining_bit (this also skips the payload of an unknown type)
  if (has_payload_size) {
    uint32_t current_bit_pos = static_cast<uint32_t>(br.bits_read());
    uint32_t bits_consumed = current_bit_pos - start_bit_pos;
    uint32_t expected_bits = metadata_payload_size_ * 8;

    // Check for non-byte-aligned parsing
    if (bits_consumed % 8 != 0) {
      LIB_DEBUG(
        "    Metadata payload parsing ended at non-byte-aligned position ({} bits, {} remainder)",
        bits_consumed, bits_consumed % 8);
    }

    if (bits_consumed < expected_bits) {
      uint32_t bits_to_skip = expected_bits - bits_consumed;
      LIB_DEBUG("    Skipping {} remaining payload bits ({} bytes)", bits_to_skip,
                    bits_to_skip / 8);

      // Skip remaining bits
      while (bits_to_skip >= 32) {
        br.read_bits(32);
        bits_to_skip -= 32;
      }
      if (bits_to_skip > 0) {
        br.read_bits(bits_to_skip);
      }
    } else if (bits_consumed > expected_bits) {
      LIB_WARN("    Consumed {} bits but expected {} bits - payload parsing may be incorrect",
                   bits_consumed, expected_bits);
      return false;
    }

    LIB_DEBUG("    Successfully consumed {} bytes of payload", metadata_payload_size_);
  }

  return true;
}

void MetadataUnit::dump() const {
  LIB_DEBUG("    MetadataUnit {{");
  LIB_DEBUG("      metadata_type: {} ({})", metadata_type_, to_string(get_metadata_type()));
  LIB_DEBUG("      muh_header_size: {}", muh_header_size_);
  LIB_DEBUG("      muh_cancel_flag: {}", muh_cancel_flag_);

  if (!muh_cancel_flag_) {
    if (muh_payload_size_ > 0) {
      LIB_DEBUG("      muh_payload_size: {}", muh_payload_size_);
    }
    LIB_DEBUG("      muh_layer_idc: {}", muh_layer_idc_);
    LIB_DEBUG("      muh_persistence_idc: {}", muh_persistence_idc_);
    if (muh_priority_ > 0) {
      LIB_DEBUG("      muh_priority: {}", muh_priority_);
    }

    // Display metadata payload fields
    MetadataType type = get_metadata_type();
    if (type == MetadataType::HDR_CLL) {
      LIB_DEBUG("      max_cll: {}", max_cll_);
      LIB_DEBUG("      max_fall: {}", max_fall_);
    } else if (type == MetadataType::HDR_MDCV) {
      LIB_DEBUG("      primary_chromaticity (G): ({}, {})", primary_chromaticity_x_[0],
                    primary_chromaticity_y_[0]);
      LIB_DEBUG("      primary_chromaticity (B): ({}, {})", primary_chromaticity_x_[1],
                    primary_chromaticity_y_[1]);
      LIB_DEBUG("      primary_chromaticity (R): ({}, {})", primary_chromaticity_x_[2],
                    primary_chromaticity_y_[2]);
      LIB_DEBUG("      white_point_chromaticity: ({}, {})", white_point_chromaticity_x_,
                    white_point_chromaticity_y_);
      LIB_DEBUG("      luminance_max: {}", luminance_max_);
      LIB_DEBUG("      luminance_min: {}", luminance_min_);
    } else if (type == MetadataType::ITUT_T35) {
      LIB_DEBUG("      itu_t_t35_country_code: 0x{:02x}", itu_t_t35_country_code_);
      if (itu_t_t35_country_code_ == 0xFF) {
        LIB_DEBUG("      itu_t_t35_country_code_extension_byte: 0x{:02x}",
                      itu_t_t35_country_code_extension_byte_);
      }
      if (itu_t_t35_terminal_provider_code_ != 0) {
        LIB_DEBUG("      itu_t_t35_terminal_provider_code: 0x{:04x}",
                      itu_t_t35_terminal_provider_code_);
      }
      if (!itu_t_t35_payload_bytes_.empty()) {
        LIB_DEBUG("      itu_t_t35_payload_bytes: {} bytes", itu_t_t35_payload_bytes_.size());
      }
    } else if (type == MetadataType::TIMECODE) {
      LIB_DEBUG("      counting_type: {}", int(counting_type_));
      LIB_DEBUG("      full_timestamp_flag: {}", int(full_timestamp_flag_));
      LIB_DEBUG("      discontinuity_flag: {}", int(discontinuity_flag_));
      LIB_DEBUG("      cnt_dropped_flag: {}", int(cnt_dropped_flag_));
      LIB_DEBUG("      n_frames: {}", n_frames_);
      if (full_timestamp_flag_ || seconds_flag_) {
        LIB_DEBUG("      seconds_value: {}", int(seconds_value_));
      }
      if (full_timestamp_flag_ || minutes_flag_) {
        LIB_DEBUG("      minutes_value: {}", int(minutes_value_));
      }
      if (full_timestamp_flag_ || hours_flag_) {
        LIB_DEBUG("      hours_value: {}", int(hours_value_));
      }
      if (time_offset_length_ > 0) {
        LIB_DEBUG("      time_offset_length: {}", int(time_offset_length_));
        LIB_DEBUG("      time_offset_value: {}", time_offset_value_);
      }
    } else if (type == MetadataType::HASH) {
      LIB_DEBUG("      hash_type: {}", int(hash_type_));
      LIB_DEBUG("      per_plane: {}", int(per_plane_));
      LIB_DEBUG("      has_grain: {}", int(has_grain_));
      LIB_DEBUG("      is_monochrome: {}", int(is_monochrome_));
      const char* hash_label = per_plane_ ? "plane_hash" : "frame_hash";
      for (size_t i = 0; i < hashes_.size(); i++) {
        const auto& hash = hashes_[i];
        LIB_DEBUG(
          "      {}[{}]: "
          "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:"
          "02x}{:02x}",
          hash_label, i, hash[0], hash[1], hash[2], hash[3], hash[4], hash[5], hash[6], hash[7],
          hash[8], hash[9], hash[10], hash[11], hash[12], hash[13], hash[14], hash[15]);
      }
    } else if (type == MetadataType::ICC_PROFILE) {
      if (!icc_profile_data_payload_bytes_.empty()) {
        LIB_DEBUG("      icc_profile_data: {} bytes", icc_profile_data_payload_bytes_.size());
      }
    } else if (type == MetadataType::SCAN_TYPE) {
      LIB_DEBUG("      mps_pic_struct_type: {}", int(mps_pic_struct_type_));
      LIB_DEBUG("      mps_source_scan_type_idc: {}", int(mps_source_scan_type_idc_));
      LIB_DEBUG("      mps_duplicate_flag: {}", int(mps_duplicate_flag_));
    } else if (type == MetadataType::TEMPORAL_POINT_INFO) {
      LIB_DEBUG("      frame_presentation_time_length_minus_1: {}",
                    int(frame_presentation_time_length_minus_1_));
      LIB_DEBUG("      frame_presentation_time: {}", frame_presentation_time_);
    } else if (type == MetadataType::USER_DATA_UNREGISTERED) {
      if (user_data_uuid_present_) {
        LIB_DEBUG("      uuid_iso_iec_11578: {}", uuid_to_string(uuid_iso_iec_11578_));
        LIB_DEBUG("      user_data_payload_byte: {} bytes", user_data_payload_bytes_.size());
      }
    } else if (type == MetadataType::ALPHA_INFORMATION) {
      LIB_DEBUG("      ai_alpha_use_idc: {}", alpha_.use_idc);
      if (alpha_.parsed_params) {
        LIB_DEBUG("      ai_alpha_simple_flag: {}", alpha_.simple_flag);
        if (!alpha_.simple_flag) {
          LIB_DEBUG("      ai_alpha_value_length_minus_1: {}", alpha_.value_length_minus_1);
          LIB_DEBUG("      ai_alpha_bitdepth_msb_align_flag: {}", alpha_.bitdepth_msb_align_flag);
          LIB_DEBUG("      ai_alpha_clip_idc: {}", alpha_.clip_idc);
          LIB_DEBUG("      ai_alpha_incr_flag: {}", alpha_.incr_flag);
          LIB_DEBUG("      ai_alpha_transparent_value: {}", alpha_.transparent_value);
          LIB_DEBUG("      ai_alpha_opaque_value: {}", alpha_.signaled_opaque_value);
          LIB_DEBUG("      ai_native_color_domain_flag: {}", alpha_.native_color_domain_flag);
        }
      }
    } else if (type == MetadataType::BANDING_HINTS) {
      LIB_DEBUG("      coding_banding_present_flag: {}", int(coding_banding_present_flag_));
      LIB_DEBUG("      source_banding_present_flag: {}", int(source_banding_present_flag_));
      if (coding_banding_present_flag_) {
        LIB_DEBUG("      banding_hints_flag: {}", int(banding_hints_flag_));
        if (banding_hints_flag_) {
          LIB_DEBUG("      three_color_components: {} ({} components)",
                        int(three_color_components_), three_color_components_ ? 3 : 1);
          for (size_t i = 0; i < banding_components_.size(); i++) {
            const auto& comp = banding_components_[i];
            if (comp.banding_in_component_present_flag) {
              LIB_DEBUG("      component[{}]: width={}, step={}", i, comp.max_band_width_minus_4,
                            comp.max_band_step_minus_1);
            }
          }
          if (band_units_information_present_flag_) {
            LIB_DEBUG("      band_units: {} rows x {} cols", num_band_units_rows_minus_1_ + 1,
                          num_band_units_cols_minus_1_ + 1);
            if (varying_size_band_units_flag_) {
              LIB_DEBUG("      varying_size with {} vertical and {} horizontal sizes",
                            vert_size_in_band_blocks_minus_1_.size(),
                            horz_size_in_band_blocks_minus_1_.size());
            }
          }
        }
      }
    }
  }

  LIB_DEBUG("    }}");
}

nlohmann::ordered_json MetadataUnit::to_json() const {
  nlohmann::ordered_json j = {{"metadata_type", metadata_type_},
                              {"metadata_type_name", to_string(get_metadata_type())},
                              {"muh_header_size", muh_header_size_},
                              {"muh_cancel_flag", muh_cancel_flag_}};

  if (!muh_cancel_flag_) {
    if (muh_payload_size_ > 0) {
      j["muh_payload_size"] = muh_payload_size_;
    }
    j["muh_layer_idc"] = muh_layer_idc_;
    j["muh_persistence_idc"] = muh_persistence_idc_;
    if (muh_priority_ > 0) {
      j["muh_priority"] = muh_priority_;
    }

    if (muh_layer_idc_ == static_cast<uint32_t>(LayerIdc::LAYER_VALUES)) {
      if (muh_xlayer_map_ != 0) {
        j["muh_xlayer_map"] = muh_xlayer_map_;
      }
      if (!muh_mlayer_maps_.empty()) {
        j["muh_mlayer_maps"] = muh_mlayer_maps_;
      }
    }

    // Add metadata payload fields to JSON
    MetadataType type = get_metadata_type();
    if (type == MetadataType::HDR_CLL) {
      j["max_cll"] = max_cll_;
      j["max_fall"] = max_fall_;
    } else if (type == MetadataType::HDR_MDCV) {
      // Create arrays for primary chromaticities
      nlohmann::json primaries = nlohmann::json::array();
      for (int i = 0; i < 3; i++) {
        primaries.push_back({{"x", primary_chromaticity_x_[i]}, {"y", primary_chromaticity_y_[i]}});
      }
      j["primary_chromaticities"] = primaries;
      j["white_point"] = {{"x", white_point_chromaticity_x_}, {"y", white_point_chromaticity_y_}};
      j["luminance_max"] = luminance_max_;
      j["luminance_min"] = luminance_min_;
    } else if (type == MetadataType::ITUT_T35) {
      j["itu_t_t35_country_code"] = itu_t_t35_country_code_;
      if (itu_t_t35_country_code_ == 0xFF) {
        j["itu_t_t35_country_code_extension_byte"] = itu_t_t35_country_code_extension_byte_;
      }
      if (itu_t_t35_terminal_provider_code_ != 0) {
        j["itu_t_t35_terminal_provider_code"] = itu_t_t35_terminal_provider_code_;
      }
      if (!itu_t_t35_payload_bytes_.empty()) {
        // Format payload as hex string for readability
        // Truncate large payloads to keep JSON manageable
        const size_t MAX_PREVIEW_BYTES = 64;
        std::string hex_payload;
        char buf[3];

        size_t bytes_to_show = std::min(itu_t_t35_payload_bytes_.size(), MAX_PREVIEW_BYTES);
        for (size_t i = 0; i < bytes_to_show; i++) {
          snprintf(buf, sizeof(buf), "%02x", itu_t_t35_payload_bytes_[i]);
          hex_payload += buf;
        }

        if (itu_t_t35_payload_bytes_.size() > MAX_PREVIEW_BYTES) {
          hex_payload += "... (truncated)";
        }

        j["itu_t_t35_payload_bytes"] = hex_payload;
        j["itu_t_t35_payload_size"] = itu_t_t35_payload_bytes_.size();
      }
    } else if (type == MetadataType::TIMECODE) {
      j["counting_type"] = counting_type_;
      j["full_timestamp_flag"] = full_timestamp_flag_;
      j["discontinuity_flag"] = discontinuity_flag_;
      j["cnt_dropped_flag"] = cnt_dropped_flag_;
      j["n_frames"] = n_frames_;
      if (full_timestamp_flag_ || seconds_flag_) {
        j["seconds_value"] = seconds_value_;
      }
      if (full_timestamp_flag_ || minutes_flag_) {
        j["minutes_value"] = minutes_value_;
      }
      if (full_timestamp_flag_ || hours_flag_) {
        j["hours_value"] = hours_value_;
      }
      if (!full_timestamp_flag_) {
        j["seconds_flag"] = seconds_flag_;
        if (seconds_flag_) {
          j["minutes_flag"] = minutes_flag_;
          if (minutes_flag_) {
            j["hours_flag"] = hours_flag_;
          }
        }
      }
      if (time_offset_length_ > 0) {
        j["time_offset_length"] = time_offset_length_;
        j["time_offset_value"] = time_offset_value_;
      }
    } else if (type == MetadataType::HASH) {
      j["hash_type"] = hash_type_;
      j["per_plane"] = per_plane_;
      j["has_grain"] = has_grain_;
      j["is_monochrome"] = is_monochrome_;
      if (hash_reserved_ != 0) {
        j["reserved"] = hash_reserved_;
      }

      // Format hashes as hex strings with appropriate field name
      nlohmann::json hash_array = nlohmann::json::array();
      for (const auto& hash : hashes_) {
        char hex_string[33];  // 32 hex chars + null terminator
        snprintf(hex_string, sizeof(hex_string),
                 "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x", hash[0],
                 hash[1], hash[2], hash[3], hash[4], hash[5], hash[6], hash[7], hash[8], hash[9],
                 hash[10], hash[11], hash[12], hash[13], hash[14], hash[15]);
        hash_array.push_back(std::string(hex_string));
      }

      // Use appropriate field name based on per_plane flag
      if (per_plane_) {
        j["plane_hashes"] = hash_array;
      } else {
        // Single frame hash - export as single value, not array
        if (!hash_array.empty()) {
          j["frame_hash"] = hash_array[0];
        }
      }
    } else if (type == MetadataType::ICC_PROFILE) {
      if (!icc_profile_data_payload_bytes_.empty()) {
        // ICC profiles are typically large (KB range) and not meant for human inspection
        // Show minimal preview (16 bytes = 32 hex chars)
        const size_t MAX_PREVIEW_BYTES = 16;
        std::string hex_profile;
        char buf[3];

        size_t bytes_to_show = std::min(icc_profile_data_payload_bytes_.size(), MAX_PREVIEW_BYTES);
        for (size_t i = 0; i < bytes_to_show; i++) {
          snprintf(buf, sizeof(buf), "%02x", icc_profile_data_payload_bytes_[i]);
          hex_profile += buf;
        }

        if (icc_profile_data_payload_bytes_.size() > MAX_PREVIEW_BYTES) {
          hex_profile += "... (truncated)";
        }

        j["icc_profile_data_payload_bytes"] = hex_profile;
        j["icc_profile_size"] = icc_profile_data_payload_bytes_.size();
      }
    } else if (type == MetadataType::SCAN_TYPE) {
      j["mps_pic_struct_type"] = mps_pic_struct_type_;
      j["mps_source_scan_type_idc"] = mps_source_scan_type_idc_;
      j["mps_duplicate_flag"] = mps_duplicate_flag_;
    } else if (type == MetadataType::TEMPORAL_POINT_INFO) {
      j["frame_presentation_time_length_minus_1"] = frame_presentation_time_length_minus_1_;
      j["frame_presentation_time"] = frame_presentation_time_;
    } else if (type == MetadataType::USER_DATA_UNREGISTERED) {
      if (user_data_uuid_present_) {
        j["uuid_iso_iec_11578"] = uuid_to_string(uuid_iso_iec_11578_);
        const size_t MAX_PREVIEW_BYTES = 64;
        std::string hex_payload;
        char buf[3];
        size_t bytes_to_show = std::min(user_data_payload_bytes_.size(), MAX_PREVIEW_BYTES);
        for (size_t i = 0; i < bytes_to_show; i++) {
          snprintf(buf, sizeof(buf), "%02x", user_data_payload_bytes_[i]);
          hex_payload += buf;
        }
        if (user_data_payload_bytes_.size() > MAX_PREVIEW_BYTES) {
          hex_payload += "... (truncated)";
        }
        j["user_data_payload_bytes"] = hex_payload;
        j["user_data_payload_size"] = user_data_payload_bytes_.size();
      }
    } else if (type == MetadataType::ALPHA_INFORMATION) {
      static const char* const kUseNames[] = {"ALPHA_STRAIGHT", "ALPHA_PREMULTIPLIED",
                                              "ALPHA_UNSPECIFIED"};
      // Layers this unit is addressed to (layer addressing only, persistence not applied)
      {
        nlohmann::json layers = nlohmann::json::array();
        bool unbounded = (muh_layer_idc_ == static_cast<uint32_t>(LayerIdc::LAYER_GLOBAL));
        if (!unbounded) {
          for (uint32_t x = 0; x < 31; x++) {
            for (uint32_t m = 0; m < 8; m++) {
              if (applies_to_layer(x, m)) {
                layers.push_back({{"xlayer_id", x}, {"mlayer_id", m}});
              }
            }
          }
          j["applies_to_layers"] = layers;
        } else {
          if (obu_xlayer_id_ == 31) {
            j["applies_to_layers"] = "all";
          } else {
            j["applies_to_layers"] = {{"xlayer_id", obu_xlayer_id_}, {"mlayer_id", "all"}};
          }
        }
      }
      j["ai_alpha_use_idc"] = alpha_.use_idc;
      j["ai_alpha_use_name"] = alpha_.use_idc < 3 ? kUseNames[alpha_.use_idc] : "ALPHA_RESERVED";
      if (alpha_.parsed_params) {
        j["ai_alpha_simple_flag"] = alpha_.simple_flag;
        if (alpha_.simple_flag) {
          // Inferred values; the opaque value depends on the alpha layer's bit depth, which is
          // not known at this level.
          j["ai_alpha_bitdepth_msb_align_flag"] = 0;
          j["ai_alpha_clip_idc"] = 0;
          j["ai_alpha_incr_flag"] = 0;
          j["ai_alpha_transparent_value"] = 0;
          j["ai_alpha_opaque_value_inferred"] = "(1 << AlphaBitDepth) - 1";
          j["ai_native_color_domain_flag"] = 0;
        } else {
          j["ai_alpha_value_length_minus_1"] = alpha_.value_length_minus_1;
          j["ai_alpha_bitdepth_msb_align_flag"] = alpha_.bitdepth_msb_align_flag ? 1 : 0;
          j["ai_alpha_clip_idc"] = alpha_.clip_idc;
          j["ai_alpha_incr_flag"] = alpha_.incr_flag ? 1 : 0;
          j["ai_alpha_transparent_value"] = alpha_.transparent_value;
          j["ai_alpha_opaque_value"] = alpha_.signaled_opaque_value;
          j["ai_native_color_domain_flag"] = alpha_.native_color_domain_flag ? 1 : 0;
          if (alpha_.native_color_domain_flag) {
            j["ai_color_range"] = alpha_.color_range;
            j["ai_color_primaries"] = alpha_.color_primaries;
            j["ai_transfer_characteristics"] = alpha_.transfer_characteristics;
            j["ai_matrix_coefficients"] = alpha_.matrix_coefficients;
          }
        }
      }
    } else if (type == MetadataType::BANDING_HINTS) {
      j["coding_banding_present_flag"] = coding_banding_present_flag_;
      j["source_banding_present_flag"] = source_banding_present_flag_;

      if (coding_banding_present_flag_) {
        j["banding_hints_flag"] = banding_hints_flag_;

        if (banding_hints_flag_) {
          j["three_color_components"] = three_color_components_;

          // Serialize component info
          if (!banding_components_.empty()) {
            nlohmann::json components = nlohmann::json::array();
            for (const auto& comp : banding_components_) {
              nlohmann::json comp_json;
              comp_json["banding_in_component_present_flag"] =
                comp.banding_in_component_present_flag;
              if (comp.banding_in_component_present_flag) {
                comp_json["max_band_width_minus_4"] = comp.max_band_width_minus_4;
                comp_json["max_band_step_minus_1"] = comp.max_band_step_minus_1;
              }
              components.push_back(comp_json);
            }
            j["components"] = components;
          }

          if (band_units_information_present_flag_) {
            j["band_units_information_present_flag"] = band_units_information_present_flag_;
            j["num_band_units_rows_minus_1"] = num_band_units_rows_minus_1_;
            j["num_band_units_cols_minus_1"] = num_band_units_cols_minus_1_;
            j["varying_size_band_units_flag"] = varying_size_band_units_flag_;

            if (varying_size_band_units_flag_) {
              j["band_block_in_luma_samples"] = band_block_in_luma_samples_;
              j["vert_size_in_band_blocks_minus_1"] = vert_size_in_band_blocks_minus_1_;
              j["horz_size_in_band_blocks_minus_1"] = horz_size_in_band_blocks_minus_1_;
            }

            // Serialize 2D banding flags array
            if (!banding_in_band_unit_present_flags_.empty()) {
              nlohmann::json flags_2d = nlohmann::json::array();
              for (const auto& row : banding_in_band_unit_present_flags_) {
                flags_2d.push_back(row);
              }
              j["banding_in_band_unit_present_flags"] = flags_2d;
            }
          }
        }
      }
    }
  }

  if (!muh_header_extension_bytes_.empty()) {
    j["muh_header_extension_bytes"] = muh_header_extension_bytes_;
  }

  return j;
}

}  // namespace av2_obu
