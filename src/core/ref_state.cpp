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
#include <array>
#include <cstdlib>

#include <av2_obu/core/av2_math.h>
#include <av2_obu/core/av2_sequence_header.h>
#include <av2_obu/core/ref_state.h>

namespace av2_obu {

namespace {

constexpr uint32_t kDecayDistCap = 6;
constexpr int32_t kDistWeightBits = 6;
constexpr std::array<int32_t, kDecayDistCap + 1> kDistScoreLookup = {0, 64, 96, 112, 120, 124, 126};

bool first_slot_with_ref(const DecoderRefState& refs, size_t i) {
  if (!refs.slot(i).valid)
    return false;
  for (size_t j = 0; j < i; j++) {
    if (refs.slot(j).valid && refs.slot(j).counter == refs.slot(i).counter)
      return false;
  }
  return true;
}

bool valid_ref_frame_size(bool check_res, const RefSlotState& s, uint32_t w, uint32_t h) {
  if (!check_res)
    return true;
  return 2 * w >= s.frame_width && 2 * h >= s.frame_height && w <= 16 * s.frame_width &&
         h <= 16 * s.frame_height;
}

bool layers_allow(const AV2SequenceHeader& sh, uint32_t mlayer, uint32_t tlayer,
                  const RefSlotState& s) {
  return sh.TLayerDependencyMap[mlayer][tlayer][s.tlayer_id] &&
         sh.MLayerDependencyMap[mlayer][s.mlayer_id];
}

struct Scores {
  uint32_t n = 0;
  std::array<uint32_t, NUM_REF_FRAMES> index{};
  std::array<int32_t, NUM_REF_FRAMES> score{};
  std::array<int32_t, NUM_REF_FRAMES> order_hint{};
  std::array<int32_t, NUM_REF_FRAMES> distance{};
  std::array<uint32_t, NUM_REF_FRAMES> base_q{};
  std::array<uint32_t, NUM_REF_FRAMES> layer{};

  bool new_score_or_dist(int32_t d, int32_t sc, uint32_t mlayer) const {
    for (uint32_t i = 0; i < n; i++) {
      if (order_hint[i] == d && score[i] == sc && layer[i] == mlayer)
        return false;
    }
    return true;
  }

  // get_unmapped_ref( qThresh )
  int32_t unmapped_ref(uint32_t q_thresh) const {
    uint32_t n_past = 0, n_future = 0;
    int32_t max_past = 0, max_future = 0;
    int32_t past_idx = 0, future_idx = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (base_q[i] < q_thresh)
        continue;
      const int32_t d = distance[i];
      if (d > 0) {
        if (d > max_past) {
          max_past = d;
          past_idx = static_cast<int32_t>(i);
        }
        n_past++;
      } else if (d < 0) {
        if (-d > max_future) {
          max_future = -d;
          future_idx = static_cast<int32_t>(i);
        }
        n_future++;
      }
    }
    if (n_past > n_future)
      return past_idx;
    if (n_past < n_future)
      return future_idx;
    if (n_past > 0)
      return max_past >= max_future ? past_idx : future_idx;
    return -1;
  }

  void bubble_sort() {
    for (uint32_t i = n; i-- > 1;) {
      for (uint32_t j = 0; j < i; j++) {
        if (score[j] > score[j + 1]) {
          std::swap(index[j], index[j + 1]);
          std::swap(score[j], score[j + 1]);
          std::swap(order_hint[j], order_hint[j + 1]);
          std::swap(distance[j], distance[j + 1]);
          std::swap(base_q[j], base_q[j + 1]);
        }
      }
    }
  }
};

}  // namespace

int32_t get_relative_dist(int32_t a, int32_t b) {
  if (a == RESTRICTED_OH && b == RESTRICTED_OH)
    return 0;
  if (a == RESTRICTED_OH)
    return 127;
  if (b == RESTRICTED_OH)
    return -127;
  return Clip3(-127, 127, a - b);
}

void DecoderRefState::invalidate_all() {
  for (RefSlotState& s : slots_)
    s.valid = false;
}

void DecoderRefState::refresh(uint32_t refresh_frame_flags, const RefSlotState& frame) {
  frame_counter_++;
  bool first = true;
  for (size_t i = 0; i < slots_.size(); i++) {
    if (((refresh_frame_flags >> i) & 1) == 0)
      continue;
    slots_[i] = frame;
    slots_[i].valid =
      (frame.frame_type == KEY_FRAME || frame.frame_type == SWITCH_FRAME) ? first : true;
    slots_[i].counter = static_cast<uint32_t>(frame_counter_);
    first = false;
  }
}

RefSelection get_ref_frames(const DecoderRefState& refs, const AV2SequenceHeader& sh,
                            const RefSelectionInput& in, bool check_res) {
  const uint32_t num_ref_frames = sh.inter_config.NumRefFrames;
  std::array<int32_t, NUM_REF_FRAMES> map_order_hint;
  std::array<uint32_t, NUM_REF_FRAMES> map_base_q{};
  map_order_hint.fill(-1);
  int32_t max_disp = 0;
  for (uint32_t i = 0; i < num_ref_frames; i++) {
    const RefSlotState& s = refs.slot(i);
    if (first_slot_with_ref(refs, i) && s.order_hint != RESTRICTED_OH &&
        (!in.is_bridge || i == in.bridge_frame_ref_idx) && (in.allowed_frames & (1u << i)) &&
        layers_allow(sh, in.obu_mlayer_id, in.obu_tlayer_id, s)) {
      if (valid_ref_frame_size(check_res, s, in.frame_width, in.frame_height)) {
        map_order_hint[i] = s.order_hint;
      }
      map_base_q[i] = s.base_q_idx;
      max_disp = std::max(max_disp, s.order_hint);
    }
  }

  Scores sc;
  uint32_t max_q = 0, min_q = 0;
  for (uint32_t i = 0; i < num_ref_frames; i++) {
    const int32_t d = map_order_hint[i];
    if (d == -1)
      continue;
    const RefSlotState& s = refs.slot(i);
    const uint32_t q = map_base_q[i];
    const int32_t disp_diff = get_relative_dist(in.order_hint, d);
    const int32_t t_dist = std::abs(disp_diff) + static_cast<int32_t>(in.obu_mlayer_id) -
                           static_cast<int32_t>(s.mlayer_id);
    int32_t score;
    if (max_disp > in.order_hint) {
      score = t_dist * (1 << kDistWeightBits) + static_cast<int32_t>(q);
    } else {
      score = kDistScoreLookup[std::min<uint32_t>(std::max(t_dist, 0), kDecayDistCap)] +
              std::max<int32_t>(t_dist - static_cast<int32_t>(kDecayDistCap), 0) +
              static_cast<int32_t>(q);
    }
    const uint32_t ref_ratio = FloorLog2(s.frame_width * s.frame_height);
    score -= static_cast<int32_t>(ref_ratio << 5);
    if (!sc.new_score_or_dist(d, score, s.mlayer_id))
      continue;
    sc.index[sc.n] = i;
    sc.score[sc.n] = score;
    sc.order_hint[sc.n] = d;
    sc.distance[sc.n] = disp_diff;
    sc.base_q[sc.n] = q;
    sc.layer[sc.n] = s.mlayer_id;
    if (sc.n == 0) {
      min_q = max_q = q;
    } else {
      min_q = std::min(q, min_q);
      max_q = std::max(q, max_q);
    }
    sc.n++;
  }

  if (sc.n > REFS_PER_FRAME) {
    const int32_t unmapped = sc.unmapped_ref((max_q + min_q + 1) / 2);
    if (unmapped >= 0)
      sc.score[unmapped] = 0x7fffffff;
  }
  sc.bubble_sort();

  RefSelection out;
  out.num_total_refs = std::min<uint32_t>(sc.n, sh.inter_config.ActiveNumRefFrames);
  for (uint32_t i = 0; i < out.num_total_refs; i++) {
    out.ref_frame_idx[i] = sc.index[i];
    out.score_distance[i] = sc.distance[i];
  }

  if (check_res && !in.is_bridge) {
    for (uint32_t i = 0; i < num_ref_frames; i++) {
      const RefSlotState& s = refs.slot(i);
      if (s.valid && s.order_hint == RESTRICTED_OH &&
          layers_allow(sh, in.obu_mlayer_id, in.obu_tlayer_id, s) &&
          (in.allowed_frames & (1u << i)) &&
          out.num_total_refs < sh.inter_config.ActiveNumRefFrames) {
        out.ref_frame_idx[out.num_total_refs++] = i;
      }
    }
  }
  return out;
}

PastFutureRefs get_past_future_cur_ref_lists(const DecoderRefState& refs,
                                             const RefSelection& selection) {
  PastFutureRefs out;
  auto order_hint_of = [&](int32_t i) { return refs.slot(selection.ref_frame_idx[i]).order_hint; };
  for (uint32_t i = 0; i < selection.num_total_refs; i++) {
    if (order_hint_of(static_cast<int32_t>(i)) == RESTRICTED_OH)
      continue;
    const int32_t dist = selection.score_distance[i];
    const int32_t idx = static_cast<int32_t>(i);
    if (dist > 0) {
      out.num_past_refs++;
      if (out.closest_past == kNoRef || dist < selection.score_distance[out.closest_past]) {
        out.closest_past = idx;
      }
    } else if (dist < 0) {
      out.num_future_refs++;
      if (out.furthest_future == kNoRef ||
          order_hint_of(out.furthest_future) < order_hint_of(idx)) {
        out.furthest_future = idx;
      }
      if (out.closest_future == kNoRef || order_hint_of(idx) < order_hint_of(out.closest_future)) {
        out.closest_future = idx;
      }
    }
  }
  return out;
}

bool is_first_slot_with_ref(const DecoderRefState& refs, size_t i) {
  return first_slot_with_ref(refs, i);
}

int32_t get_disp_order_hint(const DecoderRefState& refs, const AV2SequenceHeader& sh,
                            uint32_t obu_mlayer_id, uint32_t obu_tlayer_id,
                            uint32_t order_hint_lsbs, bool lsbs_are_final) {
  if (lsbs_are_final)
    return static_cast<int32_t>(order_hint_lsbs);
  int32_t max_disp = 0;
  for (uint32_t i = 0; i < sh.inter_config.NumRefFrames; i++) {
    const RefSlotState& s = refs.slot(i);
    if (s.valid && layers_allow(sh, obu_mlayer_id, obu_tlayer_id, s) &&
        (s.implicit_output_frame || s.immediate_output_frame)) {
      max_disp = std::max(max_disp, s.order_hint);
    }
  }
  const uint32_t bits = sh.inter_config.OrderHintBits;
  int32_t disp = static_cast<int32_t>(order_hint_lsbs);
  const int32_t offset = max_disp - static_cast<int32_t>((1u << bits) >> 1) - disp;
  if (offset >= 0)
    disp += ((offset >> bits) + 1) << bits;
  return disp;
}

}  // namespace av2_obu
