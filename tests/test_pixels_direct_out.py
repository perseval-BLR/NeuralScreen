"""Pixels go straight into the result section, and they are the right pixels.

A frame that asks for its pixels (a screenshot, a CPU-recorded frame, the
converter) was read back from the GPU into a vector of the worker's own and
then copied once more into the client's result section (OUTS) - one
full-frame memcpy too many, 33 MB at 4K. The rows now go from the readback
straight into the section, bracketed by its sequence word.

Checked on the real worker on the colour-through-shared-memory path with NR
off, so the answer must be the input itself: a different picture per frame,
asked for through the result section and through the pipe (no section), each
comes back exactly as it was sent - and frames that do not ask for pixels in
between change nothing.

Run:  runtime\\python.exe tests\\test_pixels_direct_out.py
"""
import os
import sys
from pathlib import Path

import numpy as np

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from paths import WORKER_EXE  # noqa: E402

W, H = 640, 360


def _picture(i: int) -> np.ndarray:
    yy, xx = np.indices((H, W))
    rgba = np.empty((H, W, 4), np.uint8)
    rgba[..., 0] = (xx * 255 // (W - 1) + i * 17) % 256
    rgba[..., 1] = (yy * 255 // (H - 1) + i * 31) % 256
    rgba[..., 2] = (i * 53) % 256
    rgba[..., 3] = 255
    return rgba


def _run(with_out: bool, failures: list) -> int:
    from pipeline import shutdown_worker, start_worker
    from protocol import SharedFrameBuffer, send_frame, send_out
    from settings_io import PROFILES
    label = "result section" if with_out else "pipe"
    shm = SharedFrameBuffer(W, H)
    worker, logs, reader, stop = start_worker(dict(PROFILES["Natural"]), W, H, 2, 0, 0, shm)
    motion = np.zeros((H, W, 2), np.float16)
    checked = 0
    try:
        if with_out:
            shm.open_out(W, H)
            send_out(worker, W, H, shm.out_name)
            reader.wait_oak(10)
        for i in range(24):
            pic = _picture(i)
            want = i % 3 == 2
            send_frame(worker, i, pic, motion, i == 0, i, shm=shm, bypass=True,
                       want_pixels=want)
            got = reader.recv(i, timeout=15.0)
            if not want:
                continue
            if got is None or got.shape != (H, W, 4):
                failures.append(f"{label}: frame {i} came back as "
                                f"{None if got is None else got.shape}")
                continue
            diff = int(np.abs(got[..., :3].astype(int) - pic[..., :3].astype(int)).max())
            if diff:
                failures.append(f"{label}: frame {i} differs from its input by up to {diff}")
            checked += 1
    except Exception as exc:  # noqa: BLE001 - reported
        failures.append(f"{label}: the run raised {type(exc).__name__}: {exc}")
    finally:
        shutdown_worker(worker, stop)
        shm.close()
    print(f"    {label}: {checked} pictures checked")
    return checked


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    os.environ["NS_HDR"] = "0"
    os.environ["NS_NR_SMALL"] = "0"
    failures: list = []
    n_out = _run(True, failures)
    n_pipe = _run(False, failures)
    if n_out < 8 or n_pipe < 8:
        failures.append(f"too few pictures checked ({n_out} / {n_pipe})")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: pixels written straight into the result section are the frame's own, "
          "as through the pipe")
    return 0


if __name__ == "__main__":
    sys.exit(main())
