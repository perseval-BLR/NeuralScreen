"""The bundled NR runtime 310.9.16 runs where it can, on the user's real path.

The GPU tests are calibrated on 310.8's model and run with NS_NR_NO_BYO=1
(run_tests pins it): 310.9.16's default model B is lighter, edits less and does
not lean on the motion vectors - test_motion_convention measured true/none/
flipped instability 0.783 / 0.757 / 0.808 on B against 0.712 / 0.967 / 1.291
on 310.8 (and on 310.9.16's model A, number for number). Those tests pin our
pipeline, not NVIDIA's model. This one covers the runtime users actually get,
without the pin:

1. the worker loads native\\libraries\\nvngx_dlssnr.dll, verified, version
   310.9.16 or newer, and logs the preset hint;
2. where the card creates the feature (RTX 50), the network changes the
   picture with the default preset (B) and with A;
3. where it does not (RTX 40 and older), it says so in the log - the start-up
   gate then falls back to 310.8 (test_byo_fallback); reported as SKIP.

Run:  runtime\\python.exe tests\\test_nr_runtime_new.py
"""
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

from main import (FRAME_FLAG_WANT_PIXELS, FRAME_FMT, FRAME_MAGIC,  # noqa: E402
                  HEADER_FMT, NATIVE_DIR, OUT_FMT, OUT_MAGIC, VIDEO_MAGIC,
                  WORKER_EXE)
from worker_reply import read_reply  # noqa: E402

W, H = 1280, 720
WARMUP = 8
FRAMES = 6
PARAMS = dict(style=1, auto_mask=1, intensity=1.0, local_tone=1.0,
              local_structure=1.0, skin_structure=-1.0)


def make_frame() -> np.ndarray:
    rng = np.random.default_rng(7)
    yy, xx = np.mgrid[0:H, 0:W]
    f = np.zeros((H, W, 4), dtype=np.uint8)
    base = ((xx * 5 + yy * 11) % 256).astype(np.uint8)
    f[..., 0] = base
    f[..., 1] = base // 2 + rng.integers(0, 64, (H, W), dtype=np.uint8)
    f[..., 2] = 255 - base
    f[..., 3] = 255
    return np.ascontiguousarray(f)


FRAME = make_frame()
BODY = FRAME.tobytes() + np.zeros((H, W, 2), dtype=np.float16).tobytes()


def read_exact(pipe, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = pipe.read(n - len(buf))
        if not chunk:
            raise EOFError("the worker closed stdout")
        buf += chunk
    return buf


def run(preset_hint: str) -> tuple[str, float | None]:
    """(worker log, mean |output - input| of the last frame, None if no frame)."""
    env = dict(os.environ, NS_NR_PRESET=preset_hint)
    env.pop("NS_NR_NO_BYO", None)
    env.pop("NS_NR_DLL", None)
    with tempfile.TemporaryFile() as err:
        proc = subprocess.Popen([str(WORKER_EXE), "--live"], cwd=str(NATIVE_DIR), env=env,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        diff = None
        try:
            proc.stdin.write(struct.pack(HEADER_FMT, VIDEO_MAGIC, W, H, WARMUP, 0, 0, 0,
                                         PARAMS["style"], PARAMS["auto_mask"], 0,
                                         PARAMS["intensity"], PARAMS["local_tone"],
                                         PARAMS["local_structure"], PARAMS["skin_structure"],
                                         W, H))
            proc.stdin.flush()
            time.sleep(2.0)
            out = None
            for i in range(FRAMES):
                proc.stdin.write(struct.pack(FRAME_FMT, FRAME_MAGIC, i, 1 if i == 0 else 0,
                                             FRAME_FLAG_WANT_PIXELS, i))
                proc.stdin.write(BODY)
                proc.stdin.flush()
                magic, _idx, ok, nbytes, _ngx, _pts = struct.unpack(
                    OUT_FMT, read_reply(proc.stdout, struct.calcsize(OUT_FMT)))
                if magic != OUT_MAGIC or not ok:
                    break
                if nbytes:
                    out = np.frombuffer(read_exact(proc.stdout, nbytes),
                                        dtype=np.uint8).reshape(H, W, 4)
            if out is not None:
                diff = float(np.abs(out[..., :3].astype(np.int16)
                                    - FRAME[..., :3].astype(np.int16)).mean())
        except (EOFError, OSError, struct.error):
            pass
        finally:
            try:
                proc.stdin.close()
            except Exception:
                pass
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except Exception:
                proc.kill()
        err.seek(0)
        return err.read().decode("utf-8", "replace"), diff


def main() -> int:
    if not WORKER_EXE.is_file():
        print(f"FAIL: worker not found: {WORKER_EXE}")
        return 1
    if not (NATIVE_DIR / "libraries" / "nvngx_dlssnr.dll").is_file():
        print("FAIL: native\\libraries\\nvngx_dlssnr.dll is not there - the release ships it")
        return 1
    failures = []
    for hint, name in (("0", "default (B)"), ("1", "A")):
        log, diff = run(hint)
        lines = log.splitlines()
        if not any("NR runtime from native\\libraries\\ (BYO, verified)" in ln for ln in lines):
            failures.append(f"{name}: the worker did not load the bundled 310.9.16: "
                            f"{[ln for ln in lines if '[pure]' in ln][:4]}")
            continue
        version = next((ln for ln in lines if "[pure] NR runtime 310." in ln), "")
        if "310.9.16" not in version or f"preset hint {hint}" not in version:
            failures.append(f"{name}: runtime line {version.strip()!r}")
        if any("feature 18 create failed" in ln for ln in lines):
            print(f"SKIP: 310.9.16 does not create the feature on this card - the start-up "
                  f"gate falls back to 310.8 here (test_byo_fallback)")
            return 0
        if not any("feature 18 ready" in ln for ln in lines):
            failures.append(f"{name}: no feature verdict in the log")
            continue
        print(f"    preset {name}: mean change {diff if diff is None else round(diff, 2)} of 255")
        if diff is None or diff < 1.0:
            failures.append(f"{name}: the network did not change the picture ({diff})")
    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("OK: 310.9.16 loads from native\\libraries\\ and edits the picture, B and A")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
