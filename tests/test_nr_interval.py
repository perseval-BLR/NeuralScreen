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
  dragging the old edit along at full strength - on the carried frames the
  edit falls to under 60% of its strength. That is not free: the picture then
  alternates between frames with the edit and frames without it (measured:
  the output's warp error about 3x), which is why the mode is an experiment
  and off by default;
* the worker says the interval is on;
* with the stabilizer at strength 0 (nothing to carry the edit) the network
  runs on every frame - it used to show the previous network frame instead.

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


def _metrics(variant: str, interval: str, extra: dict | None = None):
    scene = hz.make_scene("object", FRAMES, seed=1)
    run = hz.run_worker(scene, variant, FRAMES,
                        env=dict({"NS_NR_INTERVAL": interval}, **(extra or {})))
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
        elif third["edit_mov"] > 0.6 * every["edit_mov"]:
            failures.append(f"with wrong vectors the carried edit is dragged along at "
                            f"{third['edit_mov']:.2f} of {every['edit_mov']:.2f} - a ghost")
    # With the stabilizer at strength 0 there is nothing to carry the edit:
    # the interval must not skip the network then (it showed the previous
    # network frame on every other frame).
    plain, _ = _metrics("gt", "1", {"NS_STAB_STRENGTH": "0"})
    nocarry, _ = _metrics("gt", "3", {"NS_STAB_STRENGTH": "0"})
    print(f"    strength 0: output warp {plain['warp_out_mov']:.3f} -> "
          f"{nocarry['warp_out_mov']:.3f}, edit {plain['edit_mov']:.2f} -> "
          f"{nocarry['edit_mov']:.2f}")
    if (nocarry["warp_out_mov"] > 1.15 * plain["warp_out_mov"]
            or abs(nocarry["edit_mov"] - plain["edit_mov"]) > 0.1 * plain["edit_mov"]):
        failures.append("with the stabilizer at strength 0 the interval still skipped "
                        "the network")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: every third frame from the network; the edit is carried with good "
          "vectors and fades with wrong ones")
    return 0


if __name__ == "__main__":
    sys.exit(main())
