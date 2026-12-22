"""With NR off the menu is dragged smoothly (user, 22.12).

NR off has no frames to pace the loop, so it sleeps between passes - 50 ms,
which redrew the menu 20 times a second: dragging the panel by its title
went in visible steps, worse than with NR on. display.idle_pause is the
loop's sleep: short while something on the open menu is dragged (the title,
a slider, an edge), the long one otherwise - a pointer merely resting on the
panel must not spin the loop.

Checked on the real menu with SDL's dummy driver: a press on the title bar
makes the pause short, the release makes it long again, and a hidden or
untouched menu keeps the long pause.

Fails before the change: there was no short pause, the loop slept 50 ms.
"""
import os
import sys
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")
BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import pygame  # noqa: E402

import display  # noqa: E402
import overlay_ui  # noqa: E402


def main() -> int:
    pygame.init()
    pygame.display.set_mode((64, 64))
    failures = []
    menu = overlay_ui.OverlayMenu(1.0, lambda size, mono=False, bold=False:
                                  pygame.font.Font(None, size))
    menu.set_state({"nr": False, "profile": "Natural", "profiles": ["Natural"]})
    menu.visible = True
    menu.layout(1920, 1080)
    if display.idle_pause(menu) != display.IDLE_PAUSE:
        failures.append("an untouched open menu spins the idle loop")
    title = menu._title_bar
    at = (title.x + 40, title.centery)
    menu.handle_event(pygame.event.Event(pygame.MOUSEMOTION, {"pos": at, "rel": (0, 0),
                                                              "buttons": (0, 0, 0)}))
    if display.idle_pause(menu) != display.IDLE_PAUSE:
        failures.append("hovering alone shortened the pause")
    menu.handle_event(pygame.event.Event(pygame.MOUSEBUTTONDOWN, {"pos": at, "button": 1}))
    short = display.idle_pause(menu)
    if short >= display.IDLE_PAUSE or 1.0 / short < 100:
        failures.append(f"dragging the title: the loop still sleeps {short * 1000:.0f} ms")
    menu.handle_event(pygame.event.Event(pygame.MOUSEMOTION, {"pos": (at[0] + 30, at[1]),
                                                              "rel": (30, 0),
                                                              "buttons": (1, 0, 0)}))
    if display.idle_pause(menu) != short:
        failures.append("the pause went long in the middle of the drag")
    menu.handle_event(pygame.event.Event(pygame.MOUSEBUTTONUP, {"pos": (at[0] + 30, at[1]),
                                                                "button": 1}))
    if display.idle_pause(menu) != display.IDLE_PAUSE:
        failures.append("the pause stayed short after the drag")
    menu.visible = False
    if display.idle_pause(menu) != display.IDLE_PAUSE:
        failures.append("a hidden menu spins the idle loop")
    pygame.quit()
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: the idle loop is fast while the menu is dragged, slow otherwise")
    return 0


if __name__ == "__main__":
    sys.exit(main())
