#!/usr/bin/env python3
"""Purpose: collect all four CI scenarios even when one has a harness failure.
Invocation: core-app.yml inside the already booted emulator. Contract: reuse existing Settings/Home helpers,
keep each subprocess outcome and raw log; continue at the next scenario, never conceal a failure with exit zero.
Verification: Actions executes real Android UI; collection.json and acceptance steps retain independent failures.
"""
import json
import subprocess
from pathlib import Path


def command(text, output=None, timeout=180):
    """Purpose: bound one existing shell action and retain stderr; Invocation: scenario bodies.
    Contract: GNU timeout bounds the shell process group, including child adb/helpers; output is retained on exit 124.
    Failed command aborts only its scenario. Verification: collection.json and core_report_test.py command fixtures.
    """
    result = subprocess.run(["timeout", "--kill-after=10s", f"{timeout}s", "bash", "-euo", "pipefail", "-c", text],
                            capture_output=True)
    if output:
        Path(output).write_bytes(result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError(f"command exit={result.returncode}: {text}: {result.stderr.decode(errors='replace')[-1000:]}")
    return result.stdout


def collect():
    """Purpose: isolate startup, recovery, gestures and tour collection failures.
    Invocation: main. Contract: same baseline command sequence; later scenarios launch independently, airplane recovery
    uses the existing UI helper; no app cache clear. Cache filename snapshots identify version/style-hash changes,
    without publishing cache contents. Logcat snapshots and per-step outcomes survive partial failures.
    Verification: CI scenario checks plus aggregate reporter; timeout/cancel keeps completed runner artifacts.
    """
    Path("capture").mkdir(exist_ok=True)
    outcomes = {}
    command("adb install -r iosmaps-core-debug.apk")
    command("adb logcat -G 32M")
    with Path("capture/logcat-live.txt").open("wb") as stream:
        live = subprocess.Popen(["adb", "logcat", "-v", "threadtime"], stdout=stream, stderr=subprocess.STDOUT)
    scenarios = {
        "startup": [
            ("adb shell am start -W -n com.iosmaps.core/.MainActivity", "capture/am-start.txt"),
            ("sleep 40; adb shell am broadcast -a android.intent.action.CLOSE_SYSTEM_DIALOGS; adb exec-out screencap -p > capture/core-40s.png", None),
            ("adb shell run-as com.iosmaps.core ls cache/tiles", "capture/s1-warm-cache.txt"),
            ("adb shell log -t coreci PHASE_RESUME_START; python3 .github/scripts/core_background.py capture/s1-home", None),
            ("sleep 5; adb shell am start -W -n com.iosmaps.core/.MainActivity", "capture/am-resume.txt"),
            ("sleep 15; adb exec-out screencap -p > capture/core-resumed.png; adb shell pidof com.iosmaps.core > capture/pid.txt", None),
            ("adb shell run-as com.iosmaps.core ls cache/tiles", "capture/s1-resume-cache.txt"),
        ],
        "recovery": [
            ("adb shell am force-stop com.iosmaps.core; adb shell input keyevent KEYCODE_HOME; python3 .github/scripts/core_airplane.py on capture/s2-airplane-on", None),
            ("adb shell input keyevent KEYCODE_HOME; adb shell log -t coreci PHASE_OFFLINE_START; adb shell am start -W -n com.iosmaps.core/.MainActivity; sleep 25; adb exec-out screencap -p > capture/s2-offline.png", None),
            ("adb shell log -t coreci PHASE_SLEEP; adb shell input keyevent KEYCODE_SLEEP; sleep 20; adb shell log -t coreci PHASE_WAKE; adb shell input keyevent KEYCODE_WAKEUP; sleep 2; adb shell input swipe 720 2600 720 800 300; sleep 10", None),
            ("adb shell log -t coreci PHASE_SETTINGS; python3 .github/scripts/core_airplane.py off capture/s2-airplane-off", None),
            ("sleep 25; adb shell log -t coreci PHASE_BACK; adb shell am start -W -n com.iosmaps.core/.MainActivity; sleep 30; adb exec-out screencap -p > capture/s2-recovered.png; adb shell pidof com.iosmaps.core > capture/s2-pid.txt", None),
            ("adb shell run-as com.iosmaps.core ls cache/tiles", "capture/s2-recovered-cache.txt"),
        ],
        "gestures": [
            ("python3 .github/scripts/core_airplane.py off capture/s3-airplane-off; adb shell input keyevent KEYCODE_WAKEUP; adb install -r iosmaps-core-gesture-test.apk", None),
            # Real platform mask/appearance/shield contract; separate process/receipt preserves gesture test count.
            ("adb shell am instrument -w -e class com.iosmaps.core.TextContractTest com.iosmaps.core.test/androidx.test.runner.AndroidJUnitRunner", "capture/text-contract-instrument.txt"),
            ("adb shell log -t coreci PHASE3_START; adb shell am instrument -w -e class com.iosmaps.core.GestureTest com.iosmaps.core.test/androidx.test.runner.AndroidJUnitRunner", "capture/s3-instrument.txt"),
        ],
        "tour": [
            ("python3 .github/scripts/core_airplane.py off capture/s4-airplane-off; adb shell input keyevent KEYCODE_WAKEUP; adb install -r iosmaps-core-gesture-test.apk", None),
            ("adb shell log -t coreci TOUR_START; adb shell am instrument -w -e class com.iosmaps.core.TourTest com.iosmaps.core.test/androidx.test.runner.AndroidJUnitRunner", "capture/s4-instrument.txt"),
        ],
    }
    try:
        for index, (name, commands) in enumerate(scenarios.items(), 1):
            try:
                # The Manhattan tour needs ~840-900 s on GitHub emulators (runs 49166305984 / 49199944395); 900 s cut a
                # tour whose app CPU had dropped, so the cap leaves headroom for runner variance. Job limit stays 60 min.
                for text, output in commands:
                    command(text, output, timeout=1200 if "am instrument" in text else 240)
                outcomes[name] = {"status": "success"}
            except (RuntimeError, subprocess.TimeoutExpired) as failure:
                outcomes[name] = {"status": "failure", "error": str(failure)}
            finally:
                try:
                    dump = command("adb logcat -d -v threadtime", timeout=60)
                    Path(f"capture/logcat{'' if index == 1 else index}.txt").write_bytes(dump)
                except RuntimeError as failure:
                    outcomes[name] = {"status": "failure", "error": str(failure)}
                Path("capture/collection.json").write_text(json.dumps(outcomes, indent=2) + "\n")
        # Export only explicitly named CI artifacts, never other private app files.
        names = command("adb shell run-as com.iosmaps.core ls files").decode().splitlines()
        for name in names:
            if name.startswith("tour-") and name.endswith(".png") and "/" not in name:
                Path("capture", name).write_bytes(command(f"adb exec-out run-as com.iosmaps.core cat files/{name}"))
        # Purpose: retain the bounded post-tour Java method sample alongside the already exported CPU/log evidence.
        # Invocation: after every scenario; Contract: exact test-owned filename only, no broad private-file export.
        # Verification: TourTest checks nonempty output; Actions retains capture even when later checks fail.
        if "tour-main-thread.trace" in names:
            Path("capture/tour-main-thread.trace").write_bytes(command(
                "adb exec-out run-as com.iosmaps.core cat files/tour-main-thread.trace"))
        subprocess.run("adb exec-out run-as com.iosmaps.core cat files/s3-map-missing.xml > capture/s3-map-missing.xml", shell=True)
        # Retain GestureTest's final untouched-map image beside its coverage/loss observations.
        for phase in ("LOADED", "PANNED", "ZOOMED_IN", "ZOOMED_OUT", "STRESSED", "STILL"):
            subprocess.run(["adb", "pull", f"/sdcard/Download/s3-PHASE3_{phase}.png", f"capture/s3-{phase}.png"], capture_output=True)
    finally:
        live.terminate()
        live.wait(timeout=15)
    return 1 if any(value["status"] != "success" for value in outcomes.values()) else 0


if __name__ == "__main__":
    raise SystemExit(collect())
