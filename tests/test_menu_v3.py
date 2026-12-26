"""The 3.0 menu: a quick panel and a settings window, and nothing lost on the way.

The redesign moved every control of the main page's fold-outs and of the four
settings tabs into ten sections of a settings window, and cut the main page
down to a quick panel. The risk of such a move is a control that is simply
gone, so this pins, without launching anything:

* every control the 2.7 menu had is reachable somewhere in the new one (the
  Boost tile became a switch in "Fine tuning", the folds became sections);
* the quick panel: three one-row tiles whose name and state fit in every
  language, the FG steps (with FG off too), the
  profiles as chips (a chip picks the profile, "+" saves a preset), the
  window picker in the strip, and "All settings" opening the window;
* the window: the side column switches sections and does not scroll with the
  content, Back from the window list returns to the window it was opened
  from, and a screen too narrow for the column gets a section drop-down;
* the author's links (YouTube, GitHub, both Boosty pages) are buttons in
  "General" and open the right pages.
"""
import queue
import sys
import types
from pathlib import Path

import pygame

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))
import commands  # noqa: E402
import fonts  # noqa: E402
import overlay_ui  # noqa: E402
import settings_io  # noqa: E402

STATE = {
    "nr": True, "frame_generation": True, "frame_multiplier": 3,
    "profile": "Natural",
    "profiles": ["Faithful", "Natural", "Strong / Cinematic", "My preset"],
    "params": {"intensity": 1.0, "local_tone": 0.5,
               "local_structure": 1.0, "skin_structure": -1.0},
    "work_scale": 0.65, "work_scale_cap": 1.0, "nr_small": True,
    "work_size": "2496x1404", "nr_passes": 2,
    "nr_pass_params": {"style": 1, "intensity": 0.6},
    "lens": True, "preset_active": True, "nr_presets": True,
    "theme": "dark", "lang": "en", "gpu_ok": True,
    "window_mode": True, "window_current": "1A2B3C: Notepad",
    "windows": ["1A2B3C: Notepad"], "monitors": ["0: 3840x2160"],
    "channel": "YouTube: @perseval_BLR",
    "about": {"version": "3.0.0", "gpu": "RTX 5080", "driver": "621.47"},
    "recording_status": "", "frame_limit_mode": "custom",
}

#: Every control of the 2.7 menu (main page with every fold open, the four
#: settings tabs), by (kind, key). The folds and the old tabs themselves are
#: navigation, not controls, and are not listed.
OLD_CONTROLS = {
    ("tile", "nr"), ("tile", "frame_generation"), ("tile", "lens"),
    ("toggle", "boost"),            # was the Boost tile
    ("toggle", "frame_multiplier"),
    *(("button", f"frame_multiplier:{m}") for m in range(2, 7)),
    ("choice", "profile"), ("slider", "intensity"),
    ("toggle", "fg_ui_protect"), ("toggle", "fg_lite"),
    ("toggle", "fg_match_display"), ("choice", "frame_limit_mode"),
    ("slider", "frame_limit_custom"), ("slider", "nr_res"),
    ("segmented", "nr_passes"), ("toggle", "pass_params"),
    ("segmented", "pass_style"),
    *(("slider", f"pass_{k}") for k in overlay_ui.PARAM_KEYS),
    ("segmented", "style"), ("segmented", "nr_preset"),
    ("slider", "local_tone"), ("slider", "local_structure"),
    ("slider", "skin_structure"),
    ("button", "save_preset"), ("button", "delete_preset"),
    ("button", "rename_preset"),
    ("toggle", "lens_bend"), ("slider", "lens_fov"),
    *(("slider", k) for k in ("lens_noise", "lens_vignette", "lens_aberration",
                              "lens_sensor", "lens_soft")),
    *(("slider", k) for k in overlay_ui.COLOUR_KEYS),
    ("segmented", "source"), ("info", "source_now"), ("slider", "split"),
    ("button", "screenshot"), ("button", "record"), ("button", "convert"),
    ("action", "exit"),
    ("choice", "monitor"), ("toggle", "hdr"), ("toggle", "window_follow"),
    ("choice", "motion_backend"), ("choice", "screenshot_mode"),
    ("segmented", "screenshot_format"), ("button", "shot_dir"),
    ("button", "record_dir"), ("toggle", "gpu_record"),
    ("segmented", "record_codec"), ("toggle", "spout"),
    ("toggle", "rec_indicator"), ("segmented", "fps_overlay"),
    ("toggle", "hotkeys_enabled"),
    *(("hotkey", cmd) for cmd, _label in overlay_ui.HOTKEY_ROWS),
    ("toggle", "open_on_start"), ("toggle", "autostart"),
    ("toggle", "tray_on_minimise"), ("toggle", "tray_on_close"),
    ("toggle", "keep_speed_when_hidden"), ("toggle", "dim_on_rebuild"),
    ("choice", "lang"), ("segmented", "theme"),
    ("segmented", "notifications"), ("segmented", "process_priority"),
    ("segmented", "menu_scale"), ("button", "channel"),
    ("button", "diagnostics"), ("button", "diagnostics_open"),
}


def font_loader(size, mono=False, bold=False):
    return pygame.font.Font(None, size)


def build(**extra):
    menu = overlay_ui.OverlayMenu(1.0, font_loader)
    state = dict(STATE)
    state.update(extra)
    menu.set_state(state)
    menu.visible = True
    return menu


def controls(menu, page, tab=None, size=(3840, 2160)):
    menu.page = page
    if tab:
        menu.settings_tab = tab
    menu.scroll = 0
    menu.layout(*size)
    return {(i.kind, i.key) for i in menu.items}


def find(menu, kind, key):
    return next((i for i in menu.items if i.kind == kind and i.key == key), None)


def click(menu, item):
    pos = (item.extra.get("hit") or item.rect).center
    out = menu.handle_event(pygame.event.Event(
        pygame.MOUSEBUTTONDOWN, {"pos": pos, "button": 1}))
    menu.handle_event(pygame.event.Event(
        pygame.MOUSEBUTTONUP, {"pos": pos, "button": 1}))
    return out


def main() -> int:
    pygame.init()
    pygame.display.set_mode((64, 64))
    failures = []

    # 1. Nothing lost: the union over the quick panel and every section.
    menu = build()
    seen = controls(menu, "main")
    for tab in overlay_ui.SETTINGS_TABS:
        seen |= controls(menu, "settings", tab)
    missing = sorted(OLD_CONTROLS - seen)
    if missing:
        failures.append(f"controls of the 2.7 menu reachable nowhere: {missing}")
    if any(kind == "fold" for kind, _key in seen):
        failures.append("a fold-out survived: the folds are sections now")

    # 2. The quick panel.
    menu = build()
    quick = controls(menu, "main")
    tiles = [i.key for i in menu.items if i.kind == "tile"]
    if tiles != ["nr", "frame_generation", "lens"]:
        failures.append(f"quick panel tiles {tiles}, expected NR, FG, camera")
    if ("button", "frame_multiplier:3") not in quick:
        failures.append("FG on: the quick panel has no FG steps")
    menu = build(frame_generation=False)
    if ("button", "frame_multiplier:2") not in controls(menu, "main"):
        failures.append("FG off: the quick panel hides the FG steps - a "
                        "40-series card could not pick x2 before switching on")
    menu = build()
    controls(menu, "main")
    chip = find(menu, "button", "profile_pick:My preset")
    if chip is None:
        failures.append("no chip for the user's preset on the quick panel")
    elif click(menu, chip) != [("profile", "My preset")]:
        failures.append("a profile chip did not pick its profile")
    controls(menu, "main")
    plus = find(menu, "button", "save_preset")
    if plus is None or click(menu, plus) != [("button", "save_preset")]:
        failures.append("the '+' chip did not save a preset")
    controls(menu, "main")
    pick = find(menu, "button", "source_pick")
    if pick is None or click(menu, pick) != [("button", "window_mode")]:
        failures.append("in window mode the strip's source cell did not "
                        "return to the whole screen")
    menu = build(window_mode=False)
    controls(menu, "main")
    click(menu, find(menu, "button", "source_pick"))
    if menu.page != "windows":
        failures.append("in full-screen mode the source cell did not open "
                        "the window list")
    menu = build()
    controls(menu, "main")
    click(menu, find(menu, "action", "all_settings"))
    if menu.page != "settings":
        failures.append("'All settings' did not open the settings window")

    # 2b. A tile is one row (3.0): the name and the state side by side, and
    #     both fit uncut in every language, on and off.
    from i18n import STRINGS
    for lang in STRINGS:
        for fg_on in (True, False):
            menu = overlay_ui.OverlayMenu(
                1.0, lambda size, mono=False, bold=False, L=lang:
                fonts.load(size, mono=mono, bold=bold, lang=L))
            menu.set_state(dict(STATE, lang=lang, frame_generation=fg_on,
                                lens=not fg_on))
            menu.visible = True
            menu.lang = lang
            controls(menu, "main")
            for tile in (i for i in menu.items if i.kind == "tile"):
                inset = menu._u(10)
                need = (menu._font.size(str(tile.extra["label"]))[0]
                        + menu._small_font.size(str(tile.extra["value_text"]))[0]
                        + 3 * inset)
                if need > tile.rect.w:
                    failures.append(f"{lang}: the {tile.key} tile needs {need} px "
                                    f"for {tile.extra['label']!r} + "
                                    f"{tile.extra['value_text']!r}, has {tile.rect.w}")
                if tile.rect.h > menu._u(overlay_ui.TILE_H):
                    failures.append(f"{lang}: the {tile.key} tile is two rows tall")

    # 2c. No collapsed bar (user, 22.12): the header has no bar icon, and a
    #     2.7 config that saved the bar opens the quick panel - with NR off
    #     the bar was a menu nobody could see.
    menu = build()
    controls(menu, "main")
    if find(menu, "icon", "mini") is not None:
        failures.append("the quick panel still has the bar icon")
    import json
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "config.json"
        path.write_bytes(json.dumps({"menu_mini": True,
                                     "menu_bar_offset": [0, 0]}).encode())
        import contextlib
        import io
        with contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            cfg = settings_io.load_config(path)
        menu = build()
        settings_io.restore_menu_extras(menu, cfg)
        controls(menu, "main")
        if [i.key for i in menu.items if i.kind == "tile"] != \
                ["nr", "frame_generation", "lens"]:
            failures.append("a config that saved the bar did not open the quick panel")

    # 3. The window: navigation, pinned column, back target, narrow screen.
    menu = build()
    controls(menu, "settings", "picture")
    nav = find(menu, "tab", "keys")
    if nav is None or not nav.extra.get("nav"):
        failures.append("the settings window has no side column")
    else:
        click(menu, nav)
        if menu.settings_tab != "keys":
            failures.append("a side-column row did not switch the section")
        menu.layout(3840, 2160)
        before = find(menu, "tab", "general").rect.copy()
        menu.scroll = menu._max_scroll
        menu.layout(3840, 2160)
        if menu._max_scroll and find(menu, "tab", "general").rect != before:
            failures.append("the side column scrolled with the content")
        if not all(menu._side_rect.contains(i.rect) or i.rect.x >= menu._side_rect.right
                   for i in menu.items if not i.extra.get("nav")
                   and i.kind != "icon"):
            failures.append("a content row sits inside the side column")
    menu = build(window_mode=False)
    controls(menu, "settings", "source")
    click(menu, find(menu, "button", "source:window")
          or find(menu, "segmented", "source"))
    if menu.page == "windows":
        menu.layout(3840, 2160)
        click(menu, find(menu, "action", "back"))
        if menu.page != "settings":
            failures.append("Back from the window list opened from the "
                            "settings window went to the quick panel")
    # Every section starts level with the side column - the sections laid
    # out hidden before it once left 60 px of air on top (seen live, 22.12).
    # As in the program: the quick panel is laid out first, then the window.
    menu = build()
    for tab in overlay_ui.SETTINGS_TABS:
        controls(menu, "main")
        controls(menu, "settings", tab)
        first = min(r.y for _t, r in menu._section_rects)
        column = menu._nav_group_rects[0][1].y
        if abs(first - column) > menu._u(12):
            failures.append(f"{tab}: the first section starts {first - column} px "
                            f"below the side column")
    # No section is a stub (user, 22.12: Picture held a profile and one
    # slider): colour is part of Picture, and every section has some weight.
    menu = build()
    pic = controls(menu, "settings", "picture")
    for key in overlay_ui.COLOUR_KEYS:
        if ("slider", key) not in pic:
            failures.append(f"Picture lacks the {key} slider")
    for tab in overlay_ui.SETTINGS_TABS:
        rows = [k for k in controls(menu, "settings", tab)
                if k[0] not in ("icon", "tab", "action")]
        if len(rows) < 5:
            failures.append(f"the {tab} section holds only {len(rows)} controls")
    # Code review, 22.12. (a) A long section keeps its scroll: measuring
    # the other sections reset it to 0 on every layout.
    menu = build()
    controls(menu, "settings", "tune", size=(1920, 1080))
    if menu._max_scroll <= 0:
        failures.append("Fine tuning with the NR passes does not scroll at 1080p "
                        "- this check no longer covers its case")
    else:
        menu.scroll = menu._max_scroll
        menu.layout(1920, 1080)
        if menu.scroll != menu._max_scroll:
            failures.append(f"Fine tuning's scroll was reset to {menu.scroll}")
    # (b) Tab walks the side column as one block, not row by row with the
    #     content.
    keys = [i.extra.get("nav", False) for i in menu._focusables()
            if i.kind != "icon"]
    first, last = keys.index(True), len(keys) - 1 - keys[::-1].index(True)
    if not all(keys[first:last + 1]):
        failures.append("Tab interleaves the side column with the content")
    # (c) A panel dragged short still shows the whole column.
    menu = build()
    menu.user_height = 200
    controls(menu, "settings", "picture")
    hidden = [i.key for i in menu.items if i.extra.get("nav")
              and not menu._viewport.contains(i.rect)]
    if hidden:
        failures.append(f"a short panel cuts the column off: {hidden}")
    # (d) The captured-window row opens the list, and Back returns to the
    #     settings window it was opened from.
    menu = build()
    controls(menu, "settings", "source")
    row = find(menu, "info", "source_now")
    menu._activate_item(row)
    if menu.page == "windows":
        menu.layout(3840, 2160)
        click(menu, find(menu, "action", "back"))
    if menu.page != "settings":
        failures.append(f"Back from the list opened by the window row went to "
                        f"{menu.page!r}")
    narrow = build()
    keys = controls(narrow, "settings", "media", size=(620, 1400))
    if any(i.extra.get("nav") for i in narrow.items) or \
            ("choice", "settings_tab") not in keys:
        failures.append("a narrow screen: expected a section drop-down "
                        "instead of the side column")

    # 3b. Sections on the quick panel (#212): none until one is picked in
    #     General; then one click opens the window at it, and it is kept.
    if settings_io.MENU_SECTIONS != overlay_ui.SETTINGS_TABS:
        failures.append("settings_io.MENU_SECTIONS is not the settings window's list")
    menu = build()
    if any(str(k).startswith("open_section:") for _kind, k in controls(menu, "main")):
        failures.append("the quick panel has section buttons nobody asked for")
    st = types.SimpleNamespace(cfg={}, display=types.SimpleNamespace(menu=menu))
    for tab in ("tune", "smooth"):
        controls(menu, "settings", "general")
        chip = find(menu, "button", f"pin:{tab}")
        if chip is None:
            failures.append(f"General cannot put {tab} on the quick panel")
            continue
        for action in click(menu, chip):
            commands.apply_menu_action(st, action)
    controls(menu, "main")
    row = [i.key for i in menu.items if str(i.key).startswith("open_section:")]
    if row != ["open_section:smooth", "open_section:tune"]:
        failures.append(f"the picked sections on the quick panel: {row}")
    else:
        click(menu, find(menu, "button", "open_section:tune"))
        if (menu.page, menu.settings_tab) != ("settings", "tune"):
            failures.append(f"the Fine tuning button opened {menu.page}/{menu.settings_tab}")
        menu.layout(3840, 2160)
        click(menu, find(menu, "icon", "back"))
        if menu.page != "main":
            failures.append("Back in the settings header did not return to the quick panel")
    if st.cfg.get("menu_pins") != ["smooth", "tune"]:
        failures.append(f"the picked sections were not kept: {st.cfg}")
    fresh = build()
    settings_io.restore_menu_extras(fresh, st.cfg)
    if fresh.pins != ["smooth", "tune"]:
        failures.append(f"a new menu came up with {fresh.pins}")
    controls(menu, "settings", "general")
    click(menu, find(menu, "button", "pin:tune"))
    if menu.pins != ["smooth"]:
        failures.append(f"a second click did not take the section off: {menu.pins}")
    # Every section picked, in every language: nothing past the panel's edge,
    # and the quick panel still fits a 1080p screen.
    for lang in STRINGS:
        full = overlay_ui.OverlayMenu(
            1.0, lambda size, mono=False, bold=False, L=lang:
            fonts.load(size, mono=mono, bold=bold, lang=L))
        full.set_state(dict(STATE, lang=lang))
        full.visible, full.lang = True, lang
        full.pins = list(overlay_ui.SETTINGS_TABS)
        controls(full, "main", size=(1920, 1080))
        out = [i.key for i in full.items if not full.panel_rect.contains(i.rect)]
        if out or full._max_scroll:
            failures.append(f"{lang}: the quick panel with every section: {out}, "
                            f"scroll {full._max_scroll}")

    # 4. The author's links.
    menu = build()
    controls(menu, "settings", "general")
    for key in ("channel", "github", "boosty_donate", "boosty"):
        button = find(menu, "button", key)
        if button is None:
            failures.append(f"'General' has no {key} button")
        elif click(menu, button) != [("button", key)]:
            failures.append(f"the {key} button sent the wrong command")
            controls(menu, "settings", "general")
    # The channel's own label is the handle alone; the button says YouTube.
    menu = build(channel="@perseval_BLR")
    controls(menu, "settings", "general")
    label = str(find(menu, "button", "channel").extra.get("label"))
    if "YouTube" not in label or "@perseval_BLR" not in label:
        failures.append(f"the channel button reads {label!r}")
    opened = []
    real_open = commands.webbrowser.open
    commands.webbrowser.open = lambda url, *a, **k: opened.append(url)
    try:
        st = types.SimpleNamespace(
            cfg={"lang": "en"}, lang="en", tray_commands=queue.Queue(),
            display=types.SimpleNamespace(alert=lambda *a, **k: None))
        for name in ("boosty_donate", "boosty"):
            commands.apply_menu_action(st, ("button", name))
    finally:
        commands.webbrowser.open = real_open
    if opened != [settings_io.BOOSTY_DONATE_URL, settings_io.BOOSTY_URL] or \
            opened[0] != "https://boosty.to/perseval/donate" or \
            opened[1] != "https://boosty.to/perseval":
        failures.append(f"the Boosty buttons opened {opened}")

    if failures:
        for f in failures:
            print("FAIL:", f)
        return 1
    print("OK: the quick panel, the settings window and every 2.7 control in it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
