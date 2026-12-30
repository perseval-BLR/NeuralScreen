r"""Frame Generation with the HDR switch on keeps the right output format.

DLSS-G takes HDR as 10-bit PQ, ordinary HDR goes out as FP16 scRGB, and an SDR
desktop as 8 bits. Three ways the choice went wrong:

* Windows HDR off on a 10-bit display. The capture comes as FP16 there too, and
  that alone counted as HDR: an SDR picture was encoded as PQ for an SDR desktop
  (wrong brightness), or the worker ended (exit 9) where Windows refuses PQ;
* a display that says HDR but refuses the PQ colour space: the refusal was
  remembered as done, so the first frame ended the worker. FG goes off instead,
  and the picture stays;
* a refused multiplier: the one frame between two attempts was presented as
  scRGB, so the swap chain changed format twice, a flash each.

The displays are played by the worker's test stages (deep-sdr-capture,
hdr-display, hdr-space), so this runs on any monitor. The first case also compares the
frame handed to the screen with the picture in the window (NS_FG_DUMP).
Shows nothing: windows are ghosts, off every monitor. Needs an RTX GPU with
DLSS-G.

Run:  runtime\python.exe tests\test_fg_hdr_formats.py
"""
import ctypes
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import numpy as np  # noqa: E402

from paths import WORKER_EXE  # noqa: E402
from test_fg_motion import H, Panning, W  # noqa: E402

GW, GH = 320, 180


def _run(stage: str, multiplier: int, dump=None, seconds: float = 3.0):
    """(alive, log lines) of an FG run on a panning picture."""
    from pipeline import shutdown_worker, start_worker
    from protocol import send_frame, send_motion_size, send_wgc, send_window
    from settings_io import PROFILES
    os.environ["NS_TEST_FAIL_STAGE"] = stage
    if dump is not None:
        os.environ["NS_FG_DUMP"] = str(dump)
    target = Panning(W, H, name="NsFgHdr", ghost=True)
    worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), W, H, 2, 0, 0, None)
    os.environ.pop("NS_TEST_FAIL_STAGE", None)
    os.environ.pop("NS_FG_DUMP", None)
    motion = np.zeros((GH, GW, 2), np.float16)
    alive = False
    try:
        send_wgc(worker, target.hwnd)
        reader.wait_wgak(15)
        send_motion_size(worker, GW, GH)
        reader.wait_mack(10)
        send_window(worker, W, H)
        reader.wait_wack(10)
        target.animate_interval = 1.0 / 30.0
        target.animate = True
        index, end = 0, time.perf_counter() + seconds
        while time.perf_counter() < end:
            send_frame(worker, index, None, motion, index == 0, index, no_color=True,
                       motion_small=True, bypass=True, worker_scene=True,
                       frame_generation=True, frame_multiplier=multiplier)
            reader.recv(index, timeout=10.0)
            index += 1
            time.sleep(1 / 120)
        alive = worker.poll() is None
    except Exception as exc:  # noqa: BLE001 - the caller judges
        time.sleep(0.5)
        print(f"    {stage}: {type(exc).__name__}: {exc} (exit {worker.poll()})")
    finally:
        shutdown_worker(worker, stop)
        target.close()
    return alive, [str(ln) for ln in logs]


def _formats(log: list) -> list:
    return [ln.split("presentation=")[1] for ln in log if "[hdr] presentation=" in ln]


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    os.environ.update(NS_WINDOW_POS="-30000,-30000", NS_NR_SMALL="0", NS_HDR="1")
    failures: list = []

    # 1. A 10-bit SDR desktop.
    dump = Path(tempfile.mkdtemp(prefix="ns-fg-hdr-"))
    try:
        alive, log = _run("deep-sdr-capture", 2, dump)
        if not any("[fg] 2x enabled" in ln for ln in log):
            if any("[fg] CreateFeature failed" in ln or "load failed" in ln for ln in log):
                print("SKIP: no DLSS-G on this GPU")
                return 0
            failures.append("10-bit SDR: Frame Generation never started")
        if not any("capture format 10 " in ln for ln in log):
            failures.append("10-bit SDR: the capture was not FP16 - nothing was tested")
        if not alive:
            failures.append("10-bit SDR: the worker ended")
        if any("PQ" in f or "scRGB" in f for f in _formats(log)):
            failures.append(f"10-bit SDR: an SDR desktop got {_formats(log)}")
        raw = dump / "fg-30-0.raw"
        if raw.is_file() and raw.stat().st_size == W * H * 4:
            shown = np.fromfile(raw, np.uint8).reshape(H, W, 4)[..., :3].mean()
            meant = Panning.picture[..., :3].mean()
            print(f"    10-bit SDR: mean level {shown:.0f} shown, {meant:.0f} in the window")
            if abs(shown - meant) > 3:
                failures.append(f"10-bit SDR: the picture is at {shown:.0f}, not {meant:.0f}")
        elif alive:
            failures.append("10-bit SDR: no 8-bit frame was handed to the screen")
    finally:
        shutil.rmtree(dump, ignore_errors=True)

    # 2. An HDR display that refuses PQ: FG goes, the HDR picture stays.
    alive, log = _run("hdr-display,hdr-space", 2)
    print(f"    HDR, PQ refused: formats {_formats(log)}")
    if not alive:
        failures.append("HDR, PQ refused: the worker ended")
    if not any("[fg] presenter failed: the display refuses HDR10" in ln for ln in log):
        failures.append("HDR, PQ refused: nothing says why Frame Generation is off")

    # 3. A refused multiplier, where this machine takes PQ at all.
    alive, log = _run("hdr-display,fg-alloc", 4)
    if any("unsupported" in ln for ln in log):
        print("    (this display takes no PQ - the refused multiplier is not checked)")
    else:
        formats = _formats(log)
        print(f"    HDR, 4x refused once: formats {formats}")
        if not any("[fg] 3x enabled" in ln for ln in log):
            failures.append("HDR, 4x refused: FG did not come back at 3x")
        if len(formats) != 1:
            failures.append(f"HDR, 4x refused: the output changed format {len(formats)} times: {formats}")
        if not alive:
            failures.append("HDR, 4x refused: the worker ended")
    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("PASS: Frame Generation keeps the output format the display is in")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
