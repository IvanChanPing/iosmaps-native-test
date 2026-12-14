#!/usr/bin/env python3
"""core_host_check.py <outdir> [--fetch-only] [--new BIN --old BIN] — CI host check for iOS Maps Core (core-app/).

Checks the app's fresh Apple tile code (apple_tiles.cpp, vertex_pool.cpp) without trusting it, using only the facts in
projects/iosmaps-core/JOURNAL.md "FACTS SPEC":
  1. fetches Apple's geod manifest and works out the style-1 base tileset, its auth and the tile request in Python;
  2. requires the app's C++ (BIN request ...) to print exactly the same request;
  3. fetches the check tiles with the Python-built request (HTTP 200 required) and counts the vertex chapters the
     decoder reads that use curves (so the report says whether the curve-flattening path was exercised);
  4. requires the fresh decoder (--new) and slice 1's earlier copy (--old, built by the workflow from commit ceeb5a3)
     to print byte-identical decoded tiles;
  5. does the same for a synthetic tile built here from the format spec, because no real tile carries curve pools
     (checked 2026-12-10: styles 1/20/58/73/66 around NYC, z12-z17): plain run, corner arc, spline, trailing control
     point, a curve sharp enough to force splitting, zero-length tangent, near-duplicate points, negative coordinate;
     read at z14 (coarse tolerance) and z15 (fine), and the flattening must have added points.
--fetch-only does 1 and 3 only (no binaries). Saves manifest.pb, tile files and a report.txt in <outdir>.
Exit 1 on any mismatch or fetch failure.
"""
import base64
import gzip
import hashlib
import hmac
import math
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request
import zlib

MANIFEST_URL = ("https://gspe35-ssl.ls.apple.com/geo_manifest/dynamic/config?application=geod&application_version=1"
                "&country_code=US&hardware=iPhone17,1&os=ios&os_build=24B156&os_version=27.2.1")
# (style, zoom, x, y, place) or (style, zoom, longitude, latitude, place) with float coordinates.
# Style 1 = the base tiles the app reads today (live 2026-12-10: no curve pools, max zoom 14). Style 20 (roads) tiles go
# through the same decoder (z15 = the fine-tolerance branch). No real tile carries curve pools today (checked 2026-12-10),
# so the curve path is proven by the synthetic tile below. Every listed tile must be compared and decode to something.
TILES = [
    (1, 14, 4823, 6158, "slice-1 tile (Hudson, west Manhattan)"),
    (1, 14, -73.9654, 40.7829, "Central Park"),
    (1, 14, -74.0700, 40.7900, "Secaucus interchange"),
    (1, 12, -73.9800, 40.7500, "Manhattan z12"),
    (20, 14, 4823, 6158, "roads, slice-1 area"),
    (20, 14, -74.0700, 40.7900, "roads, Secaucus interchange"),
    (20, 15, -74.0700, 40.7900, "roads z15, Secaucus interchange (fine)"),
    (20, 15, -73.9654, 40.7829, "roads z15, Central Park (fine)"),
    (20, 12, -73.9800, 40.7500, "roads z12, Manhattan"),
]

# Existing dv3d reference captures: a broad initial tile and a close street tile with mapped crosswalks.
# Purpose: exercise the app's reused surface decoder through detail_check, separately from slice-1 vector comparisons.
# Contract: same manifest/auth owner; raw source files retained in capture, never fabricated detail data.
DETAIL_TILES = [(14, 4823, 6158), (17, 38592, 49264)]


ENCODED = []   # URLs whose response came Content-Encoding: gzip (Apple's edge can do this unasked, run 48589646118)


def get(url, headers, tries=4):
    """GET asking for gzip like the app and iOS do; the body is decoded according to Content-Encoding."""
    last = None
    for attempt in range(tries):
        try:
            req = urllib.request.Request(url, headers=dict(headers, **{"Accept-Encoding": "gzip"}))
            with urllib.request.urlopen(req, timeout=30) as r:
                body = r.read()
                encoding = (r.headers.get("Content-Encoding") or "identity").strip().lower()
                if encoding == "gzip":
                    ENCODED.append(url)
                    body = gzip.decompress(body)
                elif encoding != "identity":
                    raise SystemExit("unexpected Content-Encoding %r from %s" % (encoding, url))
                return r.status, body
        except urllib.error.HTTPError as e:
            last = "HTTP %d" % e.code
            if e.code not in (403, 429) and e.code < 500:
                return e.code, b""
        except Exception as e:  # network
            last = repr(e)
        time.sleep(2 * (attempt + 1))
    raise SystemExit("fetch failed after %d tries: %s (%s)" % (tries, url, last))


def varint(b, p):
    v = s = 0
    while True:
        c = b[p]
        p += 1
        v |= (c & 0x7F) << s
        s += 7
        if c < 0x80:
            return v, p


def fields(b):
    p = 0
    while p < len(b):
        key, p = varint(b, p)
        f, w = key >> 3, key & 7
        if w == 0:
            v, p = varint(b, p)
            yield f, w, v
        elif w == 2:
            n, p = varint(b, p)
            yield f, w, b[p:p + n]
            p += n
        elif w == 1:
            p += 8
        elif w == 5:
            p += 4
        else:
            raise SystemExit("manifest: wire type %d not expected" % w)


def tileset(manifest, style):
    """First record of `style` with scale 0 and size 2 (style 1 also needs request style 1)."""
    token = None
    records = []
    for f, w, v in fields(manifest):
        if f == 30 and w == 2:
            token = v
        elif f == 2 and w == 2:
            records.append(v)
    for rec in records:
        r = {}
        for f, w, v in fields(rec):
            r.setdefault((f, w), []).append(v)
        if r.get((3, 0)) == [style] and (style != 1 or r.get((16, 0)) == [1]) and r.get((6, 0)) == [0] \
                and r.get((7, 0)) == [2] \
                and (1, 2) in r and (5, 2) in r:
            url = r[(1, 2)][-1].decode()
            version_id, zooms = None, set()
            for f, w, v in fields(r[(5, 2)][0]):
                if f == 1 and w == 0:
                    version_id = v
                if f == 2 and w == 2:
                    reg = dict(((ff, ww), vv) for ff, ww, vv in fields(v))
                    lo, hi = reg.get((5, 0)), reg.get((6, 0))
                    if lo is not None and hi is not None and lo <= hi <= 30:
                        zooms.update(range(lo, hi + 1))
            return token, url, str(version_id), sorted(zooms)
    raise SystemExit("manifest: no style-%d tileset" % style)


def expected_request(token, url, version, z, x, y, style=1):
    key = hashlib.sha512(b"4cjLaD4jGRwlQ9U" + token).digest()
    auth = base64.b64encode(hmac.new(key, version.encode(), hashlib.sha256).digest()).decode()
    url = url.split("#", 1)[0]
    endpoint, _, query = url.partition("?")
    tile_style = (query + "&" if query else "") + "style=%d&size=2&scale=0&v=" % style + version
    headers = [("Maps-Tile-X", str(x)), ("Maps-Tile-Y", str(y)), ("Maps-Tile-Z", str(z)),
               ("Maps-Tile-Style", tile_style), ("Maps-Auth-Token", auth)]
    return endpoint, headers


def tile_xy(z, lon, lat):
    n = 2 ** z
    x = int((lon + 180.0) / 360.0 * n)
    y = int((1.0 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2.0 * n)
    return x, y


def chapter(tile, entries, i):
    tag, off, length = entries[i]
    body = tile[off:off + length]
    if body[0] == 0:
        return body[1:]
    return zlib.decompress(body[5:])


def curve_pools(tile):
    """(tag, referenced vertex chapter ordinal, curves flag) for the first tag-31 and tag-32 chapters (what the app reads)."""
    assert tile[:4] == b"VMP4", "not VMP4"
    count = int.from_bytes(tile[6:8], "little")
    entries = []
    for i in range(count):
        e = tile[8 + 10 * i: 18 + 10 * i]
        entries.append((int.from_bytes(e[0:2], "little"), int.from_bytes(e[2:6], "little"), int.from_bytes(e[6:10], "little")))
    out = []
    for want in (31, 32):
        for i, (tag, _, _) in enumerate(entries):
            if tag != want:
                continue
            ordinal, _ = varint(chapter(tile, entries, i), 0)
            pool = chapter(tile, entries, ordinal)
            _, p = varint(pool, 0)
            _, p = varint(pool, p)
            flag = (pool[p + 2] >> 7) & 1 if p + 2 < len(pool) else 0   # bits 6+6+4 then the curves bit
            out.append((want, ordinal, flag))
            break
    return out


class BitWriter:
    """MSB-first bit writer (the VMP4 chapter bit order); varuints only at byte boundaries."""
    def __init__(self):
        self.bits = []

    def put(self, value, width):
        for i in range(width - 1, -1, -1):
            self.bits.append((value >> i) & 1)

    def signed(self, value, width):
        self.put(value & ((1 << width) - 1), width)

    def varuint(self, value):
        assert len(self.bits) % 8 == 0
        while True:
            byte = value & 0x7F
            value >>= 7
            self.put(byte | (0x80 if value else 0), 8)
            if not value:
                return

    def bytes(self):
        bits = self.bits + [0] * (-len(self.bits) % 8)
        return bytes(int("".join(map(str, bits[i:i + 8])), 2) for i in range(0, len(bits), 8))


def synthetic_curve_tile():
    """VMP4 tile: chapter 0 = tag-20 vertex chapter with curves, 1 = tag-31 lines, 2 = tag-32 polygons, both using chapter 0
    for all shapes. Returns (tile bytes, raw point count)."""
    # Each shape: start (x, y) in 13-bit units, then (dx, dy, control) steps; 15-bit deltas.
    shapes = [
        ((100, 100), [(500, 0, 0), (0, 500, 0), (-900, -700, 0)]),                 # plain, ends at a negative coordinate
        ((1000, 1000), [(2000, 0, 1), (0, 2000, 0)]),                               # corner arc
        ((2000, 500), [(1500, 3000, 1), (1500, -3000, 1), (1500, 3000, 1), (1000, 0, 0)]),   # spline
        ((500, 500), [(100, 100, 0), (200, 0, 1)]),                                 # trailing control point
        ((4000, 4000), [(16000, 16000, 1), (16000, -16000, 0), (-16000, 9000, 1), (-9000, -16000, 1), (100, 100, 0)]),  # sharp
        ((3000, 3000), [(0, 0, 1), (500, 500, 0)]),                                 # zero-length incoming tangent
        ((10, 10), [(0, 0, 0), (1, 0, 0), (300, 0, 0)]),                            # near-duplicate points
        ((7000, 7000), []),                                                          # single point
    ]
    raw_points = sum(1 + len(steps) for _, steps in shapes)
    v = BitWriter()
    v.varuint(len(shapes))
    v.varuint(raw_points)
    v.put(13, 6)       # coordinate bits
    v.put(8, 6)        # run-length bits
    v.put(4, 4)        # delta-width bits
    v.put(1, 1)        # curves
    for (x, y), steps in shapes:
        v.put(x, 13)
        v.put(y, 13)
        v.put(len(steps), 8)
        v.put(15 if steps else 0, 4)
        for dx, dy, control in steps:
            v.signed(dx, 15)
            v.signed(dy, 15)
            v.put(control, 1)
    lines = BitWriter()
    for value in (0, 0, 0, 0, 0, 1):      # vertex chapter, first shape, label/shield/lane capacities, feature count
        lines.varuint(value)
    lines.put(0, 8)                       # no labels, no shields
    lines.put(0x82, 8)                    # shape count + attribute changes
    for value in (len(shapes), 1, 3, 7, 0):
        lines.varuint(value)
    polygons = BitWriter()
    for value in (0, 0, 0, 1):            # vertex chapter, first shape, label capacity, feature count
        polygons.varuint(value)
    polygons.varuint(0)                   # labels
    polygons.put(0x88, 8)                 # shape count + attribute changes
    for value in (len(shapes), 1, 3, 18, 0):
        polygons.varuint(value)
    chapters = [(20, b"\x00" + v.bytes()), (31, b"\x00" + lines.bytes()), (32, b"\x00" + polygons.bytes())]
    header = b"VMP4" + b"\x00\x00" + len(chapters).to_bytes(2, "little")
    offset = len(header) + 10 * len(chapters)
    table, body = b"", b""
    for tag, payload in chapters:
        table += tag.to_bytes(2, "little") + (offset + len(body)).to_bytes(4, "little") + len(payload).to_bytes(4, "little")
        body += payload
    return header + table + body, raw_points


def label_fixture(missing_strings=False, bad_offset=False):
    """Purpose: exercise production tag10/31/30 parsing with explicit source strings and inherited attrs.
    Invocation: Actions host step only. Contract: reuses BitWriter and the existing curve pool fixture;
    offset zero, multilingual names, one-point anchors and absent/bad tables have distinct assertions.
    Verification: new_dump labels output must match every source reference below; geometry A/B stays unchanged.
    """
    tile, _ = synthetic_curve_tile()
    n = int.from_bytes(tile[6:8], "little")
    chapters = []
    for i in range(n):
        entry = tile[8 + 10 * i:18 + 10 * i]
        tag, offset, length = (int.from_bytes(entry[a:b], "little") for a, b in ((0, 2), (2, 6), (6, 10)))
        if tag != 31:
            chapters.append((tag, tile[offset:offset + length]))
    names = ["Canal Street", "Rue du Canal", "Montréal"]
    strings = b"".join(text.encode("utf-8") + b"\0" for text in names)
    offsets = [0, len(names[0].encode()) + 1, len(names[0].encode()) + len(names[1].encode()) + 2]
    lines = BitWriter()
    for value in (0, 0, 3, 0, 0, 2):
        lines.varuint(value)
    lines.put(0x20, 8)
    for value in (len(strings) if bad_offset else 0, 0, offsets[1], 7):
        lines.varuint(value)
    lines.put(0x02, 8)
    for value in (1, 1, 2, 0):  # one attr addition and no removal
        lines.varuint(value)
    lines.put(0x10, 8)
    for value in (0, 0):
        lines.varuint(value)
    lines.put(0, 8)  # second feature inherits attrs and advances to shape 1
    points = BitWriter()
    for value in (0, 7, 1, 1, 1, offsets[2], 7):
        points.varuint(value)
    points.put(0x04, 8)
    for value in (3, 6, 3, 10, 4, 85, 8, 0):
        points.varuint(value)
    chapters.extend([(31, b"\0" + lines.bytes()), (30, b"\0" + points.bytes())])
    if not missing_strings:
        chapters.append((10, b"\0" + strings))
    offset = 8 + 10 * len(chapters)
    table, body = b"", b""
    for tag, payload in chapters:
        table += tag.to_bytes(2, "little") + (offset + len(body)).to_bytes(4, "little") + len(payload).to_bytes(4, "little")
        body += payload
    expected = [f"road 0 1 0 {names[0].encode().hex()}", f"road 0 1 7 {names[1].encode().hex()}",
                f"road 1 1 0 {names[0].encode().hex()}", f"place 7 1 7 {names[2].encode().hex()}"]
    return b"VMP4\0\0" + len(chapters).to_bytes(2, "little") + table + body, expected


def main():
    args = sys.argv[1:]
    if not args:
        raise SystemExit(__doc__)
    outdir = args[0]
    fetch_only = "--fetch-only" in args
    new_bin = args[args.index("--new") + 1] if "--new" in args else None
    old_bin = args[args.index("--old") + 1] if "--old" in args else None
    if not fetch_only and not (new_bin and old_bin):
        raise SystemExit("need --new and --old (or --fetch-only)")
    os.makedirs(outdir, exist_ok=True)
    report = []

    def say(line):
        print(line)
        report.append(line)

    status, manifest = get(MANIFEST_URL, {})
    if status != 200:
        raise SystemExit("manifest HTTP %d" % status)
    open(os.path.join(outdir, "manifest.pb"), "wb").write(manifest)
    sets = {s: tileset(manifest, s) for s in (1, 20, 58, 68, 73)}
    token, url, version, zooms = sets[1]
    for s, (_, u, v, zs) in sorted(sets.items()):
        say("manifest %d B; style %d %s version %s zooms %s" % (len(manifest), s, u, v, " ".join(map(str, zs))))
    failures = []

    if not fetch_only:
        endpoint, headers = expected_request(token, url, version, 14, 4823, 6158)
        want = ["version " + version, "zooms " + " ".join(map(str, zooms)), "url " + endpoint] + \
               ["header %s: %s" % h for h in headers]
        got = subprocess.run([new_bin, "request", os.path.join(outdir, "manifest.pb"), "14", "4823", "6158"],
                             capture_output=True, text=True)
        if got.returncode != 0 or got.stdout.splitlines() != want:
            failures.append("request mismatch")
            say("REQUEST MISMATCH rc=%d\n want: %s\n got:  %s\n stderr: %s" % (got.returncode, want, got.stdout.splitlines(), got.stderr))
        else:
            say("request: app C++ == Python from facts (url, 5 headers, version, zooms)")

    # Purpose: validate the new detail request and preserve actual style-58 input for the compact-mesh checks.
    # Invocation: same Actions host step. Contract: every declared fixture must be covered and fetched; failure is fatal.
    # Verification: request equality plus detail_check's decoded content, quantization and disk round-trip assertions.
    detail_token, detail_url, detail_version, detail_zooms = sets[58]
    for z, x, y in DETAIL_TILES:
        if z not in detail_zooms:
            raise SystemExit(f"detail fixture z{z} is outside advertised coverage")
        endpoint, headers = expected_request(detail_token, detail_url, detail_version, z, x, y, 58)
        if not fetch_only:
            want = ["version " + detail_version, "zooms " + " ".join(map(str, detail_zooms)), "url " + endpoint] + \
                   ["header %s: %s" % h for h in headers]
            got = subprocess.run([new_bin, "request", os.path.join(outdir, "manifest.pb"), str(z), str(x), str(y), "58"],
                                 capture_output=True, text=True)
            if got.returncode != 0 or got.stdout.splitlines() != want:
                raise SystemExit(f"detail request mismatch: {got.stderr}")
        status, body = get(endpoint, dict(headers))
        if status != 200:
            raise SystemExit(f"detail tile {z}/{x}/{y}: HTTP {status}")
        path = os.path.join(outdir, f"tile-s58-{z}-{x}-{y}.vmp4")
        with open(path, "wb") as out:
            out.write(body)
        say(f"detail tile {z}/{x}/{y}: {len(body)} B sha256={hashlib.sha256(body).hexdigest()}")

    # Purpose: retain a real building source for the production compact footprint decoder on this same runner.
    # Invocation: existing host fixture collection. Contract: same manifest/auth, advertised zoom and actual HTTP200.
    building_token, building_url, building_version, building_zooms = sets[73]
    z, x, y = 15, 9651, 12312
    if z not in building_zooms:
        raise SystemExit("building fixture outside advertised coverage")
    endpoint, headers = expected_request(building_token, building_url, building_version, z, x, y, 73)
    status, body = get(endpoint, dict(headers))
    if status != 200:
        raise SystemExit(f"building fixture HTTP{status}")
    path = os.path.join(outdir, "tile-s73-15-9651-12312.vmp4")
    with open(path, "wb") as target:
        target.write(body)
    say(f"building tile15/9651/12312: {len(body)} B sha256={hashlib.sha256(body).hexdigest()}")
    # Purpose: sea-level building source whose ring heights are all 0 (Tidewater VA, owner report 2026-12-14): content_check
    # requires its buildings to survive the zero-height sliver filter. Contract: same manifest/auth, HTTP200.
    endpoint, headers = expected_request(building_token, building_url, building_version, 15, 9451, 12770, 73)
    status, body = get(endpoint, dict(headers))
    if status != 200:
        raise SystemExit(f"sea-level building fixture HTTP{status}")
    with open(os.path.join(outdir, "tile-s73-15-9451-12770.vmp4"), "wb") as target:
        target.write(body)
    say(f"sea-level building tile15/9451/12770: {len(body)} B sha256={hashlib.sha256(body).hexdigest()}")
    # Purpose: retain the real point source used by the app's artwork pipeline, with the same signed request owner.
    # Invocation: Actions host step. Contract: source68 (VECTOR_POI_V2) advertised z15, exact request equality and HTTP200 required.
    # Verification: content_check preserves every actual named/unnamed point and its cache identity.
    poi_token, poi_url, poi_version, poi_zooms = sets[68]
    z, x, y = 15, 9649, 12314
    if z not in poi_zooms:
        raise SystemExit("POI fixture outside advertised coverage")
    endpoint, headers = expected_request(poi_token, poi_url, poi_version, z, x, y, 68)
    if not fetch_only:
        want = ["version " + poi_version, "zooms " + " ".join(map(str, poi_zooms)), "url " + endpoint] + ["header %s: %s" % h for h in headers]
        got = subprocess.run([new_bin, "request", os.path.join(outdir, "manifest.pb"), str(z), str(x), str(y), "68"], capture_output=True, text=True)
        if got.returncode != 0 or got.stdout.splitlines() != want:
            raise SystemExit(f"POI request mismatch: {got.stderr}")
    status, body = get(endpoint, dict(headers))
    if status != 200:
        raise SystemExit(f"POI fixture HTTP{status}")
    with open(os.path.join(outdir, "tile-s68-15-9649-12314.vmp4"), "wb") as target:
        target.write(body)
    say(f"POI tile15/9649/12314: {len(body)} B sha256={hashlib.sha256(body).hexdigest()}")

    curved = fine_curved = compared = 0
    real_roads = real_places = 0
    for style, z, a, b, place in TILES:
        _, s_url, s_version, s_zooms = sets[style]
        if z not in s_zooms:
            failures.append("tile list out of date: style %d does not cover z%d" % (style, z))
            say("style %d z%d %s: NOT COMPARED, tileset does not cover z%d (update TILES)" % (style, z, place, z))
            continue
        x, y = (a, b) if isinstance(a, int) else tile_xy(z, a, b)
        place = "style %d %s" % (style, place)
        endpoint, headers = expected_request(token, s_url, s_version, z, x, y, style)
        status, body = get(endpoint, dict(headers))
        if status != 200:
            failures.append("tile %d/%d/%d HTTP %d" % (z, x, y, status))
            say("tile %d/%d/%d %s: HTTP %d" % (z, x, y, place, status))
            continue
        path = os.path.join(outdir, "tile-s%d-%d-%d-%d.vmp4" % (style, z, x, y))
        open(path, "wb").write(body)
        pools = curve_pools(body)
        n_curved = sum(flag for _, _, flag in pools)
        curved += n_curved
        if z > 14:
            fine_curved += n_curved
        line = "tile %d/%d/%d %s: %d B, read pools %s" % (z, x, y, place, len(body),
                                                         ", ".join("tag%d->ch%d curves=%d" % p for p in pools))
        if not fetch_only:
            # Purpose: require labels to survive the same real decoder invocation as geometry, across the real fixture set.
            # Contract: a source tile may legitimately have no names; the complete geographic set must contain both kinds.
            # The exact synthetic reference assertions below guard framing/text/locale, rather than accepting counts alone.
            label_run = subprocess.run([new_bin, "labels", path, str(z)], capture_output=True, text=True)
            if label_run.returncode != 0:
                failures.append(f"real label decode {z}/{x}/{y}: {label_run.stderr}")
            real_roads += sum(row.startswith("road ") for row in label_run.stdout.splitlines())
            real_places += sum(row.startswith("place ") for row in label_run.stdout.splitlines())
            runs = []
            for name, binary in (("new", new_bin), ("old", old_bin)):
                r = subprocess.run([binary, "tile", path, str(z)], capture_output=True)
                open(path + "." + name + ".txt", "wb").write(r.stdout)
                runs.append(r)
            if runs[0].returncode != 0 or runs[1].returncode != 0 or runs[0].stdout != runs[1].stdout:
                failures.append("decode mismatch %d/%d/%d" % (z, x, y))
                a, b = runs[0].stdout.decode().splitlines(), runs[1].stdout.decode().splitlines()
                first = next((i for i in range(max(len(a), len(b))) if i >= len(a) or i >= len(b) or a[i] != b[i]), None)
                line += "; DECODE MISMATCH rc new=%d old=%d first differing line %s (new %r / old %r) %s" % (
                    runs[0].returncode, runs[1].returncode, first,
                    a[first][:120] if first is not None and first < len(a) else None,
                    b[first][:120] if first is not None and first < len(b) else None, runs[0].stderr.decode()[:200])
            else:
                head = runs[0].stdout.decode().splitlines()
                layers = [h for h in head if h.startswith("layer ")]
                line += "; new == old byte for byte (%d B text; %s)" % (len(runs[0].stdout), "; ".join(layers))
                compared += 1
                if not any(int(h.split("shapes=")[1].split()[0]) for h in layers):
                    failures.append("real tile %d/%d/%d decoded to no shapes" % (z, x, y))
        say(line)

    if not fetch_only and compared != len(TILES):
        failures.append("only %d of %d real tiles compared" % (compared, len(TILES)))
    say("real tiles compared: %d of %d" % (compared, len(TILES)))
    say("real tiles: curve pools read %d (fine-flatten zooms: %d); responses that came gzip-encoded: %d" % (curved, fine_curved, len(ENCODED)))
    synth, raw_points = synthetic_curve_tile()
    for z in (14, 15):
        path = os.path.join(outdir, "synthetic-curves-z%d.vmp4" % z)
        open(path, "wb").write(synth)
        if fetch_only:
            say("synthetic curve tile z%d: %d B, %d raw points (not decoded in --fetch-only)" % (z, len(synth), raw_points))
            continue
        runs = [subprocess.run([b, "tile", path, str(z)], capture_output=True) for b in (new_bin, old_bin)]
        layers = [h for h in runs[0].stdout.decode().splitlines() if h.startswith("layer ")]
        flat_points = [int(h.split("points=")[1].split()[0]) for h in layers]
        if runs[0].returncode != 0 or runs[1].returncode != 0 or runs[0].stdout != runs[1].stdout:
            failures.append("synthetic curve tile z%d mismatch" % z)
            say("synthetic curve tile z%d: MISMATCH rc new=%d old=%d %s %s" % (z, runs[0].returncode, runs[1].returncode,
                                                                            runs[0].stderr.decode()[:200], runs[1].stderr.decode()[:200]))
        elif not flat_points or any(n <= raw_points for n in flat_points):
            failures.append("synthetic curve tile z%d: flattening added no points" % z)
            say("synthetic curve tile z%d: identical but points %s <= raw %d" % (z, flat_points, raw_points))
        else:
            say("synthetic curve tile z%d: new == old byte for byte; %d raw points -> %s" % (z, raw_points, "; ".join(layers)))
    if not fetch_only:
        for variant in ("valid", "missing-strings", "bad-offset"):
            data, expected = label_fixture(variant == "missing-strings", variant == "bad-offset")
            path = os.path.join(outdir, f"synthetic-labels-{variant}.vmp4")
            with open(path, "wb") as target:
                target.write(data)
            result = subprocess.run([new_bin, "labels", path, "14"], capture_output=True, text=True)
            if variant == "valid":
                if result.returncode != 0 or result.stdout.splitlines() != expected:
                    failures.append(f"source label mismatch: {result.stdout!r} {result.stderr}")
            elif result.returncode == 0:
                failures.append(f"malformed label fixture accepted: {variant}")
        if real_roads == 0 or real_places == 0:
            failures.append(f"real fixture label coverage missing: roads={real_roads} places={real_places}")
        say(f"labels: real roads={real_roads} places={real_places}; exact multilingual/offset-zero and malformed-table cases checked")
    open(os.path.join(outdir, "report.txt"), "w").write("\n".join(report) + "\n")
    if failures:
        print("FAIL: " + "; ".join(failures))
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
