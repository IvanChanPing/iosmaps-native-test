#!/usr/bin/env python3
"""core_airplane.py on|off <prefix> — CI helper for .github/workflows/core-app.yml (iOS Maps Core recovery test).

Turns Airplane mode on or off the way a user does it: opens the Airplane-mode Settings screen, finds the
"Airplane mode" row in a uiautomator dump, taps it (its nearest clickable ancestor), then reads the resulting state
with the read-only `cmd connectivity airplane-mode` query. No settings are written by command (user's UI-first rule).
Leaves the Settings screen in front (the caller decides how to return to the app).
Saves <prefix>-ui.xml (screen dump used for the tap), <prefix>.png (screen after the tap), <prefix>.txt (state).
Exits 1 if the row is not found or the state did not reach the wanted value within 15 s.
"""
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ET


def run(*args, binary=False):
    r = subprocess.run(list(args), capture_output=True)
    return r.stdout if binary else r.stdout.decode(errors="replace").strip()


def state():
    return run("adb", "shell", "cmd", "connectivity", "airplane-mode")


def main():
    want, prefix = sys.argv[1], sys.argv[2]
    target = {"on": "enabled", "off": "disabled"}[want]
    before = state()
    run("adb", "shell", "am", "start", "-W", "-a", "android.settings.AIRPLANE_MODE_SETTINGS")
    tapped = None
    ui_deadline = time.monotonic() + 15  # preserve the full existing UI-settlement window before reporting a failure
    while time.monotonic() < ui_deadline:
        run("adb", "shell", "uiautomator", "dump", "/sdcard/core-ui.xml")
        xml = run("adb", "exec-out", "cat", "/sdcard/core-ui.xml", binary=True)
        with open(prefix + "-ui.xml", "wb") as f:
            f.write(xml)
        try:
            root = ET.fromstring(xml)
        except ET.ParseError:
            continue
        parent = {child: p for p in root.iter() for child in p}
        node = next((n for n in root.iter("node") if n.get("text", "").strip().lower() == "airplane mode"), None)
        if node is None:
            continue
        hit = node
        while hit is not None and hit.get("clickable") != "true":
            hit = parent.get(hit)
        hit = hit if hit is not None else node
        x1, y1, x2, y2 = map(int, re.findall(r"\d+", hit.get("bounds", "")))
        tapped = ((x1 + x2) // 2, (y1 + y2) // 2)
        if before != target:
            run("adb", "shell", "input", "tap", str(tapped[0]), str(tapped[1]))
        break
    # Purpose: the requested airplane flag is not completed radio teardown. CI48845612260 admitted HTTP200 before
    # CELLULAR101 disconnected. Invocation: after the real UI tap. Contract: read-only authoritative default-network
    # dumps, two separate settled observations, full15s window; no command changes a radio or bypasses its UI.
    # Verification: saved connectivity dump plus the unchanged required offline failure before sleep.
    after = before
    deadline = time.monotonic() + 15
    confirmed = 0
    network = "unknown"
    while time.monotonic() < deadline:
        after = state()
        dump = run("adb", "shell", "dumpsys", "connectivity")
        with open(prefix + "-connectivity.txt", "w") as f:
            f.write(dump)
        match = re.search(r"Active default network:\s*(none|\d+)", dump)
        if match is None:
            raise RuntimeError("ConnectivityService default-network receipt missing")
        network = match[1]
        confirmed = confirmed + 1 if after == target and (want == "off" or network == "none") else 0
        if confirmed >= 2:
            break
    with open(prefix + ".png", "wb") as f:
        f.write(run("adb", "exec-out", "screencap", "-p", binary=True))
    with open(prefix + ".txt", "w") as f:
        f.write(f"want={target} before={before} after={after} tapped={tapped} default_network={network} settled={confirmed}\n")
    print(f"airplane {want}: before={before} after={after} tapped={tapped}")
    if tapped is None:
        print("Airplane mode row not found in the Settings screen dump")
        return 1
    return 0 if after == target and confirmed >= 2 else 1


if __name__ == "__main__":
    sys.exit(main())
