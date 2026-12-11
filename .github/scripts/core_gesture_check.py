#!/usr/bin/env python3
"""Purpose: CI scenario 3 acceptance (slice 3a) from the app's own log: real pan / pinch gestures (GestureTest via
UiAutomator) moved the native camera, the new view's tiles were fetched, uploaded and drawn, and frame times were logged.
Invocation: core_gesture_check.py <logcat -v threadtime dump> <am instrument output>. Phases come from GestureTest's
logcat markers (tag coreci): PHASE3_LOADED, PHASE3_PANNED, PHASE3_ZOOMED_IN, PHASE3_ZOOMED_OUT; the app process is
the one whose "session start" follows the adb marker PHASE3_START (am instrument restarts it).
Proves log-level behaviour on the emulator only (llvmpipe): not phone frame times, not pixel correctness.
"""
import re
import sys
from pathlib import Path

MARKERS = ["PHASE3_START", "PHASE3_LOADED", "PHASE3_PANNED", "PHASE3_ZOOMED_IN", "PHASE3_ZOOMED_OUT", "PHASE3_STRESSED", "PHASE3_STILL"]


def check(log_text, instrument_text):
    lines = log_text.splitlines()
    # A native crash first: print the system crash report (debuggerd "DEBUG" lines: signal, abort message, backtrace).
    start = next((i for i, l in enumerate(lines) if re.search(r"coreci *: PHASE3_START\b", l)), 0)
    crash = next((i for i in range(start, len(lines)) if "Fatal signal" in lines[i] or "FATAL EXCEPTION" in lines[i]), None)
    if crash is not None:
        report = [l for l in lines[crash:] if " DEBUG " in l or "crash_dump" in l or "AndroidRuntime" in l][:120]
        raise AssertionError("app crashed during the gestures:\n" + lines[crash] + "\n" + "\n".join(report))
    assert "OK (1 test)" in instrument_text, "GestureTest did not pass:\n" + instrument_text[-2000:]
    marks = {}
    for i, line in enumerate(lines):
        for m in MARKERS:
            if m not in marks and re.search(r"coreci *: " + m + r"\b", line):
                marks[m] = i
    missing = [m for m in MARKERS if m not in marks]
    assert not missing, f"phase markers missing: {missing}"
    order = [marks[m] for m in MARKERS]
    assert order == sorted(order), f"phase markers out of order: {marks}"
    pid = None
    for line in lines[marks["PHASE3_START"]:]:
        if re.search(r" iosmapscore *: session start", line):
            pid = line.split()[2]
            break
    assert pid, "no app session start after PHASE3_START"
    app = [(i, l.split(": ", 1)[1] if ": " in l else l) for i, l in enumerate(lines)
           if i > marks["PHASE3_START"] and len(l.split()) > 5 and l.split()[2] == pid and " iosmapscore" in l]
    assert app, "no app lines"
    for i, l in enumerate(lines[marks["PHASE3_START"]:]):
        assert "FATAL EXCEPTION" not in l and "Fatal signal" not in l, f"crash: {l}"
    errors = [t for _, t in app if t.startswith("ERROR")]
    assert not errors, f"native ERROR lines: {errors[:3]}"

    def window(a, b):
        return [t for i, t in app if marks[a] < i < marks[b]]

    def gesture_ends(texts):
        out = []
        for t in texts:
            m = re.search(r"gesture end events=(\d+) pointers max=(\d+) camera zoom=([0-9.]+) centre=([0-9.]+),([0-9.]+) data z=(-?\d+)", t)
            if m:
                out.append((int(m[2]), float(m[3]), float(m[4]), float(m[5]), int(m[6])))
        return out

    def uploads(texts):
        return [tuple(map(int, m.group(1, 2, 3))) + (m[4],) for t in texts
                for m in [re.search(r"vk upload tile (\d+)/(\d+)/(\d+) (base|roads) ", t)] if m]

    loaded = window("PHASE3_START", "PHASE3_LOADED")
    assert any("frame presented with scene vertices=" in t for t in loaded), "no tile frame before the gestures"
    before = set(uploads(loaded))
    start_end = None
    pan = window("PHASE3_LOADED", "PHASE3_PANNED")
    pan_ends = gesture_ends(pan)
    assert pan_ends and pan_ends[-1][0] == 1, f"pan gesture not seen as one finger: {pan_ends}"
    pan_new = [u for u in uploads(pan) if u not in before]
    assert pan_new, "pan: no new tile uploaded for the new view"
    assert any("frame presented with scene vertices=" in t for t in pan), "pan: no frame with new tiles"
    zoom_after_pan = pan_ends[-1][1]
    zin = window("PHASE3_PANNED", "PHASE3_ZOOMED_IN")
    zin_ends = gesture_ends(zin)
    assert zin_ends and max(e[0] for e in zin_ends) >= 2, f"pinch open not seen with two fingers: {zin_ends}"
    assert zin_ends[-1][1] >= zoom_after_pan + 0.5, f"pinch open did not zoom in: {zoom_after_pan} -> {zin_ends[-1][1]}"
    assert any(u[0] > 14 for u in uploads(zin)), "zoom in: no deeper tile (z > 14) uploaded"
    zout = window("PHASE3_ZOOMED_IN", "PHASE3_ZOOMED_OUT")
    zout_ends = gesture_ends(zout)
    assert zout_ends and zout_ends[-1][1] <= zin_ends[-1][1] - 0.5, f"pinch close did not zoom out: {zout_ends}"
    # A cached zoom-out needs no upload; camera movement plus complete resource coverage below proves the reuse route.
    stress = window("PHASE3_ZOOMED_OUT", "PHASE3_STRESSED")
    stress_ends = gesture_ends(stress)
    assert len(stress_ends) >= 24, f"stress: too few gestures reached the core: {len(stress_ends)}"
    print(f"stress: {len(stress_ends)} gestures, zoom range {min(e[1] for e in stress_ends):.2f}-{max(e[1] for e in stress_ends):.2f}")
    stats = [t for _, t in app if t.startswith("frames n=")]
    assert len(stats) >= 3, f"too few frame-time lines: {len(stats)}"
    for t in stats:
        assert re.search(r"cpu ms p50=[0-9.]+ max=[0-9.]+", t), f"bad frame line: {t}"
        loop = re.search(r"loop ms p50=([0-9.]+) max=([0-9.]+) gap max ms=([0-9.]+)", t)
        assert loop, f"whole-loop/gap measurements missing: {t}"
        # Software Vulkan is not a phone FPS benchmark. This ceiling catches multi-second freezes;
        # the actual distributions remain in the artifact instead of claiming 60 Hz on llvmpipe.
        assert float(loop[2]) < 2000 and float(loop[3]) < 2000, f"render froze for two seconds: {t}"
    print(f"gestures: pan +{len(pan_new)} tiles, zoom {zoom_after_pan:.2f} -> {zin_ends[-1][1]:.2f} -> {zout_ends[-1][1]:.2f}")
    print("frame-time lines (emulator, llvmpipe):")
    for t in stats:
        print("  " + t)
    # Build-once change (2026-12-10): every tile is built at most once per process; revisits load the built file from disk.
    builds = {}
    for _, t in app:
        m = re.search(r"tile scene \[(\S+ \S+)\]", t)
        if m:
            builds[m[1]] = builds.get(m[1], 0) + 1
    twice = {k: v for k, v in builds.items() if v > 1}
    assert not twice, f"tiles built more than once (must load from the disk cache instead): {twice}"
    totals = {}
    maxima = {}
    for _, t in app:
        if t.startswith("loading ") or t.startswith("pipeline "):
            for key, value in re.findall(r"([a-z][a-z ]*?)=([0-9.]+)", t):
                key = key.strip()
                totals[key] = totals.get(key, 0) + float(value)
                maxima[key] = max(maxima.get(key, 0), float(value))
    drops = [t for _, t in app if t.startswith("tile drop ")]
    assert not [t for t in drops if "still=1" in t], f"exact tile lost while stationary: {drops}"
    # Purpose: measure holes from disjoint ready-resource clips, independent of feature/background colour.
    # Invocation: each settled gesture phase and the final untouched interval. Contract: require observations,
    # full coverage of both layers, and no loss of previously covered area; missing telemetry fails closed.
    # Verification: production log records plus the deterministic coverage host check in the same CI job.
    def coverage(texts):
        return [tuple(map(float, m.groups())) for t in texts for m in
                [re.search(r"coverage base pct=([0-9.]+) roads pct=([0-9.]+) lost still px=([0-9.]+)", t)] if m]

    all_coverage = coverage([t for _, t in app])
    assert all_coverage, "coverage telemetry absent"
    assert max(r[2] for r in all_coverage) <= 1, f"stationary region loss: {max(r[2] for r in all_coverage)} pixels"
    for label, texts in [("loaded", loaded), ("pan", pan), ("zoom in", zin), ("zoom out", zout)]:
        samples = coverage(texts)
        assert len(samples) >= 2, f"{label}: insufficient coverage samples"
        assert all(min(r[:2]) >= 99.99 for r in samples[-2:]), f"{label}: settled holes: {samples[-2:]}"
    stationary = coverage(window("PHASE3_STRESSED", "PHASE3_STILL"))
    assert len(stationary) >= 5, f"hold: insufficient idle observations: {len(stationary)}"
    assert all(min(r[:2]) >= 99.99 and r[2] <= 1 for r in stationary), f"hold: coverage changed: {stationary}"
    assert not any("replaced=1" in t for _, t in app if "vk upload tile " in t), "resident geometry reuploaded"
    print(f"build-once: {len(builds)} tiles built once each; disk hits {totals.get('disk hit', 0):.0f}, "
          f"loads {totals.get('loads', 0):.0f}, restyles {totals.get('restyles', 0):.0f}, uploads {totals.get('uploads', 0):.0f}, "
          f"evicted {totals.get('evicted', 0):.0f}")
    print(f"screen: tile drops {totals.get('drops', 0):.0f} (while still {totals.get('still', 0):.0f}), blank pieces max "
          f"{maxima.get('blank max', 0):.0f}, slowest tile on screen after {maxima.get('wait max ms', 0):.0f} ms, "
          f"gpu MB max base {maxima.get('gpu MB base', 0):.2f} roads {maxima.get('roads', 0):.2f}")
    for t in drops[:20]:
        print("  " + t)
    del start_end
    return len(stats)


if __name__ == "__main__":
    check(Path(sys.argv[1]).read_text(errors="replace"), Path(sys.argv[2]).read_text(errors="replace"))
