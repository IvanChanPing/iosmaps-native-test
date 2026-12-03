"""Purpose: real-data acceptance for the native renderer decoding foundation.
Invocation: python3 verify_native.py INSPECT_XY INSPECT_TILE TILE_DATA_DIRECTORY.
Contract: no synthetic/modified fixtures, downloads, Android compilation or writes.
Verification: exact retained XY results plus raw VMP4-to-NXYP coverage reconciliation.
"""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import zlib


def f32(value):
    return struct.unpack("f", struct.pack("f", value))[0]


def header_values(body, count):
    """Read only the source chapter's declared counts, independently of C++ output."""
    position = 0
    values = []
    for _ in range(count):
        value = 0
        for shift in range(0, 70, 7):
            assert position < len(body)
            byte = body[position]
            position += 1
            value |= (byte & 127) << shift
            if byte < 128:
                break
        else:
            raise AssertionError("Unterminated source header")
        values.append(value & 0xFFFFFFFF)
    return values


def verify(xy_tool, tile_tool, directory):
    root = Path(directory)
    decoded = root / "native-standard-z12-1205-1539-decoded"
    total = 0
    for fixture in sorted(decoded.glob("*.bin.vertices.json")):
        expected = json.loads(fixture.read_text())
        rows = subprocess.check_output(
            [xy_tool, str(decoded / expected["source"])], text=True
        ).splitlines()
        assert list(map(int, rows[0].split()[1:])) == [
            expected["shape_count"], expected["vertex_count"], expected["consumed_bytes"]
        ]
        shapes = [list(map(int, row.split()[1:])) for row in rows if row.startswith("S ")]
        assert shapes == [[s["start"], s["count"]] for s in expected["shapes"]]
        vertices = [row.split()[1:] for row in rows if row.startswith("V ")]
        assert len(vertices) == expected["vertex_count"]
        for actual, wanted in zip(vertices, expected["quantized_vertices"]):
            assert list(map(int, actual[:3])) == wanted
            for axis in range(2):
                assert f32(float(actual[axis + 3])) == f32(
                    f32(wanted[axis]) / f32(expected["coordinate_denominator"])
                )
        total += len(vertices)
    assert total == 14893
    print("XY: 14893 vertices and 963 shape ranges match retained real data")

    fixtures = {
        "native-standard-z12-1205-1539.bin": "328b68d21a34b185b88149c6f0c9286aae25fdd7fe9f0f4ff4e7cda44b5c692d",
        "native-standard-z12-1206-1539.bin": "f1775504cc69c52d3e765b71b8e32bb08ca58501c0012c3a351e76da99fddaae",
        "native-standard-z10-301-384.bin": "1131724cd58fc23b7ad0f5e267ef7bf02e78d588390b3a097daa8542627b1d97",
        "native-standard-z14-4821-6157.bin": "deb3b498b5ad23a3ca1e58dde3263c4d20a7a27130a99b4b066bca7ee33d4732",
    }
    for name, digest in fixtures.items():
        tile = (root / name).read_bytes()
        assert hashlib.sha256(tile).hexdigest() == digest
        assert tile[:4] == b"VMP4"
        chapters = []
        for index in range(struct.unpack_from("<H", tile, 6)[0]):
            tag, offset, length = struct.unpack_from("<HII", tile, 8 + index * 10)
            raw = tile[offset:offset + length]
            assert len(raw) == length
            if raw[0] == 0:
                body = raw[1:]
            else:
                assert raw[0] == 1
                stream = zlib.decompressobj()
                body = stream.decompress(raw[5:]) + stream.flush()
                assert stream.eof and not stream.unused_data
                assert len(body) == struct.unpack_from("<I", raw, 1)[0]
            chapters.append((tag, body))
        output = subprocess.check_output([tile_tool, str(root / name)])
        assert struct.unpack_from(">III", output) == (0x4E585950, 1, 3)
        position = 12
        counts = []
        for layer in range(3):
            shapes, vertices = struct.unpack_from(">II", output, position)
            position += 8
            covered = 0
            for _ in range(shapes):
                start, count = struct.unpack_from(">II", output, position)
                position += 8
                assert start == covered and count > 0
                covered += count
            assert covered == vertices
            position += vertices * 8
            assert position <= len(output)
            counts.append([shapes, vertices])
        assert position == len(output)
        expected_counts = [[0, 0]]
        for feature_tag in (31, 32):
            feature = next((body for tag, body in chapters if tag == feature_tag), None)
            if feature is None:
                expected_counts.append([0, 0])
                continue
            reference = header_values(feature, 1)[0]
            assert reference < len(chapters) and chapters[reference][0] == 20
            expected_counts.append(header_values(chapters[reference][1], 2))
        assert counts == expected_counts, (name, counts, expected_counts)
        if "1205" in name:
            assert counts == [[0, 0], [67, 841], [845, 14001]]
        print(name, "NXYP layers", counts, "bytes", len(output),
              "source SHA256", hashlib.sha256(tile).hexdigest())


if __name__ == "__main__":
    verify(*sys.argv[1:])
