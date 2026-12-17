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

#include <array>
#include <cstdint>

#include <av2_obu/core/av2_types.h>

namespace av2_obu {

struct AV2SequenceHeader;

constexpr int32_t RESTRICTED_OH = -1;
constexpr int32_t kNoRef = -1;

// get_relative_dist( a, b ), clipped to [-127, 127]; RESTRICTED_OH sorts as far away.
int32_t get_relative_dist(int32_t a, int32_t b);

// The reference frame state the frame header syntax depends on (Ref* arrays of the spec).
struct RefSlotState {
  bool valid = false;
  int32_t order_hint = 0;
  uint32_t order_hint_lsbs = 0;
  uint32_t counter = 0;  // equal counters mean the same frame stored in several slots
  uint32_t frame_type = KEY_FRAME;
  uint32_t mlayer_id = 0;
  uint32_t tlayer_id = 0;
  int32_t long_term_id = -1;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t base_q_idx = 0;
  bool implicit_output_frame = false;
  bool immediate_output_frame = false;
  bool filters_on[3] = {};            // RefFrameFiltersOn: frame-level loop restoration filters
  uint32_t num_filter_classes = 1;    // RefNumFilterClasses
  uint32_t num_total_refs = 0;        // RefNumTotalRefs
};

class DecoderRefState {
public:
  RefSlotState& slot(size_t i) { return slots_[i]; }
  const RefSlotState& slot(size_t i) const { return slots_[i]; }

  void invalidate_all();

  // Reference frame update process: stores `frame` in every slot whose bit is set in
  // refresh_frame_flags. The first slot of a key or switch frame is the only valid one.
  void refresh(uint32_t refresh_frame_flags, const RefSlotState& frame);

private:
  std::array<RefSlotState, NUM_REF_FRAMES> slots_{};
  int64_t frame_counter_ = -1;
};

// first_slot_with_ref( i ): slot i holds a frame and no lower slot holds the same frame.
bool is_first_slot_with_ref(const DecoderRefState& refs, size_t i);

// Inputs of get_ref_frames() that come from the OBU and the frame header.
struct RefSelectionInput {
  uint32_t obu_mlayer_id = 0;
  uint32_t obu_tlayer_id = 0;
  bool is_bridge = false;
  uint32_t bridge_frame_ref_idx = 0;
  int32_t order_hint = 0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t allowed_frames = 0xFFFFFFFFu;  // AllowedFrames; -1 means every slot
};

// ref_frame_idx[] with the order hint distance of each entry (ScoresDistance).
struct RefSelection {
  uint32_t num_total_refs = 0;
  std::array<uint32_t, NUM_REF_FRAMES> ref_frame_idx{};
  std::array<int32_t, NUM_REF_FRAMES> score_distance{};
};

// Get ref frames process. `check_res` is the checkRes input (reference size is validated).
RefSelection get_ref_frames(const DecoderRefState& refs, const AV2SequenceHeader& sh,
                            const RefSelectionInput& in, bool check_res);

// Get past future cur ref lists process.
struct PastFutureRefs {
  uint32_t num_past_refs = 0;
  uint32_t num_future_refs = 0;
  int32_t closest_past = kNoRef;
  int32_t closest_future = kNoRef;
  int32_t furthest_future = kNoRef;
};
PastFutureRefs get_past_future_cur_ref_lists(const DecoderRefState& refs,
                                             const RefSelection& selection);

// get_disp_order_hint(): lifts OrderHintLsbs to a display order hint.
int32_t get_disp_order_hint(const DecoderRefState& refs, const AV2SequenceHeader& sh,
                            uint32_t obu_mlayer_id, uint32_t obu_tlayer_id,
                            uint32_t order_hint_lsbs, bool lsbs_are_final);

}  // namespace av2_obu
