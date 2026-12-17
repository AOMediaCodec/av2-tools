#!/usr/bin/env python3
"""av2_mp4_e2e.py -- end-to-end AV2-in-MP4 check: encode -> mux -> inspect -> demux -> decode.

Two modes
---------
  full:  y4m --avmenc--> enc.obu --av2_mux--> out.mp4 --av2_demux--> rt.obu --avmdec/dav2d--> frames
  --mp4: an existing MP4 --av2_demux--> rt.obu --avmdec/dav2d--> frames

What "OK" means (exit 0 only if every check passes)
--------------------------------------------------
  container : sample count; a sync sample at every key frame (every --gop); one stts delta;
              mdhd timescale/duration exact; min CTS 0 and CTS an exact permutation of the
              sample times; no 'elst'; colr matches --transfer; sample entry 'av02'.
  decode    : the frames decoded from the DEMUXED stream are byte-identical to the frames
              decoded from the encoder's own output (full mode), by avmdec AND by dav2d when
              --dav2d is given. In --mp4 mode avmdec and dav2d must agree with each other
              (and with --ref-md5 if given).

Why decoded frames and not bitstream bytes: av2-isobmff removes the Temporal Delimiter
(re-added as implicit on demux), keeps the Sequence Header only in 'av2C', and forbids
Content Interpretation OBUs in both 'av2C' and samples. So demuxed bytes legitimately
differ from the encoder output while every decoded frame must be identical.

Decoded frames are hashed through a named pipe, never written to disk: 3600 frames of
3840x2160 10-bit is ~89 GB.

Example
-------
  av2_mp4_e2e.py --input clip.y4m --out-dir /tmp/e2e --width 1920 --height 1080 \
      --fps 60000/1001 --frames 60 --gop 30 --qp 185 --cpu-used 4 --transfer pq \
      --avmenc build/avmenc --avmdec build/avmdec --dav2d dav2d/build/tools/dav2d \
      --av2-mux build-linux/apps/av2_mux/av2_mux --av2-demux build-linux/apps/av2_demux/av2_demux
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_DUMP = os.path.join(HERE, "..", "validate", "mp4_dump.py")

# Same CICP triples av2_mux's colr profiles use (colr_info.cpp).
TRANSFER = {"pq": ("smpte2084", (9, 16, 9, 0)), "hlg": ("hlg", (9, 18, 9, 0)),
            "sdr": ("bt709", (1, 1, 1, 0))}


def run(cmd, log_path):
    t0 = time.time()
    with open(log_path, "wb") as lf:
        rc = subprocess.call(cmd, stdout=lf, stderr=subprocess.STDOUT)
    return rc, time.time() - t0


def md5_through_fifo(make_cmd, log_path):
    """Run a decoder that writes raw frames to a path; hash them through a FIFO.
    Returns (rc, md5hex, nbytes, seconds)."""
    d = tempfile.mkdtemp(prefix="av2e2e_")
    fifo = os.path.join(d, "frames.yuv")
    os.mkfifo(fifo)
    h, n = hashlib.md5(), [0]

    def reader():
        with open(fifo, "rb") as f:
            for b in iter(lambda: f.read(1 << 22), b""):
                h.update(b)
                n[0] += len(b)

    t = threading.Thread(target=reader, daemon=True)
    t.start()
    t0 = time.time()
    with open(log_path, "wb") as lf:
        p = subprocess.Popen(make_cmd(fifo), stdout=lf, stderr=subprocess.STDOUT)
        rc = p.wait()
    if t.is_alive():
        # Decoder exited without ever opening the FIFO: open it once so the reader returns.
        try:
            os.close(os.open(fifo, os.O_WRONLY | os.O_NONBLOCK))
        except OSError:
            pass
    t.join(timeout=30)
    os.unlink(fifo)
    os.rmdir(d)
    return rc, h.hexdigest(), n[0], time.time() - t0


def avmdec_cmd(avmdec, obu):
    return lambda out: [avmdec, "--rawvideo", "-o", out, obu]


def dav2d_cmd(dav2d, obu):
    # av2_demux writes low-overhead (section 5) OBUs; dav2d autodetects them, forced here
    # so a misdetection fails loudly. --filmgrain 0 matches avmdec's raw output.
    return lambda out: [dav2d, "-i", obu, "--demuxer", "section5", "--muxer", "yuv",
                        "--filmgrain", "0", "-o", out]


def container_checks(boxes, frames, gop, fps_num, fps_den, colr):
    d = boxes
    offs = []
    for e in (d.get("ctts") or {}).get("entries", []):
        offs += [e["sample_offset_signed"]] * e["sample_count"]
    n = d.get("sample_count", 0)
    offs += [0] * max(0, n - len(offs))
    cts = sorted(k * fps_den + o for k, o in enumerate(offs))
    c = d.get("colr") or {}
    got_colr = (c.get("colour_type"), c.get("colour_primaries"), c.get("transfer_characteristics"),
                c.get("matrix_coefficients"), c.get("full_range_flag"))
    checks = {
        f"sample_count == {frames}": n == frames,
        f"stss == key frame every {gop}": (d.get("stss") or {}).get("sample_numbers")
            == [1 + gop * k for k in range((frames + gop - 1) // gop)],
        f"stts single delta {fps_den}": (d.get("stts") or {}).get("distinct_deltas") == [fps_den],
        f"mdhd timescale {fps_num}": (d.get("mdhd") or {}).get("timescale") == fps_num,
        f"mdhd duration {frames * fps_den}": (d.get("mdhd") or {}).get("duration") == frames * fps_den,
        "min CTS == 0": d.get("min_cts") == 0,
        "CTS exact permutation of sample times": cts == [i * fps_den for i in range(n)],
        "no elst": not d.get("has_elst"),
        f"colr nclx {colr}": got_colr == ("nclx",) + tuple(colr),
        "sample entry av02": d.get("sample_entry_4cc") == "av02",
        "av2C reserved1 == 0": (d.get("av2C") or {}).get("byte0_reserved1") == 0,
    }
    return checks


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    m = ap.add_mutually_exclusive_group(required=True)
    m.add_argument("--input", help="source .y4m (full mode)")
    m.add_argument("--mp4", help="existing .mp4 (decode-check mode)")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--width", type=int)
    ap.add_argument("--height", type=int)
    ap.add_argument("--fps", default="60000/1001", help="N/D, passed to avmenc and av2_mux")
    ap.add_argument("--frames", type=int, help="frames to encode / expected sample count")
    ap.add_argument("--gop", type=int, help="closed GOP length (key frame interval)")
    ap.add_argument("--qp", type=int, default=185)
    ap.add_argument("--cpu-used", type=int, default=4)
    ap.add_argument("--transfer", choices=sorted(TRANSFER), default="pq")
    ap.add_argument("--enc-arg", action="append", default=[], help="extra avmenc arg (repeatable)")
    ap.add_argument("--ref-md5", help="--mp4 mode: expected md5 of the RAW decoded frames "
                    "(avmdec --rawvideo bytes). NOT the value printed by `avmdec --md5`, "
                    "which uses a different convention. Prefer --ref-obu.")
    ap.add_argument("--ref-obu", help="--mp4 mode: the original encoder output; its frames are "
                    "decoded with avmdec and hashed the same way, giving the reference")
    ap.add_argument("--avmenc")
    ap.add_argument("--avmdec", required=True)
    ap.add_argument("--dav2d", help="optional second decoder")
    ap.add_argument("--av2-mux")
    ap.add_argument("--av2-demux", required=True)
    ap.add_argument("--mp4-dump", default=DEFAULT_DUMP)
    a = ap.parse_args()

    os.makedirs(a.out_dir, exist_ok=True)
    O = lambda name: os.path.join(a.out_dir, name)
    num, den = (int(x) for x in a.fps.split("/"))
    rep = {"mode": "full" if a.input else "mp4", "args": vars(a), "steps": {}, "checks": {}}
    ok = True

    def fail(step, msg):
        nonlocal ok
        ok = False
        rep["steps"][step] = {"rc": "FAIL", "error": msg}
        print(f"NOT OK -- {step}: {msg}", flush=True)

    ref_md5 = a.ref_md5
    if a.input:
        for need in ("width", "height", "frames", "gop", "avmenc", "av2_mux"):
            if getattr(a, need) is None:
                ap.error(f"--{need.replace('_', '-')} is required in full mode")
        enc = O("enc.obu")
        cmd = [a.avmenc, f"--width={a.width}", f"--height={a.height}", f"--fps={a.fps}",
               "--bit-depth=10", f"--cpu-used={a.cpu_used}", "--passes=1", "--end-usage=q",
               f"--qp={a.qp}", "--use-fixed-qp-offsets=1", "--deltaq-mode=0",
               "--enable-tpl-model=0", "--enable-keyframe-filtering=0", "--lag-in-frames=19",
               "--auto-alt-ref=1", "--min-gf-interval=16", "--max-gf-interval=16",
               "--gf-min-pyr-height=4", "--gf-max-pyr-height=4",
               f"--kf-min-dist={a.gop}", f"--kf-max-dist={a.gop}", f"--limit={a.frames}",
               "--test-decode=fatal", "--row-mt=0", "--obu",
               "--color-primaries=bt2020" if a.transfer != "sdr" else "--color-primaries=bt709",
               "--matrix-coefficients=bt2020ncl" if a.transfer != "sdr" else "--matrix-coefficients=bt709",
               f"--transfer-characteristics={TRANSFER[a.transfer][0]}",
               *a.enc_arg, "-o", enc, a.input]
        rc, s = run(cmd, O("enc.log"))
        rep["steps"]["encode"] = {"rc": rc, "seconds": round(s, 1), "cmd": " ".join(cmd),
                                  "bytes": os.path.getsize(enc) if os.path.exists(enc) else 0}
        print(f"encode rc={rc} {s:.1f}s", flush=True)
        if rc:
            fail("encode", f"avmenc rc={rc}, see enc.log")
            json.dump(rep, open(O("report.json"), "w"), indent=1)
            return 1
        rc, ref_md5, nb, s = md5_through_fifo(avmdec_cmd(a.avmdec, enc), O("dec_ref.log"))
        rep["steps"]["decode_encoder_output_avmdec"] = {"rc": rc, "md5": ref_md5, "bytes": nb}
        print(f"reference decode (avmdec, encoder output) rc={rc} md5={ref_md5}", flush=True)
        if rc or nb == 0:
            fail("reference decode", f"avmdec rc={rc} bytes={nb}")
        mp4 = O("out.mp4")
        rc, s = run([a.av2_mux, enc, "-o", mp4, "--fps", a.fps], O("mux.log"))
        rep["steps"]["mux"] = {"rc": rc}
        print(f"mux rc={rc}", flush=True)
        if rc:
            fail("mux", open(O("mux.log"), errors="replace").read()[-400:])
            json.dump(rep, open(O("report.json"), "w"), indent=1)
            return 1
    else:
        mp4 = a.mp4
        if a.ref_obu:
            rc, ref_md5, nb, s = md5_through_fifo(avmdec_cmd(a.avmdec, a.ref_obu), O("dec_ref.log"))
            rep["steps"]["decode_ref_obu_avmdec"] = {"rc": rc, "md5": ref_md5, "bytes": nb}
            print(f"reference decode (avmdec, --ref-obu) rc={rc} md5={ref_md5}", flush=True)
            if rc or nb == 0:
                fail("reference decode", f"avmdec rc={rc} bytes={nb}")

    # Container inspection
    boxes_path = O("boxes.json")
    with open(boxes_path, "wb") as f:
        rc = subprocess.call([sys.executable, a.mp4_dump, mp4], stdout=f)
    boxes = json.load(open(boxes_path))
    frames = a.frames or boxes.get("sample_count", 0)
    gop = a.gop
    if gop is None:
        ss = (boxes.get("stss") or {}).get("sample_numbers") or [1]
        gop = (ss[1] - ss[0]) if len(ss) > 1 else frames
    expect_colr = TRANSFER[a.transfer][1]
    rep["checks"] = container_checks(boxes, frames, gop, num, den, expect_colr)

    # Demux, then decode the demuxed stream with each decoder
    rt = O("demuxed.obu")
    rc, s = run([a.av2_demux, mp4, "-o", rt], O("demux.log"))
    rep["steps"]["demux"] = {"rc": rc}
    print(f"demux rc={rc}", flush=True)
    if rc:
        fail("demux", open(O("demux.log"), errors="replace").read()[-400:])
    else:
        decs = [("avmdec", avmdec_cmd(a.avmdec, rt))]
        if a.dav2d:
            decs.append(("dav2d", dav2d_cmd(a.dav2d, rt)))
        md5s = {}
        for name, mk in decs:
            rc, h, nb, s = md5_through_fifo(mk, O(f"dec_{name}.log"))
            md5s[name] = h
            rep["steps"][f"decode_demuxed_{name}"] = {"rc": rc, "md5": h, "bytes": nb,
                                                     "seconds": round(s, 1)}
            print(f"decode demuxed ({name}) rc={rc} md5={h} {s:.1f}s", flush=True)
            rep["checks"][f"{name} decodes demuxed stream (rc 0, frames out)"] = rc == 0 and nb > 0
        if ref_md5:
            for name in md5s:
                rep["checks"][f"{name} frames == reference frames"] = md5s[name] == ref_md5
        if len(md5s) > 1:
            rep["checks"]["avmdec frames == dav2d frames"] = len(set(md5s.values())) == 1

    bad = [k for k, v in rep["checks"].items() if not v]
    ok = ok and not bad
    rep["ok"] = ok
    json.dump(rep, open(O("report.json"), "w"), indent=1)
    print("\nCHECKS", flush=True)
    for k, v in rep["checks"].items():
        print(f"  {'PASS' if v else 'FAIL'}  {k}", flush=True)
    print(f"\nRESULT {'OK' if ok else 'NOT OK -- ' + ', '.join(bad)}", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
