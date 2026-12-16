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

#include "mp4_writer.h"
#include "mux_log.h"

#include <cstring>

#include <spdlog/spdlog.h>

extern "C" {
#include "MP4Atoms.h"
}

namespace av2_obu {

namespace {

constexpr uint32_t kBrandAv02 = MP4_FOUR_CHAR_CODE('a', 'v', '0', '2');
constexpr uint32_t kBrandIso6 = MP4_FOUR_CHAR_CODE('i', 's', 'o', '6');
constexpr uint32_t kAtomTypeAv2C = MP4_FOUR_CHAR_CODE('a', 'v', '2', 'C');
constexpr uint32_t kAtomTypeAu2C = MP4_FOUR_CHAR_CODE('a', 'u', '2', 'C');
// av2-isobmff sample entry 4CCs: the third character is ASCII zero for out-of-band and
// uppercase "I" for in-band.
constexpr uint32_t kSampleEntryTypeAv02 = MP4_FOUR_CHAR_CODE('a', 'v', '0', '2');
constexpr uint32_t kSampleEntryTypeAu02 = MP4_FOUR_CHAR_CODE('a', 'u', '0', '2');
constexpr uint32_t kAtomTypeColr = MP4_FOUR_CHAR_CODE('c', 'o', 'l', 'r');
constexpr uint32_t kColourTypeNclx = MP4_FOUR_CHAR_CODE('n', 'c', 'l', 'x');
constexpr uint32_t kAtomTypePixi = MP4_FOUR_CHAR_CODE('p', 'i', 'x', 'i');
constexpr uint32_t kAtomTypePasp = MP4_FOUR_CHAR_CODE('p', 'a', 's', 'p');
constexpr uint32_t kAtomTypeAlpx = MP4_FOUR_CHAR_CODE('a', 'l', 'p', 'x');
constexpr uint32_t kAtomTypeClli = MP4_FOUR_CHAR_CODE('c', 'l', 'l', 'i');
constexpr uint32_t kAtomTypeMdcv = MP4_FOUR_CHAR_CODE('m', 'd', 'c', 'v');

// Allocate an MP4Handle and copy bytes into it.
MP4Handle make_handle(const void* data, size_t size) {
  MP4Handle h = nullptr;
  if (MP4NewHandle(static_cast<u32>(size), &h) != MP4NoErr || !h) return nullptr;
  if (size > 0) std::memcpy(*h, data, size);
  return h;
}

}  // namespace

Mp4Writer::Mp4Writer() {
  // 0xff in each profile slot = "no profile" per libisomedia conventions.
  MP4Err err = MP4NewMovie(&movie_, /*initialODID=*/1,
                           /*OD*/ 0xff, /*scene*/ 0xff,
                           /*audio*/ 0xff, /*visual*/ 0xff,
                           /*graphics*/ 0xff);
  if (err != MP4NoErr) {
    MUX_ERROR("MP4NewMovie failed (err={})", err);
    movie_ = nullptr;
    return;
  }

  ISOSetMovieBrand(movie_, kBrandAv02, /*minor=*/0);
  ISOSetMovieCompatibleBrand(movie_, kBrandAv02);
  ISOSetMovieCompatibleBrand(movie_, kBrandIso6);
}

Mp4Writer::~Mp4Writer() {
  for (auto& [idx, handle] : sample_entries_) {
    if (handle) MP4DisposeHandle(handle);
  }
  if (movie_) MP4DisposeMovie(movie_);
}

bool Mp4Writer::set_track_dimensions(uint16_t width, uint16_t height, uint32_t track_width,
                                     uint32_t track_height) {
  const uint32_t tkhd_width = track_width > 0 ? track_width : width;
  const uint32_t tkhd_height = track_height > 0 ? track_height : height;
  MP4Err err = MJ2SetTrackDimensions(track_, tkhd_width, tkhd_height);
  if (err != MP4NoErr) {
    MUX_ERROR("MJ2SetTrackDimensions failed (err={})", err);
    return false;
  }
  return true;
}

bool Mp4Writer::add_video_track_outofband(uint32_t timescale, uint16_t width, uint16_t height,
                                          const OutOfBandAV2CodecConfigurationBox& av2c,
                                          uint32_t track_width, uint32_t track_height) {
  if (!movie_) return false;

  MP4Err err = MP4NewMovieTrack(movie_, MP4NewTrackIsVisual, &track_);
  if (err != MP4NoErr || !track_) {
    MUX_ERROR("MP4NewMovieTrack failed (err={})", err);
    return false;
  }

  if (!set_track_dimensions(width, height, track_width, track_height)) return false;

  err = MP4NewTrackMedia(track_, &media_, MP4VisualHandlerType, timescale, /*dataRef=*/nullptr);
  if (err != MP4NoErr || !media_) {
    MUX_ERROR("MP4NewTrackMedia failed (err={})", err);
    return false;
  }

  uint32_t desc_idx = add_sample_entry(av2c, width, height, std::nullopt);
  return desc_idx == 1;
}

bool Mp4Writer::add_video_track_inband(uint32_t timescale, uint16_t width, uint16_t height,
                                       const InBandAV2CodecConfigurationBox& au2c,
                                       uint32_t track_width, uint32_t track_height) {
  if (!movie_) return false;

  MP4Err err = MP4NewMovieTrack(movie_, MP4NewTrackIsVisual, &track_);
  if (err != MP4NoErr || !track_) {
    MUX_ERROR("MP4NewMovieTrack failed (err={})", err);
    return false;
  }

  if (!set_track_dimensions(width, height, track_width, track_height)) return false;

  err = MP4NewTrackMedia(track_, &media_, MP4VisualHandlerType, timescale, /*dataRef=*/nullptr);
  if (err != MP4NoErr || !media_) {
    MUX_ERROR("MP4NewTrackMedia failed (err={})", err);
    return false;
  }

  std::vector<uint8_t> au2c_bytes = au2c.serialize();
  if (au2c_bytes.empty()) {
    MUX_ERROR("au2C serialization produced empty payload");
    return false;
  }

  MP4Handle au2c_payload = make_handle(au2c_bytes.data(), au2c_bytes.size());
  if (!au2c_payload) {
    MUX_ERROR("MP4NewHandle(au2C payload) failed");
    return false;
  }

  MP4GenericAtom au2c_atom = nullptr;
  err = MP4NewForeignAtom(&au2c_atom, kAtomTypeAu2C, au2c_payload);
  if (err != MP4NoErr || !au2c_atom) {
    MUX_ERROR("MP4NewForeignAtom('au2C') failed (err={})", err);
    MP4DisposeHandle(au2c_payload);
    return false;
  }

  MP4Handle entry = nullptr;
  err = MP4NewHandle(0, &entry);
  if (err != MP4NoErr || !entry) {
    MUX_ERROR("MP4NewHandle(sample_entry) failed (err={})", err);
    return false;
  }

  err = ISONewGeneralSampleDescription(track_, entry, /*dataRefIdx=*/1,
                                       kSampleEntryTypeAu02, au2c_atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISONewGeneralSampleDescription('au02') failed (err={})", err);
    MP4DisposeHandle(entry);
    return false;
  }

  err = ISOSetSampleDescriptionDimensions(entry, width, height);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOSetSampleDescriptionDimensions failed (err={})", err);
    MP4DisposeHandle(entry);
    return false;
  }

  uint32_t desc_idx = ++next_desc_idx_;
  sample_entries_[desc_idx] = entry;
  return desc_idx == 1;
}

bool Mp4Writer::attach_colr_nclx(MP4Handle entry, const ColrInfo& info) {
  // TODO(https://github.com/MPEGGroup/isobmff/issues/76): replace with a libisomedia helper once landed.
  // ColourInformationBox
  uint8_t payload[11];
  payload[0] = static_cast<uint8_t>((kColourTypeNclx >> 24) & 0xFF);
  payload[1] = static_cast<uint8_t>((kColourTypeNclx >> 16) & 0xFF);
  payload[2] = static_cast<uint8_t>((kColourTypeNclx >> 8) & 0xFF);
  payload[3] = static_cast<uint8_t>(kColourTypeNclx & 0xFF);
  payload[4] = static_cast<uint8_t>((info.colour_primaries >> 8) & 0xFF);
  payload[5] = static_cast<uint8_t>(info.colour_primaries & 0xFF);
  payload[6] = static_cast<uint8_t>((info.transfer_characteristics >> 8) & 0xFF);
  payload[7] = static_cast<uint8_t>(info.transfer_characteristics & 0xFF);
  payload[8] = static_cast<uint8_t>((info.matrix_coefficients >> 8) & 0xFF);
  payload[9] = static_cast<uint8_t>(info.matrix_coefficients & 0xFF);
  payload[10] = static_cast<uint8_t>((info.full_range_flag & 0x1) << 7);

  MP4Handle h = make_handle(payload, sizeof(payload));
  if (!h) {
    MUX_ERROR("MP4NewHandle(colr payload) failed");
    return false;
  }

  MP4GenericAtom atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&atom, kAtomTypeColr, h);
  if (err != MP4NoErr || !atom) {
    MUX_ERROR("MP4NewForeignAtom('colr') failed (err={})", err);
    MP4DisposeHandle(h);
    return false;
  }

  err = ISOAddAtomToSampleDescription(entry, atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOAddAtomToSampleDescription('colr') failed (err={})", err);
    return false;
  }

  MUX_DEBUG("Attached colr/nclx (cp={} tc={} mc={} fr={})", info.colour_primaries,
                info.transfer_characteristics, info.matrix_coefficients,
                info.full_range_flag);
  return true;
}

bool Mp4Writer::add_colr_nclx(const ColrInfo& info, uint32_t desc_idx) {
  auto it = sample_entries_.find(desc_idx);
  if (it == sample_entries_.end()) return false;
  return attach_colr_nclx(it->second, info);
}

uint32_t Mp4Writer::add_sample_entry(const OutOfBandAV2CodecConfigurationBox& av2c, uint16_t width,
                                     uint16_t height, const std::optional<ColrInfo>& colr) {
  if (!track_) return 0;

  std::vector<uint8_t> av2c_bytes = av2c.serialize();
  if (av2c_bytes.empty()) {
    MUX_ERROR("av2C serialization produced empty payload");
    return 0;
  }

  MP4Handle av2c_payload = make_handle(av2c_bytes.data(), av2c_bytes.size());
  if (!av2c_payload) {
    MUX_ERROR("MP4NewHandle(av2C payload) failed");
    return 0;
  }

  MP4GenericAtom av2c_atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&av2c_atom, kAtomTypeAv2C, av2c_payload);
  if (err != MP4NoErr || !av2c_atom) {
    MUX_ERROR("MP4NewForeignAtom('av2C') failed (err={})", err);
    MP4DisposeHandle(av2c_payload);
    return 0;
  }

  MP4Handle entry = nullptr;
  err = MP4NewHandle(0, &entry);
  if (err != MP4NoErr || !entry) {
    MUX_ERROR("MP4NewHandle(sample_entry) failed (err={})", err);
    return 0;
  }

  err = ISONewGeneralSampleDescription(track_, entry, /*dataRefIdx=*/1, kSampleEntryTypeAv02,
                                       av2c_atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISONewGeneralSampleDescription failed (err={})", err);
    MP4DisposeHandle(entry);
    return 0;
  }

  err = ISOSetSampleDescriptionDimensions(entry, width, height);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOSetSampleDescriptionDimensions failed (err={})", err);
    MP4DisposeHandle(entry);
    return 0;
  }

  if (colr && !attach_colr_nclx(entry, *colr)) {
    MP4DisposeHandle(entry);
    return 0;
  }

  uint32_t desc_idx = ++next_desc_idx_;
  sample_entries_[desc_idx] = entry;
  return desc_idx;
}

bool Mp4Writer::add_pixi(const PixiBox& pixi, uint32_t desc_idx) {
  auto it = sample_entries_.find(desc_idx);
  if (it == sample_entries_.end() || !it->second) return false;

  std::vector<uint8_t> payload = pixi.serialize_payload();
  if (payload.empty()) {
    MUX_ERROR("PixiBox::serialize_payload() produced empty payload");
    return false;
  }

  MP4Handle h = make_handle(payload.data(), payload.size());
  if (!h) {
    MUX_ERROR("MP4NewHandle(pixi payload) failed");
    return false;
  }

  MP4GenericAtom atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&atom, kAtomTypePixi, h);
  if (err != MP4NoErr || !atom) {
    MUX_ERROR("MP4NewForeignAtom('pixi') failed (err={})", err);
    MP4DisposeHandle(h);
    return false;
  }

  err = ISOAddAtomToSampleDescription(it->second, atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOAddAtomToSampleDescription('pixi') failed (err={})", err);
    return false;
  }

  MUX_DEBUG("Attached pixi (desc_idx={}, version={}, flags=0x{:x}, num_channels={})",
            desc_idx, pixi.version, pixi.flags, pixi.channels.size());
  return true;
}

bool Mp4Writer::add_alpx(uint8_t premultiplication_mode, uint16_t opaque_value,
                         uint16_t transparent_value, uint32_t desc_idx) {
  auto it = sample_entries_.find(desc_idx);
  if (it == sample_entries_.end() || !it->second || premultiplication_mode > 2) return false;

  // FullBox: version 0, flags = premultiplication_mode (is_float bit 0x4 clear), then two uint16.
  const uint8_t payload[8] = {0, 0, 0, premultiplication_mode,
                              static_cast<uint8_t>(opaque_value >> 8),
                              static_cast<uint8_t>(opaque_value & 0xFF),
                              static_cast<uint8_t>(transparent_value >> 8),
                              static_cast<uint8_t>(transparent_value & 0xFF)};
  MP4Handle h = make_handle(payload, sizeof(payload));
  if (!h) {
    MUX_ERROR("MP4NewHandle(alpx payload) failed");
    return false;
  }
  MP4GenericAtom atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&atom, kAtomTypeAlpx, h);
  if (err != MP4NoErr || !atom) {
    MUX_ERROR("MP4NewForeignAtom('alpx') failed (err={})", err);
    MP4DisposeHandle(h);
    return false;
  }
  err = ISOAddAtomToSampleDescription(it->second, atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOAddAtomToSampleDescription('alpx') failed (err={})", err);
    return false;
  }
  MUX_DEBUG("Attached alpx (desc_idx={}, mode={}, opaque={}, transparent={})", desc_idx,
            premultiplication_mode, opaque_value, transparent_value);
  return true;
}

bool Mp4Writer::add_pasp(uint32_t h_spacing, uint32_t v_spacing, uint32_t desc_idx) {
  auto it = sample_entries_.find(desc_idx);
  if (it == sample_entries_.end() || !it->second || h_spacing == 0 || v_spacing == 0) return false;

  uint8_t payload[8];
  payload[0] = static_cast<uint8_t>((h_spacing >> 24) & 0xFF);
  payload[1] = static_cast<uint8_t>((h_spacing >> 16) & 0xFF);
  payload[2] = static_cast<uint8_t>((h_spacing >> 8) & 0xFF);
  payload[3] = static_cast<uint8_t>(h_spacing & 0xFF);
  payload[4] = static_cast<uint8_t>((v_spacing >> 24) & 0xFF);
  payload[5] = static_cast<uint8_t>((v_spacing >> 16) & 0xFF);
  payload[6] = static_cast<uint8_t>((v_spacing >> 8) & 0xFF);
  payload[7] = static_cast<uint8_t>(v_spacing & 0xFF);

  MP4Handle h = make_handle(payload, sizeof(payload));
  if (!h) {
    MUX_ERROR("MP4NewHandle(pasp payload) failed");
    return false;
  }

  MP4GenericAtom atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&atom, kAtomTypePasp, h);
  if (err != MP4NoErr || !atom) {
    MUX_ERROR("MP4NewForeignAtom('pasp') failed (err={})", err);
    MP4DisposeHandle(h);
    return false;
  }

  err = ISOAddAtomToSampleDescription(it->second, atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOAddAtomToSampleDescription('pasp') failed (err={})", err);
    return false;
  }

  MUX_DEBUG("Attached pasp ({}:{}, desc_idx={})", h_spacing, v_spacing, desc_idx);
  return true;
}

bool Mp4Writer::add_clli(const ClliInfo& info, uint32_t desc_idx) {
  auto it = sample_entries_.find(desc_idx);
  if (it == sample_entries_.end() || !it->second) return false;

  // ContentLightLevelBox (ISO/IEC 14496-12); the AV2 values use the same units.
  uint8_t payload[4];
  payload[0] = static_cast<uint8_t>((info.max_content_light_level >> 8) & 0xFF);
  payload[1] = static_cast<uint8_t>(info.max_content_light_level & 0xFF);
  payload[2] = static_cast<uint8_t>((info.max_pic_average_light_level >> 8) & 0xFF);
  payload[3] = static_cast<uint8_t>(info.max_pic_average_light_level & 0xFF);

  MP4Handle h = make_handle(payload, sizeof(payload));
  if (!h) {
    MUX_ERROR("MP4NewHandle(clli payload) failed");
    return false;
  }

  MP4GenericAtom atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&atom, kAtomTypeClli, h);
  if (err != MP4NoErr || !atom) {
    MUX_ERROR("MP4NewForeignAtom('clli') failed (err={})", err);
    MP4DisposeHandle(h);
    return false;
  }

  err = ISOAddAtomToSampleDescription(it->second, atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOAddAtomToSampleDescription('clli') failed (err={})", err);
    return false;
  }

  MUX_DEBUG("Attached clli (desc_idx={}, max_cll={} max_fall={})", desc_idx,
            info.max_content_light_level, info.max_pic_average_light_level);
  return true;
}

bool Mp4Writer::add_mdcv(const MdcvInfo& info, uint32_t desc_idx) {
  auto it = sample_entries_.find(desc_idx);
  if (it == sample_entries_.end() || !it->second) return false;

  // MasteringDisplayColourVolumeBox (ISO/IEC 14496-12), same field order and units as the AV2
  // payload. Copied verbatim: the order of the primaries is not normative, so it is not changed.
  uint8_t payload[24];
  size_t k = 0;
  auto put16 = [&](uint16_t v) {
    payload[k++] = static_cast<uint8_t>((v >> 8) & 0xFF);
    payload[k++] = static_cast<uint8_t>(v & 0xFF);
  };
  auto put32 = [&](uint32_t v) {
    payload[k++] = static_cast<uint8_t>((v >> 24) & 0xFF);
    payload[k++] = static_cast<uint8_t>((v >> 16) & 0xFF);
    payload[k++] = static_cast<uint8_t>((v >> 8) & 0xFF);
    payload[k++] = static_cast<uint8_t>(v & 0xFF);
  };
  for (int i = 0; i < 3; i++) {
    put16(info.primary_chromaticity_x[i]);
    put16(info.primary_chromaticity_y[i]);
  }
  put16(info.white_point_chromaticity_x);
  put16(info.white_point_chromaticity_y);
  put32(info.luminance_max);
  put32(info.luminance_min);

  MP4Handle h = make_handle(payload, sizeof(payload));
  if (!h) {
    MUX_ERROR("MP4NewHandle(mdcv payload) failed");
    return false;
  }

  MP4GenericAtom atom = nullptr;
  MP4Err err = MP4NewForeignAtom(&atom, kAtomTypeMdcv, h);
  if (err != MP4NoErr || !atom) {
    MUX_ERROR("MP4NewForeignAtom('mdcv') failed (err={})", err);
    MP4DisposeHandle(h);
    return false;
  }

  err = ISOAddAtomToSampleDescription(it->second, atom);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOAddAtomToSampleDescription('mdcv') failed (err={})", err);
    return false;
  }

  MUX_DEBUG("Attached mdcv (desc_idx={}, luminance {}..{})", desc_idx, info.luminance_min,
            info.luminance_max);
  return true;
}

bool Mp4Writer::add_sample(const std::vector<uint8_t>& bytes, uint32_t duration, bool is_sync,
                           int32_t composition_offset, uint32_t desc_idx) {
  if (!media_ || sample_entries_.find(desc_idx) == sample_entries_.end()) return false;

  if (fragmented_) {
    if (!pending_sizes_.empty() &&
        (is_sync || desc_idx != current_desc_idx_ ||
         (max_fragment_ticks_ > 0 && pending_duration_ticks_ >= max_fragment_ticks_))) {
      if (!flush_chunk()) return false;
    }
  } else if (current_desc_idx_ != 0 && desc_idx != current_desc_idx_) {
    if (!flush_chunk()) return false;
  }
  current_desc_idx_ = desc_idx;

  pending_sizes_.push_back(static_cast<uint32_t>(bytes.size()));
  pending_data_.insert(pending_data_.end(), bytes.begin(), bytes.end());
  pending_durations_.push_back(duration);
  pending_duration_ticks_ += duration;
  if (is_sync) {
    pending_sync_indices_.push_back(static_cast<uint32_t>(pending_sizes_.size()));
  }
  if (signed_ctts_enabled_) pending_ctts_offsets_.push_back(composition_offset);
  if (!fragmented_ && samples_per_chunk_ > 0 && pending_sizes_.size() >= samples_per_chunk_) {
    return flush_chunk();
  }
  return true;
}

bool Mp4Writer::enable_signed_composition_offsets() {
  if (!media_) return false;
  if (!pending_sizes_.empty()) {
    MUX_ERROR("enable_signed_composition_offsets() called after samples were buffered");
    return false;
  }
  MP4Err err = MP4UseSignedCompositionTimeOffsets(media_);
  if (err != MP4NoErr) {
    MUX_ERROR("MP4UseSignedCompositionTimeOffsets failed (err={})", err);
    return false;
  }
  signed_ctts_enabled_ = true;
  return true;
}

bool Mp4Writer::enable_fragmentation(uint32_t default_sample_duration,
                                     uint64_t max_fragment_ticks) {
  if (!movie_ || !track_ || !media_ || sample_entries_.empty()) return false;
  if (!pending_sizes_.empty()) {
    MUX_ERROR("enable_fragmentation() called after samples were buffered");
    return false;
  }

  MP4Err err = MP4BeginMediaEdits(media_);
  if (err != MP4NoErr) {
    MUX_ERROR("MP4BeginMediaEdits failed (err={})", err);
    return false;
  }

  err = ISOSetTrackFragmentDefaults(track_, default_sample_duration, /*default_size=*/0,
                                    /*is_sync=*/0, /*pad=*/0);
  if (err != MP4NoErr) {
    MUX_ERROR("ISOSetTrackFragmentDefaults failed (err={})", err);
    return false;
  }

  // Register all sample entries in stsd with 0 samples prior to starting the first fragment.
  MP4Handle empty_h = make_handle(nullptr, 0);
  for (const auto& [idx, entry_h] : sample_entries_) {
    err = MP4AddMediaSamples(media_, empty_h, /*sampleCount=*/0, nullptr, nullptr, entry_h,
                             nullptr, nullptr);
    if (err != MP4NoErr) {
      MUX_ERROR("MP4AddMediaSamples(0, desc_idx={}) failed (err={})", idx, err);
      MP4DisposeHandle(empty_h);
      return false;
    }
    entries_attached_.insert(idx);
  }
  MP4DisposeHandle(empty_h);

  // Set default sample entry index in stbl to 1 so trex->default_sample_description_index = 1.
  auto* mdia = reinterpret_cast<MP4MediaAtomPtr>(media_);
  auto* minf = reinterpret_cast<MP4MediaInformationAtomPtr>(mdia->information);
  auto* stbl = reinterpret_cast<MP4SampleTableAtomPtr>(minf->sampleTable);
  stbl->setDefaultSampleEntry(stbl, 1);

  err = MP4EndMediaEdits(media_);
  if (err != MP4NoErr) {
    MUX_ERROR("MP4EndMediaEdits failed (err={})", err);
    return false;
  }

  fragmented_ = true;
  max_fragment_ticks_ = max_fragment_ticks;
  return true;
}

bool Mp4Writer::flush_chunk() {
  if (pending_sizes_.empty()) return true;
  if (!media_) return false;

  uint32_t n = static_cast<uint32_t>(pending_sizes_.size());

  if (fragmented_) {
    MP4Err frag_err = ISOStartMovieFragment(movie_);
    if (frag_err != MP4NoErr) {
      MUX_ERROR("ISOStartMovieFragment failed (err={})", frag_err);
      return false;
    }
    ++fragment_count_;

    auto* mdia = reinterpret_cast<MP4MediaAtomPtr>(media_);
    auto* traf = reinterpret_cast<MP4TrackFragmentAtomPtr>(mdia->information);
    auto* tfhd = reinterpret_cast<MP4TrackFragmentHeaderAtomPtr>(traf->tfhd);
    tfhd->sample_description_index = current_desc_idx_;
  }

  MP4Handle data = make_handle(pending_data_.data(), pending_data_.size());
  MP4Handle sizes = make_handle(pending_sizes_.data(), n * sizeof(uint32_t));
  MP4Handle durations = make_handle(pending_durations_.data(), n * sizeof(uint32_t));
  // In fragmented mode, TrackFragmentAtom treats sync == nullptr as "all samples are sync",
  // so always pass a non-null handle (even when 0 sync samples are in the fragment).
  MP4Handle sync = (!fragmented_ && pending_sync_indices_.empty())
                     ? nullptr
                     : make_handle(pending_sync_indices_.data(),
                                   pending_sync_indices_.size() * sizeof(uint32_t));
  // Stored as u32 in the handle; libisomedia interprets as int32 when signed ctts is enabled.
  MP4Handle ctts = nullptr;
  if (signed_ctts_enabled_) {
    ctts = make_handle(pending_ctts_offsets_.data(), n * sizeof(int32_t));
  }

  bool already_attached = entries_attached_.count(current_desc_idx_) > 0;
  MP4Handle entry_for_call =
    (fragmented_ || already_attached) ? nullptr : sample_entries_.at(current_desc_idx_);

  MP4Err err = MP4AddMediaSamples(media_, data, n, durations, sizes, entry_for_call,
                                  /*decodingOffsetsH=*/ctts, sync);

  MP4DisposeHandle(data);
  MP4DisposeHandle(sizes);
  MP4DisposeHandle(durations);
  if (sync) MP4DisposeHandle(sync);
  if (ctts) MP4DisposeHandle(ctts);

  if (err != MP4NoErr) {
    MUX_ERROR("MP4AddMediaSamples failed (err={}, samples={})", err, n);
    return false;
  }

  entries_attached_.insert(current_desc_idx_);
  pending_data_.clear();
  pending_sizes_.clear();
  pending_durations_.clear();
  pending_duration_ticks_ = 0;
  pending_sync_indices_.clear();
  pending_ctts_offsets_.clear();
  if (fragmented_) {
    MUX_DEBUG("Flushed movie fragment {}: {} samples (desc_idx={})", fragment_count_, n,
              current_desc_idx_);
  } else {
    MUX_DEBUG("Flushed chunk: {} samples", n);
  }
  return true;
}

bool Mp4Writer::finalize(const std::string& output_path) {
  if (!movie_) return false;
  if (!flush_chunk()) return false;

  // Closing the media edit makes libisomedia compute the media duration. The fragmented path
  // already does this in enable_fragmentation().
  if (!fragmented_ && media_) {
    MP4Err edit_err = MP4EndMediaEdits(media_);
    if (edit_err != MP4NoErr) {
      MUX_ERROR("MP4EndMediaEdits failed (err={})", edit_err);
      return false;
    }
  }

  MP4Err err = MP4WriteMovieToFile(movie_, output_path.c_str());
  if (err != MP4NoErr) {
    MUX_ERROR("MP4WriteMovieToFile failed (err={})", err);
    return false;
  }
  MUX_DEBUG("MP4WriteMovieToFile: {}", output_path);
  return true;
}

}  // namespace av2_obu
