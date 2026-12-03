"""The motion-backend status reads only the new log lines each frame.

MotionBackendStatus.update runs on every frame. It walked the worker's log
buffer from the end back to the "[nvofa] active:" line - and once that line
had rotated out of the 2000-line buffer, every frame walked all 2000 lines
(estimated 0.2-0.4 ms of Python a frame, for nothing). It now stops at the
newest line it had already seen.

Checked with a buffer that counts the lines handed out:

* the verdict is still right: active, then unavailable, kept across a
  rotation that drops the verdict line, reset for a new worker;
* with 2000 lines and no verdict, a frame with no new lines reads one line at
  most, and a frame with three new lines reads four at most.

Run:  runtime\\python.exe tests\\test_motion_status_scan.py
"""
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

from motion_backend import MotionBackendStatus  # noqa: E402


class CountingList(list):
    read = 0

    def __reversed__(self):
        for item in list.__reversed__(self):
            CountingList.read += 1
            yield item


def _line(text: str) -> str:
    return "".join(["12:00:00.000  ", text])   # a fresh string object, like a pipe read


def main() -> int:
    failures = []
    worker = object()
    st = MotionBackendStatus()
    logs = CountingList(_line(f"[video] line {i}") for i in range(10))
    logs.append(_line("[nvofa] active: 320x180, grid=4"))
    if not st.update(worker, logs):
        failures.append("the active line was not seen")
    for i in range(2500):                      # the buffer rotates past it
        logs.append(_line(f"[perf] line {i}"))
        if len(logs) > 2000:
            del logs[:len(logs) - 2000]
        st.update(worker, logs)
    if not st.update(worker, logs) or st.failed:
        failures.append("the verdict was lost when its line rotated out")
    CountingList.read = 0
    for _ in range(100):
        st.update(worker, logs)
    idle = CountingList.read / 100
    for k in range(3):
        logs.append(_line(f"[perf] new {k}"))
    CountingList.read = 0
    st.update(worker, logs)
    busy = CountingList.read
    print(f"    lines read per frame: {idle:.1f} with nothing new, {busy} with 3 new "
          f"(buffer {len(logs)})")
    if idle > 1:
        failures.append(f"a frame with no new lines read {idle:.0f} lines")
    if busy > 4:
        failures.append(f"a frame with three new lines read {busy} lines")
    logs.append(_line("[nvofa] unavailable: no OFA engine"))
    if st.update(worker, logs) or not st.failed:
        failures.append("the unavailable line was not seen")
    if st.update(object(), CountingList([_line("[video] x")])) or st.failed:
        failures.append("a new worker kept the old verdict")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: the motion status reads only new lines and keeps its verdict")
    return 0


if __name__ == "__main__":
    sys.exit(main())
