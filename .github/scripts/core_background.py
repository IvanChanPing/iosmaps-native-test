#!/usr/bin/env python3
"""core_background.py <prefix> — CI helper for .github/workflows/core-app.yml (iOS Maps Core).

Presses the Home key the way a user does, then confirms the system really moved com.iosmaps.core out of focus by
reading the window focus line (read-only `dumpsys window`). Up to 3 presses, 10 s each.
Why: in run 48581033162 one Home press was not acted on (the following `am start` reported the activity was still the
top-most instance), so the resume check failed for a harness reason. This makes that case a visible harness failure.
Root cause of that run (logcat 15:37:27.128 WindowManager): "Not going home because user setup is in progress." — the
emulator's first-boot setup flag was not set yet ~90 s after boot (in run 48574781972 it was). So before pressing, this
waits (read-only `settings get secure user_setup_complete`, nothing is written) up to 180 s for setup to finish.
Saves <prefix>.txt (setup wait + one line per press with the focus line seen). Exit 1 if setup never completes or the
app still has focus after 3 presses.
"""
import subprocess
import sys
import time

PACKAGE = "com.iosmaps.core"


def focus():
    out = subprocess.run(["adb", "shell", "dumpsys", "window"], capture_output=True, text=True).stdout
    return " | ".join(line.strip() for line in out.splitlines() if "mCurrentFocus" in line)


def main():
    prefix = sys.argv[1]
    lines = []
    ok = False
    setup = ""
    for second in range(180):
        setup = subprocess.run(["adb", "shell", "settings", "get", "secure", "user_setup_complete"],
                               capture_output=True, text=True).stdout.strip()
        if setup == "1":
            break
        time.sleep(1)
    lines.append(f"user_setup_complete={setup} after {second} s")
    if setup != "1":
        with open(prefix + ".txt", "w") as f:
            f.write("\n".join(lines) + "\n")
        print("\n".join(lines))
        print("harness: device setup never completed; Android ignores Home until it does")
        return 1
    for press in range(1, 4):
        subprocess.run(["adb", "shell", "input", "keyevent", "KEYCODE_HOME"])
        seen = ""
        for _ in range(10):
            time.sleep(1)
            seen = focus()
            if "mCurrentFocus=Window{" in seen and PACKAGE not in seen:
                ok = True
                break
        lines.append(f"press {press}: {'left focus' if ok else 'still focused'}: {seen}")
        if ok:
            break
    with open(prefix + ".txt", "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    if not ok:
        print("harness: app still in front after 3 Home presses")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
