"""Purpose: reproduce the whole-tile sand defect with an unchanged native response.
Invocation: python3 verify_surface_partition.py BASELINE_DECODER CANDIDATE_DECODER TILE.
Contract: invokes the actual decoder owners; parses all NXYP records to EOF. It
does not recolour, suppress a material, alter a fixture or claim Android UI proof.
Verification: baseline paints one full tile; candidate resolves the material's
submesh instead. All referenced materials must remain represented in the output.
"""
import collections
import hashlib
import struct
import subprocess
import sys
from pathlib import Path


def inspect(data):
    offset = 0

    def take(fmt):
        nonlocal offset
        values = struct.unpack_from(">" + fmt, data, offset)
        offset += struct.calcsize(">" + fmt)
        return values[0] if len(values) == 1 else values

    assert take("III") == (0x4E585950, 5, 3)
    for _ in range(3):
        shapes, vertices = take("II")
        offset += shapes * 8 + vertices * 8
    polygons = take("I")
    offset += polygons * 8
    for _ in range(take("I")):
        pairs = take("I")
        offset += pairs * 8
    meshes = take("I")
    materials = collections.Counter()
    sand_area = 0.0
    sand_triangles = 0
    total_triangles = 0
    for _ in range(meshes):
        attrs = dict(take("II") for _ in range(take("I")))
        materials[tuple(sorted(attrs.items()))] += 1
        take("Iffff")
        count = take("I")
        assert count % 6 == 0
        xy = take("f" * count) if count else ()
        total_triangles += count // 6
        for _ in range(take("I")):
            points = take("I")
            offset += points * 4
        if attrs.get(100) == 10 and attrs.get(71) == 21:
            sand_triangles += count // 6
            for i in range(0, count, 6):
                ax, ay, bx, by, cx, cy = xy[i:i + 6]
                sand_area += abs((bx - ax) * (cy - ay) - (by - ay) * (cx - ax)) / 2
    assert offset == len(data), (offset, len(data))
    return meshes, total_triangles, sand_triangles, sand_area, materials


def main():
    before_tool, after_tool, tile = sys.argv[1:]
    raw = Path(tile).read_bytes()
    assert hashlib.sha256(raw).hexdigest() == "57ea753b3f5fa07400af3d11b39dd33158581312be4b68048aad604bbc56b1ef"
    before = inspect(subprocess.check_output([before_tool, tile]))
    after = inspect(subprocess.check_output([after_tool, tile]))
    assert before[3] == 1.0, "Expected the captured whole-tile failure"
    assert 0 < after[3] < before[3], "Sand still covers the full tile or was merely removed"
    assert all(after[4][material] >= count for material, count in before[4].items()), "A material reference was discarded"
    print("PASS unchanged real tile; before meshes/triangles/sand/area", before[:4])
    print("after meshes/triangles/sand/area", after[:4])


if __name__ == "__main__":
    main()
