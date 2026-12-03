r"""NS_NR_INTERVAL: the network on every Nth frame, its edit carried in between.

An experiment, off by default (the idea of the optiscaler-dlss5 mod: model
every N frames, the cached edit reprojected along the motion). Between the
network's frames the stabilizer carries the last edit along the motion and
fades it where the input no longer matches what it was made for; the native
picture underneath is never delayed.

Checked on the real worker in Boost with known motion (tests/nr_motion_harness.py),
interval 3 against the network on every frame, on the same frames:

* exact vectors (a moving object): the edit keeps at least 80% of its
  strength on the moving content, and the output's warp error grows by no
  more than half - the carried edit moves with the object;
* wrong (zero) vectors on the moving object: the carry fades instead of
  ghosting - the output's warp error stays within 1.5x;
* the worker says the interval is on.

Run:  runtime\python.exe tests\test_nr_interval.py
"""
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import nr_motion_harness as hz  # noqa: E402
from paths import WORKER_EXE  # noqa: E402

FRAMES = 30


def _metrics(variant: str, interval: str):
    scene = hz.make_scene("object", FRAMES, seed=1)
    run = hz.run_worker(scene, variant, FRAMES, env={"NS_NR_INTERVAL": interval})
    if not run.ok:
        raise RuntimeError(f"object/{variant} interval {interval}: {run.error}")
    return hz.stability_metrics(scene, run.outputs, skip=4), run.log


def main() -> int:
    if not WORKER_EXE.is_file():
        print("SKIP: native/nvngx.dll is not built - the worker cannot run")
        return 0
    failures = []
    for variant in ("gt", "zero"):
        every, _ = _metrics(variant, "1")
        third, log = _metrics(variant, "3")
        print(f"    object/{variant:4s} edit {every['edit_mov']:.2f} -> {third['edit_mov']:.2f}, "
              f"output warp {every['warp_out_mov']:.3f} -> {third['warp_out_mov']:.3f}, "
              f"instability {every['instab_mov']:.3f} -> {third['instab_mov']:.3f}")
        if "NS_NR_INTERVAL" not in str(log):
            failures.append(f"object/{variant}: the worker never said the interval is on")
        if variant == "gt":
            if third["edit_mov"] < 0.8 * every["edit_mov"]:
                failures.append(f"with exact vectors the carried edit lost its strength "
                                f"({every['edit_mov']:.2f} -> {third['edit_mov']:.2f})")
            if third["warp_out_mov"] > 1.5 * every["warp_out_mov"]:
                failures.append(f"with exact vectors the carried edit does not move with "
                                f"the object ({every['warp_out_mov']:.3f} -> "
                                f"{third['warp_out_mov']:.3f})")
        elif third["warp_out_mov"] > 1.5 * every["warp_out_mov"]:
            failures.append(f"with wrong vectors the carry ghosts ({every['warp_out_mov']:.3f} "
                            f"-> {third['warp_out_mov']:.3f})")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: every third frame from the network, the edit carried along the motion "
          "in between without ghosting")
    return 0


if __name__ == "__main__":
    sys.exit(main())
