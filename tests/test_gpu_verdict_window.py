"""The FPS counter and the GPU dot do not depend on how chatty the worker was (#204).

The verdict "this card runs NR" (st.gpu_ok) came from the worker's
"feature 18 ready" line, looked for in the last 80 lines of its log only. A
first start after an update logs a great deal before the loop first asks
(the first compatibility pass, NGX and DLSS-G creation), the line fell out of
that window, and the verdict stayed "not said" for the whole worker. The rate
readings treated "not said" as "refused": no FPS counter, grey dot - and on
the next start, faster, both were there.

Checked without a worker:

* "feature 18 ready" followed by 300 other lines before the first call: the
  verdict is True;
* the readings are there while the verdict is still None, and gone only for
  a card the worker refused (False);
* the scan is incremental: a call with nothing new reads no line, and a new
  worker (a fresh log) is read from its start.

Run:  runtime\\python.exe tests\\test_gpu_verdict_window.py
"""
import sys
import types
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import overlay_ui  # noqa: E402
import settings_io  # noqa: E402


def _line(text: str) -> str:
    return "".join(["12:00:00.000  ", text])


class CountingList(list):
    read = 0

    def __reversed__(self):
        for item in list.__reversed__(self):
            CountingList.read += 1
            yield item


def main() -> int:
    failures = []
    logs = CountingList([_line("[host] adapter 0 runs the network")])
    logs.append(_line("[pure] direct feature 18 ready: 2496x1404 preset=0 result=0x00000001"))
    for i in range(300):
        logs.append(_line(f"[cap] setup line {i}"))
    st = types.SimpleNamespace(worker_logs=logs, gpu_ok=None, gpu_alerted=False, lang="en",
                               display=types.SimpleNamespace(alert=lambda *a, **k: None))
    settings_io.refresh_gpu_ok(st)
    print(f"    verdict after 300 lines of setup: {st.gpu_ok}")
    if st.gpu_ok is not True:
        failures.append(f"'feature 18 ready' 300 lines back gave {st.gpu_ok!r}, not True")

    s = {"nr_short": "NR", "fg_short": "FG"}
    unknown = overlay_ui.status_readings({"gpu_ok": None, "nr": True},
                                         {"gpu_ok": None, "nr": True, "fps": 60.0}, s)
    refused = overlay_ui.status_readings({"gpu_ok": False, "nr": True},
                                         {"gpu_ok": False, "nr": True, "fps": 60.0}, s)
    print(f"    readings: verdict not said yet {unknown}, refused {refused}")
    if not unknown:
        failures.append("no readings while the verdict is not said yet - the counter hides")
    if refused:
        failures.append(f"a refused card still shows readings: {refused}")

    st2 = types.SimpleNamespace(worker_logs=CountingList(_line(f"[x] {i}") for i in range(500)),
                                gpu_ok=None, gpu_alerted=False, lang="en",
                                display=types.SimpleNamespace(alert=lambda *a, **k: None))
    settings_io.refresh_gpu_ok(st2)
    CountingList.read = 0
    for _ in range(50):
        settings_io.refresh_gpu_ok(st2)
    idle = CountingList.read / 50
    st2.worker_logs.append(_line("[pure] direct feature 18 ready"))
    settings_io.refresh_gpu_ok(st2)
    if idle > 1 or st2.gpu_ok is not True:
        failures.append(f"the scan is not incremental ({idle:.0f} lines a call) or missed "
                        f"the new line ({st2.gpu_ok})")
    st2.worker_logs = CountingList([_line("[pure] direct feature 18 create failed")])
    st2.gpu_ok = None
    st2.gpu_scan_mark = None
    settings_io.refresh_gpu_ok(st2)
    if st2.gpu_ok is not False:
        failures.append(f"a new worker's refusal was not read ({st2.gpu_ok})")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: the verdict is found however much the worker logged, and the counter "
          "only hides for a refused card")
    return 0


if __name__ == "__main__":
    sys.exit(main())
