#!/usr/bin/env python3
"""Purpose: explain owner symptoms per real-touch tour phase, retaining optional metrics as null, never invented zeroes.
Invocation: core-app.yml passes capture/; emits results.json, results.md and contact.png even on acceptance failure.
Contract: native lines scoped to the tour PID; phase markers from TourTest; per-second counters summed or maximized as
documented. Pillow handles PNG decoding/cropping; no custom image codec. Extra engine log fields are ignored.
Verification: core_report_test.py fixtures on Actions plus actual emulator tour and exported raw evidence.
"""
import collections
import json
import os
import re
import sys
from pathlib import Path
from PIL import Image, ImageDraw

LINE = re.compile(r"^\S+\s+\S+\s+(\d+)\s+(\d+)\s+\S\s+(\S+)\s*:\s?(.*)$")
TILE = r"(\d+/\d+/\d+) (base|roads|detail|buildings|pois)"
METRICS = {
    "frame_cpu_p50_max_ms": ("frames ", r"cpu ms p50=([\d.]+)", max),
    "frame_cpu_max_ms": ("frames ", r"cpu ms p50=[\d.]+ max=([\d.]+)", max),
    "frame_loop_max_ms": ("frames ", r"loop ms p50=[\d.]+ max=([\d.]+)", max),
    "frame_gap_max_ms": ("frames ", r"gap max ms=([\d.]+)", max),
    "drawn_max": ("frames ", r"drawn=(\d+)", max),
    "gpu_tiles_max": ("frames ", r"gpu tiles=(\d+)", max),
    "blank_max": ("pipeline ", r"blank max=(\d+)", max),
    "drops_counter": ("pipeline ", r"drops=(\d+)", sum),
    "still_drops_counter": ("pipeline ", r"still=(\d+)", sum),
    "visible_tile_wait_max_ms": ("pipeline ", r"wait max ms=([\d.]+)", max),
    "gpu_base_mb_max": ("pipeline ", r"gpu MB base=([\d.]+)", max),
    "gpu_roads_mb_max": ("pipeline ", r"roads=([\d.]+)", max),
    "gpu_detail_mb_max": ("pipeline ", r"detail MB=([\d.]+)", max),
    "gpu_buildings_mb_max": ("pipeline ", r"buildings MB=([\d.]+)", max),
    "gpu_text_mb_max": ("pipeline ", r"text MB=([\d.]+)", max),
    "labels_roads_drawn_max": ("labels draw ", r"roads=(\d+)", max),
    "labels_places_drawn_max": ("labels draw ", r"places=(\d+)", max),
    "road_shields_drawn_max": ("labels draw ", r"shields=(\d+)", max),
    "label_uploaded_bytes_max": ("labels draw ", r"uploadedBytes=(\d+)", max),
    "label_draw_calls_max": ("labels draw ", r"drawCalls=(\d+)", max),
    "label_submitted_quads_max": ("labels draw ", r"submittedQuads=(\d+)", max),
    "label_words_shaped": ("text tile ", r"shaped=(\d+)", sum),
    "label_words_rasterised": ("text tile ", r"rasterised=(\d+)", sum),
    "label_native_bytes": ("text tile ", r"nativeBytes=(\d+)", sum),
    "label_cache_words_max": ("text tile ", r"cacheWords=(\d+)", max),
    "label_cache_looks_max": ("text tile ", r"cacheLooks=(\d+)", max),
    "label_cache_bytes_max": ("text tile ", r"cacheBytes=(\d+)", max),
    "glyph_cache_max": ("glyph frame=", r"size=(\d+)", max),
    "glyph_evictions": ("glyph frame=", r"evictions=(\d+)", sum),
    "glyph_rasters": ("glyph frame=", r"rasters=(\d+)", sum),
    "glyph_native_bytes_max": ("glyph frame=", r"bytes=(\d+)", max),
    "poi_icons_drawn_max": ("labels draw ", r"pois=(\d+)", max),
    "footprints_drawn_max": ("footprints draw ", r"parts=(\d+)", max),
    "oblique_presented_last": ("buildings presented ", r"oblique=(\d+)", lambda values: values[-1]),
    "solid_triangles_max": ("buildings presented ", r"triangles=(\d+)", max),
    "solid_triangles_last": ("buildings presented ", r"triangles=(\d+)", lambda values: values[-1]),
    "markings_visible_last": ("markings presented ", r"visible=(\d+)", lambda values: values[-1]),
    "markings_lanes_max": ("markings presented ", r"lanes=(\d+)", max),
    "markings_crosswalks_max": ("markings presented ", r"crosswalks=(\d+)", max),
    "detail_surfaces": ("detail [", r"surfaces=(\d+)", sum),
    "detail_lanes": ("detail [", r"lanes=(\d+)", sum),
    "detail_crosswalks": ("detail [", r"crosswalks=(\d+)", sum),
    "detail_surfaces_drawn_max": ("detail draw ", r"surfaces=(\d+)", max),
    "detail_lanes_drawn_max": ("detail draw ", r"lanes=(\d+)", max),
    "detail_crosswalks_drawn_max": ("detail draw ", r"crosswalks=(\d+)", max),
    "disk_hits": ("loading ", r"disk hit=(\d+)", sum),
    "builds": ("loading ", r"builds=(\d+)", sum),
    "duplicate_builds": ("loading ", r"duplicate=(\d+)", sum),
    "rss_mb_max": ("process ", r"rss MB=([\d.]+)", max),
    "process_cpu_pct_max": ("process ", r"cpu %=([\d.]+)", max),
}


def cache_check(warm, after, warm_files="", after_files=""):
    """Purpose: require build-once reuse for the same resource identity, while allowing a new Apple generation.
    Invocation: --cache startup|recovery capture; fixtures. Contract: core.cpp meshPath includes tileset version,
    style and stylesheet SHA1. Compare manifest receipts and start-tile filename hashes; preserve real same-generation
    failures. New generation must still upload both start layers. Verification: changed/same-version CI fixtures.
    """
    pattern = r"manifest parsed style=1 version=(\S+).*roads version=(\S+).*stylesheet=(\S+)"
    before_gen = [m.groups() for t in warm for m in [re.search(pattern, t)] if m]
    after_gen = [m.groups() for t in after for m in [re.search(pattern, t)] if m]
    old = before_gen[-1] if before_gen else None
    new = after_gen[-1] if after_gen else old
    names = r"(?:base|roads)-14-4823-6158-[0-9a-f]+\.imc"
    old_keys = set(re.findall(names, warm_files))
    added_keys = set(re.findall(names, after_files)) - old_keys
    changed = (old is not None and new is not None and old != new) or bool(old_keys and added_keys)
    errors = []
    # A new Surface can present unchanged GPU buffers directly. Require actual presented IDs, not just a cache count.
    uploads = [t for t in after if "vk upload tile 14/4823/6158 " in t or
               (not changed and "vk retained tile 14/4823/6158 " in t and "source=gpu" in t)]
    for layer in ("base", "roads"):
        present = [t for t in uploads if f"6158 {layer} " in t]
        if not present or (not changed and not any("source=disk" in t or "source=gpu" in t for t in present)):
            errors.append(f"start {layer}: expected {'new-generation upload' if changed else 'disk or GPU reuse'}")
    if not changed:
        errors.extend(t for t in after if re.search(r"^tile 14/4823/6158 style (1|20) attempt=\d+ start", t)
                      or re.search(r"tile scene \[14/4823/6158 (base|roads)\]", t))
    return {"generation_before": old, "generation_after": new, "generation_changed": changed,
            "new_cache_keys": sorted(added_keys), "errors": errors,
            "status": "failure" if errors else "success"}


def cache_main():
    """Purpose: bind cache checks to real startup/recovery PIDs and phase boundaries, retaining a JSON receipt.
    Invocation: workflow after the existing screen/lifecycle assertions. Contract: warm evidence from before HOME;
    recovery after PHASE_BACK; no app mutation. Verification: actual Actions run and cache_check regression fixtures.
    """
    mode, directory = sys.argv[2], Path(sys.argv[3])
    text = (directory / "logcat.txt").read_text(errors="replace")
    pid = (directory / "pid.txt").read_text().strip()
    boundary = next(i for i, t in enumerate(text.splitlines()) if "coreci" in t and "PHASE_RESUME_START" in t)
    def app(lines, wanted):
        return [m[4] for t in lines for m in [LINE.match(t)] if m and m[1] == wanted and m[3] == "iosmapscore"]
    warm = app(text.splitlines()[:boundary], pid)
    if mode == "startup":
        after = app(text.splitlines()[boundary:], pid)
        files = "s1-resume-cache.txt"
    else:
        lines = (directory / "logcat2.txt").read_text(errors="replace").splitlines()
        boundary = next(i for i, t in enumerate(lines) if "coreci" in t and "PHASE_BACK" in t)
        after = app(lines[boundary:], (directory / "s2-pid.txt").read_text().strip())
        files = "s2-recovered-cache.txt"
    result = cache_check(warm, after, (directory / "s1-warm-cache.txt").read_text(),
                         (directory / files).read_text())
    (directory / f"cache-{mode}.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return int(bool(result["errors"]))


def metrics(messages):
    """Purpose: read known numeric fields tolerantly. Invocation: every phase and still interval.
    Contract: no samples => None, preserving distinction from measured zero; names specify max versus sum.
    Verification: optional telemetry/unknown-field fixtures; counter windows may straddle a phase by up to one second.
    """
    result = {}
    for key, (prefix, pattern, reduce) in METRICS.items():
        values = [float(match[1]) for text in messages if text.startswith(prefix)
                  for match in [re.search(pattern, text)] if match]
        result[key] = reduce(values) if values else None
    result["tile_drop_events"] = sum(t.startswith("tile drop ") for t in messages)
    result["still_drop_events"] = sum(t.startswith("tile drop ") and "still=1" in t for t in messages)
    result["blank_events"] = sum(t.startswith("blank tiles ") for t in messages)
    # Purpose: include detail, footprint and all atlas/buffer allocations in simultaneous GPU totals.
    # Invocation: each phase. Contract: optional fields preserve historical reports; no fabricated resource metric.
    # Verification: reporter fixtures check two/five-owner totals and actual detail/label/footprint submissions.
    samples = []
    for t in messages:
        m = re.search(r"gpu MB base=([\d.]+) roads=([\d.]+)", t) if t.startswith("pipeline ") else None
        if m:
            extras = [re.search(rf"{name} MB=([\d.]+)", t) for name in ("detail", "buildings", "text")]
            samples.append(sum(map(float, m.groups())) + sum(float(value[1]) for value in extras if value))
    result["gpu_total_mb_max"] = max(samples, default=None)
    detail = [tuple(map(int, m.groups())) for t in messages
              for m in [re.search(r"polygons features=(\d+) unmatched=(\d+) invisible=(\d+)", t)] if m]
    result["polygon_features"] = sum(v[0] for v in detail) if detail else None
    result["unmatched_polygon_features"] = sum(v[1] for v in detail) if detail else None
    vertices = [int(m[1]) for t in messages
                for m in [re.search(r"vk upload tile .* vertices=(\d+)", t)] if m]
    result["uploaded_vertices"] = sum(vertices) if vertices else None
    return result


def fade_evidence(messages):
    """Purpose: require successful-presentation opacity evidence, never timer or queued-only counters.
    Invocation: tour acceptance; Contract:400ms is native configured duration; the0.9/0.1 snaps finish earlier.
    Tile completion reports actual500ms linear elapsed time. Verification: production native policy fixture/tour.
    """
    sessions = [dict((key, int(value)) for key, value in re.findall(r"(\w+)=(\d+)", msg))
                for msg in messages if msg.startswith("fade session ")]
    labels = [float(m[1]) for msg in messages for m in [re.match(r"fade sample label alpha=([\d.]+)", msg)] if m]
    tiles = [float(m[1]) for msg in messages for m in [re.match(r"fade sample tile alpha=([\d.]+)", msg)] if m]
    durations = [float(m[1]) for msg in messages for m in [re.match(r"tile fade completed count=\d+ elapsedMs=([\d.]+)", msg)] if m]
    label_durations = [{"direction": m[1], "elapsed_ms": float(m[2])} for msg in messages
                       for m in [re.match(r"label fade completed direction=(show|hide) elapsedMs=([\d.]+)", msg)] if m]
    summary = {key: max((row.get(key, 0) for row in sessions), default=0)
               for key in ("shows", "hides", "tiles", "zoomCuts", "peak", "midLabels", "midTiles")}
    errors = []
    for key in ("shows", "hides", "tiles", "peak"):
        if summary[key] <= 0:
            errors.append(f"fade evidence missing: {key}")
    if not any(.15 <= alpha <= .85 for alpha in labels):
        errors.append("no successfully presented label midpoint alpha")
    if not any(.15 <= alpha <= .85 for alpha in tiles):
        errors.append("no successfully presented tile midpoint alpha")
    if not any(row["elapsed_ms"] > 0 for row in label_durations):
        errors.append("no successfully presented label completion duration")
    if not durations or min(durations) < 495:
        errors.append("joint tile fade lacks a completed500ms presentation interval")
    if not sessions or sessions[-1].get("active") != 0:
        errors.append("fade clock did not become idle")
    return {**summary, "label_alphas": labels, "tile_alphas": tiles, "tile_elapsed_ms": durations, "label_elapsed": label_durations, "errors": errors}


def label_look_evidence(messages):
    """Purpose: expose the final native source-points to physical-pixels boundary by class.
    Invocation: tour acceptance; Contract: evidence comes from actual admitted production labels, not a
    test override. Source em height is pt*density once; source/font/halo/category colours remain in JSON.
    Verification: real Android tour, platform source-style regression and reference comparison crop.
    """
    rows = []
    for msg in messages:
        if not msg.startswith("label look "):
            continue
        values = dict(re.findall(r"(\w+)=([^ ]+)", msg))
        rows.append({**values, **{key: float(values[key]) for key in ("pt", "density", "px", "haloPt", "width")}})
    errors = []
    for row in rows:
        if abs(row["px"] - row["pt"] * row["density"]) > .15 and row["class"] != "shield":
            errors.append(f"label density applied incorrectly: {row}")
        if row["class"] == "poi" and not 7 <= row["pt"] <= 16:
            errors.append(f"POI height outside iOS caption range7..16pt: {row}")
    for kind in ("poi", "road", "place"):
        if not any(row["class"] == kind for row in rows):
            errors.append(f"no submitted {kind} appearance evidence")
    return {"rows": rows, "errors": errors}


def image_fraction(path, rect):
    """Purpose: quantify background-colour pixels in the actual Map area, not system bars or status text.
    Invocation: immediate toggle, moving and still PNGs. Contract: crop to visible bounds, inset sides 5%, top 30%, bottom 5%;
    exact #F9F5ED plus RGB tolerance 3 reported separately. This proxy includes legitimately background-coloured land.
    Black <=3/channel is separate: CI35 lost surfaces are >99% black despite native draw submissions.
    A second middle-map crop (30..80% height) excludes both overlays and detects ANY flat colour after toggles.
    Verification: fixture with known crop and colours; original screenshots preserved for human interpretation.
    """
    with Image.open(path) as source:
        source = source.convert("RGB")
        left, top, right, bottom = rect
        w, h = right - left, bottom - top
        box = (max(0, left + w // 20), max(0, top + h * 3 // 10),
               min(source.width, right - w // 20), min(source.height, bottom - h // 20))
        if box[2] <= box[0] or box[3] <= box[1]:
            raise ValueError(f"invalid map crop {box}")
        crop = source.crop(box)
        colours = crop.getcolors(crop.width * crop.height)
        target = (249, 245, 237)
        exact = sum(n for n, rgb in colours if rgb == target)
        near = sum(n for n, rgb in colours if max(abs(a - b) for a, b in zip(rgb, target)) <= 3)
        black = sum(n for n, rgb in colours if max(rgb) <= 3)
        total = crop.width * crop.height
        flat_box = (box[0], box[1], box[2], min(source.height, bottom - h // 5))
        if flat_box[3] <= flat_box[1]:
            raise ValueError(f"invalid flat-map crop {flat_box}")
        probe = source.crop(flat_box)
        dominant, rgb = max(probe.getcolors(probe.width * probe.height))
        return {"file": path.name, "crop": box, "pixels": total, "exact": exact / total, "near": near / total,
                "black": black / total, "flat_crop": flat_box, "dominant_rgb": rgb,
                "flat": dominant / (probe.width * probe.height)}


def analyze(text, directory):
    """Purpose: associate phase input/still/revisit with native events and CPU samples from the same process.
    Invocation: report and regression fixtures. Contract: repeated successful fetch/build identities are evidence;
    uploads from disk or GPU reuse are legitimate. Missing phases/metrics remain explicit and cannot silently pass.
    Verification: regression fixtures plus the >=60 identity gate in main; this does not assert style richness/parity.
    """
    lines = text.splitlines()
    start = next((i for i, t in enumerate(lines) if "coreci" in t and "TOUR_START" in t), None)
    errors = []
    if start is None:
        return {"phases": [], "errors": ["tour start marker missing"], "tile_layer_identities": 0}
    records = [(i, m[1], m[3], m[4]) for i, line in enumerate(lines[start:], start)
               for m in [LINE.match(line)] if m]
    pid = next((p for _, p, tag, msg in records if tag == "coreci" and msg.startswith("TOUR_BEGIN ")), None)
    if pid is None:
        return {"phases": [], "errors": ["tour never reached first phase"], "tile_layer_identities": 0}
    app = [(i, msg) for i, p, tag, msg in records if p == pid and tag == "iosmapscore"]
    own = [(i, msg) for i, p, tag, msg in records if p == pid and tag == "coreci"]
    if any("Fatal signal" in l or "FATAL EXCEPTION" in l for l in lines[start:]):
        errors.append("crash during tour (see raw logcat)")
    errors.extend(msg for _, msg in app if msg.startswith("ERROR"))
    # Native policy is applied at each completed preparation, before this emitted cache receipt.
    # Invocation: actual tour log. Contract: never accept a cache over the source1023-glyph ceiling.
    for _, msg in app:
        glyphs = re.match(r"glyph frame=\d+ size=(\d+)", msg)
        if glyphs and int(glyphs[1]) > 1023:
            errors.append(f"glyph cache exceeded1023 entries: {msg}")
    if not any(msg.startswith("TOUR_DONE ") for _, msg in own):
        errors.append("tour did not finish")
    uploads = set()
    builds = collections.Counter()
    downloads = collections.Counter()
    phase_rows = []
    prior_cpu = {}
    cpu_values = []
    for i, msg in own:
        m = re.match(r"TOUR_CPU pid=(\d+) tid=(\d+) name=(\S+) ticks=(\d+) hz=(\d+) elapsed=(\d+)", msg)
        if m:
            p, tid, name, ticks, hz, elapsed = m.groups()
            ticks, hz, elapsed = int(ticks), int(hz), int(elapsed)
            previous = prior_cpu.get(tid)
            if previous and elapsed > previous[1] and ticks >= previous[0] and hz > 0:
                pct = (ticks - previous[0]) / hz / ((elapsed - previous[1]) / 1000) * 100
                cpu_values.append((i, tid, name, pct, tid == p))
            prior_cpu[tid] = (ticks, elapsed)
    for n, (begin, marker) in enumerate(own):
        m = re.match(r"TOUR_BEGIN (\S+) revisit=(\d) rect=(\d+),(\d+),(\d+),(\d+)", marker)
        if not m:
            continue
        name, revisit = m[1], m[2] == "1"
        end = next((i for i, msg in own[n + 1:] if msg.startswith(f"TOUR_END {name} ")), None)
        still = next((i for i, msg in own[n + 1:] if msg.startswith(f"TOUR_STILL {name} ")), None)
        if end is None or still is None or not begin < still < end:
            errors.append(f"{name}: incomplete phase")
            end = len(lines)
        messages = [msg for i, msg in app if begin < i < end]
        row = {"name": name, "revisit": revisit, **metrics(messages),
               "still": metrics([msg for i, msg in app if still is not None and still < i < end])}
        row["repeat_downloads"] = []
        row["repeat_builds"] = []
        row["disk_uploads"] = 0
        row["new_tile_layers"] = 0
        for msg in messages:
            up = re.search(r"vk upload tile " + TILE, msg)
            build = re.search(r"tile scene \[" + TILE + r"\]", msg)
            fetch = re.search(r"^tile (\d+/\d+/\d+) style (\d+) attempt=\d+ status=200", msg)
            if up:
                key = f"{up[1]} {up[2]}"
                row["new_tile_layers"] += key not in uploads
                uploads.add(key)
                row["disk_uploads"] += "source=disk" in msg
            if build:
                key = f"{build[1]} {build[2]}"
                if builds[key]:
                    row["repeat_builds"].append(key)
                builds[key] += 1
            if fetch:
                key = f"{fetch[1]} style={fetch[2]}"
                if downloads[key]:
                    row["repeat_downloads"].append(key)
                downloads[key] += 1
        threads = collections.defaultdict(list)
        for i, tid, name_thread, pct, main in cpu_values:
            if begin < i < end:
                threads[f"{tid}:{name_thread}{':MAIN' if main else ''}"].append(pct)
        row["threads_cpu_pct_max"] = {key: max(value) for key, value in threads.items()}
        row["main_cpu_pct_max"] = max((max(v) for key, v in threads.items() if key.endswith(":MAIN")), default=None)
        row["native_threads"] = [t for t in messages if t.startswith("threads cpu %")]
        row["images"] = []
        # Purpose: reject lost map surfaces using actual PNGs, including immediate pre-recreation toggle captures.
        # Contract: >99% black allows tiny UI overlays (CI35 bad crops99.34/99.32%, matching stills0%). No delay added.
        # Verification: original CI35 black and CI36 grey PNG/log fixtures exercise actual report acceptance.
        # Flat-colour gate applies to dense-street control phases; ordinary pans over uniform water remain valid.
        toggled = name in {"markings-off", "markings-on", "buildings-3d", "buildings-2d"}
        modes = ("toggle", "moving", "still") if toggled else ("moving", "still")
        for mode in modes:
            path = directory / f"tour-{row['name']}-{mode}.png"
            try:
                image = image_fraction(path, tuple(map(int, m.group(3, 4, 5, 6))))
                row["images"].append(image)
                if image["black"] > 0.99:
                    errors.append(f"{row['name']} {mode}: black map frame ({image['black']:.2%})")
                if toggled and image["flat"] > 0.99:
                    errors.append(f"{row['name']} {mode}: flat-colour map frame ({image['flat']:.2%}, RGB {image['dominant_rgb']})")
            except (OSError, ValueError) as failure:
                errors.append(f"{row['name']} {mode} image: {failure}")
        row["missing_optional_metrics"] = [key for key, value in row.items() if value is None]
        for reason, condition in (
            ("tile dropped while still", row["still_drop_events"] or row["still_drops_counter"]),
            ("repeat scene build", row["repeat_builds"]),
            ("repeat download", row["repeat_downloads"]),
        ):
            if condition:
                errors.append(f"{row['name']}: {reason}")
        phase_rows.append(row)
    names = {r["name"] for r in phase_rows}
    required = {"z12-start", "z14-anchor", "z16-anchor", "z19-anchor", "z12-return", "z19-revisit", "z12-finish"}
    required.update(f"z{z}-{leg}-{block}" for z in (14, 16, 19) for leg in ("out", "back") for block in range(4))
    errors.extend(f"missing phase {name}" for name in sorted(required - names))
    # Do not accept a mislabeled phase if real gesture feedback did not reach its target.
    for _, msg in own:
        m = re.match(r"TOUR_END z(\d+)-(?:anchor|start|return|revisit|finish) camera=([\d.]+)", msg)
        if m and abs(float(m[2]) - int(m[1])) > 0.1:
            errors.append(f"camera endpoint mismatch: {msg}")
    return {"pid": int(pid), "phases": phase_rows, "errors": errors,
            "tile_layer_identities": len(uploads), "geographic_tiles": len({u.split()[0] for u in uploads}),
            "gesture_ends": sum(msg.startswith("gesture end ") for _, msg in app),
            "scene_builds": sum(builds.values()), "successful_downloads": sum(downloads.values()),
            "frame_timing_environment": "Android x86_64 emulator; llvmpipe software Vulkan, not phone timings",
            "coverage_proxy": "background-colour fraction is not a count of missing map features",
            "counter_boundary_uncertainty_seconds": 1}


def render(report, directory):
    """Purpose: publish a short human table and a browsable contact sheet alongside complete JSON.
    Invocation: main regardless of acceptance. Contract: preview is a new asset on this run's own release; full PNGs
    and raw logs stay in Actions artifacts. Verification: result JSON and exact same table in job summary/results.md.
    """
    lines = ["# iOS Maps Core session results", "", report.get("frame_timing_environment", "tour absent"), "",
             f"Distinct tile/layer identities: {report['tile_layer_identities']}; geographic tiles: {report.get('geographic_tiles', 0)}.",
             "", "| Phase | New tiles/layers | Still drops | Blank max | Background by capture | Gap ms | Slow tile ms | GPU MB | RSS MB | CPU % | Main % | Rebuild/fetch repeats |",
             "|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|"]
    thumbs = []
    def show(value):
        return "n/a" if value is None else f"{value:.1f}"
    for row in report["phases"]:
        fractions = "/".join(f"{i['near']:.1%}" for i in row["images"]) or "n/a"
        lines.append(f"| {row['name']} | {row['new_tile_layers']} | {show(row['still_drops_counter'])} | "
                     f"{show(row['blank_max'])} | {fractions} | {show(row['frame_gap_max_ms'])} | "
                     f"{show(row['visible_tile_wait_max_ms'])} | {show(row['gpu_total_mb_max'])} | "
                     f"{show(row['rss_mb_max'])} | {show(row['process_cpu_pct_max'])} | "
                     f"{show(row['main_cpu_pct_max'])} | {len(row['repeat_builds'])}/{len(row['repeat_downloads'])} |")
        for item in row["images"]:
            with Image.open(directory / item["file"]) as original:
                thumb = original.convert("RGB")
                thumb.thumbnail((240, 460))
                thumbs.append((item["file"], thumb.copy()))
    if thumbs:
        sheet = Image.new("RGB", (4 * 260, ((len(thumbs) + 3) // 4) * 500), "white")
        draw = ImageDraw.Draw(sheet)
        for i, (name, thumb) in enumerate(thumbs):
            x, y = (i % 4) * 260, (i // 4) * 500
            draw.text((x + 5, y + 5), name.replace("tour-", "").replace(".png", ""), fill="black")
            sheet.paste(thumb, (x + 5, y + 30))
        sheet.save(directory / "contact.png")
    if report.get("label_looks"):
        lines.extend(["", "## Text appearance", "", "| Class | Type/style/zoom | Source pt | Density | Final px | Fill/halo ARGB | Halo pt | Font/width |",
                      "|---|---|---:|---:|---:|---|---:|---|"])
        for row in report["label_looks"]["rows"]:
            lines.append(f"| {row['class']} | {row['type']}/{row['style']}/{row['z']} | {row['pt']:.2f} | {row['density']:.2f} | {row['px']:.2f} | {row['fill']}/{row['halo']} | {row['haloPt']:.2f} | {row['font']}/{row['width']:.2f} |")
        frame = next((directory / f"tour-{phase}-still.png" for phase in ("z16-anchor", "z16-out-0")
                      if (directory / f"tour-{phase}-still.png").exists()), None)
        if frame:
            reference = Path(__file__).parent / "fixtures" / "core-label-ios" / "ios-midtown.png"
            with Image.open(reference) as ios, Image.open(frame) as android:
                current = android.convert("RGB")
                current = current.crop((0, int(current.height * .25), current.width, int(current.height * .85)))
                current.thumbnail((528, 660))
                comparison = Image.new("RGB", (1080, 700), "white")
                draw = ImageDraw.Draw(comparison)
                draw.text((8, 8), "iOS26 reference (Midtown)", fill="black")
                draw.text((548, 8), "Current Actions z16 map", fill="black")
                comparison.paste(ios.convert("RGB"), (0, 30));comparison.paste(current, (540, 30))
                comparison.save(directory / "label-comparison.png")
            comparison_url = "label-comparison.png"
            if os.environ.get("GITHUB_REPOSITORY") and report.get("run_id") and report.get("source_commit"):
                tag = f"core-{report['run_id']}-{os.environ.get('GITHUB_RUN_ATTEMPT', '1')}-{report['source_commit'][:7]}"
                comparison_url = f"https://github.com/{os.environ['GITHUB_REPOSITORY']}/releases/download/{tag}/label-comparison.png"
            lines.extend(["", f"![iOS/current label comparison]({comparison_url})",
                          "Reference and tour cover different blocks; compare typography, scale and halo rather than POI density."])
    if report.get("fades"):
        fade = report["fades"]
        lines.extend(["", "## Fades", "", f"Shows {fade['shows']}; hides {fade['hides']}; tile families {fade['tiles']}; zoom cuts {fade['zoomCuts']}; peak active {fade['peak']}.",
                      f"Presented label alpha samples: {fade['label_alphas']}; tile samples: {fade['tile_alphas']}.",
                      f"Joint tile elapsed ms: {fade['tile_elapsed_ms']}; label completions: {fade['label_elapsed']}. Labels use native400ms QuadOut/QuadIn with the native0.9/0.1 completion snaps (show can finish near234ms)."])
    lines.extend(["", "## Label costs", "", "| Phase | Shaped/rasterised words | New native bytes | Uploaded bytes (cumulative) | Cached words/looks | Cached bytes | Shields |",
                  "|---|---:|---:|---:|---:|---:|---:|"])
    for row in report["phases"]:
        lines.append(f"| {row['name']} | {show(row.get('label_words_shaped'))}/{show(row.get('label_words_rasterised'))} | "
                     f"{show(row.get('label_native_bytes'))} | {show(row.get('label_uploaded_bytes_max'))} | "
                     f"{show(row.get('label_cache_words_max'))}/{show(row.get('label_cache_looks_max'))} | "
                     f"{show(row.get('label_cache_bytes_max'))} | {show(row.get('road_shields_drawn_max'))} |")
    lines.extend(["", "## Glyph costs", "", "| Phase | Peak glyphs | Evictions | Rasters | Peak native glyph bytes |",
                  "|---|---:|---:|---:|---:|"])
    for row in report["phases"]:
        lines.append(f"| {row['name']} | {show(row.get('glyph_cache_max'))} | {show(row.get('glyph_evictions'))} | "
                     f"{show(row.get('glyph_rasters'))} | {show(row.get('glyph_native_bytes_max'))} |")
    lines.extend(["", "Current text tiles retain shaped runs only; glyph rasters belong to the frame LRU. Cached bytes in the older label-cost columns cover Apple artwork.",
                  "Background-colour pixels include legitimate land; compare the images with logged blanks.",
                  "Per-second counter attribution can cross phase boundaries by up to one second; raw events are separate.",
                  "Missing optional metrics are n/a and listed in JSON. Full per-thread samples are in JSON/logcat.", "",
                  "## Scenario checks", ""])
    for name, value in report.get("scenarios", {}).items():
        lines.append(f"- {name}: {value}")
    for name, value in report.get("cache_checks", {}).items():
        lines.append(f"- {name} cache: {value['status']}; generation changed={value['generation_changed']}; "
                     f"{value['generation_before']} -> {value['generation_after']}")
    lines.extend(["", "## Findings", ""] + [f"- {error}" for error in report["errors"]])
    body = "\n".join(lines) + "\n"
    (directory / "results.md").write_text(body)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as out:
            out.write(body)


def main():
    directory = Path(sys.argv[1])
    directory.mkdir(exist_ok=True)
    path = directory / "logcat4.txt"
    report = analyze(path.read_text(errors="replace") if path.exists() else "", directory)
    instrument = directory / "s4-instrument.txt"
    if not instrument.exists() or "OK (1 test)" not in instrument.read_text(errors="replace"):
        report["errors"].append("TourTest instrumentation did not pass")
    if report.get("geographic_tiles", 0) < 60:
        report["errors"].append("workload below 60 distinct geographic uploaded tiles (layers counted separately)")
    if report.get("gesture_ends", 0) < 120:
        report["errors"].append("fewer than 120 real tour gestures reached the native camera")
    # Purpose: reject a content batch that only decoded/uploaded detail but never submitted it on the map.
    # Invocation: current branch Actions acceptance. Contract: additive to every existing workload/cache/coverage check;
    # actual raster appearance is reviewed in the saved pictures, and draw counts do not claim pixel identity with iOS.
    for kind in ("surfaces", "lanes", "crosswalks"):
        if not any((row.get(f"detail_{kind}_drawn_max") or 0) > 0 for row in report["phases"]):
            report["errors"].append(f"no detail {kind} colour draws observed during tour")
    # Purpose: require visible new content on this branch while retaining historical report/fixture compatibility.
    # Invocation: core-app.yml explicitly enables this gate. Contract: source decode/upload alone cannot pass;
    # all original coverage, gesture, cache, image and tour checks stay required. Verification: content screenshots.
    if os.environ.get("REQUIRE_CORE_CONTENT") == "1":
        for field in ("labels_roads_drawn_max", "labels_places_drawn_max", "footprints_drawn_max", "poi_icons_drawn_max", "road_shields_drawn_max"):
            if not any((row.get(field) or 0) > 0 for row in report["phases"]):
                report["errors"].append(f"no visible content submissions: {field}")
        platform = directory / "text-contract-instrument.txt"
        if not platform.exists() or "OK (1 test)" not in platform.read_text(errors="replace"):
            report["errors"].append("platform text mask/appearance/shield contract failed or absent")
        if not any((row.get("label_uploaded_bytes_max") or 0) > 0 for row in report["phases"]):
            report["errors"].append("text upload cost counters absent")
    if os.environ.get("REQUIRE_MARKINGS") == "1":
        phases = {row["name"]: row for row in report["phases"]}
        off, on = phases.get("markings-off", {}), phases.get("markings-on", {})
        if (off.get("markings_visible_last"), off.get("markings_lanes_max"), off.get("markings_crosswalks_max")) != (0, 0, 0):
            report["errors"].append("markings-off: no presented disabled frame with zero lane/crosswalk draws")
        if on.get("markings_visible_last") != 1:
            report["errors"].append("markings-on: no presented enabled frame")
    if os.environ.get("REQUIRE_BUILDINGS_3D") == "1":
        phases = {row["name"]: row for row in report["phases"]}
        solid, flat = phases.get("buildings-3d", {}), phases.get("buildings-2d", {})
        if solid.get("oblique_presented_last") != 1 or (solid.get("solid_triangles_max") or 0) <= 0:
            report["errors"].append("buildings-3d: no presented oblique roofs/walls")
        if flat.get("oblique_presented_last") != 0 or flat.get("solid_triangles_last") != 0:
            report["errors"].append("buildings-2d: no presented flat frame without solids")
    # Purpose: scope evidence to the same tour process as analyze(), across the JSON integer/log string boundary.
    # Invocation: the real report entry point. Contract: keep exact native tag/PID and every acceptance threshold;
    # earlier process sessions cannot supply a missing tour receipt. Verification: main-entry integration fixture.
    records = [m[4] for line in (path.read_text(errors="replace") if path.exists() else "").splitlines()
               for m in [LINE.match(line)] if m and m[1] == str(report.get("pid")) and m[3] == "iosmapscore"]
    report["fades"] = fade_evidence(records)
    report["label_looks"] = label_look_evidence(records)
    if os.environ.get("REQUIRE_CORE_TEXT_SIZE") == "1":
        report["errors"].extend(report["label_looks"]["errors"])
    if os.environ.get("REQUIRE_CORE_FADES") == "1":
        report["errors"].extend(report["fades"]["errors"])
    report["schema_version"] = 1
    report["source_commit"] = os.environ.get("GITHUB_SHA")
    report["run_id"] = os.environ.get("GITHUB_RUN_ID")
    report["scenarios"] = {name: os.environ.get(f"CHECK_{name.upper()}", "absent")
                           for name in ("startup", "recovery", "gestures")}
    report["cache_checks"] = {name: json.loads(path.read_text()) for name in ("startup", "recovery")
                              for path in [directory / f"cache-{name}.json"] if path.exists()}
    collection = directory / "collection.json"
    report["collection"] = json.loads(collection.read_text()) if collection.exists() else {}
    for name in ("startup", "recovery", "gestures", "tour"):
        if report["collection"].get(name, {}).get("status") != "success":
            report["errors"].append(f"{name}: collection failed or absent")
    (directory / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    render(report, directory)
    print((directory / "results.md").read_text())
    return int(bool(report["errors"]))


if __name__ == "__main__":
    raise SystemExit(cache_main() if sys.argv[1:2] == ["--cache"] else main())
