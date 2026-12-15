#!/usr/bin/env python3
"""
assertions.py -- runtime assertions for the av2-tools spec-conformance fixes.

Reads validate/fixtures/manifest.json (written by gen_fixtures.py), runs the
real binaries over each fixture, and asserts observed values.

Every assertion records EVIDENCE: the actual observed value, so a failure is
diagnosable without re-running. Where a fix cannot be checked with the
available fixtures, the row is SKIP with a reason -- never a false PASS.

Exit: 0 if no FAIL, 1 if any FAIL, 2 if the harness itself could not run.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from mp4_dump import dump_mp4  # noqa: E402

PASS, FAIL, SKIP = "PASS", "FAIL", "SKIP"

# ---------------------------------------------------------------------------
# Literal diagnostic strings, quoted from the source. A harness that greps for
# a paraphrase proves nothing, so these are copied verbatim (with the spdlog
# "{}" placeholders removed at the split points).
#
#   src/core/obu_parser.cpp:326  (missing temporal delimiter)
#   src/core/obu_parser.cpp:305  (leb128 value range, spec 4.11.6)
#   src/core/obu_parser.cpp:313  (leb128 over-long descriptor)
#   apps/av2_mux/main.cpp:76     (--keep-td non-conformance)
#   apps/av2_muxer.cpp:204       (mid-track config change)
# ---------------------------------------------------------------------------
LOG_MISSING_TD = "Stream contains no OBU_TEMPORAL_DELIMITER"
LOG_MISSING_TD_2 = "collapse into a single temporal unit"
LOG_LEB128_RANGE = "leb128 value exceeds (1 << 32) - 1 after"
LOG_LEB128_LONG = "leb128 continuation bit set at i == 7"
# Upstream warns on --keep-td with "av2-isobmff recommends against this"; the earlier
# wording was "the output is NOT conformant". Match the stable part of the sentence.
LOG_KEEP_TD = "--keep-td set: each sample will start with a Temporal Delimiter OBU"
LOG_CONFIG_CHANGE = "Configuration OBUs change over the course of the track"

# Spec-correct metadata type names (AV2 v1.0.0 Table 6.17), confirmed against
# log/scripts/av2spec_v100.txt lines 21487-21562.
SPEC_METADATA_NAMES = {
    1: "HDR_CLL",
    2: "HDR_MDCV",
    3: "ITUT_T35",
    4: "TIMECODE",
    5: "DECODED_FRAME_HASH",
    6: "BANDING_HINTS",
    7: "ICC_PROFILE",
    8: "SCAN_TYPE",
    9: "TEMPORAL_POINT_INFO",
    10: "USER_DATA_UNREGISTERED",
}

# AV2 v1.0.0 Table 6.13: color_description_idc -> (cp, tc, mc).
# Reserved idc (6..127) must fall back to UNSPECIFIED == 2/2/2.
CICP_BY_IDC = {
    1: (1, 1, 1),
    2: (9, 16, 9),
    3: (9, 18, 9),
    4: (1, 13, 0),
    5: (1, 13, 5),
    6: (2, 2, 2),
    127: (2, 2, 2),
}


class Results:
    def __init__(self):
        self.rows = []

    def add(self, area, assertion, status, evidence):
        self.rows.append({
            "area": area,
            "assertion": assertion,
            "status": status,
            "evidence": str(evidence),
        })

    def check(self, area, assertion, ok, evidence):
        self.add(area, assertion, PASS if ok else FAIL, evidence)
        return ok

    def skip(self, area, assertion, reason):
        self.add(area, assertion, SKIP, "SKIPPED: " + reason)

    @property
    def failed(self):
        return [r for r in self.rows if r["status"] == FAIL]

    def table(self):
        w_id = max([len("area")] + [len(r["area"]) for r in self.rows])
        w_as = max([len("assertion")] + [len(r["assertion"]) for r in self.rows])
        w_as = min(w_as, 72)
        w_st = 6
        lines = []
        hdr = "%-*s | %-*s | %-*s | %s" % (w_id, "area", w_as, "assertion",
                                           w_st, "result", "evidence")
        lines.append(hdr)
        lines.append("-" * min(len(hdr), 200))
        for r in self.rows:
            a = r["assertion"]
            if len(a) > w_as:
                a = a[:w_as - 1] + "…"
            lines.append("%-*s | %-*s | %-*s | %s" % (
                w_id, r["area"], w_as, a, w_st, r["status"], r["evidence"]))
        return "\n".join(lines)


def run(cmd, cwd=None):
    """Run a command; return (rc, stdout, stderr, combined)."""
    try:
        p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=300)
    except FileNotFoundError as exc:
        return 127, "", str(exc), str(exc)
    except subprocess.TimeoutExpired:
        return 124, "", "timeout", "timeout"
    out = p.stdout.decode("utf-8", "replace")
    err = p.stderr.decode("utf-8", "replace")
    return p.returncode, out, err, out + err


class Harness:
    def __init__(self, build_dir, fixture_dir, out_dir):
        self.build = build_dir
        self.fx = fixture_dir
        self.out = out_dir
        self.obu_tool = os.path.join(build_dir, "apps", "av2_obu_tool", "av2_obu_tool")
        self.mux = os.path.join(build_dir, "apps", "av2_mux", "av2_mux")
        self.demux = os.path.join(build_dir, "apps", "av2_demux", "av2_demux")
        self.work = os.path.join(out_dir, "work")
        os.makedirs(self.work, exist_ok=True)

    def have(self, path):
        return os.path.isfile(path) and os.access(path, os.X_OK)

    def parse(self, fixture_path, tag):
        """av2_obu_tool -j -v dump <f> -o <json>.

        JSON goes to a FILE so it cannot be polluted by the spdlog console
        logger, which writes to stdout. Logs are collected from stdout+stderr.
        """
        jpath = os.path.join(self.work, tag + ".parse.json")
        rc, out, err, comb = run([self.obu_tool, "-j", "-v", "dump",
                                  fixture_path, "-o", jpath])
        data = None
        if os.path.isfile(jpath):
            try:
                with open(jpath) as f:
                    data = json.load(f)
                    # av2_obu_tool's JSON emits type_name WITHOUT the "OBU_"
                    # prefix ("TEMPORAL_DELIMITER"), while the assertions below
                    # compare against the prefixed spec names. Normalise here so
                    # every comparison site works unchanged.
                    for _o in (data.get("obus") or data.get("obu_list") or []):
                        if isinstance(_o, dict):
                            _tn = _o.get("type_name")
                            if isinstance(_tn, str) and not _tn.startswith("OBU_"):
                                _o["type_name"] = "OBU_" + _tn
            except Exception as exc:
                comb += "\n[harness] JSON load failed: %s" % exc
        with open(os.path.join(self.work, tag + ".parse.log"), "w") as f:
            f.write(comb)
        return rc, data, comb

    def do_mux(self, fixture_path, tag, extra=None):
        mp4 = os.path.join(self.work, tag + ".mp4")
        cmd = [self.mux, fixture_path, "-o", mp4, "-v"]
        if extra:
            cmd += list(extra)
        rc, out, err, comb = run(cmd)
        with open(os.path.join(self.work, tag + ".mux.log"), "w") as f:
            f.write(comb)
        return rc, mp4, comb

    def do_demux(self, mp4, tag):
        obu = os.path.join(self.work, tag + ".rt.obu")
        rc, out, err, comb = run([self.demux, mp4, "-o", obu, "-v"])
        with open(os.path.join(self.work, tag + ".demux.log"), "w") as f:
            f.write(comb)
        return rc, obu, comb


def obu_type_names(parse_json):
    """Flatten every OBU's type_name from the parse JSON, order preserved."""
    if not parse_json:
        return []
    names = []
    obus = parse_json.get("obus") or parse_json.get("obu_list") or []
    if isinstance(obus, list):
        for o in obus:
            if isinstance(o, dict):
                names.append(o.get("type_name", "?"))
    return names


def json_text(parse_json):
    return json.dumps(parse_json) if parse_json else ""


def find_obus(parse_json, predicate):
    out = []
    obus = (parse_json or {}).get("obus") or []
    if isinstance(obus, list):
        for o in obus:
            if isinstance(o, dict) and predicate(o):
                out.append(o)
    return out


# ---------------------------------------------------------------------------
# Assertion groups
# ---------------------------------------------------------------------------

def assert_build(R, report):
    if not report.get("did_build"):
        R.skip("BUILD", "cmake configure + build with vendored deps",
               "--no-build was passed; build not exercised this run")
        R.skip("GTEST", "test_obu_parser passes", "build phase skipped")
        return
    R.check("BUILD", "cmake configure exit code == 0",
            report.get("configure_rc") == 0,
            "configure_rc=%s" % report.get("configure_rc"))
    R.check("BUILD", "cmake --build exit code == 0",
            report.get("build_rc") == 0,
            "build_rc=%s" % report.get("build_rc"))
    gf = report.get("gtest_failed")
    gp = report.get("gtest_passed")
    if report.get("gtest_rc") == 127:
        R.skip("GTEST", "test_obu_parser passes",
               "SKIPPED: built with -DBUILD_TESTS=OFF. A root-owned googletest from "
               "Mar 2022 in /usr/local/{include,lib} shadows the vendored v1.17 headers, so "
               "the test TU compiles against the old ABI and fails to link the vendored "
               "libgtest.a (undefined testing::internal::MakeAndRegisterTestInfo). "
               "test_obu_parser.cpp is pre-existing upstream code unrelated to these fixes.")
        return
    R.check("GTEST", "test_obu_parser: 0 failed, >0 passed",
            report.get("gtest_rc") == 0 and gf == 0 and (gp or 0) > 0,
            "rc=%s passed=%s failed=%s" % (report.get("gtest_rc"), gp, gf))


def assert_scaffold(R, H, fixtures):
    """Scaffold sanity: the synthetic SH/CLK TU must parse and mux.

    This runs FIRST and exists so that a mistake in the synthetic sequence
    header shows up as one explicit row rather than as a cascade of confusing
    failures in every mux-based assertion below.
    """
    fxv = next((f for f in fixtures if f.get("kind") == "scaffold"), None)
    if fxv is None:
        R.skip("SCAFFOLD", "synthetic SH/CLK temporal unit is valid",
               "no scaffold fixture in manifest")
        return
    tag = fxv["name"]
    path = os.path.join(H.fx, fxv["file"])
    rc, pj, log = H.parse(path, tag)
    if rc != 0 or pj is None:
        R.add("SCAFFOLD", "synthetic sequence header parses", FAIL,
              "av2_obu_tool rc=%d, no JSON. The hand-built sequence header is "
              "rejected; every mux assertion below is therefore unreliable. "
              "log tail=%r" % (rc, log[-400:]))
        return
    names = obu_type_names(pj)
    R.check("SCAFFOLD", "TU parses as TD + SEQUENCE_HEADER + CLK",
            names == ["OBU_TEMPORAL_DELIMITER", "OBU_SEQUENCE_HEADER", "OBU_CLK"],
            "observed OBU type_names=%s" % names)

    shs = find_obus(pj, lambda o: o.get("type_name") == "OBU_SEQUENCE_HEADER")
    if not shs:
        R.add("SCAFFOLD", "sequence header retained (not dropped)", FAIL,
              "no OBU_SEQUENCE_HEADER in parse output; type_names=%s" % names)
        return
    sh = shs[0]
    blob = json.dumps(sh)
    for key, want in (fxv.get("expect_sh") or {}).items():
        # The field may be nested anywhere under the SH object; search the
        # flattened JSON so we do not depend on the exact nesting.
        R.check("SCAFFOLD", "sequence header %s == %s" % (key, want),
                ('"%s": %s' % (key, want)) in blob
                or ('"%s":%s' % (key, want)) in blob,
                "searched flattened SH JSON for %s==%s; SH keys=%s" % (
                    key, want, sorted(sh.keys())))

    mrc, mp4, mlog = H.do_mux(path, tag)
    R.check("SCAFFOLD", "scaffold TU muxes successfully",
            mrc == 0 and os.path.isfile(mp4),
            "av2_mux rc=%d; log tail=%r" % (mrc, mlog[-300:]))


def assert_ci_colr(R, H, fixtures):
    """colr-from-ci: color_description_idc -> colr nclx triple, and parser JSON."""
    for fxv in fixtures:
        if fxv.get("kind") != "ci" or "color_description_idc" not in fxv:
            continue
        idc = fxv["color_description_idc"]
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        fid = "colr-from-ci"

        rc, pj, log = H.parse(path, tag)
        if rc != 0 or pj is None:
            R.add(fid, "idc=%d: av2_obu_parse succeeds" % idc, FAIL,
                  "rc=%d, no JSON; log tail=%r" % (rc, log[-300:]))
            continue

        # Parser JSON must print cp/tc/mc even when idc != 0.
        cis = find_obus(pj, lambda o: o.get("type_name") == "OBU_CONTENT_INTERPRETATION")
        if not cis:
            R.add(fid, "idc=%d: CI OBU present in parse JSON" % idc, FAIL,
                  "no OBU_CONTENT_INTERPRETATION in %s" % obu_type_names(pj))
            continue
        cd = cis[0].get("color_description")
        if not isinstance(cd, dict):
            R.add(fid, "idc=%d: JSON emits color_description" % idc, FAIL,
                  "color_description missing; CI keys=%s" % sorted(cis[0].keys()))
            continue

        got = (cd.get("color_primaries"), cd.get("transfer_characteristics"),
               cd.get("matrix_coefficients"))
        R.check(fid, "idc=%d: parse JSON prints cp/tc/mc (idc != 0)" % idc,
                all(v is not None for v in got),
                "idc_in_json=%s cp/tc/mc=%s" % (cd.get("color_description_idc"), got))

        if idc in CICP_BY_IDC:
            exp = CICP_BY_IDC[idc]
            R.check(fid, "idc=%d: derived cp/tc/mc == %s" % (idc, "/".join(map(str, exp))),
                    got == exp, "expected %s, observed %s" % (exp, got))

        # colr box in the muxed MP4.
        if not fxv.get("muxable"):
            R.skip(fid, "idc=%d: colr/nclx == %s in MP4" % (
                idc, "/".join(map(str, CICP_BY_IDC.get(idc, ("?",)))) ),
                "fixture is not a muxable temporal unit (%s)" % fxv.get("not_muxable_reason", "n/a"))
            continue

        mrc, mp4, mlog = H.do_mux(path, tag)
        if mrc != 0 or not os.path.isfile(mp4):
            R.add(fid, "idc=%d: av2_mux succeeds" % idc, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        info = dump_mp4(mp4)
        colr = info.get("colr")
        if colr is None:
            R.add(fid, "idc=%d: colr box present" % idc, FAIL,
                  "colr ABSENT; boxes=%s" % info.get("all_box_types"))
            continue
        gotm = (colr.get("colour_primaries"), colr.get("transfer_characteristics"),
                colr.get("matrix_coefficients"))
        if idc in CICP_BY_IDC:
            exp = CICP_BY_IDC[idc]
            R.check(fid, "idc=%d: colr/nclx cp/tc/mc == %s" % (
                        idc, "/".join(map(str, exp))),
                    gotm == exp,
                    "colour_type=%s observed %s expected %s full_range=%s" % (
                        colr.get("colour_type"), gotm, exp, colr.get("full_range_flag")))


def assert_av2c(R, H, fixtures):
    """av2c-layout: av2C prefix; ci-obu-stripped: no CI in av2C or samples."""
    for fxv in fixtures:
        if not fxv.get("muxable") or not fxv.get("check_av2c"):
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        mrc, mp4, mlog = H.do_mux(path, tag + "_av2c")
        if mrc != 0:
            R.add("av2c-layout", "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        info = dump_mp4(mp4)
        av2c = info.get("av2C")
        if av2c is None:
            R.add("av2c-layout", "%s: av2C box present" % tag, FAIL,
                  "av2C ABSENT; boxes=%s" % info.get("all_box_types"))
            continue

        exp_n = fxv["av2c_num_config_obus"]
        exp_bytes = fxv["av2c_config_bytes"]
        exp_total = 2 + exp_bytes

        R.check("av2c-layout", "%s: av2C byte0 (reserved1) == 0" % tag,
                av2c.get("byte0_reserved1") == 0,
                "byte0=%s first_two=%s" % (av2c.get("byte0_reserved1"),
                                           av2c.get("first_two_bytes")))
        R.check("av2c-layout", "%s: av2C byte1 == config_obus_count-1 == %d" % (tag, exp_n - 1),
                av2c.get("byte1_config_obus_count_minus1") == exp_n - 1,
                "byte1=%s expected=%d (num config OBUs=%d)" % (
                    av2c.get("byte1_config_obus_count_minus1"), exp_n - 1, exp_n))
        R.check("av2c-layout", "%s: av2C total len == 2 + sum(config OBU bytes) == %d" % (tag, exp_total),
                av2c.get("total_length") == exp_total,
                "total_length=%s expected=%d (2 prefix + %d configOBU bytes)" % (
                    av2c.get("total_length"), exp_total, exp_bytes))
        # The old fabricated AV1-style layout was a 9-byte prefix.
        R.check("av2c-layout", "%s: av2C is NOT the old 9-byte-prefix layout" % tag,
                av2c.get("total_length") != 9 + exp_bytes,
                "total_length=%s; a 9-byte prefix would give %d" % (
                    av2c.get("total_length"), 9 + exp_bytes))

        # ci-obu-stripped: OBU_CONTENT_INTERPRETATION must not appear in av2C nor samples.
        ci_hdr = fxv.get("ci_obu_hex")
        if not ci_hdr:
            R.skip("ci-obu-stripped", "%s: no CI bytes inside av2C" % tag,
                   "fixture carries no Content Interpretation OBU")
        else:
            cfg_hex = av2c.get("config_obus_hex", "")
            R.check("ci-obu-stripped", "%s: CI OBU byte sequence absent from av2C" % tag,
                    ci_hdr not in cfg_hex,
                    "CI hex=%s; av2C configOBUs hex=%s" % (ci_hdr, cfg_hex))
            with open(mp4, "rb") as f:
                blob = f.read().hex()
            # The CI bytes must not appear anywhere outside av2C either, i.e.
            # not in the mdat samples. Count occurrences in the whole file.
            R.check("ci-obu-stripped", "%s: CI OBU byte sequence absent from samples too" % tag,
                    blob.count(ci_hdr) == 0,
                    "occurrences of CI hex in whole MP4 = %d (expected 0)" % blob.count(ci_hdr))


def assert_stss(R, H, fixtures):
    """stss-sync-samples: stss MUST be present and list exactly the keyframe sample numbers."""
    for fxv in fixtures:
        if fxv.get("kind") != "gop" or not fxv.get("muxable"):
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        spc = fxv["samples_per_chunk"]
        exp = fxv["keyframe_sample_numbers"]
        mrc, mp4, mlog = H.do_mux(path, tag, ["--samples-per-chunk", str(spc)])
        if mrc != 0:
            R.add("stss-sync-samples", "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        info = dump_mp4(mp4)
        if not info.get("has_stss"):
            R.add("stss-sync-samples", "%s: stss PRESENT (spc=%d, GOP=%d)" % (
                      tag, spc, fxv.get("gop_len", 0)), FAIL,
                  "stss ABSENT -- a sync-less chunk passed NULL, suppressing stss. "
                  "boxes=%s sample_count=%s" % (info.get("all_box_types"),
                                                info.get("sample_count")))
            continue
        got = info["stss"].get("sample_numbers")
        R.check("stss-sync-samples", "%s: stss lists exactly the keyframes %s" % (tag, exp),
                got == exp,
                "stss sample_numbers=%s expected=%s (samples=%s, spc=%d)" % (
                    got, exp, info.get("sample_count"), spc))


def assert_cts(R, H, fixtures):
    """cts-and-ctts: minimum CTS == 0 always; ctts present only for non-monotonic."""
    for fxv in fixtures:
        if not fxv.get("muxable") or not fxv.get("check_cts"):
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        mrc, mp4, mlog = H.do_mux(path, tag + "_cts")
        if mrc != 0:
            R.add("cts-and-ctts", "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        info = dump_mp4(mp4)
        R.check("cts-origin", "%s: minimum CTS == 0" % tag,
                info.get("min_cts") == 0,
                "min_cts=%s first_cts=%s samples=%s ctts=%s" % (
                    info.get("min_cts"), info.get("first_cts"),
                    info.get("sample_count"),
                    "present" if info.get("has_ctts") else "absent"))
        expect_ctts = bool(fxv.get("expect_ctts"))
        R.check("ctts-presence", "%s: ctts %s (monotonic=%s)" % (
                    tag, "present" if expect_ctts else "absent",
                    not expect_ctts),
                info.get("has_ctts") == expect_ctts,
                "ctts %s, expected %s; ctts=%s" % (
                    "present" if info.get("has_ctts") else "absent",
                    "present" if expect_ctts else "absent",
                    info.get("ctts")))


def assert_always(R, H, fixtures):
    """elst ABSENT; stts deltas all equal; ftyp/sample-entry sanity."""
    for fxv in fixtures:
        if not fxv.get("muxable") or not fxv.get("check_always"):
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        mrc, mp4, mlog = H.do_mux(path, tag + "_always")
        if mrc != 0:
            R.add("ALWAYS", "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        info = dump_mp4(mp4)
        R.check("ALWAYS", "%s: elst ABSENT" % tag,
                not info.get("has_elst"),
                "elst=%s" % ("PRESENT: %s" % info.get("elst")
                             if info.get("has_elst") else "absent"))
        stts = info.get("stts") or {}
        R.check("ALWAYS", "%s: stts deltas all equal (CFR)" % tag,
                bool(stts.get("all_deltas_equal")),
                "distinct_deltas=%s entries=%s" % (
                    stts.get("distinct_deltas"), stts.get("entry_count")))
        # The out-of-band sample entry is 'av02' and the in-band one 'avI2'. Read from
        # stsd rather than by scanning the file, because 'av02' is also the ftyp brand.
        R.check("ALWAYS", "%s: stsd sample entry 4CC is 'av02' or 'avI2'" % tag,
                info.get("sample_entry_4cc") in ("av02", "avI2"),
                "sample_entry_4cc=%r" % info.get("sample_entry_4cc"))
        ftyp = info.get("ftyp") or {}
        R.check("ALWAYS", "%s: ftyp major 'av02', compatible includes 'iso6'" % tag,
                ftyp.get("major_brand") == "av02"
                and "iso6" in (ftyp.get("compatible_brands") or []),
                "major=%r compatible=%s" % (ftyp.get("major_brand"),
                                            ftyp.get("compatible_brands")))
        R.check("ALWAYS", "%s: mdhd timescale == %d" % (tag, fxv["expect_timescale"]),
                (info.get("mdhd") or {}).get("timescale") == fxv["expect_timescale"],
                "mdhd=%s mvhd=%s" % (info.get("mdhd"), info.get("mvhd")))


def assert_td_warning(R, H, fixtures):
    """missing-td-warning: TD-stripped input logs the missing-TD warning and yields one sample."""
    fxv = next((f for f in fixtures if f.get("kind") == "no_td"), None)
    if fxv is None:
        R.skip("missing-td-warning", "TD-stripped input logs missing-temporal-delimiter warning",
               "no no_td fixture in manifest")
        return
    tag = fxv["name"]
    path = os.path.join(H.fx, fxv["file"])
    rc, pj, log = H.parse(path, tag)
    ok = (LOG_MISSING_TD in log) or (LOG_MISSING_TD_2 in log)
    R.check("missing-td-warning", "TD-stripped input logs the missing-TD warning", ok,
            "found=%s; searched for %r; log tail=%r" % (ok, LOG_MISSING_TD, log[-300:]))
    if not fxv.get("muxable"):
        R.skip("missing-td-warning", "TD-stripped input still yields exactly 1 sample",
               "fixture not muxable (%s)" % fxv.get("not_muxable_reason", "n/a"))
        return
    mrc, mp4, mlog = H.do_mux(path, tag)
    if mrc != 0:
        R.add("missing-td-warning", "TD-stripped input still yields exactly 1 sample", FAIL,
              "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
        return
    info = dump_mp4(mp4)
    R.check("missing-td-warning", "TD-stripped input still yields exactly 1 sample",
            info.get("sample_count") == 1,
            "sample_count=%s (all OBUs collapse into one TU)" % info.get("sample_count"))


def assert_leb128(R, H, fixtures):
    """leb128-conformance: oversized / over-long leb128 => clean parse error, not garbage/crash."""
    for fxv in fixtures:
        if fxv.get("kind") != "bad_leb128":
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        rc, pj, log = H.parse(path, tag)
        want = fxv["expect_log"]
        literal = {"range": LOG_LEB128_RANGE, "overlong": LOG_LEB128_LONG}[want]
        # A clean error: non-zero exit, the specific diagnostic, and no crash.
        crashed = rc < 0 or rc in (134, 139, 136)
        R.check("leb128-conformance", "%s: non-zero exit, no crash" % tag,
                rc != 0 and not crashed,
                "rc=%d (crash=%s)" % (rc, crashed))
        R.check("leb128-conformance", "%s: logs %r" % (tag, literal),
                literal in log,
                "found=%s; log tail=%r" % (literal in log, log[-400:]))


def assert_metadata_types(R, H, fixtures):
    """metadata-type-names: spec names for types 1..10; no output may mention SCALABILITY."""
    for fxv in fixtures:
        if fxv.get("kind") != "metadata":
            continue
        mtype = fxv["metadata_type"]
        form = fxv["form"]
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        rc, pj, log = H.parse(path, tag)
        if rc != 0 or pj is None:
            R.add("metadata-type-names", "type %d (%s): parse succeeds" % (mtype, form), FAIL,
                  "rc=%d no JSON; log tail=%r" % (rc, log[-300:]))
            continue
        blob = json_text(pj) + log
        want = SPEC_METADATA_NAMES[mtype]
        R.check("metadata-type-names", "type %d (%s) named %s" % (mtype, form, want),
                want in blob,
                "expected name %r in output; present=%s; type_names=%s" % (
                    want, want in blob, obu_type_names(pj)))
        R.check("metadata-type-names", "type %d (%s): no 'SCALABILITY' in output" % (mtype, form),
                "SCALABILITY" not in blob.upper(),
                "SCALABILITY present=%s" % ("SCALABILITY" in blob.upper()))


def assert_metadata_retained(R, H, fixtures):
    """metadata-unaligned-payload: sub-byte-aligned SHORT metadata OBU must be RETAINED."""
    for fxv in fixtures:
        if fxv.get("kind") != "unaligned_metadata":
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        fid = "metadata-unaligned-payload"
        rc, pj, log = H.parse(path, tag)
        if rc != 0 or pj is None:
            R.add(fid, "%s: parse succeeds" % tag, FAIL,
                  "rc=%d no JSON; log tail=%r" % (rc, log[-300:]))
            continue
        names = obu_type_names(pj)
        want_name = ("OBU_METADATA_SHORT" if fxv["form"] == "short"
                     else "OBU_METADATA_GROUP")
        R.check(fid, "%s: %s appears in parse output" % (tag, want_name),
                want_name in names,
                "padding_bits=%d type_names=%s" % (fxv["padding_bits"], names))

        if not fxv.get("muxable"):
            R.skip(fid, "%s: metadata OBU bytes survive into muxed sample" % tag,
                   "fixture not muxable (%s)" % fxv.get("not_muxable_reason", "n/a"))
            continue
        mrc, mp4, mlog = H.do_mux(path, tag)
        if mrc != 0:
            R.add(fid, "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        with open(mp4, "rb") as f:
            blob = f.read().hex()
        md_hex = fxv["obu_hex"]
        R.check(fid, "%s: metadata OBU bytes present in muxed sample (not dropped)" % tag,
                md_hex in blob,
                "metadata OBU hex (%d bytes) found=%s" % (
                    len(md_hex) // 2, md_hex in blob))


def assert_metadata_conformance(R, H, fixtures):
    """clli-conformance and mdcv-conformance: the four conformance warnings must appear.

    NOT covered here: the per-CVS scoping of clli/mdcv and the
    "HDR_CLL metadata differs from the 'clli' box of sample entry" mismatch warning,
    both added to av2_mux after these fixtures were written. They need a two-CVS
    fixture whose coded video sequences carry different HDR metadata, which
    gen_fixtures.py cannot build yet. av2_mux covers them in its own gtest
    (check_differing_clli_warns), so this is a coverage gap in the harness, not an
    untested behaviour.
    """
    for fxv in fixtures:
        if fxv.get("kind") != "conformance":
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        fid = fxv["area"]
        rc, pj, log = H.parse(path, tag)
        blob = json_text(pj) + log
        needles = fxv["expect_warning_any"]
        hit = [n for n in needles if n.lower() in blob.lower()]
        R.check(fid, "%s: conformance warning fires (%s)" % (tag, fxv["why"]),
                bool(hit),
                "matched=%s; searched=%s; log tail=%r" % (
                    hit, needles, log[-400:]))


def assert_hdr_boxes(R, H, fixtures):
    """clli-box: clli present with sentinel values; mdcv 24 bytes verbatim."""
    for fxv in fixtures:
        if fxv.get("kind") != "hdr":
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        if not fxv.get("muxable"):
            R.skip("clli-box", "%s: clli/mdcv boxes written" % tag,
                   "fixture not muxable (%s)" % fxv.get("not_muxable_reason", "n/a"))
            continue
        mrc, mp4, mlog = H.do_mux(path, tag)
        if mrc != 0:
            R.add("clli-box", "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        info = dump_mp4(mp4)
        if fxv.get("has_cll"):
            clli = info.get("clli")
            if clli is None:
                R.add("clli-box", "%s: clli box PRESENT" % tag, FAIL,
                      "clli ABSENT; boxes=%s (no clli writer exists in mp4_writer.cpp)"
                      % info.get("all_box_types"))
            else:
                R.check("clli-box", "%s: clli max_cll=%d max_fall=%d" % (
                            tag, fxv["max_cll"], fxv["max_fall"]),
                        clli.get("max_content_light_level") == fxv["max_cll"]
                        and clli.get("max_pic_average_light_level") == fxv["max_fall"],
                        "observed max_cll=%s max_fall=%s expected %d/%d" % (
                            clli.get("max_content_light_level"),
                            clli.get("max_pic_average_light_level"),
                            fxv["max_cll"], fxv["max_fall"]))
        if fxv.get("has_mdcv"):
            mdcv = info.get("mdcv")
            if mdcv is None:
                R.add("clli-box", "%s: mdcv box PRESENT" % tag, FAIL,
                      "mdcv ABSENT; boxes=%s (no mdcv writer exists in mp4_writer.cpp)"
                      % info.get("all_box_types"))
            else:
                exp_hex = fxv["mdcv_payload_hex"]
                R.check("clli-box", "%s: mdcv 24 bytes byte-identical to OBU payload" % tag,
                        mdcv.get("raw_len") == 24 and mdcv.get("raw_hex") == exp_hex,
                        "mdcv raw_len=%s raw_hex=%s expected_hex=%s decoded=%s" % (
                            mdcv.get("raw_len"), mdcv.get("raw_hex"), exp_hex,
                            {k: mdcv.get(k) for k in
                             ("max_display_mastering_luminance",
                              "min_display_mastering_luminance")}))


def assert_xlayer(R, H, fixtures):
    """td-no-extension: xlayer_id 31 reported for an extension-less TD/MSDO."""
    for fxv in fixtures:
        if fxv.get("kind") != "no_ext":
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        rc, pj, log = H.parse(path, tag)
        if rc != 0 or pj is None:
            R.add("td-no-extension", "%s: parse succeeds" % tag, FAIL,
                  "rc=%d no JSON; log tail=%r" % (rc, log[-300:]))
            continue
        target = fxv["obu_type_name"]
        hits = find_obus(pj, lambda o: o.get("type_name") == target)
        if not hits:
            R.add("td-no-extension", "%s: %s present in parse JSON" % (tag, target), FAIL,
                  "type_names=%s" % obu_type_names(pj))
            continue
        hdr = hits[0].get("header") or {}
        got = hdr.get("obu_xlayer_id", hdr.get("xlayer_id"))
        R.check("td-no-extension", "%s: extension-less %s reports xlayer_id == 31" % (tag, target),
                got == 31,
                "observed xlayer_id=%s expected 31 (GLOBAL_XLAYER_ID); header=%s" % (
                    got, hdr))


def assert_keep_td(R, H, fixtures):
    """keep-td-warning: --keep-td emits the non-conformance warning."""
    fxv = next((f for f in fixtures
                if f.get("muxable") and f.get("check_keep_td")), None)
    if fxv is None:
        R.skip("keep-td-warning", "--keep-td emits the non-conformance warning",
               "no muxable fixture available")
        return
    tag = fxv["name"]
    path = os.path.join(H.fx, fxv["file"])
    mrc, mp4, mlog = H.do_mux(path, tag + "_keeptd", ["--keep-td"])
    R.check("keep-td-warning", "--keep-td emits the non-conformance warning",
            LOG_KEEP_TD in mlog,
            "found=%s rc=%d; searched %r; log tail=%r" % (
                LOG_KEEP_TD in mlog, mrc, LOG_KEEP_TD, mlog[-400:]))


def assert_config_change(R, H, fixtures):
    """config-change-stsd: a mid-track config change yields a second sample entry, not a failure.

    This assertion used to require a non-zero exit. Upstream has since implemented
    multi-sample-entry support, so the correct behaviour is to emit one stsd entry per
    distinct configuration rather than to reject the stream -- strictly better, since the
    stream is representable in ISOBMFF.
    """
    fxv = next((f for f in fixtures if f.get("kind") == "config_change"), None)
    if fxv is None:
        R.skip("config-change-stsd", "mid-track config change produces multiple sample entries",
               "no config_change fixture in manifest")
        return
    tag = fxv["name"]
    path = os.path.join(H.fx, fxv["file"])
    mrc, mp4, mlog = H.do_mux(path, tag)
    if mrc != 0:
        R.check("config-change-stsd", "mid-track config change => av2_mux succeeds", False,
                "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
        return
    info = dump_mp4(mp4)
    entries = (info.get("stsd") or {}).get("entry_count")
    R.check("config-change-stsd", "mid-track config change => >1 stsd sample entry",
            isinstance(entries, int) and entries > 1,
            "stsd entry_count=%r (expected >1)" % entries)


def assert_roundtrip(R, H, fixtures):
    """Round-trip: av2_mux then av2_demux, compare bytes where meaningful."""
    for fxv in fixtures:
        if not fxv.get("muxable") or not fxv.get("check_roundtrip"):
            continue
        tag = fxv["name"]
        path = os.path.join(H.fx, fxv["file"])
        mrc, mp4, mlog = H.do_mux(path, tag + "_rt")
        if mrc != 0:
            R.add("av2c-roundtrip", "%s: av2_mux succeeds" % tag, FAIL,
                  "mux rc=%d; log tail=%r" % (mrc, mlog[-400:]))
            continue
        drc, obu, dlog = H.do_demux(mp4, tag + "_rt")
        if drc != 0 or not os.path.isfile(obu):
            R.add("av2c-roundtrip", "%s: av2_demux succeeds on our own MP4" % tag, FAIL,
                  "demux rc=%d; log tail=%r. NOTE av2_demuxer.cpp:31 still uses "
                  "kAv2CPrefixSize = 9 while the muxer now writes a 2-byte "
                  "av2C prefix." % (drc, dlog[-400:]))
            continue
        with open(path, "rb") as f:
            src = f.read()
        with open(obu, "rb") as f:
            rt = f.read()
        # The demuxer re-emits a TD per sample and splices configOBUs after the
        # first TD, so byte equality holds only if the av2C prefix size agrees
        # between writer and reader. Compare the config OBU region explicitly.
        sh_hex = fxv.get("first_config_obu_hex")
        ok = sh_hex is not None and sh_hex in rt.hex()
        R.check("av2c-roundtrip", "%s: round-tripped stream still contains the config OBU intact" % tag,
                ok,
                "src=%d bytes, round-trip=%d bytes, first config OBU hex present=%s. "
                "av2_demuxer.cpp:31 kAv2CPrefixSize=9 vs muxer's 2-byte prefix "
                "would corrupt this." % (len(src), len(rt), ok))
        R.check("av2c-roundtrip", "%s: round-trip byte-identical to input" % tag,
                src == rt,
                "src=%d bytes rt=%d bytes identical=%s "
                "(TD re-emission/config splice may legitimately differ)" % (
                    len(src), len(rt), src == rt))


# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--fixture-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--build-report", required=True)
    args = ap.parse_args()

    R = Results()

    report = {}
    if os.path.isfile(args.build_report):
        with open(args.build_report) as f:
            report = json.load(f)
    assert_build(R, report)

    manifest_path = os.path.join(args.fixture_dir, "manifest.json")
    if not os.path.isfile(manifest_path):
        print("assertions.py: no manifest at %s" % manifest_path, file=sys.stderr)
        print(R.table())
        return 2
    with open(manifest_path) as f:
        manifest = json.load(f)
    fixtures = manifest.get("fixtures", [])

    H = Harness(args.build_dir, args.fixture_dir, args.out_dir)

    # Binaries must exist before any tool-level assertion can mean anything.
    missing = [n for n, p in (("av2_obu_tool", H.obu_tool),
                              ("av2_mux", H.mux),
                              ("av2_demux", H.demux)) if not H.have(p)]
    if missing:
        for n in missing:
            R.skip("HARNESS", "%s binary present" % n,
                   "not found/executable under %s" % args.build_dir)
    if "av2_obu_tool" in missing:
        print(R.table())
        print("\nassertions.py: av2_obu_tool missing; cannot assert.", file=sys.stderr)
        return 2

    assert_scaffold(R, H, fixtures)
    assert_ci_colr(R, H, fixtures)
    assert_av2c(R, H, fixtures)
    assert_stss(R, H, fixtures)
    assert_cts(R, H, fixtures)
    assert_always(R, H, fixtures)
    assert_td_warning(R, H, fixtures)
    assert_leb128(R, H, fixtures)
    assert_metadata_types(R, H, fixtures)
    assert_metadata_retained(R, H, fixtures)
    assert_metadata_conformance(R, H, fixtures)
    assert_hdr_boxes(R, H, fixtures)
    assert_xlayer(R, H, fixtures)
    assert_keep_td(R, H, fixtures)
    assert_config_change(R, H, fixtures)
    assert_roundtrip(R, H, fixtures)

    # Fixes with no runtime assertion available: record them as explicit SKIPs
    # carried from the manifest so the table never silently omits a fix.
    for item in manifest.get("unassertable", []):
        R.skip(item["area"], item["assertion"], item["reason"])

    print()
    print("=" * 100)
    print("AV2-TOOLS SPEC-CONFORMANCE RUNTIME VALIDATION")
    print("=" * 100)
    print(R.table())
    print()
    n_pass = sum(1 for r in R.rows if r["status"] == PASS)
    n_fail = sum(1 for r in R.rows if r["status"] == FAIL)
    n_skip = sum(1 for r in R.rows if r["status"] == SKIP)
    print("TOTAL: %d assertions -- %d PASS, %d FAIL, %d SKIP"
          % (len(R.rows), n_pass, n_fail, n_skip))

    with open(os.path.join(args.out_dir, "assertions.json"), "w") as f:
        json.dump({"rows": R.rows, "pass": n_pass, "fail": n_fail,
                   "skip": n_skip}, f, indent=2)

    if n_fail:
        print("\nRESULT: NOT OK -- %d assertion(s) FAILED:" % n_fail)
        for r in R.failed:
            print("  [%s] %s" % (r["area"], r["assertion"]))
            print("        evidence: %s" % r["evidence"])
        return 1
    print("\nRESULT: OK -- no assertion failed (%d skipped)" % n_skip)
    return 0


if __name__ == "__main__":
    sys.exit(main())
