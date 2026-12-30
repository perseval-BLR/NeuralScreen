r"""Generated frames show the movement in between, with FG Lite and without (#203).

The report: "the number is higher, but there is no frame generation to be
seen". FG Lite was on. DLSS-G's preset C places its frames by the motion field
it is given, and ours was handed over in the wrong unit, as good as zero: every
generated frame was the real one before it, the one after it, or a cross-fade
of the two. The counters were right - the frames were made and shown - so
nothing that counts frames could see it.

Checked here, on the pixels (NS_FG_DUMP): a textured picture pans at a film's
24 fps in a captured window, FG x4 runs on the worker's own optical flow, and
each generated frame has to sit at 1/4, 1/2 and 3/4 of the step:

* FG Lite with NR off at full size, and with NR on at half the work size, where
  the motion field is smaller than the picture;
* the full preset, NR off. It measures motion itself, which is why it worked
  through the wrong unit - and why only the picture can tell when it stops;
* the full preset on a fast pan. Its own motion search does not reach that far:
  without our vectors the frames were blurred double images, in the right place
  on average. So here each frame is also compared with the true picture, and
  has to be far closer to it than a plain cross-fade of the two real frames;
* the same pan of a dark picture. NR's motion field leaves out vectors where a
  picture changes little, and in the dark that is scattered pixels of a moving
  picture: Frame Generation was given a field full of holes and tore the frame
  there. The mean hides that, so the worst places are looked at.

Shows nothing: the worker's window is off every monitor and the target is a
ghost (tests/offscreen_target.py). Needs an RTX GPU with DLSS-G and NVOFA.

Run:  runtime\python.exe tests\test_fg_motion.py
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

import cv2  # noqa: E402
import numpy as np  # noqa: E402

import offscreen_target  # noqa: E402
from paths import WORKER_EXE  # noqa: E402

W, H = 1280, 720
GW, GH = 320, 180
STEP = 24          # px the picture moves per film frame
FAST = 96          # and in a fast pan
BLUR = 0.25        # the error allowed, as a share of a cross-fade's
TORN = 0.05        # and in the worst 1% of places, against its worst 1%
MULT = 4
TOLERANCE = 1.5    # px
ATTEMPTS = 3
ENV = {"NS_WINDOW_POS": "-30000,-30000", "NS_NR_SMALL": "0", "NS_HDR": "0",
       "NS_MOTION_BACKEND": "nvofa"}


def _texture(width: int, height: int) -> np.ndarray:
    """Soft noise at three sizes: something to match everywhere."""
    rng = np.random.default_rng(3)
    total = np.zeros((height, width, 3), np.float32)
    for cell, weight in ((64, .5), (24, .3), (8, .2)):
        grid = rng.random((height // cell + 2, width // cell + 2, 3), np.float32)
        total += weight * cv2.resize(grid, (width, height), interpolation=cv2.INTER_CUBIC)
    total -= total.min()
    return (total * (255.0 / total.max())).astype(np.uint8)


class _BitmapInfo(ctypes.Structure):
    _fields_ = [("size", ctypes.c_uint32), ("width", ctypes.c_int32),
                ("height", ctypes.c_int32), ("planes", ctypes.c_uint16),
                ("bits", ctypes.c_uint16), ("compression", ctypes.c_uint32),
                ("image", ctypes.c_uint32), ("ppm_x", ctypes.c_int32),
                ("ppm_y", ctypes.c_int32), ("used", ctypes.c_uint32),
                ("important", ctypes.c_uint32)]


class Panning(offscreen_target.Target):
    """The capture target with a picture that moves STEP px right per paint."""

    # The same picture twice, side by side: the pan wraps without a jump. A jump
    # is a scene cut, and FG rightly generates nothing across one.
    picture = np.tile(np.dstack([_texture(W, H), np.full((H, W), 255, np.uint8)]), (1, 2, 1))
    turns = 0
    step = STEP

    def darken(self):
        """A night scene: 5 to 30 of 255."""
        self.picture = self.picture.copy()
        self.picture[..., :3] = 5 + self.picture[..., :3] // 10

    def _paint(self):
        self.turns += 1
        x = (self.turns * self.step) % W
        view = np.ascontiguousarray(self.picture[:, W - x:2 * W - x])
        info = _BitmapInfo(40, W, -H, 1, 32, 0, 0, 0, 0, 0, 0)
        dc = offscreen_target.user32.GetDC(self.hwnd)
        offscreen_target.gdi32.SetDIBitsToDevice(
            ctypes.c_void_p(dc), 0, 0, W, H, 0, 0, 0, H,
            ctypes.c_void_p(view.ctypes.data), ctypes.byref(info), 0)
        offscreen_target.user32.ReleaseDC(self.hwnd, dc)


def _shift(real: np.ndarray, other: np.ndarray) -> float:
    a, b = (cv2.cvtColor(z[:, 300:-300, :3], cv2.COLOR_BGR2GRAY).astype(np.float32)
            for z in (real, other))
    window = cv2.createHanningWindow(a.shape[::-1], cv2.CV_32F)
    return cv2.phaseCorrelate(a, b, window)[0][0]


def _against_fade(real: np.ndarray, made: list, step: int) -> tuple:
    """The worst generated frame's error as a share of a cross-fade's: overall,
    and in the worst 1% of 16 px places. The pan wraps, so the true pictures are
    the real one rolled back."""
    def back(px):
        return np.roll(real[..., :3], -px, axis=1).astype(np.float32)
    inner = np.s_[:, step + 32:-(step + 32)]     # what enters at the edge is unknown to FG

    def places(a, b):
        off = np.abs(a - b).mean(axis=2)
        return cv2.resize(off, (off.shape[1] // 16, off.shape[0] // 16),
                          interpolation=cv2.INTER_AREA)
    worst = torn = 0.0
    for k, frame in enumerate(made, 1):
        true = back(step * (MULT - k) // MULT)[inner]
        fade = (back(step) * (1 - k / MULT) + back(0) * (k / MULT))[inner]
        ours, plain = places(frame[..., :3].astype(np.float32)[inner], true), places(fade, true)
        worst = max(worst, float(ours.mean() / plain.mean()))
        torn = max(torn, float(np.percentile(ours, 99) / np.percentile(plain, 99)))
    return worst, torn


def _run(label: str, work, nr: bool, lite: bool, step: int, dark: bool,
         failures: list) -> bool:
    """True when FG cannot run on this machine."""
    from pipeline import shutdown_worker, start_worker
    from protocol import (SharedFrameBuffer, send_frame, send_gray,
                          send_motion_size, send_wgc, send_window)
    from settings_io import PROFILES
    dump = Path(tempfile.mkdtemp(prefix="ns-fg-motion-"))
    before = {k: os.environ.get(k) for k in (*ENV, "NS_FG_DUMP")}
    os.environ.update(ENV, NS_FG_DUMP=str(dump))
    target = Panning(W, H, name="NsFgMotion", ghost=True)
    target.step = step
    if dark:
        target.darken()
    shm = SharedFrameBuffer(W, H)
    scaled = work != (W, H)
    try:
        worker, logs, reader, stop = start_worker(
            dict(PROFILES["Natural"]), *work, 2, W if scaled else 0, H if scaled else 0, shm)
        try:
            send_wgc(worker, target.hwnd)
            reader.wait_wgak(15)
            shm.open_gray(GW, GH)
            send_gray(worker, GW, GH, shm.gray_name)
            reader.wait_gak(10)
            send_motion_size(worker, GW, GH)
            reader.wait_mack(10)
            send_window(worker, W, H)
            reader.wait_wack(10)
            target.animate_pattern = (3 / 60, 2 / 60)
            target.animate = True
            motion = np.zeros((GH, GW, 2), np.float16)
            index, end = 0, time.perf_counter() + 15.0
            # The 30th slot is dumped: the real frame (0) and the generated ones.
            while time.perf_counter() < end and \
                    len(list(dump.glob("fg-30-*.raw"))) < MULT:
                send_frame(worker, index, None, motion, index == 0, index,
                           no_color=True, motion_small=True, bypass=not nr,
                           worker_scene=True, frame_generation=True,
                           frame_multiplier=MULT, fg_lite=lite)
                reader.recv(index, timeout=10.0)
                index += 1
                time.sleep(1 / 120)
        finally:
            shutdown_worker(worker, stop)
        log = list(logs)
        if any("[nvofa] unavailable" in ln or "[fg] CreateFeature failed" in ln
               for ln in log):
            return True
        if not any("[fg] 4x enabled" in ln and ("lite (preset C)" in ln) == lite
                   for ln in log):
            failures.append(f"{label}: this preset never started at 4x - nothing was tested")
            return False
        frames = [dump / f"fg-30-{k}.raw" for k in range(MULT)]
        if not all(p.is_file() and p.stat().st_size == W * H * 4 for p in frames):
            failures.append(f"{label}: the worker dumped no full set of frames")
            return False
        real, *made = (np.fromfile(p, np.uint8).reshape(H, W, 4) for p in frames)
        got = [_shift(real, z) for z in made]
        # A film frame the capture missed under load doubles the step; the
        # generated frames still have to divide whatever it was.
        wanted = [[-step * n * (1 - k / MULT) for k in range(1, MULT)] for n in (1, 2, 3)]
        off = min(max(abs(g - w) for g, w in zip(got, row)) for row in wanted)
        print(f"    {label}: generated frames at {[round(g, 1) for g in got]} px "
              f"from the new real one, wanted {wanted[0]}")
        if off > TOLERANCE:
            failures.append(f"{label}: the generated frames are not in between: "
                            f"{[round(g, 1) for g in got]} px, wanted {wanted[0]}")
        elif step == FAST:
            share, torn = _against_fade(real, made, step)
            print(f"      error {share:.2f} of a cross-fade's, in the worst places {torn:.2f}")
            if torn > TORN:
                failures.append(f"{label}: the generated frames are torn in places - "
                                f"{torn:.2f} of a cross-fade's error there, over {TORN}")
            if share > BLUR:
                failures.append(f"{label}: the generated frames are blurred doubles - "
                                f"{share:.2f} of a cross-fade's error, over {BLUR}")
        return False
    finally:
        target.close()
        shm.close()
        shutil.rmtree(dump, ignore_errors=True)
        for key, value in before.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    failures: list = []
    for label, work, nr, lite, step, dark in (
            ("FG Lite, NR off", (W, H), False, True, STEP, False),
            ("FG Lite, NR on, half work size", (W // 2, H // 2), True, True, STEP, False),
            ("FG, NR off", (W, H), False, False, STEP, False),
            ("FG, NR off, fast pan", (W, H), False, False, FAST, False),
            ("FG, NR off, fast pan in the dark", (W, H), False, False, FAST, True),
            ("FG Lite, NR off, fast pan in the dark", (W, H), False, True, FAST, True)):
        # One slot is looked at, and on a loaded machine the target's own paint
        # can come 100 ms late: FG rightly generates nothing across such a gap.
        # A preset that does not generate movement fails every time.
        for _attempt in range(ATTEMPTS):
            found: list = []
            if _run(label, work, nr, lite, step, dark, found):
                print("SKIP: no DLSS-G or no optical flow on this GPU")
                return 0
            if not found:
                break
        failures += found
    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("PASS: the generated frames show the movement in between")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
