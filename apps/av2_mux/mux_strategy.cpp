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

#include "mux_strategy.h"
#include "mux_log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>

#include <spdlog/spdlog.h>

namespace av2_obu {

namespace {

// Plain decimal digits only (no sign, whitespace or trailing text) that fit in 32 bits.
bool parse_u32(const std::string& s, uint32_t* out) {
  if (s.empty() || s.size() > 10) return false;
  if (!std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
    return false;
  }
  // At most ten digits and no sign, so the value cannot exceed 9999999999 and stoll is wide
  // enough; the digit check above has already ruled out everything it would throw on.
  const long long v = std::stoll(s);
  if (v > 0xFFFFFFFFll) return false;
  *out = static_cast<uint32_t>(v);
  return true;
}

}  // namespace

bool parse_frame_rate(const std::string& spec, UserOptions* opts) {
  if (!opts || spec.empty()) return false;

  const auto slash = spec.find('/');
  if (slash == std::string::npos) {
    // Decimal form. frame_rate_num/den stay 0, so determine_strategy() keeps the
    // timescale = fps * 1000 behaviour.
    // Only plain decimal digits and one dot: strtod would otherwise accept a C99
    // hexadecimal literal, consuming all of it so the end-pointer check below still
    // passes. "0x1Eabc" is a valid hex number (125628) and would configure a
    // 125628 fps track.
    if (spec.find_first_not_of("0123456789.") != std::string::npos) return false;
    if (!std::isdigit(static_cast<unsigned char>(spec[0])) && spec[0] != '.') return false;
    char* end = nullptr;
    const double v = std::strtod(spec.c_str(), &end);
    if (end != spec.c_str() + spec.size()) return false;
    if (!std::isfinite(v) || !(v > 0.0) || v * 1000 > 0xFFFFFFFFull) return false;
    opts->frame_rate = v;
    opts->frame_rate_num = 0;
    opts->frame_rate_den = 0;
    return true;
  }

  uint32_t num = 0;
  uint32_t den = 0;
  if (!parse_u32(spec.substr(0, slash), &num) || !parse_u32(spec.substr(slash + 1), &den)) {
    return false;
  }
  if (num == 0 || den == 0) return false;
  opts->frame_rate_num = num;
  opts->frame_rate_den = den;
  opts->frame_rate = static_cast<double>(num) / static_cast<double>(den);
  return true;
}

std::optional<ColrInfo> parse_colr_override(const std::string& spec) {
  if (spec.empty()) return std::nullopt;
  if (auto profile = colr_profile_by_name(spec)) return profile;

  std::stringstream ss(spec);
  std::string tok;
  std::vector<uint32_t> v;
  while (std::getline(ss, tok, ':')) {
    try {
      v.push_back(static_cast<uint32_t>(std::stoul(tok)));
    } catch (...) {
      MUX_ERROR("--colr-override: '{}' is neither a known profile [{}] nor a numeric tuple",
                spec, supported_colr_profile_names());
      return std::nullopt;
    }
  }
  if (v.size() != 4) {
    MUX_ERROR("--colr-override: expected 4 CICP values 'cp:tc:mc:fr' or a profile name [{}]; "
              "got '{}'",
              supported_colr_profile_names(), spec);
    return std::nullopt;
  }
  return ColrInfo{v[0], v[1], v[2], v[3]};
}

MuxStrategy determine_strategy(const OBUParser::Statistics& stats,
                               const UserOptions& user_opts) {
  MuxStrategy s;

  s.drop_temporal_delimiters = user_opts.drop_temporal_delimiters;
  s.inband_config = user_opts.inband_config;
  s.samples_per_chunk = user_opts.samples_per_chunk;
  s.start_tu = user_opts.start_tu;
  s.num_samples = user_opts.num_samples;
  s.colr_override = parse_colr_override(user_opts.colr_override);
  if (user_opts.alpha_mode == "straight") s.alpha_mode = 0;
  else if (user_opts.alpha_mode == "premult-nonlinear") s.alpha_mode = 1;
  else if (user_opts.alpha_mode == "premult-linear") s.alpha_mode = 2;
  s.fragmentation.enabled = user_opts.fragmented || (user_opts.fragment_duration_ms > 0);
  s.fragmentation.fragment_duration_ms = user_opts.fragment_duration_ms;

  // Timing precedence: --fps > CI timing_info > default 30 fps.
  const auto& ci = stats.content_interpretation;
  const bool ci_usable = ci.has_timing_info && ci.timing_info.time_scale > 0 &&
                         ci.timing_info.num_units_in_display_tick > 0;
  if (user_opts.frame_rate_explicit) {
    if (user_opts.frame_rate_den > 0) {
      // Exact rational form "--fps N/D": store it directly so that e.g. 60000/1001 is
      // represented without rounding (timescale 60000, sample duration 1001).
      s.timescale = user_opts.frame_rate_num;
      s.default_sample_duration = user_opts.frame_rate_den;
      s.frame_rate = static_cast<double>(user_opts.frame_rate_num) /
                     static_cast<double>(user_opts.frame_rate_den);
    } else {
      s.frame_rate = user_opts.frame_rate;
      s.timescale = static_cast<uint32_t>(user_opts.frame_rate * 1000);
      s.default_sample_duration = 1000;
    }
    s.timing_source = MuxStrategy::TimingSource::kCli;
  } else if (ci_usable) {
    const auto& t = ci.timing_info;
    s.timescale = t.time_scale;
    if (t.equal_picture_interval) {
      uint64_t dur = static_cast<uint64_t>(t.num_ticks_per_picture_minus_1 + 1) *
                     t.num_units_in_display_tick;
      s.default_sample_duration =
        dur > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(dur);
    } else {
      // Variable per-frame timing not yet supported; fall back to display-tick.
      s.default_sample_duration = t.num_units_in_display_tick;
      MUX_WARN("CI timing_info has equal_picture_interval=0; using num_units_in_display_tick "
               "as constant duration");
    }
    s.frame_rate = static_cast<double>(t.time_scale) /
                   static_cast<double>(s.default_sample_duration);
    s.timing_source = MuxStrategy::TimingSource::kCiTimingInfo;
  } else {
    s.frame_rate = 30.0;
    s.timescale = 30000;
    s.default_sample_duration = 1000;
    s.timing_source = MuxStrategy::TimingSource::kDefault;
  }

  s.sample_entry_mode = stats.sequence_headers.has_changes
                          ? MuxStrategy::SampleEntryMode::kMultiple
                          : MuxStrategy::SampleEntryMode::kSingle;

  const char* src = "default";
  switch (s.timing_source) {
    case MuxStrategy::TimingSource::kCli: src = "CLI"; break;
    case MuxStrategy::TimingSource::kCiTimingInfo: src = "CI timing_info"; break;
    case MuxStrategy::TimingSource::kDefault: src = "default"; break;
  }
  MUX_DEBUG("Timing: {:.3f} fps (timescale={}, duration={}, source={})", s.frame_rate,
            s.timescale, s.default_sample_duration, src);
  MUX_DEBUG("Strategy: sample_entry_mode={}, drop_TDs={}, samples_per_chunk={}",
            s.sample_entry_mode == MuxStrategy::SampleEntryMode::kMultiple ? "kMultiple"
                                                                           : "kSingle",
            s.drop_temporal_delimiters ? "yes" : "no", s.samples_per_chunk);

  return s;
}

}  // namespace av2_obu
