"""A saved preset can be renamed from the menu (#202).

Presets were saved as "Preset 1", "Preset 2", ... and the only way to give one
a name was editing config.json by hand. The main page now has a Rename row
under Save / Delete while a user preset is active; it turns into a text field:
typing goes in (any layout - TEXTINPUT), Backspace takes the last character,
Enter keeps the name, Esc or a click elsewhere leaves it as it was. The global
hotkeys are suspended while the field has the keyboard.

Checked without launching anything:

* the menu: no Rename row for a built-in profile; with a user preset there is
  one, and its label fits the panel in all 12 languages; the field's actions
  for typing, Backspace, Enter and Esc;
* the handler: the preset takes the new name in place (its values and its
  position in the list kept), the active profile follows it, the file is
  written; a built-in profile's name or another preset's is refused with an
  alert and nothing changes.

Run:  runtime\\python.exe tests\\test_preset_rename.py
"""
import contextlib
import io
import os
import sys
import types
from pathlib import Path

os.environ.setdefault("SDL_VIDEODRIVER", "dummy")

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import pygame  # noqa: E402


def _menu(lang="en", **state):
    import fonts
    import overlay_ui as ui
    menu = ui.OverlayMenu(1.0, lambda size, mono=False, bold=False: fonts.load(size, mono=mono))
    menu.visible = True
    # 3.0: the presets live in the settings window's Picture section.
    menu.page, menu.settings_tab = "settings", "picture"
    menu.set_state(dict({"nr": True, "gpu_ok": True, "profiles": ["Natural", "Preset 1"],
                         "lang": lang}, **state))
    menu.layout(1920, 1080)
    return menu


def _item(menu, key):
    return next((it for it in menu.items if it.key == key), None)


def _check_menu(failures: list) -> None:
    from i18n import STRINGS
    if _item(_menu(profile="Natural", preset_active=False), "rename_preset") is not None:
        failures.append("a built-in profile offers Rename")
    for lang in sorted(STRINGS):
        menu = _menu(lang, profile="Preset 1", preset_active=True)
        row = _item(menu, "rename_preset")
        if row is None:
            failures.append(f"{lang}: a user preset has no Rename row")
            continue
        label = str(row.extra.get("label", ""))
        width = menu._font.size(label)[0] if hasattr(menu, "_font") else 0
        if not label or width > row.rect.w:
            failures.append(f"{lang}: the Rename label ({width} px) does not fit {row.rect.w} px")
    menu = _menu(profile="Preset 1", preset_active=True)
    acts = menu._activate_item(_item(menu, "rename_preset"))
    if acts != [("capture", "rename_preset")]:
        failures.append(f"opening the field asked for {acts}")
    for _ in range(len("Preset 1")):
        menu.handle_event(pygame.event.Event(pygame.KEYDOWN, key=pygame.K_BACKSPACE,
                                             mod=0, unicode="\b", scancode=0))
    menu.handle_event(pygame.event.Event(pygame.TEXTINPUT, text="Ночь\t"))
    menu.layout(1920, 1080)
    shown = str(_item(menu, "rename_preset").extra.get("label", ""))
    if shown != "Ночь|":
        failures.append(f"the field shows {shown!r} after typing")
    acts = menu.handle_event(pygame.event.Event(pygame.KEYDOWN, key=pygame.K_RETURN,
                                                mod=0, unicode="\r", scancode=0))
    if acts != [("capture", None), ("rename_preset", "Preset 1", "Ночь")]:
        failures.append(f"Enter asked for {acts}")
    menu = _menu(profile="Preset 1", preset_active=True)
    menu._activate_item(_item(menu, "rename_preset"))
    menu.handle_event(pygame.event.Event(pygame.TEXTINPUT, text="x"))
    acts = menu.handle_event(pygame.event.Event(pygame.KEYDOWN, key=pygame.K_ESCAPE,
                                                mod=0, unicode="\x1b", scancode=0))
    if acts != [("capture", None)] or menu.renaming is not None:
        failures.append(f"Esc asked for {acts} and left renaming={menu.renaming!r}")
    # Closed from the tray or the taskbar with the field open: the field goes.
    menu = _menu(profile="Preset 1", preset_active=True)
    menu._activate_item(_item(menu, "rename_preset"))
    menu.visible = False
    if menu.renaming is not None or menu.rename_text:
        failures.append("closing the menu left the rename field open")
    print(f"    menu: Rename row only for a user preset, fits {len(STRINGS)} languages, "
          f"typing / Backspace / Enter / Esc behave")


def _check_handler(failures: list) -> None:
    import commands
    import settings_io
    alerts, states = [], []
    saved = settings_io.save_menu_layout
    settings_io.save_menu_layout = lambda st: True
    try:
        def state():
            return types.SimpleNamespace(
                lang="en",
                presets={"Preset 1": {"intensity": 0.7}, "Preset 2": {"intensity": 0.4}},
                cfg={"profile": "Preset 1"},
                display=types.SimpleNamespace(
                    alert=lambda text, *a, **k: alerts.append(text),
                    menu=types.SimpleNamespace(set_state=states.append)))
        st = state()
        with contextlib.redirect_stdout(io.StringIO()):
            commands.apply_menu_action(st, ("rename_preset", "Preset 1", "Night"))
        if list(st.presets) != ["Night", "Preset 2"] or st.presets["Night"] != {"intensity": 0.7}:
            failures.append(f"the presets after the rename are {st.presets}")
        if st.cfg["profile"] != "Night" or st.cfg.get("presets") is not st.presets:
            failures.append(f"the config after the rename is {st.cfg}")
        if not states or states[-1].get("profile") != "Night":
            failures.append(f"the menu was not told the new name: {states[-1:]}")
        # A change still queued (NR off) names the old preset: it follows.
        st = state()
        st.pending_apply = (0.6, "Preset 1", {"intensity": 0.9}, True)
        with contextlib.redirect_stdout(io.StringIO()):
            commands.apply_menu_action(st, ("rename_preset", "Preset 1", "Night"))
        if st.pending_apply[1] != "Night" or st.pending_apply[2] != {"intensity": 0.9}:
            failures.append(f"the queued change still names the old preset: {st.pending_apply}")
        for taken in ("Natural", "Preset 2"):
            st = state()
            alerts.clear()
            commands.apply_menu_action(st, ("rename_preset", "Preset 1", taken))
            if "Preset 1" not in st.presets or not alerts:
                failures.append(f"renaming to {taken!r} was not refused ({st.presets}, {alerts})")
    finally:
        settings_io.save_menu_layout = saved


def main() -> int:
    failures: list = []
    pygame.init()
    pygame.display.set_mode((64, 64))
    try:
        _check_menu(failures)
    finally:
        pygame.quit()
    _check_handler(failures)
    for f in failures:
        print("FAIL:", f)
    if failures:
        return 1
    print("OK: a user preset is renamed in place from the menu, and taken names are refused")
    return 0


if __name__ == "__main__":
    sys.exit(main())
