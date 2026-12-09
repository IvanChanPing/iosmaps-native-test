#!/usr/bin/env python3
"""Capture the real map's zoom/pan/revisit path on an isolated Android emulator.

Purpose: obtain video, Perfetto and existing app telemetry without using a phone.
Invocation: capture_emulator.py --out PATH (ANDROID_SERIAL must name an emulator).
Contract: refuses physical devices and existing output directories; operates only
through the app's accessibility-labelled controls and Android input commands.
No cache clearing, settings edits, application changes or correctness verdict.
Successful execution means capture completed, not that the map passed acceptance.
This is a button-zoom/horizontal-pan stress capture, not pinch/tilt acceptance.
Verification: syntax/CLI checks locally; actual UI capture requires the CI runner.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import threading
import time
import xml.etree.ElementTree as ET

PACKAGE = "com.iosmaps.renderer.demo"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    serial = os.environ.get("ANDROID_SERIAL", "")
    if not re.fullmatch(r"emulator-\d+", serial):
        parser.error("ANDROID_SERIAL must identify an emulator, never a phone")
    adb = ["adb", "-s", serial]
    action_deadline = None

    def run(*command, timeout=30):
        """Run one bounded ADB operation; preserve its real failure status."""
        if action_deadline is not None:
            remaining = action_deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("Scenario exceeded its recording-safe deadline")
            timeout = min(timeout, remaining)
        return subprocess.run(adb + list(command), check=True, capture_output=True,
                              timeout=timeout).stdout

    if run("shell", "getprop", "ro.kernel.qemu").strip() != b"1":
        raise RuntimeError("Selected device is not a QEMU emulator")
    args.out.mkdir(parents=True, exist_ok=False)
    events = []
    processes = []
    handles = []
    reader = None
    recordings = []
    frame_condition = threading.Condition()
    frame_sequence = 0
    report = {"source_commit": os.environ.get("GITHUB_SHA", "unknown"),
              "serial": serial, "acceptance_proven": False, "events": events,
              "capture_complete": False, "graphics_timing_is_phone_timing": False,
              "scenario": "button-zoom-horizontal-pan-stress",
              "recording_seconds": 180, "scenario_deadline_seconds": 150}

    def event(action, **fields):
        events.append({"host_monotonic_ns": time.monotonic_ns(),
                       "action": action, **fields})
        (args.out / "capture.json").write_text(json.dumps(report, indent=2) + "\n")

    def start(name, command):
        """Own bounded capture processes and their diagnostics until completion."""
        stdout = (args.out / (name + ".stdout")).open("wb")
        stderr = (args.out / (name + ".stderr")).open("wb")
        handles.extend([stdout, stderr])
        process = subprocess.Popen(adb + command, stdout=stdout, stderr=stderr)
        processes.append(process)
        return process

    def snapshot(name, await_summary=False):
        """Purpose: record baseline and post-action pixels with explicit timing.

        Invocation: first observed render and after each stress phase. Contract:
        optionally wait for the next GL summary, at most eight seconds and within
        the scenario deadline. A summary is NOT proof all tiles finished loading;
        timeout is recorded rather than hidden. Verification: source/AST checks.
        """
        if await_summary:
            with frame_condition:
                previous = frame_sequence
                limit = min(8, max(0, action_deadline - time.monotonic()))
                received = frame_condition.wait_for(lambda: frame_sequence > previous, timeout=limit)
            event("snapshot_summary_wait", received=received, name=name)
        (args.out / (name + ".png")).write_bytes(run("exec-out", "screencap", "-p"))
        event("screenshot", name=name)

    try:
        report["build_fingerprint"] = run("shell", "getprop", "ro.build.fingerprint").decode().strip()
        report["abi"] = run("shell", "getprop", "ro.product.cpu.abi").decode().strip()
        (args.out / "package.txt").write_bytes(run("shell", "dumpsys", "package", PACKAGE))
        (args.out / "graphics.txt").write_bytes(run("shell", "dumpsys", "SurfaceFlinger"))
        report["recorders_launch_host_ns"] = time.monotonic_ns()
        action_deadline = time.monotonic() + 150
        trace = start("perfetto", ["shell", "perfetto", "-t", "180s", "-b", "64mb",
                     "-a", PACKAGE, "-o", "/data/misc/perfetto-traces/map.perfetto-trace",
                     "sched", "freq", "idle", "am", "wm", "gfx", "view", "dalvik", "binder_driver"])
        recordings.append((trace, "/data/misc/perfetto-traces/map.perfetto-trace", "map.perfetto-trace"))
        report["video_launch_host_ns"] = time.monotonic_ns()
        video = start("screenrecord", ["shell", "screenrecord", "--time-limit", "180",
                      "/sdcard/map-capture.mp4"])
        recordings.append((video, "/sdcard/map-capture.mp4", "map.mp4"))
        report["device_clock_anchor_host_before_ns"] = time.monotonic_ns()
        report["device_uptime_seconds"] = run("shell", "cat", "/proc/uptime").decode().split()[0]
        report["device_clock_anchor_host_after_ns"] = time.monotonic_ns()
        report["video_time_origin"] = "host process launch estimate, not encoder first-frame timestamp"
        logerr = (args.out / "logcat.stderr").open("wb")
        handles.append(logerr)
        log = subprocess.Popen(adb + ["logcat", "-v", "monotonic", "-T", "1",
                               "DBG/perf:I", "AndroidRuntime:E", "*:S"],
                               stdout=subprocess.PIPE, stderr=logerr)
        processes.append(log)
        ready = threading.Event()
        reader_errors = []

        def drain_log():
            """Purpose: continuously drain logcat, including after first draw.

            Invocation: capture-owned thread before launch. Contract: bounded
            64MiB retained log, continued draining after cap, one readiness signal;
            join after logcat shutdown before hashing. Verification: source review;
            real log/trace timing remains an emulator-run check.
            """
            nonlocal frame_sequence
            try:
                retained = 0
                with (args.out / "stream-logcat.txt").open("wb") as stream:
                    for line in iter(lambda: log.stdout.readline(16384), b""):
                        if retained < 64 * 1024 * 1024:
                            stream.write(line)
                            stream.flush()
                            retained += len(line)
                        else:
                            report["stream_log_truncated"] = True
                        if b"gl frames=" in line:
                            with frame_condition:
                                frame_sequence += 1
                                frame_condition.notify_all()
                        if re.search(rb"gl frames=.*tiles/f=([1-9][0-9]*\.[0-9]+|0\.[1-9][0-9]*)", line):
                            ready.set()
            except Exception as error:
                reader_errors.append(str(error))

        reader = threading.Thread(target=drain_log, name="map-logcat")
        reader.start()
        event("launch")
        (args.out / "launch.txt").write_bytes(run("shell", "am", "start", "-W", "-n",
                                                       PACKAGE + "/.MapActivity"))
        # A nonempty rendered-tile summary is only a starting condition, not full coverage.
        if not ready.wait(60):
            raise RuntimeError("No nonempty map render summary within 60 seconds; inspect retained capture")
        event("first_nonempty_render_summary")
        snapshot("baseline-first-render")
        run("shell", "uiautomator", "dump", "/sdcard/map-window.xml")
        xml = run("shell", "cat", "/sdcard/map-window.xml")
        (args.out / "window.xml").write_bytes(xml)
        controls = {}
        for node in ET.fromstring(xml).iter("node"):
            description = node.get("content-desc")
            if description in {"Zoom in", "Zoom out", "Reset map"}:
                bounds = [int(x) for x in re.findall(r"\d+", node.attrib["bounds"])]
                if len(bounds) != 4:
                    raise RuntimeError("Invalid accessibility control bounds")
                controls[description] = ((bounds[0] + bounds[2]) // 2, (bounds[1] + bounds[3]) // 2)
        if set(controls) != {"Zoom in", "Zoom out", "Reset map"}:
            raise RuntimeError("Required map controls missing; refusing guessed coordinates")
        report["controls"] = controls
        # Fresh CI emulator/app install supplies the cold cache. Reset preserves it.
        for description in ["Reset map"] + ["Zoom in"] * 4 + ["Zoom out"] * 6 + ["Zoom in"] * 2:
            event("tap_begin", control=description)
            run("shell", "input", "tap", *map(str, controls[description]))
            event("tap_end", control=description)
        snapshot("after-zoom-return", await_summary=True)
        width, height = map(int, re.findall(r"(\d+)x(\d+)", run("shell", "wm", "size").decode())[-1])
        y = height // 2
        for start, end in [(3 * width // 4, width // 4), (width // 4, 3 * width // 4)] * 3:
            event("swipe_begin", start=start, end=end, y=y)
            run("shell", "input", "swipe", str(start), str(y), str(end), str(y), "700")
            event("swipe_end")
        snapshot("after-pan-return", await_summary=True)
        (args.out / "memory.txt").write_bytes(run("shell", "dumpsys", "meminfo", PACKAGE))
        (args.out / "gfxinfo.txt").write_bytes(run("shell", "dumpsys", "gfxinfo", PACKAGE, "framestats"))
        event("scenario_complete")
        report["scenario_complete"] = True
    finally:
        action_deadline = None
        # Purpose: retain the original failure's video/trace as well as successful runs.
        # Contract: recorder-owned 180s windows finish; each retrieval is independent,
        # failures remain explicit, and no completion verdict hides missing evidence.
        capture_errors = []
        for process, remote, name in recordings:
            try:
                if process.wait(timeout=190) != 0:
                    capture_errors.append(name + ": recorder exited unsuccessfully")
                run("pull", remote, str(args.out / name))
            except Exception as error:
                capture_errors.append(name + ": " + str(error))
        try:
            (args.out / "logcat.txt").write_bytes(run("logcat", "-d", "-v", "monotonic",
                                                    "DBG/perf:I", "AndroidRuntime:E", "*:S"))
        finally:
            for process in processes:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=10)
            if reader is not None:
                reader.join(timeout=10)
                if reader.is_alive():
                    capture_errors.append("logcat reader did not stop")
                capture_errors.extend(reader_errors)
            for handle in handles:
                handle.close()
            report["capture_errors"] = capture_errors
            report["capture_complete"] = bool(report.get("scenario_complete")) and not capture_errors
            event("capture_finished")
            hashes = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                      for p in args.out.iterdir() if p.is_file()}
            (args.out / "sha256.json").write_text(json.dumps(hashes, indent=2) + "\n")
    if not report["capture_complete"]:
        raise RuntimeError("Incomplete capture; inspect capture.json")


if __name__ == "__main__":
    main()
