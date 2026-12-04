"""Generate assets/ios_road_dashes.igz (IRD1, gzip; not ".gz": the APK packager strips that suffix): iOS dash lengths (STYL property 300) per road style and zoom.

Purpose: let the native road pass draw Apple's dashed lines (trails, borders, ferries, private paths).
Invocation: python3 generate_road_dashes.py PATTERN_EVIDENCE_JSON OUTPUT.igz
  PATTERN_EVIDENCE_JSON = verification/roads-land-slices-20261203/pattern-texture-evidence.json (Codex roa lane,
  decoded from native-default-58552.styl: each little-endian uint16 / 4).
Format (little endian): magic 'IRD1'; uint32 entry count; per entry uint16 style index (= STYL style order, the
  same index IosRoadStyles uses), uint16 0, then 24 zooms x 6 float32 lengths (on, off, on, off, on, off; 0 = unused).
  A zoom without property 300, or whose pattern has no gap, is all zero (drawn solid).
Contract: base values only (conditional property-300 overrides are not exported in the evidence); only styles with a
  real gap at some zoom are written. Units are the decoded native values; the renderer treats them as points times
  live key TESTAPP_DASH_SCALE (UNVERIFIED unit, see NativeGpuRenderer).
"""
import gzip
import json
import struct
import sys


def main(evidence_path, output_path):
    data = json.load(open(evidence_path))
    entries = []
    for style in data["styles"]:
        rows = []
        dashed = False
        for z in range(24):
            props = style["zooms"].get(str(z))
            value = props.get("300") if isinstance(props, dict) else None
            lengths = value.get("decoded_lengths") if isinstance(value, dict) else None
            row = [0.0] * 6
            if lengths and 2 <= len(lengths) <= 6 and len(lengths) % 2 == 0:
                gaps = sum(lengths[1::2])
                if lengths[0] > 0 and gaps > 0 and all(x >= 0 for x in lengths):
                    row[:len(lengths)] = [float(x) for x in lengths]
                    dashed = True
            rows.append(row)
        if dashed:
            entries.append((int(style["id"]), rows))
    entries.sort()
    out = bytearray(b"IRD1") + struct.pack("<I", len(entries))
    for style, rows in entries:
        if not 0 <= style < 65536:
            raise ValueError("style index out of range: %d" % style)
        out += struct.pack("<HH", style, 0)
        for row in rows:
            out += struct.pack("<6f", *row)
    with gzip.GzipFile(output_path, "wb", compresslevel=9, mtime=0) as f:
        f.write(bytes(out))
    print("styles=%d raw=%d" % (len(entries), len(out)))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: generate_road_dashes.py PATTERN_EVIDENCE_JSON OUTPUT.igz")
    main(sys.argv[1], sys.argv[2])
