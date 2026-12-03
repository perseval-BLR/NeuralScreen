r"""A moving picture handed over twice is evaluated once per new picture.

A source slower than the capture - a 59.94 fps video on a 119.88 Hz display,
a capture card, a window that repaints at 30 fps while the loop runs at 100 -
gives the worker a still frame between every two new ones. The still-picture
hold waited for more than four still frames in a row before keeping the
result, so in a moving stream every one of those in-between frames was
evaluated again: up to half the network's time on an input it had just seen.
A still frame within two frames of a new one now keeps the result; a stream
that has really stopped still gets its settling evaluations.

Checked on the worker in one-window mode with NS_PHASE=1 counts: a ghost
window repainting 30 times a second while frames are asked for ~100 times a
second - the evaluations stay close to the new pictures (at most 1.3 per
fresh source); and the existing still/repaint/parameter behaviour is
test_still_capture_kept.py's.

Run:  runtime\\python.exe tests\\test_duplicate_hold.py
"""
import ctypes
import os
import re
import sys
import time
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import numpy as np  # noqa: E402

from offscreen_target import Target  # noqa: E402
from paths import WORKER_EXE  # noqa: E402

W, H = 640, 360
GW, GH = 160, 90


def _counts(logs, start):
    fresh = ev = pr = 0
    for line in logs[start:]:
        m = re.search(r"activity [0-9.]+s: .*?fresh-source=(\d+) evaluated=(\d+) .*?processed=(\d+)",
                      line)
        if m:
            fresh += int(m.group(1))
            ev += int(m.group(2))
            pr += int(m.group(3))
    return fresh, ev, pr


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    os.environ["NS_WINDOW_POS"] = "-30000,-30000"
    os.environ["NS_NR_SMALL"] = "0"
    os.environ["NS_HDR"] = "0"
    os.environ["NS_PHASE"] = "1"
    from pipeline import shutdown_worker, start_worker
    from protocol import send_frame, send_motion_size, send_wgc, send_window
    from settings_io import PROFILES

    failures: list = []
    target = Target(W, H, name="NsDuplicateHold", ghost=True)
    worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), W, H, 2, 0, 0, None)
    os.environ.pop("NS_PHASE", None)
    motion = np.zeros((GH, GW, 2), np.float16)
    counts = (0, 0, 0)
    try:
        send_wgc(worker, target.hwnd)
        reader.wait_wgak(15)
        send_motion_size(worker, GW, GH)
        reader.wait_mack(10)
        send_window(worker, W, H)
        reader.wait_wack(10)
        target.animate_interval = 1.0 / 30.0
        target.animate = True
        i = 0
        start = None
        t0 = time.perf_counter()
        while time.perf_counter() - t0 < 9.0:
            if start is None and time.perf_counter() - t0 > 2.5:
                start = len(logs)
            send_frame(worker, i, None, motion, i == 0, i, no_color=True, motion_small=True)
            reader.recv(i, timeout=10.0)
            i += 1
            time.sleep(0.008)
        time.sleep(2.3)
        counts = _counts(logs, start or 0)
    except Exception as exc:
        failures.append(f"the run raised {type(exc).__name__}: {exc}")
    finally:
        target.animate = False
        shutdown_worker(worker, stop)
        target.close()
    fresh, ev, pr = counts
    print(f"    {pr} frames processed, {fresh} new pictures, {ev} evaluated "
          f"({ev / max(1, fresh):.2f} per new picture)")
    if fresh < 60 or pr < fresh * 1.5:
        failures.append(f"the run did not give a stream with duplicates ({fresh} new of "
                        f"{pr}) - the check proves nothing")
    elif ev > fresh * 1.3:
        failures.append(f"a moving stream with duplicates was evaluated {ev} times for "
                        f"{fresh} new pictures")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: duplicates inside a moving stream keep the result; only new pictures "
          "are evaluated")
    return 0


if __name__ == "__main__":
    sys.exit(main())
