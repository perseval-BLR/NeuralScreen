r"""A film's generated frames all reach the screen, evenly spaced (#203).

The report: a 24 fps film in the browser, FG on, "no frame generation to be
seen". The log had the reason: at x4 about 79 frames a second were shown, not
96, and at x6 about 91. Two things lost them:

* the presenter's waits between frames were a condition variable's, rounded to
  the system timer (up to 15.6 ms against a 10 ms step), so the next frame's
  turn had passed by the time it woke, and that frame was dropped as late;
* the step was the source's LAST gap. A player on a 60 Hz clock shows a film
  as 50 and 33 ms in turn, so every second slot was planned too long and the
  next picture cut it short.

Checked here:

1. the arithmetic (native/fg_pace.h, built into a small driver): the slots of
   a 50/33 ms source start evenly, no picture waits longer than the limit, one
   stutter does not change the step and a new rate does. Skipped without MSVC;
2. the worker itself, NR off, a window repainted at 50/33 ms: at least 93% of
   the generated frames are shown (78% before), at the highest step up to x4
   that the display has room for.

Shows nothing: the worker's window is off every monitor and the target is a
ghost (tests/offscreen_target.py). Needs an RTX GPU with DLSS-G for part 2.

Run:  runtime\python.exe tests\test_fg_cadence.py
"""
import ctypes
import os
import subprocess
import sys
import tempfile
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from paths import WORKER_EXE  # noqa: E402

FILM = (3 / 60, 2 / 60)
FILM_FPS = 24.0


def _arithmetic(failures) -> None:
    from test_scene_cut import _vcvars
    vcvars = _vcvars()
    if vcvars is None:
        print("    (MSVC not found - the pacing arithmetic is skipped)")
        return
    with tempfile.TemporaryDirectory(prefix="ns-pace-") as scratch:
        exe = Path(scratch) / "fg_pace_check.exe"
        cmd = (f'"{vcvars}" >nul && cl /nologo /O2 /EHsc /W3 /std:c++17 '
               f'"{BASE / "tests" / "fg_pace_check.cpp"}" /Fe:"{exe}" /Fo:"{scratch}\\\\"')
        built = subprocess.run('cmd /d /s /c "' + cmd + '"', capture_output=True,
                               text=True, encoding="cp866", errors="replace", timeout=300)
        if built.returncode != 0 or not exe.is_file():
            failures.append("native/fg_pace.h does not compile: " + " ".join(
                ln for ln in (built.stdout + built.stderr).splitlines()
                if "error" in ln.lower())[:400])
            return
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        for line in ran.stdout.splitlines():
            if line.startswith("FAIL: "):
                failures.append(line[6:])
            else:
                print("    " + line)
        if ran.returncode not in (0, 1):
            failures.append(f"the pacing driver ended with {ran.returncode}")


def _worker(failures) -> bool:
    """True when the desktop left nothing to judge by."""
    import test_fg_fresh_frames as fresh
    from fg_auto import best_multiplier
    from offscreen_target import Target
    from protocol import send_frame, send_motion_size, send_wgc, send_window
    from settings_io import PROFILES

    import offscreen_target as win    # the handles' types are declared there
    dc = win.user32.GetDC(None)
    refresh = ctypes.WinDLL("gdi32").GetDeviceCaps(ctypes.c_void_p(dc), 116)  # VREFRESH
    win.user32.ReleaseDC(None, dc)
    # Room to spare: what the display cannot show is dropped by design.
    step = best_multiplier(FILM_FPS, refresh * 0.85, 4)
    target = Target(fresh.W, fresh.H, name="NsFgCadence", ghost=True)
    session = fresh.Session(dict(PROFILES["Natural"]))
    session._send_frame = lambda *a, **k: send_frame(*a, **{**k, "frame_multiplier": step})
    try:
        send_wgc(session.worker, target.hwnd)
        session.reader.wait_wgak(15)
        send_motion_size(session.worker, fresh.GW, fresh.GH)
        session.reader.wait_mack(10)
        send_window(session.worker, fresh.W, fresh.H)
        session.reader.wait_wack(10)
        fresh.warm_up(session, target)
        target.animate_pattern = FILM
        target.animate = True
        # Something else on the desktop can cost a run its frames; the fault
        # this looks for lost them in every run (73-80% shown). Reports from
        # while the compositor held presents back are left out, and there is
        # one more run before calling it.
        for _attempt in (1, 2):
            _rate, lines = session.run_for(8.0)
            lines = fresh.judged(lines)
            if len(lines) < 2:
                planned = None
                continue
            shown, planned, late, superseded, *_rest = fresh.presenter_totals(lines)
            print(f"    a film at x{step} on a {refresh} Hz display: generated shown "
                  f"{shown} of {planned} (late {late}, superseded {superseded})")
            if planned >= 100 and shown >= 0.93 * planned:
                return False
        if planned is None:
            print("SKIP: the compositor held every present back - another program "
                  "has the GPU; nothing to judge the worker by")
        elif planned < 100:
            failures.append(f"only {planned} generated frames were planned - FG did not run")
        else:
            failures.append(f"{planned - shown} of {planned} generated frames of a film "
                            f"never reached the screen")
        return planned is None
    finally:
        if session.failed():
            failures.append("the FG presenter failed during the run")
        session.close()
        target.close()


def main() -> int:
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    os.environ.update(NS_WINDOW_POS="-30000,-30000", NS_NR_SMALL="0", NS_PHASE="1", NS_HDR="0")
    failures: list = []
    skipped = False
    _arithmetic(failures)
    if WORKER_EXE.is_file():
        try:
            skipped = _worker(failures)
        except Exception as exc:  # noqa: BLE001 - reported
            failures.append(f"the worker run failed: {type(exc).__name__}: {exc}")
    else:
        print("    native/nvngx.dll is not built - the worker part is skipped")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    if skipped:
        return 0
    print("OK: a film's generated frames reach the screen, evenly spaced")
    return 0


if __name__ == "__main__":
    sys.exit(main())
