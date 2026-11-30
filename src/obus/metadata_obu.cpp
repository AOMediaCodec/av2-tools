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

#include <av2_obu/core/bitstream_reader.h>
#include <av2_obu/obus/metadata_obu.h>

namespace av2_obu {

bool MetadataOBU::parse_payload(std::ifstream& ifs) {
  if (position_.payload_size == 0) {
    LIB_WARN("Metadata OBU has no payload");
    return true;
  }

  LIB_DEBUG("Parsing metadata OBU payload ({} bytes)", position_.payload_size);

  try {
    BitstreamReader br(ifs, position_.payload_size);

    // Parse OBU-level field
    metadata_is_suffix_ = static_cast<uint8_t>(br.read_bits(1));
    LIB_DEBUG("  metadata_is_suffix: {}", int(metadata_is_suffix_));

    // Parse short metadata unit header
    if (!metadata_unit_.parse_simple_header(br)) {
      LIB_WARN("Failed to parse metadata unit header");
      return true;
    }

    // Spec 5.17.2: "metadataPayloadSize = obuPayloadSize - 2 - Leb128Bytes".
    // metadata_is_suffix + muh_layer_idc + muh_cancel_flag + muh_persistence_idc occupy
    // exactly one byte, so everything parse_simple_header consumed beyond that first byte is
    // the metadata_type leb128(). The second subtracted byte is the OBU trailing_bits() byte.
    uint32_t leb128_bytes = (static_cast<uint32_t>(br.bits_read()) - 8) / 8;
    uint32_t metadata_payload_size = 0;
    if (position_.payload_size >= 2 + leb128_bytes) {
      metadata_payload_size = static_cast<uint32_t>(position_.payload_size) - 2 - leb128_bytes;
    } else {
      LIB_WARN("Metadata OBU payload size {} is too small for a {}-byte metadata_type leb128",
               position_.payload_size, leb128_bytes);
    }

    // Parse metadata unit payload if not cancelled
    if (!metadata_unit_.is_cancelled()) {
      if (!metadata_unit_.parse_payload(br, metadata_payload_size)) {
        LIB_WARN("Failed to parse metadata unit payload");
      }
    }

    // Parse trailing_bits (non-extensible OBU)
    if (!parse_obu_trailing_bits(br))
      return false;

    return true;

  } catch (const std::exception& e) {
    LIB_WARN("Failed to parse metadata OBU ({}), continuing with next OBU", e.what());
    return true;
  }
}

json MetadataOBU::to_json() const {
  json j = BaseOBU::to_json();
  j["metadata_is_suffix"] = metadata_is_suffix_;
  j["metadata_unit"] = metadata_unit_.to_json();
  return j;
}

}  // namespace av2_obu
