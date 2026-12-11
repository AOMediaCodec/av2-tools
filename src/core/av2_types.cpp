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
#include <cctype>

#include <spdlog/sinks/stdout_color_sinks.h>

#include <av2_obu/core/av2_types.h>
#include <av2_obu/core/logging.h>

namespace av2_obu {

// ========== LOGGING ==========

spdlog::logger& log() {
  static const std::shared_ptr<spdlog::logger> kLogger = []() {
    auto existing = spdlog::get("av2_obu");
    if (existing) return existing;
    auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    auto l = std::make_shared<spdlog::logger>("av2_obu", sink);
    l->set_level(spdlog::level::warn);
    spdlog::register_logger(l);
    return l;
  }();
  return *kLogger;
}

void set_log_level(spdlog::level::level_enum level) { log().set_level(level); }

spdlog::level::level_enum get_log_level() { return log().level(); }

// ========== TYPE MAPPINGS ==========

namespace {

const std::map<OBUType, std::string> OBU_TYPE_NAMES = {
  {OBUType::SEQUENCE_HEADER, "OBU_SEQUENCE_HEADER"},
  {OBUType::TEMPORAL_DELIMITER, "OBU_TEMPORAL_DELIMITER"},
  {OBUType::MULTI_FRAME_HEADER, "OBU_MULTI_FRAME_HEADER"},
  {OBUType::CLK, "OBU_CLK"},
  {OBUType::OLK, "OBU_OLK"},
  {OBUType::LEADING_TILE_GROUP, "OBU_LEADING_TILE_GROUP"},
  {OBUType::REGULAR_TILE_GROUP, "OBU_REGULAR_TILE_GROUP"},
  {OBUType::METADATA, "OBU_METADATA_SHORT"},
  {OBUType::METADATA_GROUP, "OBU_METADATA_GROUP"},
  {OBUType::SWITCH, "OBU_SWITCH"},
  {OBUType::LEADING_SEF, "OBU_LEADING_SEF"},
  {OBUType::REGULAR_SEF, "OBU_REGULAR_SEF"},
  {OBUType::LEADING_TIP, "OBU_LEADING_TIP"},
  {OBUType::REGULAR_TIP, "OBU_REGULAR_TIP"},
  {OBUType::BUFFER_REMOVAL_TIMING, "OBU_BUFFER_REMOVAL_TIMING"},
  {OBUType::LAYER_CONFIGURATION_RECORD, "OBU_LAYER_CONFIGURATION_RECORD"},
  {OBUType::ATLAS_SEGMENT, "OBU_ATLAS_SEGMENT"},
  {OBUType::OPERATING_POINT_SET, "OBU_OPERATING_POINT_SET"},
  {OBUType::BRIDGE_FRAME, "OBU_BRIDGE_FRAME"},
  {OBUType::MSDO, "OBU_MSDO"},
  {OBUType::RAS_FRAME, "OBU_RAS_FRAME"},
  {OBUType::QM, "OBU_QM"},
  {OBUType::FGM, "OBU_FGM"},
  {OBUType::CONTENT_INTERPRETATION, "OBU_CONTENT_INTERPRETATION"},
  {OBUType::PADDING, "OBU_PADDING"},
  {OBUType::UNKNOWN, "UNKNOWN_OBU"}};

const std::map<uint32_t, OBUType> VALUE_TO_OBU_TYPE = {{1, OBUType::SEQUENCE_HEADER},
                                                       {2, OBUType::TEMPORAL_DELIMITER},
                                                       {3, OBUType::MULTI_FRAME_HEADER},
                                                       {4, OBUType::CLK},
                                                       {5, OBUType::OLK},
                                                       {6, OBUType::LEADING_TILE_GROUP},
                                                       {7, OBUType::REGULAR_TILE_GROUP},
                                                       {8, OBUType::METADATA},
                                                       {9, OBUType::METADATA_GROUP},
                                                       {10, OBUType::SWITCH},
                                                       {11, OBUType::LEADING_SEF},
                                                       {12, OBUType::REGULAR_SEF},
                                                       {13, OBUType::LEADING_TIP},
                                                       {14, OBUType::REGULAR_TIP},
                                                       {15, OBUType::BUFFER_REMOVAL_TIMING},
                                                       {16, OBUType::LAYER_CONFIGURATION_RECORD},
                                                       {17, OBUType::ATLAS_SEGMENT},
                                                       {18, OBUType::OPERATING_POINT_SET},
                                                       {19, OBUType::BRIDGE_FRAME},
                                                       {20, OBUType::MSDO},
                                                       {21, OBUType::RAS_FRAME},
                                                       {22, OBUType::QM},
                                                       {23, OBUType::FGM},
                                                       {24, OBUType::CONTENT_INTERPRETATION},
                                                       {25, OBUType::PADDING}};

const std::map<MetadataType, std::string> METADATA_TYPE_NAMES = {
  {MetadataType::RESERVED, "METADATA_RESERVED"},
  {MetadataType::HDR_CLL, "METADATA_TYPE_HDR_CLL"},
  {MetadataType::HDR_MDCV, "METADATA_TYPE_HDR_MDCV"},
  {MetadataType::ITUT_T35, "METADATA_TYPE_ITUT_T35"},
  {MetadataType::TIMECODE, "METADATA_TYPE_TIMECODE"},
  {MetadataType::HASH, "METADATA_TYPE_DECODED_FRAME_HASH"},
  {MetadataType::BANDING_HINTS, "METADATA_TYPE_BANDING_HINTS"},
  {MetadataType::ICC_PROFILE, "METADATA_TYPE_ICC_PROFILE"},
  {MetadataType::SCAN_TYPE, "METADATA_TYPE_SCAN_TYPE"},
  {MetadataType::TEMPORAL_POINT_INFO, "METADATA_TYPE_TEMPORAL_POINT_INFO"},
  {MetadataType::USER_DATA_UNREGISTERED, "METADATA_TYPE_USER_DATA_UNREGISTERED"},
  {MetadataType::ALPHA_INFORMATION, "METADATA_TYPE_ALPHA_INFORMATION"},
  {MetadataType::UNKNOWN_METADATA, "UNKNOWN_METADATA"}};

const std::map<uint32_t, MetadataType> VALUE_TO_METADATA_TYPE = {
  {0, MetadataType::RESERVED},
  {1, MetadataType::HDR_CLL},
  {2, MetadataType::HDR_MDCV},
  {3, MetadataType::ITUT_T35},
  {4, MetadataType::TIMECODE},
  {5, MetadataType::HASH},
  {6, MetadataType::BANDING_HINTS},
  {7, MetadataType::ICC_PROFILE},
  {8, MetadataType::SCAN_TYPE},
  {9, MetadataType::TEMPORAL_POINT_INFO},
  {10, MetadataType::USER_DATA_UNREGISTERED},
  {11, MetadataType::ALPHA_INFORMATION}};
}  // namespace

std::string to_string(OBUType type) {
  auto it = OBU_TYPE_NAMES.find(type);
  return (it != OBU_TYPE_NAMES.end()) ? it->second : "UNKNOWN_OBU";
}

OBUType to_obu_type(uint32_t value) {
  auto it = VALUE_TO_OBU_TYPE.find(value);
  return (it != VALUE_TO_OBU_TYPE.end()) ? it->second : OBUType::UNKNOWN;
}

std::ostream& operator<<(std::ostream& os, OBUType type) {
  return os << to_string(type);
}

bool is_valid_obu_type(uint32_t value) {
  return VALUE_TO_OBU_TYPE.find(value) != VALUE_TO_OBU_TYPE.end();
}

std::string to_string(MetadataType type) {
  auto it = METADATA_TYPE_NAMES.find(type);
  return (it != METADATA_TYPE_NAMES.end()) ? it->second : "UNKNOWN_METADATA";
}

MetadataType to_metadata_type(uint32_t value) {
  auto it = VALUE_TO_METADATA_TYPE.find(value);
  return (it != VALUE_TO_METADATA_TYPE.end()) ? it->second : MetadataType::UNKNOWN_METADATA;
}

std::ostream& operator<<(std::ostream& os, MetadataType type) {
  return os << to_string(type);
}

bool is_valid_metadata_type(uint32_t value) {
  return VALUE_TO_METADATA_TYPE.find(value) != VALUE_TO_METADATA_TYPE.end();
}

bool color_description_preset(uint32_t idc, uint32_t& primaries, uint32_t& transfer, uint32_t& matrix) {
  switch (idc) {
    case 1: primaries = 1; transfer = 1; matrix = 1; return true;    // BT.709 SDR
    case 2: primaries = 9; transfer = 16; matrix = 9; return true;   // BT.2100 PQ
    case 3: primaries = 9; transfer = 18; matrix = 9; return true;   // BT.2100 HLG
    case 4: primaries = 1; transfer = 13; matrix = 0; return true;   // sRGB
    case 5: primaries = 1; transfer = 13; matrix = 5; return true;   // sYCC
    default: return false;
  }
}

}  // namespace av2_obu
