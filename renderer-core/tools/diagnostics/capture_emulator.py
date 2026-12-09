#!/usr/bin/env python3
"""Capture the real map's zoom/pan/revisit path on an isolated Android emulator.

Purpose: obtain video, Perfetto and existing app telemetry without using a phone.
Invocation: capture_emulator.py --out PATH (ANDROID_SERIAL must name an emulator).
Contract: refuses physical devices and existing output directories; operates only
through the app's accessibility-labelled controls and Android input commands.
No cache clearing, settings edits, application changes or correctness verdict.
Successful execution means capture completed, not that the map passed acceptance.
This starts from an observed requested-tile commit, then captures button zoom
away/return and horizontal pan. It is not pinch/tilt or visual acceptance.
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


def requested_tiles_committed(line):
    """Purpose: reject partial first-draw summaries as a warm baseline.

    Invocation: the continuous logcat reader, before any scripted gestures.
    Contract: NativeGpuRenderer increments holdSwitches only when required data
    and draws pass prepare(); this is an observed commit, not a pixel verdict.
    Verification: compare the retained first capture's partial and commit lines.
    """
    return (b"gl frames=" in line
            and re.search(rb"\bholdSwitches=[1-9][0-9]*(?: |$)", line) is not None
            and re.search(rb"\btiles/f=([1-9][0-9]*\.[0-9]+|0\.[1-9][0-9]*)", line) is not None)


# Purpose: retain the interaction instead of overwriting it in a 64 MiB ring.
# Invocation: adb shell perfetto --txt -c -; the retained config is its stdin.
# Contract: Android 35 supported fields, 180 s bounded recording, 5 s disk drains;
# streaming still requires post-capture data-loss/interval checks. Extra disk I/O
# affects timings. Verification: official Perfetto config/Android tracing docs;
# actual device parsing and data-loss counters are checked in the CI artifact.
TRACE_CONFIG = """duration_ms: 180000
write_into_file: true
file_write_period_ms: 5000
max_file_size_bytes: 536870912
buffers { size_kb: 65536 fill_policy: RING_BUFFER }
data_sources { config {
  name: "linux.ftrace"
  ftrace_config {
    ftrace_events: "sched/sched_switch"
    ftrace_events: "sched/sched_waking"
    ftrace_events: "sched/sched_wakeup"
    ftrace_events: "sched/sched_wakeup_new"
    ftrace_events: "sched/sched_blocked_reason"
    ftrace_events: "sched/sched_process_exit"
    ftrace_events: "sched/sched_process_free"
    ftrace_events: "power/cpu_frequency"
    ftrace_events: "power/cpu_idle"
    ftrace_events: "task/task_newtask"
    ftrace_events: "task/task_rename"
    ftrace_events: "ftrace/print"
    atrace_categories: "am"
    atrace_categories: "wm"
    atrace_categories: "gfx"
    atrace_categories: "view"
    atrace_categories: "dalvik"
    atrace_categories: "binder_driver"
    atrace_apps: "com.iosmaps.renderer.demo"
  }
} }
data_sources { config {
  name: "linux.process_stats"
  process_stats_config { scan_all_processes_on_start: true }
} }
"""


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
              "scenario": "warm-baseline-button-zoom-return-and-pan",
              "recording_seconds": 180, "scenario_deadline_seconds": 150,
              "warmup_deadline_seconds": 300, "trace_coverage_verified": False}

    def event(action, **fields):
        events.append({"host_monotonic_ns": time.monotonic_ns(),
                       "action": action, **fields})
        (args.out / "capture.json").write_text(json.dumps(report, indent=2) + "\n")

    def start(name, command, input_path=None):
        """Purpose: own bounded recorders and their diagnostics.

        Invocation: after baseline commit, before the scripted interaction.
        Contract: optional retained config supplies finite stdin; all handles
        remain owned until finally. Verification: source review and CI capture.
        """
        stdout = (args.out / (name + ".stdout")).open("wb")
        stderr = (args.out / (name + ".stderr")).open("wb")
        handles.extend([stdout, stderr])
        source = subprocess.DEVNULL
        if input_path is not None:
            source = input_path.open("rb")
            handles.append(source)
        process = subprocess.Popen(adb + command, stdin=source, stdout=stdout, stderr=stderr)
        processes.append(process)
        return process

    def snapshot(name, await_summary=False):
        """Purpose: record baseline and post-action pixels with explicit timing.

        Invocation: initial requested-tile commit and after each gesture phase. Contract:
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
            64MiB retained log, continued draining after cap, one commit signal;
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
                        if requested_tiles_committed(line):
                            ready.set()
            except Exception as error:
                reader_errors.append(str(error))

        reader = threading.Thread(target=drain_log, name="map-logcat")
        reader.start()
        event("launch")
        (args.out / "launch.txt").write_bytes(run("shell", "am", "start", "-W", "-n",
                                                       PACKAGE + "/.MapActivity"))
        # The first capture committed only after 159 s of app time. Keep that cold
        # loading outside the 180 s recording; timeout preserves logs, not success.
        if not ready.wait(report["warmup_deadline_seconds"]):
            snapshot("warmup-timeout")
            raise RuntimeError("No requested-tile commit within 300 seconds; warm revisit not started")
        event("baseline_requested_tiles_committed")
        snapshot("baseline-committed")
        config_path = args.out / "trace-config.pbtx"
        config_path.write_text(TRACE_CONFIG)
        report["recorders_launch_host_ns"] = time.monotonic_ns()
        action_deadline = time.monotonic() + report["scenario_deadline_seconds"]
        trace = start("perfetto", ["shell", "perfetto", "--txt", "-c", "-",
                     "-o", "/data/misc/perfetto-traces/map.perfetto-trace"], config_path)
        recordings.append((trace, "/data/misc/perfetto-traces/map.perfetto-trace", "map.perfetto-trace"))
        report["video_launch_host_ns"] = time.monotonic_ns()
        video = start("screenrecord", ["shell", "screenrecord", "--time-limit", "180",
                      "/sdcard/map-capture.mp4"])
        recordings.append((video, "/sdcard/map-capture.mp4", "map.mp4"))
        report["device_clock_anchor_host_before_ns"] = time.monotonic_ns()
        report["device_uptime_seconds"] = run("shell", "cat", "/proc/uptime").decode().split()[0]
        report["device_clock_anchor_host_after_ns"] = time.monotonic_ns()
        report["video_time_origin"] = "host process launch estimate, not encoder first-frame timestamp"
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
        # Purpose: revisit the preloaded baseline, not a new, colder wider view.
        # Invocation: labelled zoom controls, two x2 taps then two x0.5 taps.
        # Contract: one summary between away/return; detailed zoom may still load.
        # Verification: MapActivity uses those exact factors; actual frames/logs
        # decide whether baseline coverage survives. No acceptance inferred here.
        for phase, description in [("zoomed-in", "Zoom in"), ("zoom-return", "Zoom out")]:
            for _ in range(2):
                event("tap_begin", control=description)
                run("shell", "input", "tap", *map(str, controls[description]))
                event("tap_end", control=description)
            snapshot(phase, await_summary=True)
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
