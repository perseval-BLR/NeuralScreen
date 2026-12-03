"""The overlay never takes the foreground when it is placed or resized (#195, #198).

The overlay (and the veil of a mode switch) is a click-through layer over
someone else's windows; display.py's rule is "no focus is taken here - ever".
Three SetWindowPos calls broke it: the window's creation, set_fullscreen_layer
and enter_switch_mode passed SWP_NOZORDER without SWP_NOACTIVATE. Right after
a hotkey or a menu click our process holds the foreground right, so each of
them could hand the foreground to the transparent layer - the window the
user clicked or Alt-Tabbed to then did not come to the front.

Checked on the real overlay window: every SetWindowPos the display issues on
its own window while it is created, laid over the whole screen and veiled for
a switch carries SWP_NOACTIVATE.

Run:  runtime\\python.exe tests\\test_hud_never_activates.py
"""
import ctypes
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

SWP_NOACTIVATE = 0x0010


def main() -> int:
    user32 = ctypes.windll.user32
    real = user32.SetWindowPos
    calls = []

    def spy(hwnd, after, x, y, cx, cy, flags):
        calls.append((int(getattr(hwnd, "value", hwnd) or 0), int(flags)))
        return real(hwnd, after, x, y, cx, cy, flags)

    user32.SetWindowPos = spy
    failures = []
    disp = None
    try:
        import display as D
        disp = D.Display(640, 360, click_through=True)
        disp.reveal()
        hwnd = int(disp.get_hwnd() or 0)
        if not hwnd:
            print("SKIP: no overlay window here")
            return 0
        steps = []
        steps.append(("created", len(calls)))
        sw, sh = user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)
        disp.set_fullscreen_layer(sw, sh)
        steps.append(("laid over the screen", len(calls)))
        disp.enter_switch_mode(None, 640, 360)
        steps.append(("veiled for a switch", len(calls)))
        disp.exit_switch_mode()
        steps.append(("unveiled", len(calls)))
        start = 0
        for label, end in steps:
            own = [f for h, f in calls[start:end] if h == hwnd]
            bad = [f for f in own if not f & SWP_NOACTIVATE]
            print(f"    {label}: {len(own)} SetWindowPos on the overlay, "
                  f"{len(bad)} without SWP_NOACTIVATE")
            if bad:
                failures.append(f"{label}: SetWindowPos flags {[hex(f) for f in bad]} "
                                f"can activate the overlay")
            start = end
    finally:
        user32.SetWindowPos = real
        if disp is not None:
            try:
                disp.close()
            except Exception:
                pass
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: the overlay is placed, laid over the screen and veiled without "
          "ever taking the foreground")
    return 0


if __name__ == "__main__":
    sys.exit(main())
