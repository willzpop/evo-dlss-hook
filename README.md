# evo-dlss-hook

A `version.dll` for Assetto Corsa EVO that:

1. **Forces the DLSS Super Resolution preset** on every quality mode, DLAA
   included, each time EVO creates DLSS. In triple-screen mode EVO runs one DLSS
   per screen, and each screen can get its own preset: by default **L on the
   centre screen, K on the side screens**. On a 5070 Ti at DLAA, L costs about
   3.3 ms more per screen than K (pit box, all-L 26.9 fps vs all-K 36.3 fps with
   centre-only NR). So the expensive model only runs where you look.
2. **Runs DLSS 5 Neural Rendering on the centre screen only** of the triple
   setup. The side screens get the plain image. This is the same idea as the AC
   `dlssnr-centre` proxy (`..\dlssnr-centre-proxy`), whose NR logic is ported
   here.

NVIDIA's files are not touched or replaced. EVO ships the newest DLSS DLLs
(SR, frame generation and NR all at 310.9.16 with Streamline 2.14.16; checked
2026-12-13). Nothing newer had been released by then.

## How it works

EVO imports `VERSION.dll`, so Windows loads this file from the EVO folder at
start-up. It forwards every version.dll function to `System32\version.dll`, and
watches DLL loads (`LdrRegisterDllNotification`). When the NGX core (in the
NVIDIA driver) loads `nvngx_dlss.dll` / `nvngx_dlssnr.dll`, the hook points a
few of their exports (the export table entry, through a jump page next to the
module) at its own code. That code always ends by **jumping** to NVIDIA's
original function, so NVIDIA's DLL still sees the NGX core as its caller
(`nvngx_dlssnr.dll` refuses other callers). Signature checks are unaffected:
the signed files load exactly as before and are only changed in memory.

| NVIDIA export | What the hook does first |
|---|---|
| `nvngx_dlss.dll` `D3D12_CreateFeature` | Sets `DLSS.Hint.Render.Preset.{DLAA,Quality,Balanced,Performance,UltraPerformance,UltraQuality}` to `Preset` (centre) or `SidePreset` (sides) and logs what EVO asked for. A create can't see its screen, so the hook goes by the create order inside a batch. EVO creates the three screens back to back (left, centre, right), just before each one's first evaluate |
| `nvngx_dlss.dll` `D3D12_EvaluateFeature` / `ReleaseFeature` | Ties each new DLSS feature to its create and reports DLSS SR fps as `[sr-stats]`, even with NR off. When the output is one wide texture, it checks the screen from `DLSS.Output.Subrect.Base.X` and learns the order if it was wrong. In-car EVO gives each screen its own 2560×1440 output, so the log shows `single-screen view` there and the order isn't checked |
| `nvngx_dlssnr.dll` `D3D12_EvaluateFeature` | One wide triple image: copies the side thirds Color→Output and runs NR only on the centre third (DLSSNR subrect parameters). One call per screen: centre forwarded, sides copied |
| `nvngx_dlssnr.dll` `Init_Ext` / `CreateFeature` / `ReleaseFeature` | Logging and resetting the screen detection |

If the NVIDIA app's DLSS override makes the NGX core load DLSS from
`C:\ProgramData\NVIDIA\NGX\models\dlss\...` instead of the EVO folder, that copy
is hooked too.

## Install (EVO closed)

0. Get the zip from [Releases](https://github.com/willzpop/evo-dlss-hook/releases/latest)
   and unzip it into the EVO folder, which does steps 1 and 2. Or build it yourself:
1. Copy `build\version.dll` to the EVO folder
   (`...\steamapps\common\Assetto Corsa EVO\version.dll`).
2. Copy `evo_dlss.ini` to `...\Assetto Corsa EVO\evo-dlss\evo_dlss.ini`.
   (If it is missing the hook creates the folder and uses the defaults: preset
   L, centre-only NR.)
3. In EVO turn Neural Rendering on as usual. The hook does not turn it on.

**Revert:** delete `version.dll` from the EVO folder. Steam's "verify files"
does not remove it because the game does not ship a file with that name.

## Use

- **Ctrl+Shift+N** in game cycles NR: centre-only → full (pass-through) → off →
  centre-only. Use it for an A/B FPS comparison in one session.
- Change the shortcuts in `evo_dlss.ini` `[centre]`: `Hotkey=` (cycle), plus
  optional `HotkeyCentre=`, `HotkeyFull=`, `HotkeyOff=` that jump straight to
  one mode. Write them like `Ctrl+Shift+N`, `Alt+F9`, `F10` or `Ctrl+Num1`.
  The log's `[config]` line shows what was read; a key it can't read is logged
  as a WARNING and keeps its default. Old `HotkeyVK=` settings still work.
- After each switch a small text ("NR: centre only" / "NR: full" / "NR: off",
  and "Side-screen VRS: on/off" for the VRS key) shows near the top of the
  centre screen for `OsdSeconds=` (default 2; 0 = no text). It is a separate
  click-through window that never takes focus; it is only created on the first
  switch and costs nothing while hidden. It needs EVO in borderless mode (an
  exclusive-fullscreen game would cover it).
- `evo_dlss.ini` is re-read every second. A preset change applies the next time
  EVO creates DLSS (change the DLSS mode in the video settings, or restart).
- Log: `<EVO>\evo-dlss\evo_dlss.log` (previous run: `evo_dlss.prev.log`).
  Check for:
  - `[module] loaded ...nvngx_dlss.dll` + `DLSS SR NVSDK_NGX_D3D12_CreateFeature: hooked`
  - `[DLSS SR] create ...` + `create #2 of this batch -> centre screen ... preset L`
    (`#1`/`#3` -> left/right, preset K)
  - `[classify] ... wide` (or `frame-gap` / `pointer-cycle` for per-screen NR)
  - `[stats]` every 5 s: fps, NR calls, copied calls (only while NR runs).
  - `[sr-stats]` every 5 s: fps from DLSS SR and the presets in use, e.g. `L,K,K`.
- The main menu is a single screen, the first create of its batch, so it gets
  `SidePreset`. That doesn't matter in a menu.

## Foveated quality

In AC, CSP's `[FSR] FOVEATED` mode ran DLSS on the centre and a cheaper
upscaler on the sides. EVO has no such mode, but in-car it runs one DLSS per
screen, so the hook does the equivalent: the full-quality model (L) and Neural
Rendering on the centre screen, the cheaper model (K) and the plain image on the
sides. Merging the three DLSS passes into one would not help. DLSS and NR cost
scales with pixels, and EVO already draws the scene for all three screens in one
pass (view instancing).

EVO renders all three screens at one resolution (its own DLSS mode), so the
hook cannot give the sides a lower render resolution than the centre. To trade
quality for frame rate on all screens, lower EVO's DLSS mode (DLAA -> Quality ->
Balanced -> Performance).

### Side-screen variable rate shading (experimental, off by default)

`[vrs] Enable=1` shades the side thirds of EVO's 3-screen render target
coarsely (D3D12 VRS tier 2 shading-rate image, `SideRate=2x2` .. `4x4`). The
hook tracks render-target views and binds the image whenever EVO binds a
render target three 16:9 screens wide. Passes that write only 8/10-bit targets
(final image, HUD) are left alone unless `LdrPasses=1`. Ctrl+Shift+V toggles it
live once installed (it installs only if Enable=1 at start-up).

Measured at Spa in the pit box at DLAA (L centre, NR centre-only): 31.8 fps
off, 36.3 fps at 2x2, 38.0 fps at 4x4. But it causes bad ghosting on the
sides: foliage and fences leave faded copies in the sky, because DLSS
accumulates the coarse, blocky shading over time. That's why it's off.

### Settings panel

Ctrl+Shift+D (`[panel] Hotkey`) opens a small panel on the centre screen. Up/Down
pick a row, Left/Right change it: NR mode, low-res NR on/off, its size and
strength, side coarse shading, and the centre and side DLSS models (those two
apply after a restart). Every change is saved to `evo_dlss.ini`. The arrow keys
are kept from the game while the panel is open; it closes after 20 s without a
key press. Code: `src/panel.h`.

### Low-resolution Neural Rendering (experimental, off by default)

`[lowres] Enable=1` (or Ctrl+Shift+R in game) runs NR on a shrunken copy of the
centre screen (`Scale=0.5`, as in the supplied ini, = 25% of the pixels; 0.667 =
44%). The hook draws the centre
third into a scratch texture at the lower size, lets NR work on that, then adds
only what NR changed, scaled back up, onto the full-resolution image. So the
image keeps its sharpness and NR's lighting change is slightly softer. It works
only with `[centre] Mode=1` in triple-screen view. The second step is recorded
at the next NR call (the right screen's, which the hook skips), because the
hook never gets control back after NVIDIA's code. Code: `src/lowres_nr.h`.

### Neural Rendering before upscaling?

No. EVO runs DLSS NR after Super Resolution, on the upscaled, tone-mapped
8-bit image (Color at output size, Depth/MVec at render size), which is the
order NVIDIA designed it for. SR's input is the HDR scene colour before
tone mapping. Running NR there would feed it an image type it is not made for,
and SR would then upscale NR's frame-to-frame output and tone-map it again.

## Build

Needs Visual Studio Build Tools with the C++ workload (MSVC, ml64, Windows SDK).

```
build.cmd
```
