# NeuralScreen

[![Buy me a coffee](https://img.shields.io/badge/Buy_me_a_coffee-Boosty-F15F2C?logo=boosty&logoColor=white)](https://boosty.to/perseval/donate) [![Support the project](https://img.shields.io/badge/Support_the_project-Boosty-F15F2C?logo=boosty&logoColor=white)](https://boosty.to/perseval)

**NVIDIA's DLSS 5 neural renderer, applied to your whole Windows desktop in
real time.** Everything on screen — games, video, photos — goes through the
same neural network that DLSS 5 games use, and comes back sharper.

> The guide below gets you running. How it works and what was measured:
> **[TECHNICAL.md](TECHNICAL.md)**. Русская версия:
> **[README.ru.md](README.ru.md)** / **[TECHNICAL.ru.md](TECHNICAL.ru.md)**.

> **Notice.** Not affiliated with NVIDIA; NVIDIA, DLSS and the NVIDIA logo
> are NVIDIA Corporation's trademarks. The bundled NVIDIA runtimes
> (`nvngx_dlssnr.dll`, `nvngx_dlssg.dll`) are NVIDIA's property, included
> unmodified, research/educational use only, no warranty, use at your own
> risk. Rights holders: say the word and the next build ships without them.

## How it looks

<table>
<tr><td><img src="https://raw.githubusercontent.com/perseval-BLR/NeuralScreen/main/docs/screenshot-main-light.png" alt="Menu, light theme" width="400"></td><td><img src="https://raw.githubusercontent.com/perseval-BLR/NeuralScreen/main/docs/screenshot-main-dark.png" alt="Menu, dark theme" width="400"></td></tr>
<tr><td><img src="https://raw.githubusercontent.com/perseval-BLR/NeuralScreen/main/docs/screenshot-settings.png" alt="Settings" width="400"></td><td><img src="https://raw.githubusercontent.com/perseval-BLR/NeuralScreen/main/docs/screenshot-windows.png" alt="Window list" width="400"></td></tr>
</table>

*The quick panel inside the overlay, in light and dark themes; the settings window; the
window list - and the **Before / after wipe** slider that splits the screen.*

## What you need

- **Windows 11**, or Windows 10 — reported working.
- **An NVIDIA RTX card.** **Validated** = reproduced locally; **reported** = user evidence;
  **unverified** = no successful run captured; **known failure** = the shipped runtime refuses or fails.

  | Family | Neural Rendering | Frame Generation |
  |---|---|---|
  | **RTX 50** | **validated** (5070 Ti) | **validated** (5070 Ti) |
  | **RTX 40** | **reported**, unresolved 4060 reports | **reported** (4080 Super ×2; 4060 needs retest) |
  | **RTX 30** | **unverified** | **known failure** (below Ada) |
  | **RTX 20** | **known failure** | **known failure** (below Ada) |

  Hybrid laptops and multi-GPU systems remain experimental; capture may use a slower fallback when the display is attached to the iGPU.

- **The latest NVIDIA driver, and Windows up to date.** Not a formality: the
  neural runtime talks to the driver directly; an old driver is the commonest
  reason it refuses to start or the picture never appears.
- **Nothing installed.** The release archive brings its own Python.

## Install

1. Download the archive from [Releases](https://github.com/perseval-BLR/NeuralScreen/releases)
   and unpack it anywhere. Everything is inside, including NVIDIA's runtime.
2. Run **`NeuralScreen.exe`**.

Windows will probably warn you about an unknown publisher — the program is not
signed with a paid certificate. Click *More info* → *Run anyway*, or use
`NeuralScreen.vbs` next to it.

To update, unpack the new version into its own folder and copy `config.json` there from the old one: settings and presets
come with it. There is no installer: to remove the program, delete the folder. Autostart is the one thing written outside
it — turn it off before you move or delete it.

> **Do not use it in competitive online games.** A fullscreen overlay over a
> game is what anti-cheat systems look for.

## Using it

The program sits in the tray and draws over your desktop. Press **Num2** for
the menu. The hotkeys are on the numpad, so **Num Lock has to be on**.

| Key | What it does |
|---|---|
| **Num2** | open / close the menu |
| **Num1** | neural rendering on / off |
| **Num7** / **Num8** | frame generation / the camera on / off |
| **Num3** | screenshot |
| **Num0** | start / stop recording, with sound |
| **Num4** / **Num6** | processing resolution down / up |
| **Num5** | capture the window under the cursor |
| **Ctrl+Alt+Q** | quit — works even when the program hangs |

Every key can be reassigned in Settings → Keys. While the
menu is open it takes the mouse and keyboard, so it works on top of a game;
closed, clicks go straight through it.

### Whole screen or one window

The whole screen is the default. **Source** switches between **Fullscreen**
and **Window mode**, which opens the list of windows (hovering a row highlights
the window); **Num5** takes the window under the pointer. The overlay follows
the window; resizing it, or picking another window on the same monitor while
nothing records, reconfigures the worker in place, with no black moment, and
**Follow the focused window** (Settings → Source) does that for the window
that keeps the focus 2.5 s. Minimising the window pauses processing.

## The menu

A quick panel: NR, FG and Camera tiles, the profiles as chips (**+** saves one), the strength, the FG step, the NR version (**Full** / **Lite**),
Screenshot / Record / Window, and **All settings** - a window with the sections below. **General** can put a button
for any section on the quick panel, one click away. The dot is green while NR runs.

- **Source** — the whole screen or one window, and which window.
- **Profile** — how strong the effect is, from *Faithful* to *Extreme*;
  *Natural* by default. The four sliders underneath are the same thing in
  detail. **Save preset** stores the current values - the Colour block
  included - under a name and puts it in the Profile list, **Delete preset** removes it, **Rename preset** under
  them renames the active one (Enter keeps, Esc cancels, a taken name is
  refused). Dark scenes are brightened automatically so shadows keep their
  detail. A profile moves the sliders only — the model below stays put.
- **Model** — *which* network produces the picture, as opposed to how
  strongly. Three of them, and they are three different outputs rather than
  three strengths: **Default** suits a desktop, **Natural** and **Cinematic**
  are tuned for games and soften photographs and small text (measured in
  TECHNICAL.md). A saved preset keeps the model it was saved with.
- **Camera** — **Fisheye** (on by default; **Field of view** = the game's FOV,
  110-120 typical; off-centre clicks land elsewhere), noise, vignette, aberration,
  **Small sensor** (tone), **Soft corners** (blur).
- **Colour** — saturation, exposure, contrast, warmth, tint; also without the Camera.
- **Before / after wipe** — leaves the left of the screen unprocessed; 0 = off.
- **Boost** — on by default. The network runs at a reduced resolution and a
  slider under the switch chooses which: measured on a 5070 Ti at 4K,
  **45.7 → 72.6 frames** at the default step and **83.4** at the lowest. The
  picture stays sharp — the result is composed onto your original frame, so
  text and edges keep full resolution. Turn it off to compare. **NR passes**
  under the slider repeats the pass: an experiment, priced in TECHNICAL.md.
- **DLSS 4.5 FG** — Frame Generation, off by default, with a ×2-×6 multiplier
  beside the switch (and on **Num7**; ×5/×6 on RTX 50). DLSS-G's own desktop
  build: the depth is flat and the motion is estimated, there is no engine
  cooperation, so UI and text can distort — the known cost of the approach.
  The header pairs the two honest rates when they differ: "47 / 111 fps" is
  the network's output, then what the presenter shows. DLSS-G has a hardware
  floor of its own: on a card below Ada the runtime refuses and **the switch
  flips back off with a short notice** — no silent ON. Validated on RTX
  50-series; adapters beyond it are unconfirmed.

The window's other sections: **Smoothness** (FG, frame limit), **Fine tuning** (model, NR version, Boost, NR passes), **Source**
(monitor/GPU, HDR), **Media** (screenshots, recording, Spout2, frame counter, file conversion), **Keys**, **General** (tray, **Scale**,
sections on the quick panel, theme, **12** languages, **Notifications**, the author's YouTube and Boosty) and **Advanced** (**Process priority**, diagnostics).

## NR runtimes

Two ship: **310.9.16** in `native/libraries/` (two models, tried first) and **310.8** in `native/` (RTX 20-50).
**RTX 50:** **NR version** on the quick panel picks the model. **Full** (default) is steadier and stronger; **Lite** takes about half the time (RTX 5080, 2560×1440: 2.2 against 3.9 ms, at the top resolution 3.1 against 6.8), but its effect is about a third weaker and a still picture flickers 2-3 times as much. **RTX 40 and older:** 310.9.16 does not run there - the first start checks it, falls back to 310.8 (its one model is the full one) by itself and says so once (again after an update); to drop both, delete `native\libraries\nvngx_dlssnr.dll` (again after each update).
Details: [`native/libraries/README.md`](native/libraries/README.md); your own runtime goes there under the same name.

## Recording and screenshots

**Num0** records to the configured folder, on the GPU by default (NVENC, 60 fps,
sound, no frame-rate cost; a recording an error cuts short is kept), with the
pointer unless a game hides it. The open menu is not: turn **Record on the GPU**
off for the 30 fps path, which draws it in. **Num3** freezes the frame, without
the menu, before any dialog; **Save As** or quiet, PNG or JPEG, in settings.

**Recording externally:**

- **OBS (recommended):** turn on **Spout2 output (OBS)** in the settings, then
  add a **Spout2 Capture** source in OBS. Works in any mode.
- **NVIDIA App:** it has no Spout input, so use one-window mode. In full-screen
  mode the overlay intentionally hides from Windows/OBS capture to prevent a
  feedback loop; use Spout or the built-in screenshot for the processed frame.

## If something is not working

**Nothing appears after launch.** The program first runs three synthetic
frames without desktop capture. A failed, unsupported or quarantined result
blocks the overlay instead of entering a restart loop. Use **Create diagnostic
package** on the Program tab (or the path in the failure dialog), then check
`NeuralScreen.log`.

**The overlay or the menu pointer is missing in a game.** True fullscreen
cannot have anything drawn over it — a Windows rule — and hides the system
cursor the overlay shows. Switch the game to *borderless*.

**The picture lags seconds behind.** The card cannot keep up; a pop-up says
so and what to lower. At FG ×5/×6, FG shares the card with NR: use **FG
Lite** or **FG matched to the display**, fewer NR passes or a lower work
scale. A focused, uncapped GPU-heavy game can starve NR under HAGS: cap the
game's frame rate, or turn HAGS off (no FG then).

**Everything is too bright and the sliders do nothing.** HDR is on for that
display. Turn it off (Win+Alt+B), or try **HDR compatibility** in the
settings — it is experimental; see [HDR setup](https://github.com/perseval-BLR/NeuralScreen/blob/main/docs/HDR.md).

**A key does nothing.** Something else claimed it; reassign it in the menu.

## Known limitations

- **True fullscreen games** cannot have an overlay drawn over them — borderless or windowed only.
- **HDR displays:** experimental, and off until you turn on **HDR compatibility** (Settings → Source). Recording and Spout exports stay SDR. See [HDR setup and limitations](https://github.com/perseval-BLR/NeuralScreen/blob/main/docs/HDR.md).
- **Windows 10 and multi-GPU systems are experimental** — adapter/output selection is covered by regression tests, but not by local multi-GPU hardware.
- **A rotated display:** 180° is turned back over on capture; 90° and 270° are not handled yet and come out with the sides swapped.
- **Pipeline latency** is 25–30 ms (10-15ms with Boost Mode) — fine interactively, not competitively; **processing resolution is capped at 2560×1440**, output is always your full native resolution.
- **Window/menu recovery:** the menu is re-shown, raised and redrawn after taskbar, monitor or GPU reactivation; a full driver reset remains hardware-dependent.
- **Lossless Scaling:** there is no supported direct hand-off; one-window mode uses a separate presenter, so LS can still select the source HWND and show two windows.
- **Frame generation on RTX 20/30:** there is no FSR FG backend; it is a research candidate, not a promised compatibility mode.

## License

The code here is source-available under the PolyForm Strict License 1.0.0: noncommercial use is free; distributing, modifying or copying it needs the licensor's permission - see [LICENSE](LICENSE). NVIDIA's runtimes
ship unmodified and remain NVIDIA's property: `native/nvngx_dlssnr.dll` is the leaked 310.8.0 build (sm_75/86/89/120 kernels, RTX 20-50), `native/libraries/nvngx_dlssnr.dll` is NVIDIA's
signed 310.9.16.0 NR runtime, `nvngx_dlssg.dll` is the public 310.9.16.0 redistributable — all as received, no guarantees, research-only. Interface faces: IBM Plex (OFL-1.1, `fonts/OFL.txt`).
