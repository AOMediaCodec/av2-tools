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

#include <gtest/gtest.h>

#include <av2_obu/core/av2_sequence_header.h>
#include <av2_obu/core/ref_state.h>

namespace av2_obu {
namespace {

AV2SequenceHeader single_layer_sequence(uint32_t num_ref_frames = 8, uint32_t active_refs = 7,
                                        uint32_t order_hint_bits = 7) {
  AV2SequenceHeader sh;
  sh.TLayerDependencyMap[0][0][0] = 1;
  sh.MLayerDependencyMap[0][0] = 1;
  sh.inter_config.NumRefFrames = num_ref_frames;
  sh.inter_config.ActiveNumRefFrames = active_refs;
  sh.inter_config.OrderHintBits = order_hint_bits;
  return sh;
}

RefSlotState frame(int32_t order_hint, uint32_t base_q, uint32_t frame_type = INTER_FRAME) {
  RefSlotState f;
  f.order_hint = order_hint;
  f.base_q_idx = base_q;
  f.frame_type = frame_type;
  f.frame_width = 64;
  f.frame_height = 64;
  f.immediate_output_frame = true;
  return f;
}

RefSelectionInput input_at(int32_t order_hint) {
  RefSelectionInput in;
  in.order_hint = order_hint;
  in.frame_width = 64;
  in.frame_height = 64;
  return in;
}

}  // namespace

TEST(RefState, RelativeDistClipsAndTreatsRestrictedAsFarAway) {
  EXPECT_EQ(get_relative_dist(10, 4), 6);
  EXPECT_EQ(get_relative_dist(4, 10), -6);
  EXPECT_EQ(get_relative_dist(1000, 0), 127);
  EXPECT_EQ(get_relative_dist(0, 1000), -127);
  EXPECT_EQ(get_relative_dist(RESTRICTED_OH, RESTRICTED_OH), 0);
  EXPECT_EQ(get_relative_dist(RESTRICTED_OH, 5), 127);
  EXPECT_EQ(get_relative_dist(5, RESTRICTED_OH), -127);
}

TEST(RefState, RefreshStoresTheFrameInEverySelectedSlot) {
  DecoderRefState refs;
  refs.refresh(0b0101, frame(10, 100));
  EXPECT_TRUE(refs.slot(0).valid);
  EXPECT_FALSE(refs.slot(1).valid);
  EXPECT_TRUE(refs.slot(2).valid);
  EXPECT_EQ(refs.slot(0).order_hint, 10);
  EXPECT_EQ(refs.slot(0).counter, refs.slot(2).counter);

  refs.refresh(0b0010, frame(11, 90));
  EXPECT_NE(refs.slot(1).counter, refs.slot(0).counter);
  EXPECT_EQ(refs.slot(0).order_hint, 10);
}

TEST(RefState, OnlyTheFirstSlotOfAKeyFrameIsValid) {
  DecoderRefState refs;
  refs.refresh(0b0111, frame(0, 100, KEY_FRAME));
  EXPECT_TRUE(refs.slot(0).valid);
  EXPECT_FALSE(refs.slot(1).valid);
  EXPECT_FALSE(refs.slot(2).valid);
}

TEST(RefState, DispOrderHintLiftsLsbsPastTheWrap) {
  const AV2SequenceHeader sh = single_layer_sequence(8, 7, /*order_hint_bits=*/4);
  DecoderRefState refs;
  refs.refresh(0b1, frame(14, 100));
  // maxDisp 14, lsbs 1: offset = 14 - 8 - 1 = 5, so the hint wraps to 1 + 16.
  EXPECT_EQ(get_disp_order_hint(refs, sh, 0, 0, 1, false), 17);
  // lsbs 12 is within half a period of 14: no wrap.
  EXPECT_EQ(get_disp_order_hint(refs, sh, 0, 0, 12, false), 12);
  // A closed loop key frame keeps its lsbs.
  EXPECT_EQ(get_disp_order_hint(refs, sh, 0, 0, 3, true), 3);
}

TEST(RefState, DispOrderHintOnlyCountsFramesThatAreOutput) {
  const AV2SequenceHeader sh = single_layer_sequence(8, 7, 4);
  DecoderRefState refs;
  RefSlotState hidden = frame(14, 100);
  hidden.immediate_output_frame = false;
  refs.refresh(0b1, hidden);
  EXPECT_EQ(get_disp_order_hint(refs, sh, 0, 0, 1, false), 1);
}

TEST(RefState, RefsAreRankedByDistanceAndQuantizer) {
  const AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  refs.refresh(1u << 0, frame(0, 100));
  refs.refresh(1u << 1, frame(8, 120));
  refs.refresh(1u << 2, frame(4, 110));

  // At order hint 6: distances 6, -2 and 2; scores 100, -136 and -146.
  const RefSelection sel = get_ref_frames(refs, sh, input_at(6), false);
  ASSERT_EQ(sel.num_total_refs, 3u);
  EXPECT_EQ(sel.ref_frame_idx[0], 2u);
  EXPECT_EQ(sel.ref_frame_idx[1], 1u);
  EXPECT_EQ(sel.ref_frame_idx[2], 0u);
  EXPECT_EQ(sel.score_distance[0], 2);
  EXPECT_EQ(sel.score_distance[1], -2);
  EXPECT_EQ(sel.score_distance[2], 6);

  const PastFutureRefs lists = get_past_future_cur_ref_lists(refs, sel);
  EXPECT_EQ(lists.num_past_refs, 2u);
  EXPECT_EQ(lists.num_future_refs, 1u);
  EXPECT_EQ(lists.closest_past, 0);
  EXPECT_EQ(lists.closest_future, 1);
  EXPECT_EQ(lists.furthest_future, 1);
}

TEST(RefState, ASlotHoldingTheSameFrameIsCountedOnce) {
  const AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  refs.refresh(0b0011, frame(4, 100));
  refs.refresh(0b0100, frame(2, 100));
  const RefSelection sel = get_ref_frames(refs, sh, input_at(6), false);
  EXPECT_EQ(sel.num_total_refs, 2u);
}

TEST(RefState, SlotsOutsideAllowedFramesOrLayersAreSkipped) {
  AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  refs.refresh(1u << 0, frame(2, 100));
  refs.refresh(1u << 1, frame(3, 100));
  refs.refresh(1u << 2, frame(4, 100));
  refs.slot(2).tlayer_id = 1;  // no dependency on temporal layer 1

  RefSelectionInput in = input_at(6);
  in.allowed_frames = 0b010;
  const RefSelection sel = get_ref_frames(refs, sh, in, false);
  ASSERT_EQ(sel.num_total_refs, 1u);
  EXPECT_EQ(sel.ref_frame_idx[0], 1u);

  in.allowed_frames = 0xFFFFFFFFu;
  EXPECT_EQ(get_ref_frames(refs, sh, in, false).num_total_refs, 2u);
}

TEST(RefState, ARefWithAnUnusableSizeIsDroppedOnlyWhenResolutionIsChecked) {
  const AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  RefSlotState big = frame(2, 100);
  big.frame_width = 256;  // more than twice the 64 pixel current frame
  refs.refresh(1u << 0, big);
  refs.refresh(1u << 1, frame(3, 100));
  EXPECT_EQ(get_ref_frames(refs, sh, input_at(6), false).num_total_refs, 2u);
  const RefSelection checked = get_ref_frames(refs, sh, input_at(6), true);
  ASSERT_EQ(checked.num_total_refs, 1u);
  EXPECT_EQ(checked.ref_frame_idx[0], 1u);
}

TEST(RefState, RestrictedRefsAreAppendedWhenResolutionIsChecked) {
  const AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  refs.refresh(1u << 0, frame(3, 100));
  refs.refresh(1u << 1, frame(RESTRICTED_OH, 100));
  EXPECT_EQ(get_ref_frames(refs, sh, input_at(6), false).num_total_refs, 1u);
  const RefSelection sel = get_ref_frames(refs, sh, input_at(6), true);
  ASSERT_EQ(sel.num_total_refs, 2u);
  EXPECT_EQ(sel.ref_frame_idx[1], 1u);
}

TEST(RefState, BridgeFramesOnlyUseTheirBridgeRef) {
  const AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  refs.refresh(1u << 0, frame(2, 100));
  refs.refresh(1u << 1, frame(3, 100));
  RefSelectionInput in = input_at(6);
  in.is_bridge = true;
  in.bridge_frame_ref_idx = 1;
  const RefSelection sel = get_ref_frames(refs, sh, in, true);
  ASSERT_EQ(sel.num_total_refs, 1u);
  EXPECT_EQ(sel.ref_frame_idx[0], 1u);
}

TEST(RefState, TheNumberOfRefsIsCappedByActiveNumRefFrames) {
  const AV2SequenceHeader sh = single_layer_sequence(8, /*active_refs=*/2);
  DecoderRefState refs;
  for (uint32_t i = 0; i < 4; i++)
    refs.refresh(1u << i, frame(2 + static_cast<int32_t>(i), 100));
  EXPECT_EQ(get_ref_frames(refs, sh, input_at(10), false).num_total_refs, 2u);
}

TEST(RefState, TooManyRefsDropTheFurthestPastOne) {
  // Eight past references at distances 10..3 and equal quantizers: the furthest is dropped.
  const AV2SequenceHeader sh = single_layer_sequence(8, 7);
  DecoderRefState refs;
  for (uint32_t i = 0; i < 8; i++)
    refs.refresh(1u << i, frame(10 + static_cast<int32_t>(i), 100));
  const RefSelection sel = get_ref_frames(refs, sh, input_at(20), false);
  ASSERT_EQ(sel.num_total_refs, 7u);
  const uint32_t expected[7] = {7, 6, 5, 4, 3, 2, 1};
  for (uint32_t i = 0; i < 7; i++)
    EXPECT_EQ(sel.ref_frame_idx[i], expected[i]);
}

TEST(RefState, RestrictedRefsAreNotCountedAsPastOrFuture) {
  const AV2SequenceHeader sh = single_layer_sequence();
  DecoderRefState refs;
  refs.refresh(1u << 0, frame(3, 100));
  refs.refresh(1u << 1, frame(RESTRICTED_OH, 100));
  const RefSelection sel = get_ref_frames(refs, sh, input_at(6), true);
  const PastFutureRefs lists = get_past_future_cur_ref_lists(refs, sel);
  EXPECT_EQ(lists.num_past_refs, 1u);
  EXPECT_EQ(lists.num_future_refs, 0u);
}

}  // namespace av2_obu
