#!/usr/bin/env python3
"""
mp4_dump.py -- dependency-free ISOBMFF box inspector for av2-tools validation.

Stdlib only. Walks the whole box tree without assuming box order or presence,
and reports the subset of fields the spec-conformance assertions need.

Usage:
    python3 mp4_dump.py FILE.mp4            # JSON to stdout
    python3 mp4_dump.py FILE.mp4 -o out.json

Importable:
    from mp4_dump import dump_mp4
    info = dump_mp4("x.mp4")     # -> dict

Design notes
------------
* 64-bit box sizes (size == 1 -> largesize) and size == 0 ("to end of file")
  are both handled.
* `uuid` boxes are reported by their 16-byte usertype hex and otherwise skipped
  gracefully (never parsed as a container).
* Everything is "best effort": a truncated or unparsable box is recorded in
  `errors` rather than raising, so a malformed MP4 still produces a diagnosable
  report instead of a traceback.
* Absence is reported explicitly (`"stss": null`) so assertions can distinguish
  "absent" from "present but empty".
"""

import argparse
import json
import os
import struct
import sys

# Boxes whose payload is entirely a sequence of child boxes.
CONTAINER_BOXES = {
    "moov", "trak", "mdia", "minf", "stbl", "dinf", "edts", "udta",
    "mvex", "moof", "traf", "mfra", "skip", "meta", "ipro", "sinf",
    "schi", "wave", "tref", "iprp",
}

# Sample entry 4CCs: an entry is a box with a fixed-size prologue followed by
# child boxes. We treat anything appearing under stsd as a sample entry.
VISUAL_SAMPLE_ENTRY_PROLOGUE = 78  # 8 (btype/size handled) excluded; see parse

# 4CCs that are known video sample entries (used only for a nicer `kind` label).
# 'av2E' and 'av2e' are listed so that a file produced against an earlier draft still
# dumps with a readable label. av2_demux no longer accepts them; this is a dumper, so
# recognising a 4CC here is not a claim that the tools support it.
KNOWN_VIDEO_ENTRIES = {"av02", "avI2", "av2E", "av2e", "av01", "avc1", "hvc1", "hev1", "vp09", "vvc1"}


def _u8(b, o):
    return b[o]


def _u16(b, o):
    return struct.unpack_from(">H", b, o)[0]


def _u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def _s32(b, o):
    return struct.unpack_from(">i", b, o)[0]


def _u64(b, o):
    return struct.unpack_from(">Q", b, o)[0]


def _4cc(b, o):
    return b[o:o + 4].decode("latin-1")


class Box:
    __slots__ = ("type", "start", "size", "hdr_len", "payload", "children",
                 "usertype", "error")

    def __init__(self, btype, start, size, hdr_len):
        self.type = btype
        self.start = start
        self.size = size
        self.hdr_len = hdr_len
        self.payload = b""
        self.children = []
        self.usertype = None
        self.error = None

    @property
    def payload_len(self):
        return self.size - self.hdr_len


def _parse_boxes(data, base_off, end, depth=0, under_stsd=False, errors=None):
    """Parse a run of boxes in data[base_off:end]. Returns list of Box."""
    boxes = []
    off = base_off
    if errors is None:
        errors = []
    # Hard depth guard: malformed files can otherwise recurse unboundedly.
    if depth > 32:
        errors.append("box nesting deeper than 32 at offset %d; stopped" % off)
        return boxes

    while off + 8 <= end:
        try:
            size = _u32(data, off)
            btype = _4cc(data, off + 4)
        except Exception as exc:  # truncated header
            errors.append("truncated box header at offset %d: %s" % (off, exc))
            break

        hdr = 8
        if size == 1:
            if off + 16 > end:
                errors.append("64-bit box at %d claims largesize but is truncated" % off)
                break
            size = _u64(data, off + 8)
            hdr = 16
        elif size == 0:
            # Extends to the end of the enclosing container.
            size = end - off

        if size < hdr:
            errors.append("box %r at offset %d has bogus size %d (< header %d)"
                          % (btype, off, size, hdr))
            break
        if off + size > end:
            errors.append("box %r at offset %d size %d overruns container end %d; clamping"
                          % (btype, off, size, end))
            size = end - off

        box = Box(btype, off, size, hdr)

        if btype == "uuid":
            if off + hdr + 16 <= end:
                box.usertype = data[off + hdr:off + hdr + 16].hex()
                box.hdr_len = hdr + 16
            else:
                box.error = "truncated uuid usertype"
            # Never descend into a uuid box.
            box.payload = data[off + box.hdr_len:off + size]
            boxes.append(box)
            off += size
            continue

        body_start = off + hdr
        body_end = off + size

        if under_stsd:
            # Every box directly under stsd is a sample entry. Skip its
            # fixed prologue, then parse the remainder as child boxes.
            pro = VISUAL_SAMPLE_ENTRY_PROLOGUE
            if body_start + pro <= body_end:
                box.payload = data[body_start:body_start + pro]
                box.children = _parse_boxes(data, body_start + pro, body_end,
                                            depth + 1, False, errors)
            else:
                box.error = "sample entry too short for visual prologue"
                box.payload = data[body_start:body_end]
        elif btype == "stsd":
            # version/flags(4) + entry_count(4), then the entries.
            if body_start + 8 <= body_end:
                box.payload = data[body_start:body_start + 8]
                box.children = _parse_boxes(data, body_start + 8, body_end,
                                            depth + 1, True, errors)
            else:
                box.error = "stsd too short"
        elif btype in CONTAINER_BOXES:
            box.children = _parse_boxes(data, body_start, body_end,
                                        depth + 1, False, errors)
        else:
            box.payload = data[body_start:body_end]

        boxes.append(box)
        off += size

    return boxes


def _iter_all(boxes):
    for b in boxes:
        yield b
        for c in _iter_all(b.children):
            yield c


def _find(boxes, btype):
    for b in _iter_all(boxes):
        if b.type == btype:
            return b
    return None


def _find_all(boxes, btype):
    return [b for b in _iter_all(boxes) if b.type == btype]


# ---------------------------------------------------------------------------
# Per-box decoders. Each returns a dict, or a dict with an "error" key.
# ---------------------------------------------------------------------------

def _dec_ftyp(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "ftyp shorter than 8 bytes", "raw_len": len(p)}
    out = {
        "major_brand": _4cc(p, 0),
        "minor_version": _u32(p, 4),
        "compatible_brands": [],
    }
    o = 8
    while o + 4 <= len(p):
        out["compatible_brands"].append(_4cc(p, o))
        o += 4
    return out


def _dec_av2C(box):
    """av2C: reserved1 (byte0), config_obus_count_minus1 (byte1), then configOBUs."""
    p = box.payload
    out = {
        "total_length": len(p),
        "box_size": box.size,
    }
    if len(p) < 2:
        out["error"] = "av2C shorter than the 2-byte prologue"
        out["first_two_bytes"] = list(p)
        return out
    out["byte0_reserved1"] = p[0]
    out["byte1_config_obus_count_minus1"] = p[1]
    out["first_two_bytes"] = [p[0], p[1]]
    out["config_obus_length"] = len(p) - 2
    out["config_obus_hex"] = p[2:].hex()
    return out


def _dec_colr(box):
    p = box.payload
    if len(p) < 4:
        return {"error": "colr shorter than 4 bytes", "raw_len": len(p)}
    ctype = _4cc(p, 0)
    out = {"colour_type": ctype}
    if ctype == "nclx":
        if len(p) < 11:
            out["error"] = "nclx colr shorter than 11 bytes (got %d)" % len(p)
            return out
        out["colour_primaries"] = _u16(p, 4)
        out["transfer_characteristics"] = _u16(p, 6)
        out["matrix_coefficients"] = _u16(p, 8)
        b = p[10]
        out["full_range_flag"] = (b >> 7) & 1
        out["reserved_7bits"] = b & 0x7F
    else:
        out["profile_len"] = len(p) - 4
        out["profile_hex"] = p[4:].hex()
    return out


def _dec_clli(box):
    p = box.payload
    if len(p) < 4:
        return {"error": "clli shorter than 4 bytes", "raw_len": len(p)}
    return {
        "max_content_light_level": _u16(p, 0),
        "max_pic_average_light_level": _u16(p, 2),
        "raw_len": len(p),
        "raw_hex": p.hex(),
    }


def _dec_mdcv(box):
    """mdcv: 3x primary (x,y) u16, white point (x,y) u16, max/min luminance u32 = 24 bytes."""
    p = box.payload
    out = {"raw_len": len(p), "raw_hex": p.hex()}
    if len(p) < 24:
        out["error"] = "mdcv shorter than 24 bytes (got %d)" % len(p)
        return out
    prim = []
    for i in range(3):
        prim.append({
            "x": _u16(p, i * 4),
            "y": _u16(p, i * 4 + 2),
        })
    out["display_primaries"] = prim
    out["white_point_x"] = _u16(p, 12)
    out["white_point_y"] = _u16(p, 14)
    out["max_display_mastering_luminance"] = _u32(p, 16)
    out["min_display_mastering_luminance"] = _u32(p, 20)
    return out


def _dec_pasp(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "pasp shorter than 8 bytes", "raw_len": len(p)}
    return {"hSpacing": _u32(p, 0), "vSpacing": _u32(p, 4)}


def _dec_stss(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "stss shorter than 8 bytes", "raw_len": len(p)}
    n = _u32(p, 4)
    nums = []
    o = 8
    while o + 4 <= len(p) and len(nums) < n:
        nums.append(_u32(p, o))
        o += 4
    out = {"entry_count": n, "sample_numbers": nums}
    if len(nums) != n:
        out["error"] = "stss declared %d entries but only %d present" % (n, len(nums))
    return out


def _dec_stts(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "stts shorter than 8 bytes", "raw_len": len(p)}
    n = _u32(p, 4)
    entries = []
    o = 8
    while o + 8 <= len(p) and len(entries) < n:
        entries.append({"sample_count": _u32(p, o), "sample_delta": _u32(p, o + 4)})
        o += 8
    deltas = sorted({e["sample_delta"] for e in entries})
    out = {
        "entry_count": n,
        "entries": entries,
        "distinct_deltas": deltas,
        "all_deltas_equal": len(deltas) <= 1,
        "total_samples": sum(e["sample_count"] for e in entries),
    }
    if len(entries) != n:
        out["error"] = "stts declared %d entries but only %d present" % (n, len(entries))
    return out


def _dec_ctts(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "ctts shorter than 8 bytes", "raw_len": len(p)}
    version = p[0]
    n = _u32(p, 4)
    entries = []
    o = 8
    while o + 8 <= len(p) and len(entries) < n:
        cnt = _u32(p, o)
        # version 0 is unsigned, version 1 is signed. Report both readings so a
        # version-0 box carrying a would-be-negative offset is still diagnosable.
        off_s = _s32(p, o + 4)
        off_u = _u32(p, o + 4)
        entries.append({
            "sample_count": cnt,
            "sample_offset": off_s if version == 1 else off_u,
            "sample_offset_signed": off_s,
            "sample_offset_unsigned": off_u,
        })
        o += 8
    out = {"version": version, "entry_count": n, "entries": entries}
    if len(entries) != n:
        out["error"] = "ctts declared %d entries but only %d present" % (n, len(entries))
    return out


def _dec_elst(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "elst shorter than 8 bytes", "raw_len": len(p)}
    version = p[0]
    n = _u32(p, 4)
    entries = []
    o = 8
    esz = 20 if version == 1 else 12
    while o + esz <= len(p) and len(entries) < n:
        if version == 1:
            dur = _u64(p, o)
            mt = struct.unpack_from(">q", p, o + 8)[0]
            rate_o = o + 16
        else:
            dur = _u32(p, o)
            mt = _s32(p, o + 4)
            rate_o = o + 8
        entries.append({
            "segment_duration": dur,
            "media_time": mt,
            "media_rate_integer": _u16(p, rate_o),
            "media_rate_fraction": _u16(p, rate_o + 2),
        })
        o += esz
    return {"version": version, "entry_count": n, "entries": entries}


def _dec_stsz(box):
    p = box.payload
    if len(p) < 12:
        return {"error": "stsz shorter than 12 bytes", "raw_len": len(p)}
    sample_size = _u32(p, 4)
    count = _u32(p, 8)
    out = {"sample_size": sample_size, "sample_count": count}
    if sample_size == 0:
        sizes = []
        o = 12
        while o + 4 <= len(p) and len(sizes) < count:
            sizes.append(_u32(p, o))
            o += 4
        out["sample_sizes"] = sizes
        if len(sizes) != count:
            out["error"] = "stsz declared %d samples but only %d sizes present" % (
                count, len(sizes))
    else:
        out["sample_sizes"] = [sample_size] * count
    return out


def _dec_stz2(box):
    p = box.payload
    if len(p) < 12:
        return {"error": "stz2 shorter than 12 bytes", "raw_len": len(p)}
    field_size = p[7]
    count = _u32(p, 8)
    return {"field_size": field_size, "sample_count": count}


def _dec_mdhd(box):
    p = box.payload
    if len(p) < 4:
        return {"error": "mdhd too short", "raw_len": len(p)}
    version = p[0]
    need = 32 if version == 1 else 20
    if len(p) < need:
        return {"error": "mdhd v%d shorter than %d bytes" % (version, need),
                "raw_len": len(p)}
    if version == 1:
        ts = _u32(p, 20)
        dur = _u64(p, 24)
    else:
        ts = _u32(p, 12)
        dur = _u32(p, 16)
    return {"version": version, "timescale": ts, "duration": dur}


def _dec_mvhd(box):
    p = box.payload
    if len(p) < 4:
        return {"error": "mvhd too short", "raw_len": len(p)}
    version = p[0]
    need = 32 if version == 1 else 20
    if len(p) < need:
        return {"error": "mvhd v%d shorter than %d bytes" % (version, need),
                "raw_len": len(p)}
    if version == 1:
        ts = _u32(p, 20)
        dur = _u64(p, 24)
    else:
        ts = _u32(p, 12)
        dur = _u32(p, 16)
    return {"version": version, "timescale": ts, "duration": dur}


def _dec_stco(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "stco shorter than 8 bytes", "raw_len": len(p)}
    n = _u32(p, 4)
    offs = []
    o = 8
    while o + 4 <= len(p) and len(offs) < n:
        offs.append(_u32(p, o))
        o += 4
    return {"entry_count": n, "chunk_offsets": offs, "width": 32}


def _dec_co64(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "co64 shorter than 8 bytes", "raw_len": len(p)}
    n = _u32(p, 4)
    offs = []
    o = 8
    while o + 8 <= len(p) and len(offs) < n:
        offs.append(_u64(p, o))
        o += 8
    return {"entry_count": n, "chunk_offsets": offs, "width": 64}


def _dec_stsc(box):
    p = box.payload
    if len(p) < 8:
        return {"error": "stsc shorter than 8 bytes", "raw_len": len(p)}
    n = _u32(p, 4)
    entries = []
    o = 8
    while o + 12 <= len(p) and len(entries) < n:
        entries.append({
            "first_chunk": _u32(p, o),
            "samples_per_chunk": _u32(p, o + 4),
            "sample_description_index": _u32(p, o + 8),
        })
        o += 12
    return {"entry_count": n, "entries": entries}


def _dec_sample_entry(box):
    """Decode the visual sample entry prologue (width/height/compressorname)."""
    p = box.payload
    out = {"four_cc": box.type, "box_size": box.size,
           "is_known_video_entry": box.type in KNOWN_VIDEO_ENTRIES,
           "child_boxes": [c.type for c in box.children]}
    if len(p) >= VISUAL_SAMPLE_ENTRY_PROLOGUE:
        out["data_reference_index"] = _u16(p, 6)
        out["width"] = _u16(p, 24)
        out["height"] = _u16(p, 26)
        out["horizresolution"] = _u32(p, 28)
        out["vertresolution"] = _u32(p, 32)
        out["frame_count"] = _u16(p, 40)
        namelen = p[42]
        if namelen <= 31:
            out["compressorname"] = p[43:43 + namelen].decode("latin-1", "replace")
        out["depth"] = _u16(p, 74)
    else:
        out["error"] = "prologue shorter than %d bytes" % VISUAL_SAMPLE_ENTRY_PROLOGUE
    return out


def _box_tree(boxes):
    out = []
    for b in boxes:
        node = {"type": b.type, "size": b.size, "offset": b.start}
        if b.usertype:
            node["uuid"] = b.usertype
        if b.error:
            node["error"] = b.error
        if b.children:
            node["children"] = _box_tree(b.children)
        out.append(node)
    return out


def _compute_min_cts(stts, ctts):
    """Expand stts/ctts to per-sample DTS and CTS; return (min_cts, first_cts, n)."""
    if not stts or "entries" not in stts:
        return None, None, 0
    dts = []
    t = 0
    for e in stts["entries"]:
        for _ in range(e["sample_count"]):
            dts.append(t)
            t += e["sample_delta"]
    offs = []
    if ctts and "entries" in ctts:
        for e in ctts["entries"]:
            for _ in range(e["sample_count"]):
                offs.append(e["sample_offset"])
    cts = []
    for i, d in enumerate(dts):
        o = offs[i] if i < len(offs) else 0
        cts.append(d + o)
    if not cts:
        return None, None, 0
    return min(cts), cts[0], len(cts)


def dump_mp4(path):
    """Parse an MP4 and return the validation-relevant box report as a dict."""
    with open(path, "rb") as f:
        data = f.read()

    errors = []
    boxes = _parse_boxes(data, 0, len(data), 0, False, errors)

    info = {
        "file": os.path.abspath(path),
        "file_size": len(data),
        "box_tree": _box_tree(boxes),
        "top_level_boxes": [b.type for b in boxes],
        "all_box_types": sorted({b.type for b in _iter_all(boxes)}),
        "errors": errors,
    }

    # --- ftyp ---
    b = _find(boxes, "ftyp")
    info["ftyp"] = _dec_ftyp(b) if b else None

    # --- sample entries under stsd ---
    stsd = _find(boxes, "stsd")
    if stsd is not None:
        info["stsd"] = {
            "entry_count": _u32(stsd.payload, 4) if len(stsd.payload) >= 8 else None,
            "sample_entries": [_dec_sample_entry(c) for c in stsd.children],
        }
        info["sample_entry_4cc"] = stsd.children[0].type if stsd.children else None
    else:
        info["stsd"] = None
        info["sample_entry_4cc"] = None

    simple = [
        ("av2C", _dec_av2C),
        ("colr", _dec_colr),
        ("clli", _dec_clli),
        ("mdcv", _dec_mdcv),
        ("pasp", _dec_pasp),
        ("stss", _dec_stss),
        ("stts", _dec_stts),
        ("ctts", _dec_ctts),
        ("elst", _dec_elst),
        ("stsz", _dec_stsz),
        ("stz2", _dec_stz2),
        ("mdhd", _dec_mdhd),
        ("mvhd", _dec_mvhd),
        ("stco", _dec_stco),
        ("co64", _dec_co64),
        ("stsc", _dec_stsc),
    ]
    for name, dec in simple:
        box = _find(boxes, name)
        try:
            info[name] = dec(box) if box is not None else None
        except Exception as exc:
            info[name] = {"error": "decoder raised: %s" % exc}

    # Explicit presence flags: assertions must distinguish absent from empty.
    for name in ("stss", "ctts", "elst", "clli", "mdcv", "pasp", "av2C",
                 "colr", "co64", "stco"):
        info["has_" + name] = info.get(name) is not None

    # Chunk offset box actually used (co64 takes precedence if present).
    info["chunk_offset_box"] = ("co64" if info["has_co64"]
                                else ("stco" if info["has_stco"] else None))

    # Sample count: prefer stsz, fall back to stts.
    sc = None
    if info["stsz"] and "sample_count" in info["stsz"]:
        sc = info["stsz"]["sample_count"]
    elif info["stts"] and "total_samples" in info["stts"]:
        sc = info["stts"]["total_samples"]
    info["sample_count"] = sc

    min_cts, first_cts, n = _compute_min_cts(info["stts"], info["ctts"])
    info["min_cts"] = min_cts
    info["first_cts"] = first_cts
    info["cts_sample_count"] = n

    # Duplicate-box detection: more than one trak/av2C means our "first match"
    # lookups above are ambiguous, which an assertion may want to know.
    counts = {}
    for bb in _iter_all(boxes):
        counts[bb.type] = counts.get(bb.type, 0) + 1
    info["box_counts"] = counts
    info["multiple_traks"] = counts.get("trak", 0) > 1

    return info


def main():
    ap = argparse.ArgumentParser(
        description="Dependency-free ISOBMFF box inspector (JSON output).")
    ap.add_argument("file", help="Input MP4/ISOBMFF file")
    ap.add_argument("-o", "--output", help="Write JSON here instead of stdout")
    args = ap.parse_args()

    if not os.path.isfile(args.file):
        print("mp4_dump: no such file: %s" % args.file, file=sys.stderr)
        return 2

    try:
        info = dump_mp4(args.file)
    except Exception as exc:
        print(json.dumps({"file": args.file, "fatal": str(exc)}, indent=2))
        return 1

    text = json.dumps(info, indent=2, sort_keys=False)
    if args.output:
        with open(args.output, "w") as f:
            f.write(text + "\n")
        print("mp4_dump: wrote %s" % args.output, file=sys.stderr)
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
