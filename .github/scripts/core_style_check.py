#!/usr/bin/env python3
"""Purpose: reject incomplete or contradictory slice-2 evidence, independently for EVERY built scene.
Invocation: core-app.yml passes its PID-scoped core-lines.txt. Contract: decoded features, unmatched detail, class samples
and nonempty geometry must belong to the same summary/scene block; evidence from a rebuild cannot repair an earlier one.
Checks representative z16 colours, not every feature's appearance or GPU pixels. Verification: Python regression tests.
"""
import re
import sys
from pathlib import Path

WANT = {9: ("b3b5ba", "909194"), 7: ("d5d7d7", "969c9c"), 5: ("ffffff", "dadbdc"),
        4: ("ffffff", "dadcdc"), 1: ("e5e5e1", "c1c1b8")}
SUMMARY = re.compile(r"style zoom=14 polygons features=(\d+) unmatched=(\d+) invisible=(\d+) "
                     r"roads features=(\d+) unmatched=(\d+) invisible=(\d+) base lines replaced=(\d+)")
ROAD = re.compile(r"style road class=(\d+) features=(\d+) fill=#[0-9a-f]{6} casing=#[0-9a-f]{6} "
                  r"z16 fill=#([0-9a-f]{6}) casing=#([0-9a-f]{6})")


def check(text):
    pending = None
    classes = {}
    unmatched = []
    scenes = sheets = 0
    for line in text.splitlines():
        if "stylesheet default-" in line and "sha1=ok" in line:
            chapters = re.findall(r"ch(1|20|21|30) (\d+)/(\d+)", line)
            assert {c for c, _, _ in chapters} == {"1", "20", "21", "30"}, "missing chapter receipts"
            assert all(0 <= int(total) - int(used) < 8 and int(used) > 0 for _, used, total in chapters), "chapter consumption"
            nodes = re.search(r"nodes (\d+)/(\d+)", line)
            assert nodes and int(nodes[1]) > 0 and nodes[1] == nodes[2], "node count mismatch"
            sheets += 1
        summary = SUMMARY.search(line)
        if summary:
            assert pending is None, "unfinished scene evidence before next summary"
            pending = tuple(map(int, summary.groups()))
            classes, unmatched = {}, []
        if "style unmatched polygon attrs=" in line:
            assert pending is not None, "orphan unmatched detail"
            attrs = line.split("style unmatched polygon attrs=", 1)[1].strip()
            assert re.fullmatch(r"\d+:\d+(,\d+:\d+)*", attrs), "invalid unmatched attributes"
            unmatched.append(attrs)
        if "style road class=" in line:
            road = ROAD.search(line)
            assert pending is not None and road, "orphan or malformed road sample"
            cls, count, fill, casing = road.groups()
            cls, count = int(cls), int(count)
            assert cls not in classes and count > 0, "duplicate or empty road class"
            if cls in WANT:
                assert (fill, casing) == WANT[cls], f"class {cls}: {(fill, casing)} != {WANT[cls]}"
            classes[cls] = count
        if "scene ms=" in line:
            assert pending is not None, "scene without style evidence"
            polygons, missing, invisible, roads, road_missing, road_invisible, _ = pending
            assert polygons > missing + invisible and roads > road_missing + road_invisible, "no visible features"
            assert road_missing == 0, "unmatched roads"
            assert len(unmatched) == missing, "unmatched detail count differs within scene"
            assert {1, 4, 5} <= classes.keys(), "missing fixed-tile pedestrian/local class samples"
            # Lines without attr 1 (e.g. administrative borders) are intentionally absent from the class sample table.
            assert 0 < sum(classes.values()) <= roads - road_invisible, "road class counts exceed visible features"
            geometry = re.search(r"vertices=(\d+) batches=(\d+) rings=(\d+) segments=(\d+)", line)
            assert geometry and all(int(n) > 0 for n in geometry.groups()) and int(geometry[1]) > 6, "empty scene geometry"
            pending = None
            scenes += 1
    assert sheets > 0 and scenes > 0 and pending is None, "missing sheet/complete scene evidence"
    return scenes


if __name__ == "__main__":
    print(f"style evidence: {check(Path(sys.argv[1]).read_text())} complete scenes passed")
