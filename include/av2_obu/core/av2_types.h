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
#include <spdlog/spdlog.h>

#include <cstdint>
#include <iostream>
#include <map>
#include <string>

#include <av2_obu/core/av2_math.h>

namespace av2_obu {

// ========== LOGGING CONTROL ==========

// Set the log level for the av2 library
// Default is warn (only warnings and errors)
// CLI tools should set to info or debug as needed
void set_log_level(spdlog::level::level_enum level);
spdlog::level::level_enum get_log_level();

// ========== ENUMS ==========

// Parse mode for OBU parsing depth
enum class ParseMode : uint8_t {
  kLightweight = 0,  // HLS only (packaging related stuff)
  kDeep = 1          // For analysis: every syntax element
};

// OBU Types - Latest AV2 specification
// Enum values match AVM with experimental macros enabled
enum class OBUType : uint32_t {
  UNKNOWN = 0,  // For invalid/unknown types
  SEQUENCE_HEADER = 1,
  TEMPORAL_DELIMITER = 2,
  MULTI_FRAME_HEADER = 3,  // CONFIG_MULTI_FRAME_HEADER
  CLK = 4,                 // CONFIG_F024_KEYOBU - Complete Layer Key
  OLK = 5,                 // CONFIG_F024_KEYOBU - Output Layer Key
  LEADING_TILE_GROUP = 6,  // CONFIG_F024_KEYOBU
  REGULAR_TILE_GROUP = 7,  // CONFIG_F024_KEYOBU
  METADATA = 8,
  METADATA_GROUP = 9,  // CONFIG_SHORT_METADATA
  SWITCH = 10,         // CONFIG_F106_OBU_SWITCH
  LEADING_SEF = 11,    // CONFIG_F106_OBU_SEF
  REGULAR_SEF = 12,
  LEADING_TIP = 13,  // CONFIG_F106_OBU_TIP
  REGULAR_TIP = 14,
  BUFFER_REMOVAL_TIMING = 15,       // CONFIG_CWG_F293_BUFFER_REMOVAL_TIMING
  LAYER_CONFIGURATION_RECORD = 16,  // CONFIG_MULTILAYER_HLS
  ATLAS_SEGMENT = 17,
  OPERATING_POINT_SET = 18,
  BRIDGE_FRAME = 19,            // CONFIG_CWG_F317
  MSDO = 20,                    // CONFIG_MULTI_STREAM
  RAS_FRAME = 21,               // CONFIG_RANDOM_ACCESS_SWITCH_FRAME
  QM = 22,                      // CONFIG_F255_QMOBU
  FGM = 23,                     // CONFIG_F153_FGM_OBU
  CONTENT_INTERPRETATION = 24,  // CONFIG_CWG_F270_CI_OBU
  PADDING = 25
};

// Metadata Types
enum class MetadataType : uint32_t {
  RESERVED = 0,
  HDR_CLL = 1,   // METADATA_TYPE_HDR_CLL
  HDR_MDCV = 2,  // METADATA_TYPE_HDR_MDCV
  ITUT_T35 = 3,  // METADATA_TYPE_ITUT_T35
  TIMECODE = 4,  // METADATA_TYPE_TIMECODE
  HASH = 5,      // METADATA_TYPE_DECODED_FRAME_HASH
  BANDING_HINTS = 6,
  ICC_PROFILE = 7,
  SCAN_TYPE = 8,
  TEMPORAL_POINT_INFO = 9,
  USER_DATA_UNREGISTERED = 10,  // METADATA_TYPE_USER_DATA_UNREGISTERED
  ALPHA_INFORMATION = 11,       // METADATA_TYPE_ALPHA_INFORMATION
  UNKNOWN_METADATA = 999        // For invalid/unknown metadata types
};

// ai_alpha_use_idc (metadata alpha information)
enum class AlphaUseIdc : uint32_t {
  ALPHA_STRAIGHT = 0,       // texture is to be multiplied by alpha
  ALPHA_PREMULTIPLIED = 1,  // texture already multiplied by alpha
  ALPHA_UNSPECIFIED = 2,    // usage determined by external means
  // 3-7 reserved
};

// muh_layer_idc
enum class LayerIdc : uint32_t {
  LAYER_UNSPECIFIED = 0,  // Does not specify to what layers metadata applies
  LAYER_GLOBAL = 1,       // Applies to all layers (or matching obu_xlayer_id if < 31)
  LAYER_CURRENT = 2,      // Applies to current layer only (obu_xlayer_id and obu_mlayer_id)
  LAYER_VALUES = 3,       // Applies to explicitly signaled layer values
  // 4-7 Reserved for AOM use
};

// Color primaries
enum ColorPrimaries : uint32_t {
  CP_BT_709 = 1,        // [ITU-R-BT.709]
  CP_UNSPECIFIED = 2,   // Unspecified
  CP_BT_470_M = 4,      // BT.470 System M (historical)
  CP_BT_470_B_G = 5,    // BT.470 System B, G (historical)
  CP_BT_601 = 6,        // [ITU-R-BT.601]
  CP_SMPTE_240 = 7,     // SMPTE 240
  CP_GENERIC_FILM = 8,  // Generic film (color filters using illuminant C)
  CP_BT_2020 = 9,       // BT.2020, BT.2100
  CP_XYZ = 10,          // SMPTE 428 (CIE 1921 XYZ)
  CP_SMPTE_431 = 11,    // SMPTE RP 431-2
  CP_SMPTE_432 = 12,    // SMPTE EG 432-1
  CP_EBU_3213 = 22      // EBU Tech. 3213-E
};

// Transfer characteristics
enum TransferCharacteristics : uint32_t {
  TC_RESERVED_0 = 0,       // For future use
  TC_BT_709 = 1,           // [ITU-R-BT.709]
  TC_UNSPECIFIED = 2,      // Unspecified
  TC_RESERVED_3 = 3,       // For future use
  TC_BT_470_M = 4,         // BT.470 System M (historical)
  TC_BT_470_B_G = 5,       // BT.470 System B, G (historical)
  TC_BT_601 = 6,           // [ITU-R-BT.601]
  TC_SMPTE_240 = 7,        // SMPTE 240 M
  TC_LINEAR = 8,           // Linear
  TC_LOG_100 = 9,          // Logarithmic (100 : 1 range)
  TC_LOG_100_SQRT10 = 10,  // Logarithmic (100 * Sqrt(10) : 1 range)
  TC_IEC_61966 = 11,       // IEC 61966-2-4
  TC_BT_1361 = 12,         // BT.1361
  TC_SRGB = 13,            // sRGB or sYCC
  TC_BT_2020_10_BIT = 14,  // BT.2020 10-bit systems [Rec.2020]
  TC_BT_2020_12_BIT = 15,  // BT.2020 12-bit systems [Rec.2020]
  TC_SMPTE_2084 = 16,      // SMPTE ST 2084, ITU BT.2100 PQ
  TC_SMPTE_428 = 17,       // SMPTE ST 428
  TC_HLG = 18              // BT.2100 HLG, ARIB STD-B67
};

// Matrix coefficients
enum MatrixCoefficients : uint32_t {
  MC_IDENTITY = 0,      // Identity matrix
  MC_BT_709 = 1,        // [ITU-R-BT.709]
  MC_UNSPECIFIED = 2,   // Unspecified
  MC_RESERVED_3 = 3,    // For future use
  MC_FCC = 4,           // US FCC 73.628
  MC_BT_470_B_G = 5,    // BT.470 System B, G (historical)
  MC_BT_601 = 6,        // [ITU-R-BT.601]
  MC_SMPTE_240 = 7,     // SMPTE 240 M
  MC_SMPTE_YCGCO = 8,   // YCgCo
  MC_BT_2020_NCL = 9,   // BT.2020 non-constant luminance, BT.2100 YCbCr
  MC_BT_2020_CL = 10,   // BT.2020 constant luminance [Rec.2020]
  MC_SMPTE_2085 = 11,   // SMPTE ST 2085 YDzDx
  MC_CHROMAT_NCL = 12,  // Chromaticity-derived non-constant luminance
  MC_CHROMAT_CL = 13,   // Chromaticity-derived constant luminance
  MC_ICTCP = 14         // BT.2100 ICtCp
};

// Chroma sample position
enum ChromaSamplePosition : uint32_t {
  CSP_LEFT = 0,        // 4:2:2: H-offset 0; 4:2:0: H-offset 0, V-offset 0.5
  CSP_CENTER = 1,      // 4:2:2: H-offset 0.5; 4:2:0: H-offset 0.5, V-offset 0.5
  CSP_TOPLEFT = 2,     // 4:2:0 only: H-offset 0, V-offset 0
  CSP_TOP = 3,         // 4:2:0 only: H-offset 0.5, V-offset 0
  CSP_BOTTOMLEFT = 4,  // 4:2:0 only: H-offset 0, V-offset 1
  CSP_BOTTOM = 5,      // 4:2:0 only: H-offset 0.5, V-offset 1
  CSP_UNSPECIFIED = 6  // Unknown or determined by the application
};

// Frame restoration type
enum FrameRestorationType : uint32_t {
  RESTORE_NONE = 0,
  RESTORE_PC_WIENER = 1,
  RESTORE_WIENER_NONSEP = 2,
  RESTORE_SWITCHABLE = 3
};

// OPFL refine modes (enable_opfl_refine)
enum OpflRefineType : uint32_t {
  REFINE_NONE = 0,
  REFINE_SWITCHABLE = 1,
  REFINE_ALL = 2,
  REFINE_AUTO = 3
};

// Motion mode types (spec section 3)
enum MotionMode : uint32_t {
  SIMPLE = 0,
  INTERINTRA = 1,
  LOCALWARP = 2,
  DELTAWARP = 3,
  EXTENDWARP = 4
};

// DRL reorder modes
enum DrlReorder : uint32_t {
  DRL_REORDER_DISABLED = 0,
  DRL_REORDER_CONSTRAINT = 1,
  DRL_REORDER_ALWAYS = 2
};

// LCR layer types (Table 6.8)
enum LcrLayerType : uint32_t {
  TEXTURE_LAYER = 0,
  AUX_LAYER = 1
  // 2-255: Reserved
};

// LCR auxiliary types (Table 6.9)
enum LcrAuxiliaryType : uint32_t {
  ALPHA_AUX = 0,
  DEPTH_AUX = 1,
  SEGMENTATION_AUX = 2,
  GAIN_MAP_AUX = 3
  // 4-127: Reserved, 128-159: Unspecified
};

// LCR view types (Table 6.10)
enum LcrViewType : uint32_t {
  VIEW_UNSPECIFIED = 0,
  VIEW_CENTER = 1,
  VIEW_LEFT = 2,
  VIEW_RIGHT = 3,
  VIEW_EXPLICIT = 4
  // 5-255: Reserved
};

// LCR global purpose IDs (Table 6.7)
enum LcrGlobalPurpose : uint32_t {
  LCRP_UNSPECIFIED = 0,
  LCRP_STEREO_VIEWPORTS = 1,
  LCRP_IMMERSIVE_MULTI_VIEWPORTS = 2,
  LCRP_IMMERSIVE_MULTI_VIEWPORTS_ALPHA = 3,
  LCRP_IMMERSIVE_MULTI_VIEWPORTS_DEPTH = 4,
  LCRP_IMMERSIVE_MULTI_VIEWPORTS_ALPHA_DEPTH = 5,
  LCRP_MULTIVIEW_PLAYBACK = 6,
  LCRP_SUBREGION_PLAYBACK = 7
  // 8-127: Reserved
};

// OPS intent (Table 6.15)
enum OpsIntent : uint32_t {
  OPSI_UNSPECIFIED = 0,
  OPSI_SCALABILITY = 1,
  OPSI_STEREO = 2,
  OPSI_TEXTURE_ALPHA = 3,
  OPSI_TEXTURE_DEPTH = 4,
  OPSI_GAIN_MAP = 5,
  OPSI_MULTIVIEW = 6
  // 7-127: Reserved
};

// Block sizes (spec Table 6.46)
enum BlockSize : uint32_t {
  BLOCK_4X4 = 0,
  BLOCK_4X8 = 1,
  BLOCK_8X4 = 2,
  BLOCK_8X8 = 3,
  BLOCK_8X16 = 4,
  BLOCK_16X8 = 5,
  BLOCK_16X16 = 6,
  BLOCK_16X32 = 7,
  BLOCK_32X16 = 8,
  BLOCK_32X32 = 9,
  BLOCK_32X64 = 10,
  BLOCK_64X32 = 11,
  BLOCK_64X64 = 12,
  BLOCK_64X128 = 13,
  BLOCK_128X64 = 14,
  BLOCK_128X128 = 15,
  BLOCK_128X256 = 16,
  BLOCK_256X128 = 17,
  BLOCK_256X256 = 18,
  BLOCK_4X16 = 19,
  BLOCK_16X4 = 20,
  BLOCK_8X32 = 21,
  BLOCK_32X8 = 22,
  BLOCK_16X64 = 23,
  BLOCK_64X16 = 24,
  BLOCK_4X32 = 25,
  BLOCK_32X4 = 26,
  BLOCK_8X64 = 27,
  BLOCK_64X8 = 28,
  BLOCK_SIZES = 29
};

// ========== HELPER FUNCTIONS ==========

std::string to_string(OBUType type);
OBUType to_obu_type(uint32_t value);
std::ostream& operator<<(std::ostream& os, OBUType type);
bool is_valid_obu_type(uint32_t value);

std::string to_string(MetadataType type);
MetadataType to_metadata_type(uint32_t value);
std::ostream& operator<<(std::ostream& os, MetadataType type);
bool is_valid_metadata_type(uint32_t value);

// OBU type classification helpers (matching AV2 spec helper functions)
inline bool is_sef(OBUType type) {
  return type == OBUType::LEADING_SEF || type == OBUType::REGULAR_SEF;
}

inline bool is_tip_frame(OBUType type) {
  return type == OBUType::LEADING_TIP || type == OBUType::REGULAR_TIP;
}

inline bool is_tile_group(OBUType type) {
  return type == OBUType::LEADING_TILE_GROUP || type == OBUType::REGULAR_TILE_GROUP ||
         type == OBUType::CLK || type == OBUType::OLK || type == OBUType::SWITCH ||
         type == OBUType::RAS_FRAME;
}

inline bool is_key_frame_obu(OBUType type) {
  return type == OBUType::CLK || type == OBUType::OLK;
}

// Configuration OBUs carried in the OutOfBandAV2CodecConfigurationBox ('av2C') of the
// sample entry rather than in samples (for global prefix metadata OBUs, see
// is_config_obu_instance(const BaseOBU&)).
inline bool is_config_obu(OBUType type) {
  return type == OBUType::MSDO || type == OBUType::LAYER_CONFIGURATION_RECORD ||
         type == OBUType::OPERATING_POINT_SET || type == OBUType::ATLAS_SEGMENT ||
         type == OBUType::SEQUENCE_HEADER;
}

// OBUs forbidden in both OutOfBandAV2CodecConfigurationBox ('av2C') and ISOBMFF samples.
inline bool is_forbidden_in_isobmff(OBUType type) {
  return type == OBUType::TEMPORAL_DELIMITER || type == OBUType::CONTENT_INTERPRETATION ||
         type == OBUType::PADDING;
}

inline bool is_regular_obu(OBUType type) {
  return type == OBUType::OLK || type == OBUType::REGULAR_TILE_GROUP ||
         type == OBUType::REGULAR_TIP || type == OBUType::REGULAR_SEF ||
         type == OBUType::SWITCH || type == OBUType::RAS_FRAME || type == OBUType::BRIDGE_FRAME;
}

// OBU types with extensible payloads (spec: obu_extension_flag after payload)
inline bool is_extensible_obu(OBUType type) {
  return type == OBUType::SEQUENCE_HEADER || type == OBUType::MULTI_FRAME_HEADER ||
         type == OBUType::LAYER_CONFIGURATION_RECORD ||
         type == OBUType::CONTENT_INTERPRETATION || type == OBUType::OPERATING_POINT_SET ||
         type == OBUType::ATLAS_SEGMENT;
}

// get_seq_sb_size() helper
inline BlockSize get_seq_sb_size(bool use_256x256_superblock, bool use_128x128_superblock) {
  if (use_256x256_superblock) return BLOCK_256X256;
  if (use_128x128_superblock) return BLOCK_128X128;
  return BLOCK_64X64;
}

// ========== CONSTANTS ==========
constexpr uint32_t KEY_FRAME = 0;
constexpr uint32_t INTER_FRAME = 1;
constexpr uint32_t INTRA_ONLY_FRAME = 2;
constexpr uint32_t SWITCH_FRAME = 3;

// Primary reference
constexpr uint32_t PRIMARY_REF_NONE = 7;
constexpr uint32_t PRIMARY_REF_CHOOSE = 8;

// TIP frame modes
constexpr uint32_t TIP_FRAME_DISABLED = 0;
constexpr uint32_t TIP_FRAME_AS_REF = 1;
constexpr uint32_t TIP_FRAME_AS_OUTPUT = 2;

// Motion modes
constexpr uint32_t MOTION_MODES = 5;

// Delta DC quantization
constexpr uint32_t DELTA_DCQUANT_BITS = 5;
constexpr int32_t DELTA_DCQUANT_MAX = (1 << (DELTA_DCQUANT_BITS - 2));
constexpr int32_t DELTA_DCQUANT_MIN = (DELTA_DCQUANT_MAX - (1 << DELTA_DCQUANT_BITS) + 1);

// Temporal and multilayer
constexpr uint32_t MAX_NUM_TLAYERS = 4;   // Maximum number of temporal layers
constexpr uint32_t MAX_NUM_MLAYERS = 8;   // Maximum number of embedded layers
constexpr uint32_t GLOBAL_XLAYER_ID = 31; // Extended layer ID for global/all-xlayers OBUs

// Reference frames
constexpr uint32_t REFS_PER_FRAME = 7;         // Number of reference frames for Inter prediction
constexpr uint32_t MAX_REF_MV_STACK_SIZE = 6;  // Maximum number of motion vectors in the stack
constexpr uint32_t MAX_REF_BV_STACK_SIZE = 4;  // Maximum number of block vectors
constexpr uint32_t NUM_REF_FRAMES = 16;        // Number of reference frame buffers

// Segmentation
constexpr uint32_t MAX_SEGMENTS = 16;  // Maximum number of segments
constexpr uint32_t SEG_LVL_ALT_Q = 0;
constexpr uint32_t SEG_LVL_SKIP = 1;
constexpr uint32_t SEG_LVL_GLOBALMV = 2;
constexpr uint32_t SEG_LVL_MAX = 3;

// Tile limits
constexpr uint32_t MAX_TILE_WIDTH = 4096;
constexpr uint32_t MAX_TILE_AREA = 4096 * 2304;
constexpr uint32_t MAX_TILE_COLS = 64;
constexpr uint32_t MAX_TILE_ROWS = 64;

// Chroma format
constexpr uint32_t CHROMA_FORMAT_420 = 0;
constexpr uint32_t CHROMA_FORMAT_400 = 1;  // Monochrome
constexpr uint32_t CHROMA_FORMAT_444 = 2;
constexpr uint32_t CHROMA_FORMAT_422 = 3;

// Presets of color_description_idc (ci_/lcr_/ops_color_description_idc, values 1-5). Returns false for idc 0
// (explicitly signaled) and for reserved values; the outputs are then left unchanged.
bool color_description_preset(uint32_t idc, uint32_t& primaries, uint32_t& transfer, uint32_t& matrix);

// Quantizer limits (per AV2 spec)
constexpr uint32_t MAXQ_8_BITS = 255;  // Maximum quantizer when bit depth is 8
constexpr uint32_t MAXQ_OFFSET = 24;   // Increase in allowed quantizer
constexpr uint32_t MAXQ_10_BITS = MAXQ_8_BITS + 2 * MAXQ_OFFSET;  // Max quantizer (10 bit)
constexpr uint32_t MAXQ_12_BITS = MAXQ_8_BITS + 4 * MAXQ_OFFSET;  // Max quantizer (12 bit)

// CDEF on skip transform modes
constexpr uint32_t CDEF_ON_SKIP_TXFM_DISABLED = 0;
constexpr uint32_t CDEF_ON_SKIP_TXFM_ALWAYS_ON = 1;
constexpr uint32_t CDEF_ON_SKIP_TXFM_ADAPTIVE = 2;

// Screen content tools
constexpr uint32_t SELECT_SCREEN_CONTENT_TOOLS = 2;
constexpr uint32_t SELECT_INTEGER_MV = 2;

// Custom QM
constexpr uint32_t NUM_CUSTOM_QMS = 15;

}  // namespace av2_obu
