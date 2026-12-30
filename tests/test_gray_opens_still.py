r"""The brightness channel may open over a window that stands still.

On the CPU motion path (no optical flow in the driver, motion_backend cpu,
NS_WORKER_SCENE=0) the client opens GRAY after the capture runs and asks CAP1
for a fresh picture before each frame. A capture taken before the channel
existed left the worker's "the gray is up to date" flag at no, and a still
window brings no later capture to change it: CAP1 read that as a failed update
and ended the worker (exit 10), over and over, until the window repainted.

Checked on the worker, one-window mode, a ghost target that does not repaint:
frames run, then GRAY opens, then CAP1 leads every frame -

* the worker lives and answers all of them;
* the channel holds the window's own brightness, not the zeros it opened with.

Run:  runtime\python.exe tests\test_gray_opens_still.py
"""
import ctypes
import os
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


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    os.environ.update(NS_WINDOW_POS="-30000,-30000", NS_NR_SMALL="0", NS_HDR="0")
    from pipeline import shutdown_worker, start_worker
    from protocol import (SharedFrameBuffer, prepare_capture, send_frame, send_gray,
                          send_motion_size, send_wgc, send_window)
    from settings_io import PROFILES

    failures: list = []
    target = Target(W, H, name="NsGrayStill", ghost=True)
    shm = SharedFrameBuffer(W, H)
    worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), W, H, 2, 0, 0, shm)
    motion = np.zeros((GH, GW, 2), np.float16)
    done = 0
    try:
        send_wgc(worker, target.hwnd)
        reader.wait_wgak(15)
        send_motion_size(worker, GW, GH)
        reader.wait_mack(10)
        send_window(worker, W, H)
        reader.wait_wack(10)
        target.repaint()
        for i in range(30):
            send_frame(worker, i, None, motion, i == 0, i, no_color=True,
                       motion_small=True, bypass=True)
            reader.recv(i, timeout=10.0)
        time.sleep(0.5)          # nothing repaints from here on
        shm.open_gray(GW, GH)
        send_gray(worker, GW, GH, shm.gray_name)
        reader.wait_gak(10)
        level = float(shm.read_gray().mean())
        for i in range(30, 60):
            prepare_capture(worker, reader, i, i)
            send_frame(worker, i, None, motion, False, i, no_color=True,
                       motion_small=True, bypass=True, prepared=True)
            reader.recv(i, timeout=10.0)
            done += 1
        print(f"    {done} frames behind CAP1 on a still window; the channel's mean is {level:.0f}")
        if level < 1.0:
            failures.append("the channel opened empty: the picture already captured is not in it")
    except Exception as exc:  # noqa: BLE001 - reported
        time.sleep(0.5)
        failures.append(f"the worker ended after {done} frames behind CAP1 "
                        f"(exit {worker.poll()}): {type(exc).__name__}: {exc}")
        failures += [ln for ln in list(logs)[-3:]]
    finally:
        shutdown_worker(worker, stop)
        target.close()
        shm.close()
    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("PASS: the brightness channel opens over a still window")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
