"""Purpose: preserve real retained XY chapter shape ranges for TilePath host exports.
Invocation: export_vulkan_flat_inputs.py POLYGON_POOL_JSON LINE_POOL_JSON OUTPUT_DIR.
Contract: reads supplied captures unchanged; uses the existing decoder verifier's float
rounding. Never treats a flat point pool as an invented contour. Output is a test-only
big-endian shape count, then each original count and XY float pairs, plus source hashes.
Verification: Java exporter consumes every declared shape/vertex and reports its selection.
"""
import hashlib
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from verify_native import f32


def export(source, output):
    raw = source.read_bytes()
    data = json.loads(raw)
    assert len(data["shapes"]) == data["shape_count"]
    assert len(data["quantized_vertices"]) == data["vertex_count"]
    denominator = f32(data["coordinate_denominator"])
    consumed = 0
    with output.open("wb") as stream:
        stream.write(struct.pack(">I", data["shape_count"]))
        for shape in data["shapes"]:
            assert shape["start"] == consumed and shape["count"] > 0
            stream.write(struct.pack(">I", shape["count"]))
            for point in data["quantized_vertices"][consumed:consumed + shape["count"]]:
                stream.write(struct.pack(">ff", f32(f32(point[0]) / denominator),
                                         f32(f32(point[1]) / denominator)))
            consumed += shape["count"]
    assert consumed == data["vertex_count"]
    assert hashlib.sha256(source.read_bytes()).digest() == hashlib.sha256(raw).digest()
    return {"source": str(source), "sha256": hashlib.sha256(raw).hexdigest(),
            "shapes": data["shape_count"], "vertices": consumed}


if __name__ == "__main__":
    directory = Path(sys.argv[3])
    directory.mkdir(parents=True, exist_ok=True)
    records = {name: export(Path(source), directory / (name + ".contours"))
               for name, source in zip(("fill", "stroke"), sys.argv[1:3])}
    (directory / "sources.json").write_text(json.dumps(records, indent=2) + "\n")
    print("REAL_CONTOUR_EXPORT_PASS", json.dumps(records, sort_keys=True))
