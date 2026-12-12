r"""A stalled program cannot leave a frozen picture over everything (#195, #198).

Two ways out, both for a client whose main loop has stopped (an overloaded
GPU, a hang):

* the worker: when no message has come from the client for a while, it hides
  its topmost picture by itself, and shows it again once the client speaks -
  after the next Present, never with a frame from before the silence;
* the client: the quit hotkey is received on its own thread but carried out
  by the main loop; a quit the loop has not taken within QUIT_GRACE_S ends
  the process from the hotkey thread - after the emergency cleanup (frames of
  game windows, the tray icon), and not while a worker is starting (a long
  wait, not a hang). A quit the loop did take is left to the orderly
  shutdown.

Checked on the real worker with its own picture window (off-screen) and the
wait pinned to 1 s (NS_CLIENT_WATCHDOG_MS), and on the real HotkeyController
in a child process with the grace shortened.

Run:  runtime\python.exe tests\test_client_silence.py
"""
import ctypes
import os
import subprocess
import sys
import textwrap
import time
from ctypes import wintypes
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import numpy as np  # noqa: E402

from paths import WORKER_EXE  # noqa: E402

W, H = 640, 360
user32 = ctypes.windll.user32
EnumProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)


def _visible_windows(pid: int) -> int:
    found = []

    def cb(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True
    user32.EnumWindows(EnumProc(cb), 0)
    return len(found)


def _worker_part(failures: list) -> None:
    from offscreen_target import Target
    from pipeline import shutdown_worker, start_worker
    from protocol import send_frame, send_motion_size, send_wgc, send_window
    from settings_io import PROFILES

    os.environ["NS_WINDOW_POS"] = "-30000,-30000"
    os.environ["NS_HDR"] = "0"
    os.environ["NS_CLIENT_WATCHDOG_MS"] = "1000"
    target = Target(W, H, name="NsSilence", ghost=True)
    target.animate_interval = 1.0 / 30.0
    target.animate = True
    try:
        worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), W, H, 2, 0, 0, None)
    finally:
        os.environ.pop("NS_CLIENT_WATCHDOG_MS", None)
    motion = np.zeros((90, 160, 2), np.float16)
    seen = {}
    i = 0

    def frames(seconds: float) -> None:
        nonlocal i
        end = time.perf_counter() + seconds
        while time.perf_counter() < end:
            send_frame(worker, i, None, motion, i == 0, i, no_color=True, motion_small=True)
            reader.recv(i, timeout=10.0)
            i += 1

    try:
        send_wgc(worker, target.hwnd)
        reader.wait_wgak(15)
        send_motion_size(worker, 160, 90)
        reader.wait_mack(10)
        send_window(worker, W, H)
        reader.wait_wack(10)
        frames(1.5)
        seen["talking"] = _visible_windows(worker.pid)
        time.sleep(2.0)                      # the client falls silent
        seen["silent"] = _visible_windows(worker.pid)
        frames(1.0)
        seen["back"] = _visible_windows(worker.pid)
    except Exception as exc:  # noqa: BLE001 - reported
        failures.append(f"the worker run failed: {type(exc).__name__}: {exc}")
    finally:
        shutdown_worker(worker, stop)
        target.close()
    text = "\n".join(str(x) for x in logs)
    print(f"    visible worker windows: talking {seen.get('talking')}, "
          f"silent {seen.get('silent')}, back {seen.get('back')}")
    if not seen.get("talking"):
        failures.append("the worker never showed its picture - the check proves nothing")
        return
    if "client has been silent" not in text or seen.get("silent"):
        failures.append("a silent client left the worker's picture on screen")
    if "client speaks again" not in text or not seen.get("back"):
        failures.append("the picture did not come back once the client spoke again")


QUIT_CHILD = textwrap.dedent(r"""
    import queue, sys, time
    sys.path.insert(0, sys.argv[1])
    import hotkeys
    hotkeys.QUIT_GRACE_S = 0.5
    mode = sys.argv[2]
    hk = hotkeys.HotkeyController(queue.Queue())
    hk.emergency_cleanup = lambda: print("CLEANUP", flush=True)
    if mode == "busy":
        with hotkeys.long_wait():
            hk._deliver("quit", time.monotonic())
            time.sleep(1.5)            # a worker start: no exit meanwhile
            print("survived the long wait", flush=True)
        time.sleep(2.0)
    else:
        hk._deliver("quit", time.monotonic())
        if mode == "taken":
            hk.quit_taken.set()
        time.sleep(2.0)
    print("still running")
    sys.exit(0)
""")


def _quit_part(failures: list) -> None:
    app = str(BASE / "app")
    for mode, want_code in (("stalled", 3), ("taken", 0), ("busy", 3)):
        t0 = time.perf_counter()
        proc = subprocess.run([sys.executable, "-c", QUIT_CHILD, app, mode],
                              capture_output=True, text=True, timeout=30)
        took = time.perf_counter() - t0
        out = proc.stdout + proc.stderr
        print(f"    quit {mode}: exit {proc.returncode} after {took:.1f} s")
        if proc.returncode != want_code:
            failures.append(f"quit ({mode}) ended with code {proc.returncode}, expected "
                            f"{want_code}: {out.strip()[-200:]}")
        if want_code == 3 and "CLEANUP" not in out:
            failures.append(f"quit ({mode}): the hard exit skipped the emergency cleanup "
                            f"(frames of game windows, the tray icon)")
        if want_code == 0 and "CLEANUP" in out:
            failures.append("a quit the main loop took ran the emergency cleanup")
        if mode == "busy" and "survived the long wait" not in out:
            failures.append("a quit pressed while a worker was starting ended the program "
                            "before the start was done")


def main() -> int:
    failures: list = []
    _quit_part(failures)
    if WORKER_EXE.is_file():
        _worker_part(failures)
    else:
        print("    worker part skipped: native/nvngx.dll is not built")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: a silent client gets its frozen picture hidden, and a quit the main loop "
          "cannot take still ends the program")
    return 0


if __name__ == "__main__":
    sys.exit(main())
