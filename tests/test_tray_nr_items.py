"""The tray's "NR: ON" and "NR: OFF" are states, not one switch.

Both items called the same toggle, so clicking the item that was already
ticked flipped NR the other way: "NR: ON" with NR on turned it off.

Checked on the real TrayController without an icon: each item sends the
toggle only when it changes the state, and the state follows.

Run:  runtime\\python.exe tests\\test_tray_nr_items.py
"""
import queue
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import tray  # noqa: E402


def _tray(nr: bool):
    t = object.__new__(tray.TrayController)
    t._commands = queue.Queue()
    t._state = {"nr": nr, "scale": 0.65}
    t._icon = None
    return t


def _sent(t) -> list:
    out = []
    while not t._commands.empty():
        out.append(t._commands.get_nowait())
    return out


def main() -> int:
    failures = []
    for nr, item, want_sent, want_nr in ((True, "_nr_on", [], True),
                                         (True, "_nr_off", ["toggle"], False),
                                         (False, "_nr_off", [], False),
                                         (False, "_nr_on", ["toggle"], True)):
        t = _tray(nr)
        getattr(t, item)(None, None)
        sent = _sent(t)
        if sent != want_sent or t._state["nr"] != want_nr:
            failures.append(f"NR {'on' if nr else 'off'}, click {item}: sent {sent}, "
                            f"NR now {t._state['nr']} (expected {want_sent}, {want_nr})")
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: the ticked tray item leaves NR as it is; the other one switches it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
