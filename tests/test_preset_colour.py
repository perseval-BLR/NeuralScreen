"""A user preset keeps its own colour; switching presets does not carry it over (#210).

The colour sliders (saturation, exposure, contrast, warmth, tint) were global
config keys and a preset stored only the four NR sliders and the model. Save a
preset with the contrast at -20%, switch to another preset: the contrast
stayed at -20% there too, until the Colour block was reset by hand.

Checked on the real menu handler, with the apply slot and the disk stood in:

1. "Save preset" stores the colour shown at that moment;
2. picking another user preset sets the colour to that preset's own - a
   preset saved before this fix has none stored and loads the picture as it
   is (all 0); the menu sliders are told the values;
3. picking the first preset again brings its colour back;
4. a built-in profile leaves the colour alone (like the model, user rule
   15.09 - profiles move the four sliders only);
5. the colour never reaches the NR parameters - not in the apply request,
   not in the start-up params (resolve_params);
6. load_presets keeps a preset's colour, pulls it into -1..1, and drops a
   broken colour value without dropping the preset.

Fails before the change: the colour of the saved preset stays on step 2.

Run:  runtime\\python.exe tests\\test_preset_colour.py
"""
import contextlib
import io
import sys
import types
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BASE))
sys.path.insert(0, str(BASE / "app"))

import commands  # noqa: E402
import settings_io  # noqa: E402

COLOUR = settings_io.LENS_SIGNED_KEYS
GRADED = {"lens_saturation": -0.2, "lens_exposure": 0.0, "lens_contrast": -0.2,
          "lens_warmth": -0.15, "lens_tint": 0.08}
NEUTRAL = {key: 0.0 for key in COLOUR}
OLD = {"intensity": 0.7, "local_tone": 0.5, "local_structure": 0.5,
       "skin_structure": 0.5, "style": 1, "auto_mask": 0}


def _colour(cfg: dict) -> dict:
    return {key: float(cfg.get(key, 0.0)) for key in COLOUR}


def main() -> int:
    failures = []
    applied, states, alerts = [], [], []
    st = types.SimpleNamespace(
        lang="en", work_scale=1.0, pending_apply=None, worker=None,
        params={"intensity": 0.5, "local_tone": 0.5, "local_structure": 0.5,
                "skin_structure": 0.5, "style": 1, "auto_mask": 0},
        presets={"Preset 1": dict(OLD)},
        cfg=dict({"profile": "Natural"}, **GRADED),
        display=types.SimpleNamespace(
            alert=lambda text, *a, **k: alerts.append(text),
            menu=types.SimpleNamespace(set_state=states.append)))
    saved_layout, saved_apply = settings_io.save_menu_layout, commands.pipeline.request_apply
    settings_io.save_menu_layout = lambda st: True
    commands.pipeline.request_apply = (
        lambda st, scale, profile, params, *a, **k: applied.append((profile, dict(params))))
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            commands.apply_menu_action(st, ("button", "save_preset"))
            new = next((n for n in st.presets if n != "Preset 1"), None)
            if new is None:
                failures.append("Save preset made no preset")
                new = "Preset 2"
            elif _colour(st.presets[new]) != GRADED:
                failures.append(f"the saved preset holds {_colour(st.presets[new])}, "
                                f"expected {GRADED}")

            commands.apply_menu_action(st, ("profile", "Preset 1"))
            if _colour(st.cfg) != NEUTRAL:
                failures.append(f"an older preset (no colour stored) left the colour at "
                                f"{_colour(st.cfg)} - #210")
            told = {k: v for s in states for k, v in s.items() if k in COLOUR}
            if told != NEUTRAL:
                failures.append(f"the menu sliders were told {told}")

            commands.apply_menu_action(st, ("profile", new))
            if _colour(st.cfg) != GRADED:
                failures.append(f"the saved preset came back with {_colour(st.cfg)}")

            commands.apply_menu_action(st, ("profile", "Natural"))
            if _colour(st.cfg) != GRADED:
                failures.append(f"a built-in profile changed the colour to {_colour(st.cfg)}")

            leaked = [(p, sorted(set(params) & set(COLOUR))) for p, params in applied
                      if set(params) & set(COLOUR)]
            if leaked:
                failures.append(f"the colour reached the NR parameters: {leaked}")
            if len(applied) != 3:
                failures.append(f"{len(applied)} apply requests, expected 3")

        cfg = {"profile": new, "presets": {
            new: dict(st.presets[new]),
            "Wide": dict(OLD, lens_contrast=3.0),
            "Broken": dict(OLD, lens_tint="red"),
        }}
        loaded = settings_io.load_presets(cfg)
        if _colour(loaded.get(new, {})) != GRADED:
            failures.append(f"load_presets lost the colour: {loaded.get(new)}")
        if loaded.get("Wide", {}).get("lens_contrast") != 1.0:
            failures.append(f"an out-of-range colour was not pulled in: {loaded.get('Wide')}")
        if "Broken" not in loaded or "lens_tint" in loaded["Broken"]:
            failures.append(f"a broken colour value: {loaded.get('Broken')}")
        params = settings_io.resolve_params(cfg)
        if set(params) & set(COLOUR):
            failures.append(f"the start-up params carry the colour: {sorted(params)}")
    finally:
        settings_io.save_menu_layout = saved_layout
        commands.pipeline.request_apply = saved_apply

    for line in failures:
        print("FAIL:", line)
    if not failures:
        print("PASS: each preset keeps its colour; built-in profiles and the NR params "
              "do not take it")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
