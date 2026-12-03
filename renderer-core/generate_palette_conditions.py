"""Generate IPC4 conditional colors/widths/road-label eligibility and sibling ILV1 base values.

Invocation: python3 generate_palette_conditions.py DECODER_DIR STYL IRS2 OUTPUT.
Contract: reuses compile_styles.py's native matching/precedence port; writes the
named output and sibling ILV1 after validating all field bounds. The decoder's props.py currently
reads the same STYL path from this box; its SHA is checked here before emission.
Verification: compare every captured feature/zoom against resolve_feature.
Purpose: retain native PID91 visibility, PID123 text visibility, PID120 rank and PID94/97/404/105 widths.
Contract: IPC3 adds a uint16 presence mask and sparse width values; older fields and inheritance stay intact.
Invocation: existing palette generation command; ILV1 is written beside OUTPUT.
Contract: native defaults are visible=true, text visibility=1, rank=0; rank is zoom invariant.
Verification: native range predicates/getLabelKnobs and source defaults; device UI unverified.
"""
import gzip
import hashlib
import math
import struct
import sys
from pathlib import Path

EXPECTED_STYL_SHA256 = "bf7ac8fa4471dd352d1aadc0fb8e71b7d9753fefe0dbe4f75005b8f51d5daa44"


def main(decoder_dir, styl_path, road_asset_path, output_path):
    styl = Path(styl_path).read_bytes()
    if hashlib.sha256(styl).hexdigest() != EXPECTED_STYL_SHA256:
        raise ValueError("Unexpected native STYL revision")
    sys.path.insert(0, decoder_dir)
    import compile_styles as compiler
    from props import S

    relevant = [(i, j) for i, style in enumerate(S)
                for j in range(len(style["conditional"]))
                if any(pid in compiler.conditional_values((i, j), z)
                       for z in range(24) for pid in (92, 93, 104, 91, 123, 120, 94, 97, 105, 404, 403))]
    identifiers = {item: index for index, item in enumerate(relevant)}
    references = []
    starts = [0]
    for style in range(len(S)):
        references.extend(identifiers[item] for item in compiler.flat_conditionals(style)
                          if item in identifiers)
        starts.append(len(references))
    if len(S) != 11572 or len(relevant) > 65535 or len(references) >= (1 << 20):
        raise ValueError("Unexpected native style counts")
    result = bytearray(b"IPC4")
    result += struct.pack("<III", len(S), len(relevant), len(references))
    result += hashlib.sha256(Path(road_asset_path).read_bytes()).digest()
    # Purpose: retain PID403 outer colors, including outer-only trails.
    # Invocation: IPC4 loader on the existing worker; absent colors stay transparent.
    # Contract: one base ARGB value per style/zoom precedes ordered conditional references.
    # Verification: complete native-style export; device pixels remain unverified.
    for i in range(len(S)):
        for z in range(24):
            result += struct.pack("<I", color(compiler.resolve(i, z).get(403)))
    result += struct.pack("<%dI" % len(starts), *starts)
    result += struct.pack("<%dH" % len(references), *references)
    for item in relevant:
        if len({compiler.conditional_values(item, z).get(120) for z in range(24)}) != 1:
            raise ValueError("Conditional road label rank must be zoom invariant")
        conditions = S[item[0]]["conditional"][item[1]]["conditions"]
        if len(conditions) > 32:
            raise ValueError("Too many condition clauses")
        result += struct.pack("<B", len(conditions))
        for key, values in conditions:
            if not (0 <= key <= 0xffffffff and len(values) <= 32
                    and all(0 <= value <= 65535 for value in values)):
                raise ValueError("Condition field out of bounds")
            result += struct.pack("<IB", key, len(values))
            result += struct.pack("<%dH" % len(values), *values)
        for z in range(24):
            row = compiler.conditional_values(item, z)
            mask = sum(bit for bit, pid in ((1, 92), (2, 93), (4, 104),
                                          (8, 91), (16, 123), (32, 120),
                                          (64, 94), (128, 97), (256, 105), (512, 404), (1024, 403)) if pid in row)

            def argb(pid):
                raw = row.get(pid)
                if raw is None:
                    return 0
                if not isinstance(raw, bytes) or len(raw) != 4:
                    raise ValueError("Invalid native color")
                return (raw[0] << 24) | (raw[3] << 16) | (raw[2] << 8) | raw[1]

            order = int.from_bytes(row[104], "little") if 104 in row else 0
            if order > 254:
                raise ValueError("Invalid native draw order")
            result += struct.pack("<HIIBBBf", mask, argb(92), argb(93), order,
                                  integer(row.get(91), 1) != 0,
                                  integer(row.get(123), 1) != 0, rank(row.get(120)))
            for pid in (94, 97, 404):
                if pid in row:
                    value = struct.unpack("<f", row[pid])[0]
                    if not math.isfinite(value):
                        raise ValueError("Invalid conditional road width")
                    result += struct.pack("<f", value)
            if 105 in row:
                result += struct.pack("<B", integer(row[105], 0) != 0)
            if 403 in row:
                result += struct.pack("<I", color(row[403]))
    if len(result) >= (2 << 20):
        raise ValueError("Conditional palette exceeds 2 MiB")
    base = bytearray(b"ILV1") + struct.pack("<I", len(S))
    base += hashlib.sha256(Path(road_asset_path).read_bytes()).digest()
    for i in range(len(S)):
        rows = [compiler.resolve(i, z) for z in range(24)]
        if len({row.get(120) for row in rows}) != 1:
            raise ValueError("Road label rank must be zoom invariant")
        visible = sum((integer(row.get(91), 1) != 0) << z for z, row in enumerate(rows))
        text = sum((integer(row.get(123), 1) != 0) << z for z, row in enumerate(rows))
        base += struct.pack("<IIf", visible, text, rank(rows[0].get(120)))
    label_path = Path(output_path).with_name("ios_label_visibility.bin")
    # Purpose: keep the complete palette below the repository generated-file limit.
    # Invocation: worker GZIPInputStream reads this exact IPC4 payload before parsing.
    # Contract: deterministic gzip metadata; decoded bytes and all style IDs are unchanged.
    # Verification: gzip roundtrip plus complete record/source comparison.
    Path(output_path).write_bytes(gzip.compress(result, mtime=0))
    label_path.write_bytes(base)
    print("ILV1", len(base), "bytes", hashlib.sha256(base).hexdigest())
    print("IPC4", len(result), "bytes", len(S), "styles", len(relevant),
          "conditionals", len(references), "references",
          hashlib.sha256(result).hexdigest())


def color(raw):
    if raw is None:
        return 0
    if not isinstance(raw, bytes) or len(raw) != 4:
        raise ValueError("Invalid native outer color")
    return (raw[0] << 24) | (raw[3] << 16) | (raw[2] << 8) | raw[1]


def integer(raw, default):
    return default if raw is None else int.from_bytes(raw, "little") if isinstance(raw, bytes) else int(raw)


def rank(raw):
    value = 0.0 if raw is None else struct.unpack("<f", raw)[0]
    if not math.isfinite(value) or value < 0 or value > 252:
        raise ValueError("Invalid native label rank")
    return value


if __name__ == "__main__":
    if len(sys.argv) != 5:
        raise SystemExit("usage: generate_palette_conditions.py DECODER_DIR STYL IRS2 OUTPUT")
    main(*sys.argv[1:])
