"""NS_GPU_WAIT_CAPTURE: the desktop capture with the copy waited for on the GPU.

An experiment, off by default. The D3D11 copy of the duplicated desktop was
waited for on the CPU before the D3D12 swizzle was even submitted - one
CPU<->GPU hand-off per captured frame (about 0.3-0.5 ms of the `dda(total)`
phase). With the switch the D3D12 queue waits for the copy itself, the
swizzle goes at once, and the duplication's frame is released only once the
swizzle's own wait has covered the copy (releasing before the copy ended let
the compositor overwrite the surface mid-copy).

Checked on the real worker with Desktop Duplication over a cover of four
coloured bars, NR off so the picture is the raw capture, with the switch and
without: every frame is answered, each bar comes back in its own colour, the
worker says the switch is on, and nothing fails.

The cover shows briefly on the primary monitor (tests/offscreen_target.py).

Run:  runtime\\python.exe tests\\test_gpu_wait_capture.py
"""
import ctypes
import os
import sys
import time
from pathlib import Path

import numpy as np

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import protocol as pipe  # noqa: E402
from offscreen_target import BARS, Target  # noqa: E402
from paths import WORKER_EXE  # noqa: E402

GW, GH = 160, 90


def _bars_rgb():
    # COLORREF 0x00BBGGRR -> (r, g, b); the last bar's low bits step per paint.
    return [((c & 0xFF), (c >> 8) & 0xFF, (c >> 16) & 0xFF) for c in BARS]


def _run(flag: bool, failures: list) -> None:
    from pipeline import shutdown_worker, start_worker
    from settings_io import PROFILES
    user32 = ctypes.windll.user32
    sw, sh = user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)
    label = "GPU wait" if flag else "CPU wait"
    if flag:
        os.environ["NS_GPU_WAIT_CAPTURE"] = "1"
    # The picture that comes back is the top-left 640x360 of the screen.
    cover = Target(640, 360, name=f"NsGpuWait{int(flag)}", cover=True)
    try:
        worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), 640, 360, 2,
                                                  0, 0, None)
    finally:
        os.environ.pop("NS_GPU_WAIT_CAPTURE", None)
    motion = np.zeros((GH, GW, 2), np.float16)
    answered = 0
    pictures = []
    try:
        pipe.send_dda(worker, sw, sh)
        reader.wait_dack(15)
        pipe.send_motion_size(worker, GW, GH)
        reader.wait_mack(10)
        for i in range(90):
            if i % 3 == 0:
                cover.repaint()
                user32.SetWindowPos(cover.hwnd, -1, 0, 0, 0, 0, 0x0002 | 0x0001)
            want = i >= 30 and i % 15 == 0
            pipe.send_frame(worker, i, None, motion, i == 0, i, no_color=True,
                            motion_small=True, bypass=True, want_pixels=want)
            got = reader.recv(i, timeout=10.0)
            answered += 1
            if want and got is not None and getattr(got, "size", 0):
                pictures.append(got)
            time.sleep(0.01)
    except Exception as exc:  # noqa: BLE001 - reported
        failures.append(f"{label}: the run raised {type(exc).__name__}: {exc}")
    finally:
        shutdown_worker(worker, stop)
        cover.close()
    text = "\n".join(str(x) for x in logs)
    said = "waited for on the GPU" in text
    worst = None
    for pic in pictures:
        h, w = pic.shape[:2]
        for k, (r, g, b) in enumerate(_bars_rgb()):
            patch = pic[h // 4:3 * h // 4, k * w // 4 + w // 16:(k + 1) * w // 4 - w // 16, :3]
            d = float(np.abs(patch.reshape(-1, 3).mean(0) - np.array([r, g, b])).max())
            worst = d if worst is None else max(worst, d)
    print(f"    {label}: {answered} frames answered, {len(pictures)} pictures, worst bar "
          f"colour error {worst if worst is None else round(worst, 1)}")
    if answered < 90:
        failures.append(f"{label}: only {answered} of 90 frames answered")
    if not pictures:
        failures.append(f"{label}: no picture came back")
    elif worst > 12:
        failures.append(f"{label}: a bar came back in the wrong colour (off by {worst:.0f})")
    if flag and not said:
        failures.append("the worker never said the copy is waited for on the GPU")
    if not flag and said:
        failures.append("the GPU wait was on without the switch")
    bad = [ln for ln in text.splitlines() if "fence timeout" in ln or "swizzle" in ln and "fail" in ln]
    if bad:
        failures.append(f"{label}: " + "; ".join(bad[-3:]))


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    os.environ["NS_WINDOW_POS"] = "-30000,-30000"
    os.environ["NS_HDR"] = "0"
    failures: list = []
    _run(False, failures)
    _run(True, failures)
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: the desktop capture is right with the copy waited for on the GPU, "
          "and the switch is off unless asked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
