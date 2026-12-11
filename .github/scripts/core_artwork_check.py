#!/usr/bin/env python3
"""Purpose: verify bundled Apple artwork, source mappings and fonts before the Android build.
Invocation: core-app.yml; Contract: read-only actual PNG/JSON/font bytes, no generated or substitute art.
Verification: exact manifest hashes, crop bounds, 890 available IDs / 761 unique shield backgrounds;
unavailable native variants remain explicit, never counted as recovered artwork.
"""
import hashlib
import json
from pathlib import Path
from PIL import Image

root = Path("core-app/app/src/main/assets")
index_bytes = (root / "shield-index.json").read_bytes()
assert hashlib.sha256(index_bytes).hexdigest() == "7aa5cea5d50a8bd6c3a0e5f0ff6b91c2921d6ce0913c23bbd21548362a0162f1"
index = json.loads(index_bytes)
assert index["version"] == 1 and index["raster_scale"] == 2
assert len(index["kinds"]) == 2673 and len(index["overrides"]) == 18

def checked(name, digest):
    data = (root / name).read_bytes()
    assert len(data) <= 1 << 20 and hashlib.sha256(data).hexdigest() == digest, name
    return data

pages = []
for row in index["backgrounds"]:
    checked(row["file"], row["sha256"])
    image = Image.open(root / row["file"]).convert("RGBA")
    assert image.size == (row["width"], row["height"])
    pages.append(image)
styles = {}
crops = set()
for part in index["styles"]:
    records = json.loads(checked(part["file"], part["sha256"]))
    assert len(records) == part["count"]
    for row in records:
        assert row["id"] not in styles
        styles[row["id"]] = row
        page, x, y, width, height = row["background"]
        assert 0 <= page < len(pages) and min(x, y) >= 0 and min(width, height) > 0
        assert x + width <= pages[page].width and y + height <= pages[page].height
        crops.add((width, height, hashlib.sha256(pages[page].crop((x, y, x + width, y + height)).tobytes()).hexdigest()))
        assert sum(layer[0] == 3 for layer in row["layers"]) <= 1
assert len(styles) == index["selected_count"] == 890 and len(crops) == 761
for name, path in index["fonts"].items():
    checked(path, index["font_hashes"][path.rsplit("/", 1)[-1]])
checked("poi-icons-ios-light.png", "6c63457746b277f6a4e65429b64983f27d89856e92b177d753197fabf7479356")
checked("poi-icons-ios-light.bin", "930184179f55089d73835e31bdde3febfdb478a6b10456bf5f21d43ffed63bbb")
checked("poi-ios-light-style.json", "654367440d6ed9713ae9497761192cd75db7862e59d35c524af70024de665790")
print("Apple artwork: 2673 kinds, 18 overrides, 890 selected IDs, 761 original backgrounds; hashes/crops/fonts passed")
