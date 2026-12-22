"""The screenshot folder: a configured dir is where Save As opens.

Issue #20: the user wanted a fixed output folder for screenshots. The
folder picker in the settings remembers the folder; the Save As dialog
then opens in it (the dialog itself always appears - the folder is the
starting point, not a replacement).

Checked: the payload carries the configured folder; the settings button
shows the folder in its caption; the dialog's initial dir comes from
the config.
"""
import importlib.util
import os
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))  # the modules live in app/

spec = importlib.util.spec_from_file_location("ns_main", str(BASE / "main.py"))
ns_main = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ns_main)


def main() -> int:
    failures = []

    # 1. The payload carries the configured folder.
    class _Menu:
        user_scale = 1.0
        user_height = None
        state = {"theme": "dark"}
        offset = [10, 20]

    cfg = {"profile": "Natural", "screenshot_dir": r"C:\Shots"}
    params = {"intensity": 1.0, "local_tone": 1.0,
              "local_structure": 1.0, "skin_structure": -1.0}
    payload = ns_main._menu_layout_payload(
        cfg, params, 0, "en", 0.65, 0.5, True, False, _Menu())
    if payload.get("screenshot_dir") != r"C:\Shots":
        failures.append(f"the folder did not persist: {payload.get('screenshot_dir')!r}")

    # 2. The configured folder is VISIBLE on the settings page, and the button
    #    beside it opens the picker. The direction split what used to be one
    #    button carrying the path in its caption into a path row plus an action
    #    ("Screenshot folder..." became path + "Change folder..."), so the folder
    #    is asserted on the row that now owns it - the intent (the user can see
    #    where screenshots go) is unchanged.
    import pygame
    os.environ.setdefault("SDL_VIDEODRIVER", "dummy")
    pygame.init()
    try:
        import display as display_mod
        disp = display_mod.Display(640, 360)
        disp.menu.set_state({"screenshot_dir": r"C:\Shots"})
        disp.menu.page, disp.menu.settings_tab = "settings", "media"
        disp.menu.layout(640, 360)
        row = next((it for it in disp.menu.items
                    if it.key == "shot_dir_path"), None)
        btn = next((it for it in disp.menu.items
                    if it.kind == "button" and it.key == "shot_dir"), None)
        if row is None:
            failures.append("no screenshot-folder row on the settings page")
        else:
            value = str(row.extra.get("value", ""))
            if "Shots" not in value:
                failures.append(f"the row does not show the folder: {value!r}")
        if btn is None:
            failures.append("no Change folder button on the settings page")
        else:
            label = str(btn.extra.get("label", ""))
            if "C:\\Shots" in label:
                failures.append(
                    f"the button still carries the path in its caption: "
                    f"{label!r}")
    finally:
        pygame.quit()

    # 3. The dialog's initial dir comes from the config. Checked on the
    #    SHAPE of the call, not on its text: the previous version grepped
    #    main.py for one exact line and broke the moment the dialog moved
    #    into dialogs.py, which told us nothing about the wiring.
    #
    #    The flow lives in commands.py now - opening the dialog is an answer
    #    to what the user asked for, and dialogs.py stayed a leaf.
    import ast
    src = (BASE / "app" / "commands.py").read_text(encoding="utf-8")
    passes_initial_dir = False
    for node in ast.walk(ast.parse(src)):
        if not isinstance(node, ast.Call):
            continue
        func = node.func
        name = (func.attr if isinstance(func, ast.Attribute)
                else getattr(func, "id", ""))
        if name not in ("ask_save_path", "_ask_save_path"):
            continue
        args = [a.id for a in node.args if isinstance(a, ast.Name)]
        args += [k.value.id for k in node.keywords
                 if isinstance(k.value, ast.Name)]
        if "initial_dir" in args:
            passes_initial_dir = True
    if not passes_initial_dir:
        failures.append("the dialog does not receive the initial dir")
    if "screenshot_dir" not in src.split("def open_save_dialog")[1][:800]:
        failures.append("open_save_dialog does not read screenshot_dir")

    print("=" * 60)
    if failures:
        print(f"FAIL: {len(failures)} - {failures}")
        return 1
    print("OK: the screenshot folder is where Save As opens")
    return 0


if __name__ == "__main__":
    sys.exit(main())
