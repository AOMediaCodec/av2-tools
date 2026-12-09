#!/usr/bin/env python3
"""
gen_fixtures.py -- synthetic AV2 test bitstreams for the validation harness.

Drives the repo's EXISTING generators (scripts/generate_test_ci.py,
scripts/generate_test_metadata.py, scripts/av2_obu_writer.py) by importing
them. It does NOT modify them.

Two deliberate local re-implementations, both justified:

1. `uvlc()`  -- scripts/av2_obu_writer.py:96-117 `BitWriter.write_uvlc` is
   WRONG for every value of the form 2**k - 1 (1, 3, 7, 15, 31): its loop
   condition is `while temp > (1 << (leading_zeros + 1))` where it must be
   `>=`, so it under-counts leading zeros. Writing 1 emits a single `1` bit,
   which the parser decodes as 0. We need correct uvlc for the sequence
   header, so a correct writer lives here. The upstream script is untouched.

2. metadata type numbers -- scripts/av2_obu_writer.py:37-59 carries the AV1
   numbering (METADATA_TYPE_SCALABILITY = 3, ITUT_T35 = 4, ...). AV2 v1.0.0
   Table 6.17 has NO SCALABILITY type: 3=ITUT_T35, 4=TIMECODE,
   5=DECODED_FRAME_HASH, 6=BANDING_HINTS, 7=ICC_PROFILE, 8=SCAN_TYPE,
   9=TEMPORAL_POINT_INFO, 10=USER_DATA_UNREGISTERED. We therefore import the
   generators' PAYLOAD BUILDER FUNCTIONS but supply our own spec-correct type
   numbers.

Temporal-unit scaffold
----------------------
A bare metadata/CI OBU is not muxable: Av2Muxer::setup_video_track() fails with
"No Sequence Header OBU found" (apps/av2_mux/av2_muxer.cpp:107-112), and a TU
containing only a TD is empty so "No temporal units found" fires. Every muxable
fixture is therefore wrapped as

    TD (0x01 0x08) | SEQUENCE_HEADER | <payload under test> | CLK

per spec 7.3.7/7.3.6 ordering. The sequence header body is built field-by-field
from the parser in src/core/av2_sequence_header.cpp:799-991; the CLK frame
header from src/core/tile_group_header.cpp:21-45 +
src/core/frame_header_info.cpp:39-377.

Known generator limitation (verified, not assumed)
--------------------------------------------------
`--no-byte-alignment` / `skip_byte_alignment=True` CANNOT produce a
non-byte-aligned payload: `BitWriter.to_bytes()` unconditionally zero-pads to a
byte boundary, so the aligned and "unaligned" variants are BYTE-IDENTICAL for
timecode, banding_hints and temporal_point_info alike (checked by running them).
What actually exercises the `metadata_unit_remaining_bit` padding path is a
payload whose natural parse ends mid-byte inside a whole-byte payload:
banding_hints consumes 3 bits of an 8-bit payload (5 padding bits), timecode 23
of 24 (1 padding bit), temporal_point_info 15 of 16 (1 padding bit). Those are
the fixtures emitted for metadata-unaligned-payload; the no-op flag is not used.
"""

import argparse
import json
import os
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))

from av2_obu_writer import (  # noqa: E402
    BitWriter,
    create_obu,
    write_leb128,
    OBU_SEQUENCE_HEADER,
    OBU_TEMPORAL_DELIMITER,
    OBU_CLK,
    OBU_REGULAR_TILE_GROUP,
    OBU_METADATA_SHORT,
    OBU_METADATA_GROUP,
    OBU_CONTENT_INTERPRETATION,
)
from generate_test_ci import content_interpretation  # noqa: E402
from generate_test_metadata import (  # noqa: E402
    metadata_short_obu,
    metadata_group_obu,
    metadata_hdr_cll,
    metadata_hdr_mdcv,
    metadata_itut_t35,
    metadata_timecode,
    metadata_decoded_frame_hash,
    metadata_banding_hints,
    metadata_icc_profile,
    metadata_scan_type,
    metadata_temporal_point_info,
)

# --- AV2 v1.0.0 Table 6.17 (spec lines 21487-21562) ------------------------
MT_HDR_CLL = 1
MT_HDR_MDCV = 2
MT_ITUT_T35 = 3
MT_TIMECODE = 4
MT_DECODED_FRAME_HASH = 5
MT_BANDING_HINTS = 6
MT_ICC_PROFILE = 7
MT_SCAN_TYPE = 8
MT_TEMPORAL_POINT_INFO = 9
MT_USER_DATA_UNREGISTERED = 10

SPEC_NAMES = {
    1: "HDR_CLL", 2: "HDR_MDCV", 3: "ITUT_T35", 4: "TIMECODE",
    5: "DECODED_FRAME_HASH", 6: "BANDING_HINTS", 7: "ICC_PROFILE",
    8: "SCAN_TYPE", 9: "TEMPORAL_POINT_INFO", 10: "USER_DATA_UNREGISTERED",
}

TD_OBU = bytes([0x01, 0x08])  # leb128(1) || [ext=0|type=2|tlayer=0]

# Scaffold geometry. 64x64 keeps frame_width_bits_minus_1 = 5.
FRAME_W = 64
FRAME_H = 64
DEFAULT_TIMESCALE = 30000  # mux_strategy.cpp:82-87 default 30 fps


# ---------------------------------------------------------------------------
# Correct uvlc / ns writers (see module docstring, point 1)
# ---------------------------------------------------------------------------

def uvlc_bits(value):
    """Correct uvlc(): z zeros, a 1, then z bits of (value+1 - 2**z)."""
    assert value >= 0
    t = value + 1
    z = t.bit_length() - 1          # floor(log2(value+1))
    bits = [0] * z + [1]
    rest = t - (1 << z)
    for i in range(z - 1, -1, -1):
        bits.append((rest >> i) & 1)
    return bits


def ns_bits(n, value):
    """ns(n) per AV2 spec: w = FloorLog2(n)+1, m = (1<<w) - n."""
    assert n > 0 and 0 <= value < n
    w = (n.bit_length() - 1) + 1
    m = (1 << w) - n
    if value < m:
        return [(value >> i) & 1 for i in range(w - 2, -1, -1)]
    # value >= m: encode (value + m) in w bits
    v = value + m
    return [(v >> i) & 1 for i in range(w - 1, -1, -1)]


class BW(BitWriter):
    """BitWriter plus a correct uvlc and an ns writer."""

    def uvlc(self, value):
        self.bits.extend(uvlc_bits(value))

    def ns(self, n, value):
        self.bits.extend(ns_bits(n, value))


# ---------------------------------------------------------------------------
# Sequence header
# ---------------------------------------------------------------------------

def sequence_header_payload(monotonic=1, seq_level_idx=0,
                            width=FRAME_W, height=FRAME_H,
                            order_hint_bits_minus_1=0):
    """Build a minimal multi-picture sequence header payload.

    Field order follows AV2SequenceHeader::parse
    (src/core/av2_sequence_header.cpp:799-991) exactly. Multi-picture
    (single_picture_header_flag = 0), 4:2:0, 10-bit, no decoder model,
    no tile info, no cropping, 64x64 superblocks.

    Terminated with obu_extension_flag = 0 + trailing_one_bit = 1 + zero pad,
    which is what BaseOBU::parse_obu_trailing_bits (src/core/base_obu.cpp:
    271-303) requires: first slack bit 1, remaining 0, slack in 1..8.
    """
    b = BW()

    # --- sequence_header_obu() top level ---
    b.uvlc(0)                       # seq_header_id
    b.write_f(5, 0)                 # seq_profile_idc
    b.write_f(1, 0)                 # single_picture_header_flag
    b.write_f(5, seq_level_idx)     # seq_level_idx (<= 3 => no seq_tier)
    assert seq_level_idx <= 3, "seq_level_idx > 3 adds seq_tier; not modelled"
    b.uvlc(0)                       # chroma_format_idc: 0 = 4:2:0
    b.uvlc(0)                       # bit_depth_idc: 0 = 10-bit

    # --- layer block (single_picture_header_flag == 0) ---
    b.write_f(3, 0)                 # seq_lcr_id
    b.write_f(1, 0)                 # still_picture
    b.write_f(2, 0)                 # max_tlayer_id  (0 => no tlayer dep map)
    b.write_f(3, 0)                 # max_mlayer_id  (0 => no mlayer dep map)
    b.write_f(1, monotonic)         # monotonic_output_order_flag

    # --- dimensions ---
    wbits = max(1, (width - 1).bit_length())
    hbits = max(1, (height - 1).bit_length())
    b.write_f(4, wbits - 1)         # frame_width_bits_minus_1
    b.write_f(4, hbits - 1)         # frame_height_bits_minus_1
    b.write_f(wbits, width - 1)     # max_frame_width_minus_1
    b.write_f(hbits, height - 1)    # max_frame_height_minus_1
    b.write_f(1, 0)                 # seq_cropping_window_present_flag

    # --- decoder model ---
    b.write_f(1, 0)                 # seq_initial_display_delay_present_flag
    b.write_f(1, 0)                 # decoder_model_info_present_flag

    # --- sequence_partition_config() (av2_sequence_header.cpp:75-117) ---
    b.write_f(1, 0)                 # use_256x256_superblock
    b.write_f(1, 0)                 # use_128x128_superblock -> SB 64x64
    b.write_f(1, 0)                 # enable_sdp (read: not monochrome)
    b.write_f(1, 0)                 # enable_ext_partitions
    b.write_f(1, 0)                 # reduce_pb_aspect_ratio

    # --- sequence_segment_config() (:154-169) ---
    b.write_f(1, 0)                 # enable_ext_seg
    b.write_f(1, 0)                 # seq_seg_info_present_flag

    # --- sequence_intra_config() (:180-198) ---
    b.write_f(1, 0)                 # enable_dip
    b.write_f(1, 0)                 # enable_intra_edge_filter
    b.write_f(1, 0)                 # enable_mrls
    b.write_f(1, 0)                 # enable_cfl_intra
    b.write_f(2, 0)                 # cfl_ds_filter_index (not monochrome)
    b.write_f(1, 0)                 # enable_mhccp
    b.write_f(1, 0)                 # enable_ibp

    # --- sequence_inter_config(), multi-picture branch (:252-354) ---
    for _ in range(4):
        b.write_f(1, 0)             # seq_enabled_motion_modes[1..4]
    b.write_f(1, 0)                 # enable_masked_compound
    b.write_f(1, 0)                 # enable_ref_frame_mvs
    b.write_f(4, order_hint_bits_minus_1)   # order_hint_bits_minus_1
    b.write_f(1, 0)                 # enable_refmvbank
    b.write_f(1, 1)                 # disable_drl_reorder = 1
    b.write_f(1, 0)                 # explicit_ref_frame_map
    b.write_f(1, 0)                 # explicit_num_ref_frames -> NumRefFrames=8
    b.write_f(3, 0)                 # long_term_frame_id_bits
    b.ns(5, 0)                      # seq_max_drl_bits_minus_1
    b.write_f(1, 0)                 # allow_frame_max_drl_bits
    b.ns(3, 0)                      # seq_max_bvp_drl_bits_minus_1
    b.write_f(1, 0)                 # allow_frame_max_bvp_drl_bits
    b.write_f(2, 0)                 # num_same_ref_compound
    b.write_f(1, 0)                 # enable_tip
    b.write_f(1, 0)                 # enable_mv_traj
    b.write_f(1, 0)                 # enable_bawp
    b.write_f(1, 0)                 # enable_cwp
    b.write_f(1, 0)                 # enable_imp_msk_bld
    b.write_f(1, 0)                 # enable_lf_sub_pu
    b.write_f(2, 0)                 # enable_opfl_refine
    b.write_f(1, 0)                 # enable_refinemv
    b.write_f(1, 0)                 # enable_bru
    b.write_f(1, 0)                 # enable_adaptive_mvd
    b.write_f(1, 0)                 # enable_mvd_sign_derive
    b.write_f(1, 0)                 # enable_flex_mvres
    b.write_f(1, 0)                 # enable_global_motion
    b.write_f(1, 0)                 # enable_short_refresh_frame_flags

    # --- sequence_scc_config() (:405-429) ---
    b.write_f(1, 0)                 # seq_choose_screen_content_tools
    b.write_f(1, 0)                 # seq_force_screen_content_tools

    # --- sequence_transform_quant_entropy_config() (:446-537) ---
    b.write_f(1, 0)                 # enable_fsc
    b.write_f(1, 0)                 # enable_idtx_intra (read: !enable_fsc)
    b.write_f(1, 0)                 # enable_intra_ist
    b.write_f(1, 0)                 # enable_inter_ist
    b.write_f(1, 0)                 # enable_chroma_dctonly (not monochrome)
    b.write_f(1, 0)                 # enable_inter_ddt (!single_picture)
    b.write_f(1, 0)                 # reduced_tx_part_set
    b.write_f(1, 0)                 # enable_cctx (not monochrome)
    b.write_f(1, 0)                 # enable_tcq = 0
    # enable_parity_hiding is read unless (enable_tcq && !choose_tcq_per_frame);
    # enable_tcq == 0 so it IS read (:488-492).
    b.write_f(1, 0)                 # enable_parity_hiding
    b.write_f(1, 0)                 # enable_avg_cdf (!single_picture)
    b.write_f(1, 0)                 # separate_uv_delta_q (not monochrome)
    b.write_f(1, 1)                 # equal_ac_dc_q = 1 (skips y/uv dc deltas)
    b.write_f(5, 0)                 # base_uv_ac_delta_q (unconditional, !mono)
    b.write_f(1, 0)                 # uv_ac_delta_q_enabled

    # --- sequence_filter_config() (:570-623) ---
    b.write_f(1, 0)                 # disable_loopfilters_across_tiles
    b.write_f(1, 0)                 # enable_cdef
    b.write_f(1, 0)                 # enable_gdf
    b.write_f(1, 0)                 # enable_restoration
    b.write_f(1, 0)                 # enable_ccso
    b.write_f(1, 0)                 # cdef_on_skip_txfm_always_on (!single_pic)
    b.write_f(1, 0)                 # cdef_on_skip_txfm_disabled
    b.write_f(2, 0)                 # df_par_bits_minus_2

    # --- sequence_tile_config() (:744-757) ---
    b.write_f(1, 0)                 # seq_tile_info_present_flag = 0

    b.write_f(1, 0)                 # film_grain_params_present

    body_bits = b.bit_count()

    # trailing bits contract for extensible OBUs
    b.write_f(1, 0)                 # obu_extension_flag = 0
    b.write_f(1, 1)                 # trailing_one_bit
    # to_bytes() zero-pads, giving slack of 1..8 bits as required.
    return b.to_bytes(), body_bits


def sequence_header_obu(**kw):
    payload, body_bits = sequence_header_payload(**kw)
    return create_obu(OBU_SEQUENCE_HEADER, payload), body_bits


# ---------------------------------------------------------------------------
# Frame OBUs
# ---------------------------------------------------------------------------

def frame_obu(obu_type, monotonic=1, order_hint=0, order_hint_bits=1,
              immediate_output=1, implicit_output=1, num_ref_frames=8,
              opaque_tile_bytes=0):
    """Build a CLK (key) or REGULAR_TILE_GROUP (non-key) OBU.

    Field order from TileGroupHeader::parse_lightweight
    (src/core/tile_group_header.cpp:21-45) then
    FrameHeaderInfo::parse_lightweight (src/core/frame_header_info.cpp:39-377).
    Nothing past the lightweight header is ever parsed (parse_deep is a stub),
    so trailing opaque "tile data" bytes are retained verbatim and harmless.
    """
    b = BW()
    b.write_f(1, 1)                 # is_first_tile_group = 1 => fh present
    b.uvlc(0)                       # cur_mfh_id
    b.uvlc(0)                       # seq_header_id_in_frame_header (mfh_id==0)

    is_key = (obu_type == OBU_CLK)
    if not is_key:
        # LEADING/REGULAR_TILE_GROUP read frame_is_inter (:116-117).
        b.write_f(1, 0)             # frame_is_inter = 0 => intra, not KEY
    # long_term_frame_id_bits == 0 => no long_term_id_plus_1
    # CLK is not RAS/OLK => no num_key_ref_frames

    b.write_f(1, immediate_output)  # immediate_output_frame
    if not (immediate_output or monotonic):
        b.write_f(1, implicit_output)   # implicit_output_frame (:148-152)

    b.write_f(1, 0)                 # frame_size_override_flag
    if order_hint_bits > 0:
        b.write_f(order_hint_bits, order_hint)   # order_hint

    # FrameIsIntra => signal_primary_ref_frame block skipped (:177-189)

    # refresh_frame_flags (:198-230)
    if is_key:
        pass        # KEY + CLK + max_mlayer_id==0 => no bits at all
    else:
        # enable_short_refresh_frame_flags == 0 => f(NumRefFrames)
        b.write_f(num_ref_frames, 0)

    # frame_size() only if frame_size_override_flag => skipped. Stop.
    payload = bytearray(b.to_bytes())
    if opaque_tile_bytes:
        payload.extend(b"\xA5" * opaque_tile_bytes)
    return create_obu(obu_type, bytes(payload))


# ---------------------------------------------------------------------------
# Metadata payloads, keyed by the SPEC-CORRECT type number
# ---------------------------------------------------------------------------

def user_data_unregistered(uuid=None, data=b"AV2VALIDATE"):
    """metadata_user_data_unregistered() -- spec 5.17.13 line 8460:
    uuid_iso_iec_11578 f(128) then user_data_payload_byte f(8) for
    i = 16 .. metadataPayloadSize-1. No generator exists for type 10, so it is
    built here directly from the spec syntax (not invented bytes).
    """
    if uuid is None:
        uuid = bytes(range(16))
    b = BW()
    for by in uuid:
        b.write_f(8, by)
    for by in data:
        b.write_f(8, by)
    bits = b.bit_count()
    return b.to_bytes(), bits


def metadata_payload(mtype):
    """Return (payload_bytes, bits_before_alignment) for a spec type number."""
    builders = {
        MT_HDR_CLL: lambda: metadata_hdr_cll(max_cll=1000, max_fall=400),
        MT_HDR_MDCV: lambda: metadata_hdr_mdcv(),
        MT_ITUT_T35: lambda: metadata_itut_t35(),
        MT_TIMECODE: lambda: metadata_timecode(),
        MT_DECODED_FRAME_HASH: lambda: metadata_decoded_frame_hash(),
        MT_BANDING_HINTS: lambda: metadata_banding_hints(),
        MT_ICC_PROFILE: lambda: metadata_icc_profile(),
        MT_SCAN_TYPE: lambda: metadata_scan_type(),
        MT_TEMPORAL_POINT_INFO: lambda: metadata_temporal_point_info(),
        MT_USER_DATA_UNREGISTERED: user_data_unregistered,
    }
    return builders[mtype]()


# ---------------------------------------------------------------------------
# Fixture assembly helpers
# ---------------------------------------------------------------------------

class Gen:
    def __init__(self, out_dir):
        self.dir = out_dir
        self.fixtures = []
        self.unassertable = []
        os.makedirs(out_dir, exist_ok=True)
        self.sh_obu, self.sh_bits = sequence_header_obu()
        self.clk_obu = frame_obu(OBU_CLK)

    def write(self, name, chunks, **meta):
        """chunks: list of bytes objects concatenated into the fixture file."""
        blob = b"".join(chunks)
        fname = name + ".obu"
        with open(os.path.join(self.dir, fname), "wb") as f:
            f.write(blob)
        entry = {"name": name, "file": fname, "size": len(blob)}
        entry.update(meta)
        self.fixtures.append(entry)
        print("  %-44s %5d bytes  %s" % (fname, len(blob), meta.get("kind")))
        return entry

    def tu(self, payload_obus=(), include_sh=True, frame=None):
        """One temporal unit: TD | [SH] | payloads... | frame."""
        out = [TD_OBU]
        if include_sh:
            out.append(self.sh_obu)
        out.extend(payload_obus)
        out.append(frame if frame is not None else self.clk_obu)
        return out

    def muxable_single(self, name, payload_obus=(), **meta):
        """A one-TU muxable fixture wrapping the payload OBUs under test."""
        chunks = self.tu(payload_obus)
        # av2C carries only SEQUENCE_HEADER / LCR / OPS from the first TU
        # (apps/av2_mux/av2_muxer.cpp:158-161). Our scaffold has exactly one
        # such OBU: the sequence header.
        meta.setdefault("muxable", True)
        meta.setdefault("av2c_num_config_obus", 1)
        meta.setdefault("av2c_config_bytes", len(self.sh_obu))
        meta.setdefault("first_config_obu_hex", self.sh_obu.hex())
        meta.setdefault("expect_timescale", DEFAULT_TIMESCALE)
        return self.write(name, chunks, **meta)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output-dir", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "fixtures"))
    args = ap.parse_args()

    G = Gen(args.output_dir)
    print("Sequence header: %d body bits, %d-byte OBU" % (G.sh_bits, len(G.sh_obu)))
    print("CLK frame OBU:   %d bytes (%s)" % (len(G.clk_obu), G.clk_obu.hex()))
    print()

    # -- scaffold sanity -----------------------------------------------------
    print("scaffold:")
    G.muxable_single(
        "scaffold_minimal",
        kind="scaffold",
        check_av2c=True, check_always=True, check_cts=True, expect_ctts=False,
        check_keep_td=True, check_roundtrip=True,
        # av2_obu_tool's JSON exposes the DERIVED max_frame_width/height
        # (= *_minus_1 + 1), not the raw _minus_1 syntax elements.
        expect_sh={"max_frame_width": FRAME_W,
                   "max_frame_height": FRAME_H,
                   "monotonic_output_order_flag": 1,
                   "single_picture_header_flag": 0},
        note="proves the synthetic SH/CLK scaffold itself parses and muxes")

    # -- (a) Content Interpretation, every color_description_idc -------------
    print("\n(a) content interpretation idc 0,1,2,3,4,5 + reserved 6,127:")
    for idc in (0, 1, 2, 3, 4, 5, 6, 127):
        payload, bits = content_interpretation(
            scan_type_idc=1,
            color_description=True,
            color_description_idc=idc,
            # only consulted when idc == 0
            color_primaries=9, transfer_characteristics=16, matrix_coefficients=9,
            full_range_flag=0,
        )
        ci = create_obu(OBU_CONTENT_INTERPRETATION, payload)
        G.muxable_single(
            "ci_idc%d" % idc,
            payload_obus=[ci],
            kind="ci",
            color_description_idc=idc,
            ci_obu_hex=ci.hex(),
            check_av2c=True,      # also proves ci-obu-stripped: CI must NOT enter av2C
            bits_before_alignment=bits,
        )

    # -- (a2) CI carrying timing_info ----------------------------------------
    # Every other fixture expects DEFAULT_TIMESCALE, which is also what the muxer
    # falls back to when no timing is present (--fps default 30 -> 30 * 1000), so
    # those assertions cannot tell "read from the CI OBU" from "fell back to the
    # default". This one carries time_scale 60000 / num_units_in_display_tick 1000,
    # so a timescale of 30000 in the output means the CI timing path is broken.
    print("\n(a2) content interpretation carrying timing_info (60000/1000):")
    ci_timing_scale = 60000
    payload, bits = content_interpretation(
        scan_type_idc=1,
        timing_info=True,
        time_scale=ci_timing_scale,
        num_units_in_display_tick=1000,
        equal_picture_interval=True,
        num_ticks_per_picture_minus_1=0,
    )
    ci = create_obu(OBU_CONTENT_INTERPRETATION, payload)
    G.muxable_single(
        "ci_timing_info",
        payload_obus=[ci],
        kind="ci",
        ci_obu_hex=ci.hex(),
        bits_before_alignment=bits,
        expect_timescale=ci_timing_scale,
    )

    # -- (b) every metadata type 1..10, SHORT and GROUP ----------------------
    print("\n(b) metadata types 1..10, OBU_METADATA_SHORT and OBU_METADATA_GROUP:")
    for mtype in range(1, 11):
        payload, bits = metadata_payload(mtype)
        short = create_obu(OBU_METADATA_SHORT, metadata_short_obu(mtype, payload))
        group = create_obu(OBU_METADATA_GROUP, metadata_group_obu([(mtype, payload)]))
        for form, obu in (("short", short), ("group", group)):
            G.muxable_single(
                "md_%02d_%s_%s" % (mtype, SPEC_NAMES[mtype].lower(), form),
                payload_obus=[obu],
                kind="metadata",
                metadata_type=mtype,
                spec_name=SPEC_NAMES[mtype],
                form=form,
                obu_hex=obu.hex(),
                payload_bits=bits,
            )

    # -- (c) sub-byte-aligned payloads => metadata_unit_remaining_bit padding -
    print("\n(c) sub-byte-aligned metadata payloads (remaining-bit padding):")
    # Verified bit budgets: banding 3 bits in an 8-bit payload (5 padding bits),
    # timecode 23 in 24 (1), temporal_point_info 15 in 16 (1).
    unaligned = [
        ("banding", MT_BANDING_HINTS, metadata_banding_hints, 3, 8),
        ("timecode", MT_TIMECODE, metadata_timecode, 23, 24),
        ("temporal", MT_TEMPORAL_POINT_INFO, metadata_temporal_point_info, 15, 16),
    ]
    for label, mtype, fn, used_bits, payload_bits in unaligned:
        payload, bits = fn()
        pad = payload_bits - used_bits
        for form in ("short", "group"):
            if form == "short":
                inner = metadata_short_obu(mtype, payload)
                obu = create_obu(OBU_METADATA_SHORT, inner)
            else:
                inner = metadata_group_obu([(mtype, payload)])
                obu = create_obu(OBU_METADATA_GROUP, inner)
            G.muxable_single(
                "unaligned_%s_%s" % (label, form),
                payload_obus=[obu],
                kind="unaligned_metadata",
                metadata_type=mtype,
                form=form,
                padding_bits=pad,
                obu_hex=obu.hex(),
                note="%d bits parsed of a %d-bit payload => %d remaining bits"
                     % (used_bits, payload_bits, pad),
            )

    # -- (d) HDR_MDCV sentinels + HDR_CLL 1000/400 ---------------------------
    print("\n(d) HDR sentinels (clli 1000/400, mdcv known values):")
    MAX_CLL, MAX_FALL = 1000, 400
    cll_payload, _ = metadata_hdr_cll(max_cll=MAX_CLL, max_fall=MAX_FALL)
    cll_obu = create_obu(OBU_METADATA_SHORT,
                         metadata_short_obu(MT_HDR_CLL, cll_payload))
    G.muxable_single(
        "hdr_cll_sentinel",
        payload_obus=[cll_obu],
        kind="hdr", has_cll=True, max_cll=MAX_CLL, max_fall=MAX_FALL,
        obu_hex=cll_obu.hex(),
        cll_payload_hex=cll_payload.hex(),
    )
    # Distinctive, in-range mastering display values so the 24 bytes are
    # findable in the MP4 and byte-comparable.
    SENT_PRIM = [(34000, 16000), (13250, 34500), (7500, 3000)]  # Rec.2020
    SENT_WP = (15635, 16450)                                    # D65
    SENT_LMAX, SENT_LMIN = 10000000, 500
    mdcv_payload, _ = metadata_hdr_mdcv(primaries=SENT_PRIM, white_point=SENT_WP,
                                        luminance_max=SENT_LMAX,
                                        luminance_min=SENT_LMIN)
    mdcv_obu = create_obu(OBU_METADATA_SHORT,
                          metadata_short_obu(MT_HDR_MDCV, mdcv_payload))
    G.muxable_single(
        "hdr_mdcv_sentinel",
        payload_obus=[mdcv_obu],
        kind="hdr", has_mdcv=True,
        mdcv_payload_hex=mdcv_payload.hex(),
        obu_hex=mdcv_obu.hex(),
        luminance_max=SENT_LMAX, luminance_min=SENT_LMIN,
    )
    # Both together: the realistic HDR10 case.
    G.muxable_single(
        "hdr_cll_and_mdcv",
        payload_obus=[cll_obu, mdcv_obu],
        kind="hdr", has_cll=True, has_mdcv=True,
        max_cll=MAX_CLL, max_fall=MAX_FALL,
        mdcv_payload_hex=mdcv_payload.hex(),
    )

    # -- (e) out-of-range HDR_MDCV; (f) luminance_max == luminance_min == 50000
    print("\n(e)(f) conformance fixtures:")
    # Spec 6.16.6 ranges: primary_chromaticity_x 5..37000,
    # primary_chromaticity_y 5..42000, luminance_max 50000..100000000,
    # luminance_min 1..50000.
    oor_payload, _ = metadata_hdr_mdcv(
        primaries=[(0, 16000), (13250, 34500), (7500, 3000)],  # x = 0 (< 5)
        white_point=SENT_WP,
        luminance_max=10000000,
        luminance_min=0,                                       # < 1
    )
    oor_obu = create_obu(OBU_METADATA_SHORT,
                         metadata_short_obu(MT_HDR_MDCV, oor_payload))
    G.muxable_single(
        "mdcv_out_of_range",
        payload_obus=[oor_obu],
        kind="conformance", area="mdcv-conformance",
        why="luminance_min = 0 (legal range 1..50000) and "
            "primary_chromaticity_x[0] = 0 (legal range 5..37000)",
        expect_warning_any=[
            "luminance_min", "primary_chromaticity", "out of range",
            "outside the range", "conformance",
        ],
        mdcv_payload_hex=oor_payload.hex(),
    )
    oor2_payload, _ = metadata_hdr_mdcv(
        primaries=SENT_PRIM, white_point=SENT_WP,
        luminance_max=1,          # < 50000
        luminance_min=50,
    )
    oor2_obu = create_obu(OBU_METADATA_SHORT,
                          metadata_short_obu(MT_HDR_MDCV, oor2_payload))
    G.muxable_single(
        "mdcv_luminance_max_out_of_range",
        payload_obus=[oor2_obu],
        kind="conformance", area="mdcv-conformance",
        why="luminance_max = 1 (legal range 50000..100000000)",
        expect_warning_any=["luminance_max", "out of range",
                            "outside the range", "conformance"],
        mdcv_payload_hex=oor2_payload.hex(),
    )
    # (f) the one hard bitstream-conformance requirement in 6.16.6:
    # "when luminance_max is equal to 50000, luminance_min shall not be
    #  equal to 50000".
    eq_payload, _ = metadata_hdr_mdcv(primaries=SENT_PRIM, white_point=SENT_WP,
                                      luminance_max=50000, luminance_min=50000)
    eq_obu = create_obu(OBU_METADATA_SHORT,
                        metadata_short_obu(MT_HDR_MDCV, eq_payload))
    G.muxable_single(
        "mdcv_luminance_equal_50000",
        payload_obus=[eq_obu],
        kind="conformance", area="mdcv-conformance",
        why="luminance_max == luminance_min == 50000 violates spec 6.16.6",
        expect_warning_any=["50000", "luminance_min shall not",
                            "luminance", "conformance"],
        mdcv_payload_hex=eq_payload.hex(),
    )
    # max_cll / max_fall sanity warning fixture (max_fall > max_cll is
    # nonsensical per CTA-861 Annex P even though the spec states no range).
    bad_cll_payload, _ = metadata_hdr_cll(max_cll=100, max_fall=10000)
    bad_cll_obu = create_obu(OBU_METADATA_SHORT,
                             metadata_short_obu(MT_HDR_CLL, bad_cll_payload))
    G.muxable_single(
        "cll_fall_exceeds_cll",
        payload_obus=[bad_cll_obu],
        kind="conformance", area="clli-conformance",
        why="max_fall (10000) > max_cll (100), which CTA-861 Annex P forbids",
        expect_warning_any=["max_fall", "max_cll", "conformance",
                            "out of range"],
    )

    # -- stss-sync-samples: GOP with keyframe spacing > samples-per-chunk -------------------
    print("\nA2 stss fixture (GOP 4, 8 samples, --samples-per-chunk 2):")
    gop_len, n_samples = 4, 8
    chunks = []
    keyframes = []
    for i in range(n_samples):
        is_key = (i % gop_len == 0)
        if is_key:
            keyframes.append(i + 1)             # stss sample numbers are 1-based
            frame = frame_obu(OBU_CLK, order_hint=i % 2)
        else:
            frame = frame_obu(OBU_REGULAR_TILE_GROUP, order_hint=i % 2)
        # AV2 v1.0.0 §7.3.8.1 requires the HLS OBUs to be resent at every random access
        # point, so the Sequence Header goes in every keyframe TU -- not only TU 0. A stream
        # carrying it only at TU 0 is non-conformant and av2_mux rightly rejects it with
        # "Sync sample TU <n> has no Sequence Header OBU".
        chunks.extend(self_tu(G, is_key, frame))
    G.write(
        "gop_stss", chunks,
        kind="gop", muxable=True,
        samples_per_chunk=2, gop_len=gop_len,
        keyframe_sample_numbers=keyframes,
        num_samples=n_samples,
        av2c_num_config_obus=1,
        av2c_config_bytes=len(G.sh_obu),
        first_config_obu_hex=G.sh_obu.hex(),
        expect_timescale=DEFAULT_TIMESCALE,
        check_always=True, check_cts=True, expect_ctts=False,
        note="keyframe spacing (4) exceeds samples-per-chunk (2), so chunks 2 "
             "and 4 contain no sync sample; stss must still list %s" % keyframes,
    )

    # -- ctts-presence: non-monotonic stream (best-effort ctts fixture) -----------------
    print("\nA7 non-monotonic fixture (best-effort):")
    nm_sh, _ = sequence_header_obu(monotonic=0, order_hint_bits_minus_1=2)
    nm_chunks = []
    # One CLK (the DOH lifter rejects >1 CLK on the base xlayer), then
    # reordered intra tile groups carrying out-of-order order_hints.
    order_hints = [0, 3, 1, 2]
    for i, oh in enumerate(order_hints):
        nm_chunks.append(TD_OBU)
        if i == 0:
            nm_chunks.append(nm_sh)
            nm_chunks.append(frame_obu(OBU_CLK, monotonic=0, order_hint=oh,
                                       order_hint_bits=3, immediate_output=0,
                                       implicit_output=1))
        else:
            nm_chunks.append(frame_obu(OBU_REGULAR_TILE_GROUP, monotonic=0,
                                       order_hint=oh, order_hint_bits=3,
                                       immediate_output=0, implicit_output=1))
    G.write(
        "nonmonotonic_ctts", nm_chunks,
        kind="nonmonotonic", muxable=True,
        check_cts=True, expect_ctts=True,
        av2c_num_config_obus=1, av2c_config_bytes=len(nm_sh),
        first_config_obu_hex=nm_sh.hex(),
        expect_timescale=DEFAULT_TIMESCALE,
        order_hints=order_hints,
        note="monotonic_output_order_flag = 0 with out-of-order order_hints "
             "%s; BEST EFFORT -- if the DOH lifter yields all-zero offsets the "
             "mux legitimately omits ctts and the evidence will say so"
             % order_hints,
    )

    # -- missing-td-warning: TD-stripped stream ---------------------------------------------
    print("\nA8 TD-stripped fixture:")
    G.write(
        "no_temporal_delimiter",
        [G.sh_obu, G.clk_obu],
        kind="no_td", muxable=True,
        av2c_num_config_obus=1, av2c_config_bytes=len(G.sh_obu),
        first_config_obu_hex=G.sh_obu.hex(),
        expect_timescale=DEFAULT_TIMESCALE,
        note="first OBU is OBU_SEQUENCE_HEADER, not a TD; all OBUs collapse "
             "into one temporal unit => exactly 1 sample",
    )

    # -- td-no-extension: extension-less OBU should report xlayer_id 31 -------------------
    print("\nO7 extension-less xlayer fixture:")
    G.write(
        "no_extension_td",
        [TD_OBU, G.sh_obu, G.clk_obu],
        kind="no_ext", muxable=False,
        not_muxable_reason="parse-only fixture",
        obu_type_name="OBU_TEMPORAL_DELIMITER",
        note="TD has obu_extension_flag = 0; per the fix get_xlayer_id() must "
             "report GLOBAL_XLAYER_ID (31), not the 0 default",
    )

    # -- leb128-conformance: malformed leb128 size fields ------------------------------------
    print("\nO8 malformed leb128 fixtures:")
    # Value range: 0x80 0x80 0x80 0x80 0x10 -> 16 << 28 == 2**32 > 2**32-1.
    G.write(
        "leb128_oversized",
        [TD_OBU, bytes([0x80, 0x80, 0x80, 0x80, 0x10]), b"\x00" * 8],
        kind="bad_leb128", muxable=False,
        not_muxable_reason="intentionally malformed framing",
        expect_log="range",
        note="num_bytes_in_obu leb128 decodes to 2**32, exceeding the spec "
             "4.11.6 limit of (1 << 32) - 1",
    )
    # Over-long: 8 continuation bytes, so at i == 7 the MSB is still set.
    G.write(
        "leb128_overlong",
        [TD_OBU, bytes([0x80] * 8), bytes([0x01]), b"\x00" * 8],
        kind="bad_leb128", muxable=False,
        not_muxable_reason="intentionally malformed framing",
        expect_log="overlong",
        note="9-byte leb128 descriptor: continuation bit still set at i == 7",
    )

    # -- config-change-stsd: mid-track configuration change ---------------------------------
    print("\nO11 mid-track config change fixture:")
    alt_sh, _ = sequence_header_obu(seq_level_idx=1)
    assert alt_sh != G.sh_obu, "alternate sequence header must differ"
    cc_chunks = []
    cc_chunks.extend([TD_OBU, G.sh_obu, G.clk_obu])
    cc_chunks.extend([TD_OBU, alt_sh, frame_obu(OBU_CLK)])
    G.write(
        "config_change_midtrack", cc_chunks,
        kind="config_change", muxable=True,
        av2c_num_config_obus=1, av2c_config_bytes=len(G.sh_obu),
        first_config_obu_hex=G.sh_obu.hex(),
        expect_timescale=DEFAULT_TIMESCALE,
        note="TU 1 carries a sequence header with seq_level_idx = 1 instead of "
             "0; per the fix this must be a hard error, not a warning",
    )

    # -- behaviour with no runtime assertion available -----------------------
    G.unassertable = [
        {
            "area": "metadata-unaligned-payload-flag",
            "assertion": "the generators' --no-byte-alignment path produces a "
                         "genuinely non-byte-aligned payload",
            "reason": "IMPOSSIBLE with the existing generators, verified by "
                      "running them: BitWriter.to_bytes() "
                      "(scripts/av2_obu_writer.py:162-175) unconditionally "
                      "zero-pads to a byte boundary, so skip_byte_alignment=True "
                      "and False emit byte-identical payloads for timecode, "
                      "banding_hints and temporal_point_info. The padding path "
                      "is instead exercised by the unaligned_* fixtures, whose "
                      "payloads end mid-byte within a whole-byte payload.",
        },
    ]

    manifest = {
        "generated_by": "validate/gen_fixtures.py",
        "sequence_header": {
            "body_bits": G.sh_bits,
            "obu_bytes": len(G.sh_obu),
            "obu_hex": G.sh_obu.hex(),
            "width": FRAME_W, "height": FRAME_H,
            "chroma_format_idc": 0, "bit_depth_idc": 0,
            "monotonic_output_order_flag": 1,
        },
        "clk_obu_hex": G.clk_obu.hex(),
        "spec_metadata_names": SPEC_NAMES,
        "fixtures": G.fixtures,
        "unassertable": G.unassertable,
    }
    mpath = os.path.join(args.output_dir, "manifest.json")
    with open(mpath, "w") as f:
        json.dump(manifest, f, indent=2)
    print("\nWrote %d fixtures + %s" % (len(G.fixtures), mpath))
    return 0


def self_tu(G, include_sh, frame):
    """Module-level helper so the GOP loop can build TUs."""
    out = [TD_OBU]
    if include_sh:
        out.append(G.sh_obu)
    out.append(frame)
    return out


if __name__ == "__main__":
    sys.exit(main())
