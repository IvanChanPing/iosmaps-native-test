#!/usr/bin/env python3
"""Purpose: reject incomplete or contradictory slice-2 style evidence, independently for EVERY built tile (slice 3a).
Invocation: core-app.yml passes its PID-scoped core-lines.txt. Contract: since slice 3a several workers build tiles at the
same time, so every style line carries its tile name "[z/x/y base|roads]"; evidence is grouped by that name, and each
build of a tile (from its "style [name] zoom=" line to its "tile scene [name]" line) must be complete on its own.
Checks representative z16 colours on the fixed start tile's roads, not every feature's look or GPU pixels.
Verification: test_core_style_check.py.
"""
import re
import sys
from pathlib import Path

WANT = {9: ("b3b5ba", "909194"), 7: ("d5d7d7", "969c9c"), 5: ("ffffff", "dadbdc"),
        4: ("ffffff", "dadcdc"), 1: ("e5e5e1", "c1c1b8")}
START = "14/4823/6158"
NAME = r"\[(\d+/\d+/\d+) (base|roads)\]"
BASE = re.compile(r"style " + NAME + r" zoom=(\d+) polygons features=(\d+) unmatched=(\d+) invisible=(\d+)")
ROADS = re.compile(r"style " + NAME + r" zoom=(\d+) roads features=(\d+) unmatched=(\d+) invisible=(\d+)")
UNMATCHED = re.compile(r"style " + NAME + r" unmatched polygon attrs=(\S*) count=(\d+)$")
ROAD = re.compile(r"style " + NAME + r" road class=(\d+) features=(\d+) fill=#[0-9a-f]{6} casing=#[0-9a-f]{6} "
                  r"z16 fill=#([0-9a-f]{6}) casing=#([0-9a-f]{6})")
SCENE = re.compile(r"tile scene " + NAME + r" ms=[0-9.]+ vertices=(\d+) batches=(\d+) rings=(\d+) segments=(\d+)")


def check(text):
    open_builds = {}
    done = {"base": 0, "roads": 0}
    start_roads = 0
    sheets = 0
    for line in text.splitlines():
        if "stylesheet default-" in line and "sha1=ok" in line:
            chapters = re.findall(r"ch(1|20|21|30) (\d+)/(\d+)", line)
            assert {c for c, _, _ in chapters} == {"1", "20", "21", "30"}, "missing chapter receipts"
            assert all(0 <= int(total) - int(used) < 8 and int(used) > 0 for _, used, total in chapters), "chapter consumption"
            nodes = re.search(r"nodes (\d+)/(\d+)", line)
            assert nodes and int(nodes[1]) > 0 and nodes[1] == nodes[2], "node count mismatch"
            sheets += 1
        m = BASE.search(line) or ROADS.search(line)
        if m:
            key = (m[1], m[2])
            assert key not in open_builds, f"{key}: unfinished build before the next one"
            open_builds[key] = {"features": int(m[4]), "missing": int(m[5]), "invisible": int(m[6]),
                                "unmatched": [], "classes": {}}
            continue
        m = UNMATCHED.search(line)
        if m:
            key = (m[1], m[2])
            assert key in open_builds and m[2] == "base", f"{key}: orphan unmatched detail"
            assert re.fullmatch(r"\d+:\d+(,\d+:\d+)*", m[3]), "invalid unmatched attributes"
            assert int(m[4]) > 0, f"{key}: unmatched count must be positive"
            assert m[3] not in dict(open_builds[key]["unmatched"]), f"{key}: unmatched attributes repeated"
            open_builds[key]["unmatched"].append((m[3], int(m[4])))
            continue
        m = ROAD.search(line)
        if m:
            key = (m[1], m[2])
            assert key in open_builds and m[2] == "roads", f"{key}: orphan road sample"
            cls, count, fill, casing = int(m[3]), int(m[4]), m[5], m[6]
            classes = open_builds[key]["classes"]
            assert cls not in classes and count > 0, f"{key}: duplicate or empty road class"
            if m[1] == START and cls in WANT:
                assert (fill, casing) == WANT[cls], f"class {cls}: {(fill, casing)} != {WANT[cls]}"
            classes[cls] = count
            continue
        m = SCENE.search(line)
        if m:
            key = (m[1], m[2])
            assert key in open_builds, f"{key}: scene without style evidence"
            b = open_builds.pop(key)
            vertices, batches, rings, segments = map(int, m.group(3, 4, 5, 6))
            assert sum(c for _, c in b["unmatched"]) == b["missing"], f"{key}: unmatched detail count differs"
            if m[2] == "base":
                if b["features"] > b["missing"] + b["invisible"]:
                    assert rings > 0 and batches > 0 and vertices > 6, f"{key}: visible areas but empty geometry"
            else:
                assert b["missing"] == 0, f"{key}: unmatched roads"
                assert sum(b["classes"].values()) <= b["features"] - b["invisible"], f"{key}: class counts exceed visible"
                if b["features"] > b["invisible"]:
                    assert segments > 0 and batches > 0, f"{key}: visible roads but empty geometry"
                if m[1] == START:
                    assert {1, 4, 5} <= b["classes"].keys(), "start tile: missing pedestrian/local class samples"
                    start_roads += 1
            done[m[2]] += 1
    assert sheets > 0, "no stylesheet evidence"
    assert done["base"] > 0 and done["roads"] > 0, f"no complete tile builds {done}"
    assert start_roads > 0, "the start tile's roads were never built"
    return done["base"] + done["roads"]


if __name__ == "__main__":
    print(f"style evidence: {check(Path(sys.argv[1]).read_text())} complete tile builds passed")
