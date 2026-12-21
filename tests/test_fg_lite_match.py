"""FG Lite and FG matched to the display (scan 27.10, v2.7.0).

FG Lite asks DLSS-G for preset C (DLSSG.LiteCandidateBlendingEnabled, in the
310.9.16 runtime): cheaper generated frames. "Matched to the display" picks the
largest multiplier up to the user's own whose output still fits the screen's
refresh rate - a 30 fps video on 144 Hz runs x4, a 60 fps game x2 - and moves
only after a new choice has held, because a step change recreates FG.

Checked without a GPU:

1. the frame header carries the Lite bit only with FG explicitly set and Lite
   on; the multiplier bits are unchanged by it;
2. the step choice: table cases, the user's step as the ceiling, at least x2;
3. the hold: x2 until the first reading has held, then one change; a short dip
   does not move the step, a lasting one does; a rate read noisily around a
   boundary keeps the step; a lower ceiling applies at once;
   a near-still source keeps the step;
4. main's per-frame choice: the user's step with the switch off, the matched
   one with it on, read against the monitor's refresh rate - from the worker's
   new-picture marks when there are any (the processed-frame rate overcounts);
5. both switches: off by default, in the Network block of the panel, a press
   flips and saves them, the payloads carry them, every language has the text.

The worker side (the key set at FG create, "lite (preset C)" in the log) is
measured on the bench.

Run:  runtime\\python.exe tests\\test_fg_lite_match.py
"""
import contextlib
import io
import json
import os
import struct
import sys
import types

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, BASE)
sys.path.insert(0, os.path.join(BASE, "app"))

import numpy as np  # noqa: E402


class _Pipe:
    def __init__(self):
        self.data = b""

    def write(self, b):
        self.data += b

    def flush(self):
        pass


def _flags(**kw) -> int:
    import protocol
    worker = types.SimpleNamespace(stdin=_Pipe())
    protocol.send_frame(worker, 1, None, np.zeros((2, 2, 2), np.float16), False, 0,
                        no_color=True, **kw)
    return struct.unpack(protocol.FRAME_FMT, worker.stdin.data[:struct.calcsize(protocol.FRAME_FMT)])[3]


def main() -> int:
    failures = []
    try:
        import fg_auto
    except ImportError:
        fg_auto = None
        failures.append("there is no step chooser")

    # 1. The header bit.
    try:
        on = _flags(frame_generation=True, frame_multiplier=4, fg_lite=True)
        off = _flags(frame_generation=True, frame_multiplier=4, fg_lite=False)
        none = _flags(frame_generation=None, fg_lite=True)
        if not on & 0x40 or off & 0x40 or none & 0x40 or (on & ~0x40) != off:
            failures.append(f"the Lite bit: on {on:#x}, off {off:#x}, no FG {none:#x}")
    except TypeError as exc:
        failures.append(f"send_frame takes no Lite flag: {exc}")

    if fg_auto is not None:
        # 2. The choice.
        for source, hz, ceiling, want in ((30, 144, 6, 4), (60, 144, 6, 2), (24, 144, 6, 6),
                                          (24, 144, 4, 4), (59.94, 119.88, 6, 2),
                                          (30, 240, 6, 6), (40, 240, 6, 6), (50, 240, 6, 4),
                                          (144, 144, 6, 2), (0, 144, 3, 3)):
            got = fg_auto.best_multiplier(source, hz, ceiling)
            if got != want:
                failures.append(f"{source} fps on {hz} Hz, up to x{ceiling}: x{got}, not x{want}")
        # 3. The hold.
        c = fg_auto.Chooser(hold_s=2.0, first_hold_s=2.0)
        steps = [c.update(0.0, 30, 144, 6)]          # not held yet: the cheapest step
        steps.append(c.update(2.1, 30, 144, 6))      # held 2.1 s: taken
        steps.append(c.update(2.5, 60, 144, 6))      # a dip starts
        steps.append(c.update(3.5, 30, 144, 6))      # and ends: no change
        steps.append(c.update(4.0, 60, 144, 6))      # a lasting change starts
        steps.append(c.update(5.0, 60, 144, 6))
        steps.append(c.update(6.1, 60, 144, 6))      # held 2.1 s: taken
        steps.append(c.update(6.2, 60, 144, 3))      # ceiling lowered below: at once
        steps.append(c.update(6.3, 2, 144, 6))       # near-still source: kept
        if steps != [2, 4, 4, 4, 4, 4, 2, 2, 2]:
            failures.append(f"the hold gave {steps}")
        # A noisy reading around a boundary: 36 fps read as 39 keeps x4 (156 of
        # 144 Hz is inside the keep margin), a lasting 45 brings x3.
        c3 = fg_auto.Chooser(hold_s=2.0, first_hold_s=2.0)
        c3.update(0.0, 36, 144, 6)
        c3.update(2.1, 36, 144, 6)
        noisy = [c3.update(t, 39, 144, 6) for t in (3.0, 4.0, 5.5)]
        drop = [c3.update(t, 45, 144, 6) for t in (6.0, 7.0, 8.1)]
        if c3.current is None or noisy != [4, 4, 4] or drop != [4, 4, 3]:
            failures.append(f"near a boundary: noisy {noisy}, lasting {drop}")
        c2 = fg_auto.Chooser(hold_s=2.0, first_hold_s=2.0)
        if c2.update(0.0, 0.0, 144, 6) != 2 or c2.current is not None:
            failures.append("with no reading yet it does not run the cheapest step")
        c4 = fg_auto.Chooser()          # the shipped holds: the first choice waits longer
        first = [c4.update(t, 36, 144, 6) for t in (0.0, 2.5, 4.1)]
        if first != [2, 2, 4]:
            failures.append(f"the first choice of a run: {first}")

        # 4. main's per-frame choice.
        import main as app
        real = fg_auto.refresh_hz
        fg_auto.refresh_hz = lambda hwnd=None: 144.0
        try:
            st = types.SimpleNamespace(cfg={"frame_generation": True, "frame_multiplier": 6,
                                            "fg_match_display": False},
                                       display=types.SimpleNamespace(get_hwnd=lambda: 0),
                                       fg_chooser=None, fg_refresh=0.0, fg_refresh_at=0.0)
            with contextlib.redirect_stdout(io.StringIO()):
                plain = app.fg_multiplier(st, 30.0, 10.0)
                st.cfg["fg_match_display"] = True
                app.fg_multiplier(st, 30.0, 10.0)
                matched = app.fg_multiplier(st, 30.0, 14.1)
                # The worker's new-picture marks win over the processed-frame
                # rate: 36 fps marked, 40 fps processed -> x4, not x3.
                st.reader = types.SimpleNamespace(source_rate=lambda window=2.0: 36.0)
                st.fg_chooser.reset()
                app.fg_multiplier(st, 40.0, 13.0)
                marked = app.fg_multiplier(st, 40.0, 17.1)
                st.reader = None
                st.cfg["frame_generation"] = False
                fg_off = app.fg_multiplier(st, 30.0, 10.5)
            if (plain, matched, marked, fg_off) != (6, 4, 4, 6):
                failures.append(f"main's choice: off {plain}, matched {matched}, "
                                f"from the marks {marked}, FG off {fg_off}")
        finally:
            fg_auto.refresh_hz = real

    # 5. The switches.
    defaults = json.load(open(os.path.join(BASE, "config.default.json"), encoding="utf-8"))
    if defaults.get("fg_lite") is not False or defaults.get("fg_match_display") is not False:
        failures.append("the switches are not off by default")
    import pygame
    pygame.init()
    pygame.display.set_mode((64, 64))
    import fonts
    import overlay_ui as ui
    from i18n import STRINGS
    menu = ui.OverlayMenu(1.0, lambda size, mono=False, bold=False: fonts.load(size, mono=mono))
    menu.visible = True
    # 3.0: the FG switches are the settings window's Smoothness section.
    menu.page, menu.settings_tab = "settings", "smooth"
    menu.set_state({"nr": True, "gpu_ok": True, "frame_generation": True, "frame_multiplier": 4,
                    "frame_multiplier_active": 2, "fg_match_display": True})
    menu.layout(1920, 1080)
    for key in ("fg_lite", "fg_match_display"):
        item = next((i for i in menu.items if i.kind == "toggle" and i.key == key), None)
        if item is None:
            failures.append(f"the panel has no {key} switch")
        elif ("toggle", key) not in (menu._activate_item(item) or []):
            failures.append(f"pressing {key} does not send it")
    row = next((i for i in menu.items if i.key == "frame_multiplier"), None)
    if row is None or "x2" not in str(row.extra.get("hint", "")) or "x4" not in str(row.extra.get("hint", "")):
        failures.append(f"the FG row does not say it runs x2 matched, up to x4: "
                        f"{row and row.extra.get('hint')!r}")
    pygame.quit()

    import commands
    import settings_io
    saved = []
    real_save = settings_io.save_menu_layout
    settings_io.save_menu_layout = lambda st: saved.append(1)
    try:
        st = types.SimpleNamespace(cfg={}, display=types.SimpleNamespace(
            menu=types.SimpleNamespace(set_state=lambda d: None)))
        with contextlib.redirect_stdout(io.StringIO()):
            for key in ("fg_lite", "fg_match_display"):
                commands.apply_menu_action(st, ("toggle", key))
        if st.cfg != {"fg_lite": True, "fg_match_display": True} or len(saved) != 2:
            failures.append(f"pressing the switches gave {st.cfg}, saved {len(saved)}x")
    except Exception as exc:
        failures.append(f"the command raised {type(exc).__name__}: {exc}")
    finally:
        settings_io.save_menu_layout = real_save
    menu_stub = types.SimpleNamespace(user_scale=1.0, user_height=None, state={}, mini=False,
                                      offset=[0, 0])
    layout = settings_io._menu_layout_payload({"profile": "Natural", "gpu": 0, "presets": {},
                                               "fg_lite": True, "fg_match_display": True},
                                              {"intensity": 1.0, "local_tone": 1.0, "local_structure": 1.0,
                                               "skin_structure": -1.0},
                                              0, "en", 0.65, 0.0, False, False, menu_stub)
    if layout.get("fg_lite") is not True or layout.get("fg_match_display") is not True:
        failures.append("the saved layout drops the switches")
    for lang, s in sorted(STRINGS.items()):
        missing = [k for k in ("fg_lite", "fg_lite_hint", "fg_match_display",
                               "fg_match_display_hint", "fg_matched") if not s.get(k)]
        if missing or "{live}" not in s.get("fg_matched", "") or "{want}" not in s.get("fg_matched", ""):
            failures.append(f"{lang}: missing or broken {missing or 'fg_matched'}")

    for f in failures:
        print("  FAIL:", f)
    print("PASS" if not failures else "FAIL")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
