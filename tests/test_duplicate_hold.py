r"""A moving picture with still frames in between is evaluated once per new picture.

A source slower than the capture - a 59.94 fps video on a 119.88 Hz display,
a capture card, a player that presents every picture twice, the pointer
moving over a slow picture - gives the worker still frames between the new
ones. The still-picture hold waited for more than four still frames in a row
before keeping the result, so in a moving stream every one of those
in-between frames went through the network again: up to half of its time
on an input it had just seen. A still frame within two frames of a new one
now keeps the result; a stream that has really stopped still gets its
settling evaluations (test_still_capture_kept.py).

Checked on the worker with Desktop Duplication over a cover in the corner of
the primary monitor: its colour changes on every third frame sent while the
pointer moves every 10 ms (pointer-only updates: frames with no new picture).
Counted in frames, not in seconds: at a fixed 12 changes a second a quiet
desktop left five or six still frames between them - a stopped stream to the
worker, which settles it on purpose - and the test passed only while something
else moved on the screen.
With NS_PHASE=1 counts, the evaluations stay close to the new pictures (at
most 1.5 per fresh source), where before they were several per picture.
The cover shows briefly and the pointer is put back where it was.

Run:  runtime\python.exe tests\test_duplicate_hold.py
"""
import ctypes
import os
import re
import sys
import threading
import time
from ctypes import wintypes
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import numpy as np  # noqa: E402

from offscreen_target import Target  # noqa: E402
from paths import WORKER_EXE  # noqa: E402

GW, GH = 160, 90
PERIOD = 3          # one new picture, then two frames without one


def _counts(logs, start):
    fresh = ev = pr = 0
    for line in logs[start:]:
        m = re.search(r"activity [0-9.]+s: .*?fresh-source=(\d+) evaluated=(\d+) "
                      r".*?processed=(\d+)", line)
        if m:
            fresh += int(m.group(1))
            ev += int(m.group(2))
            pr += int(m.group(3))
    return fresh, ev, pr


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    user32 = ctypes.windll.user32
    user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    os.environ["NS_WINDOW_POS"] = "-30000,-30000"
    os.environ["NS_HDR"] = "0"
    os.environ["NS_PHASE"] = "1"
    from pipeline import shutdown_worker, start_worker
    from protocol import send_dda, send_frame, send_motion_size
    from settings_io import PROFILES

    failures: list = []
    sw, sh = user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)
    saved = wintypes.POINT()
    user32.GetCursorPos(ctypes.byref(saved))
    cover = Target(640, 360, name="NsDuplicateHold", cover=True)
    worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), 640, 360, 2,
                                              0, 0, None)
    os.environ.pop("NS_PHASE", None)
    motion = np.zeros((GH, GW, 2), np.float16)
    moving = threading.Event()
    moving.set()

    def pointer():
        k = 0
        while moving.is_set():
            k += 1
            user32.SetCursorPos(900 + (k % 40) * 3, 500 + (k % 23) * 2)
            time.sleep(0.01)

    counts = (0, 0, 0)
    try:
        send_dda(worker, sw, sh)
        reader.wait_dack(15)
        send_motion_size(worker, GW, GH)
        reader.wait_mack(10)
        threading.Thread(target=pointer, daemon=True).start()
        i = 0
        start = None
        t0 = time.perf_counter()
        colours = [(0x2020D0, 0x20B020, 0xD02020, 0x808080),
                   (0x20D0D0, 0xB02020, 0x2020D0, 0x404040)]
        while time.perf_counter() - t0 < 9.0:
            now = time.perf_counter()
            if i % PERIOD == 0:
                cover.set_bars(colours[i // PERIOD % 2])
                user32.SetWindowPos(cover.hwnd, -1, 0, 0, 0, 0, 0x0002 | 0x0001 | 0x0010)
            if start is None and now - t0 > 2.5:
                start = len(logs)
            send_frame(worker, i, None, motion, i == 0, i, no_color=True, motion_small=True)
            reader.recv(i, timeout=10.0)
            i += 1
        time.sleep(2.3)
        counts = _counts(logs, start or 0)
    except Exception as exc:  # noqa: BLE001 - reported
        failures.append(f"the run raised {type(exc).__name__}: {exc}")
    finally:
        moving.clear()
        shutdown_worker(worker, stop)
        cover.close()
        user32.SetCursorPos(saved.x, saved.y)
    fresh, ev, pr = counts
    print(f"    {pr} frames processed, {fresh} new pictures, {ev} evaluated "
          f"({ev / max(1, fresh):.2f} per new picture)")
    if fresh < 30 or pr < fresh * 1.5:
        failures.append(f"the run did not give a stream with still frames in it ({fresh} new "
                        f"of {pr}) - the check proves nothing")
    elif ev > fresh * 1.5:
        failures.append(f"a moving stream with still frames in it was evaluated {ev} times "
                        f"for {fresh} new pictures")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: still frames inside a moving stream keep the result; only new pictures "
          "are evaluated")
    return 0


if __name__ == "__main__":
    sys.exit(main())
