r"""A cursor left lying on the panel does not redraw it on every pass.

An open menu is drawn at 10 Hz, and at the loop's full rate while the user
works with it. "Works with it" was read from the hover, so a mouse left on a
button after a click had the whole panel drawn and compared 60-144 times a
second for a picture that never changed - CPU time on the frame loop's thread.

Checked with the real Display and OverlayMenu (dummy SDL driver), a second of
passes each:

* the cursor lies on the panel and nothing happens: about ten draws;
* the cursor moves over the panel: drawn on every pass, as before;
* right after a click it is still every pass - what main changes in answer
  shows at once.

Run:  runtime\python.exe tests\test_menu_resting_cursor.py
"""
import os
import sys
import time
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import pygame  # noqa: E402

PASS = 1 / 100


def main() -> int:
    failures = []
    pygame.init()
    import display as display_mod
    disp = display_mod.Display(1280, 720, click_through=False)
    disp.refresh_colorkey = lambda *a, **k: None
    menu = disp.menu
    menu.visible = True
    menu.layout(disp.width, disp.height)
    spot = menu._title_bar.center
    draws = []
    real = menu.draw
    menu.draw = lambda surface: (draws.append(1), real(surface))[1]

    def move(dx):
        menu.handle_event(pygame.event.Event(
            pygame.MOUSEMOTION, pos=(spot[0] + dx, spot[1]), rel=(1, 0), buttons=(0, 0, 0)))

    def passes(seconds, each=lambda i: None):
        """(passes made, menus drawn)"""
        draws.clear()
        n, end = 0, time.monotonic() + seconds
        while time.monotonic() < end:
            each(n)
            disp.draw_overlay()
            n += 1
            time.sleep(PASS)
        return n, len(draws)

    try:
        move(0)
        if not menu.hover:
            failures.append("the cursor is not on the panel - the premise is gone")
        n, moving = passes(1.0, lambda i: move(i % 3))
        print(f"    moving over the panel: {moving} draws in {n} passes")
        if moving < n - 2:
            failures.append(f"a moving cursor is drawn {moving} times in {n} passes")
        time.sleep(0.3)
        n, resting = passes(1.0)
        print(f"    lying on it: {resting} draws in {n} passes")
        if resting > 13:
            failures.append(f"a resting cursor had the panel drawn {resting} times in a second")
        if resting < 7:
            failures.append(f"an open panel was drawn only {resting} times in a second")
        menu.handle_event(pygame.event.Event(pygame.MOUSEBUTTONUP, pos=spot, button=1))
        n, clicked = passes(0.2)
        print(f"    just after a click: {clicked} draws in {n} passes")
        if clicked < n - 1:
            failures.append(f"after a click only {clicked} of {n} passes drew the panel")
    finally:
        pygame.quit()
    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("PASS: the panel is drawn at full rate only while it is being used")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
