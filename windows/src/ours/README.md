# windows/src/ours — Windows additions (RX 7000 / RDR2 work)

Unofficial, noncommercial fork of [TheAutomatic/DLSSNR-AMD](https://github.com/TheAutomatic/DLSSNR-AMD)
(PolyForm Noncommercial 1.0.0; upstream MIT parts by mochizuki0323). All original notices in `LICENSE` and
`NOTICE` are kept unchanged. Everything in this folder is ours; changes outside it are kept small so upstream
releases can be merged. Not affiliated with NVIDIA, AMD, Rockstar Games or the upstream author.

**Story Mode only.** Do not use any of this in Red Dead Redemption 2's online mode (Red Dead Online).

## What is in this repository, and what is not
- No NVIDIA file: each user extracts the NR model from their own `nvngx_dlssnr.dll` at install time, exactly as
  upstream does.
- No AMD binary: the FSR upscaler and frame generation are AMD's own signed runtime DLLs
  (`amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`, `amd_fidelityfx_framegeneration_dx12.dll`),
  which the user places in `<game>\dlssnr-amd\ffx\`; they are loaded at run time, never modified. Only AMD's
  FidelityFX API headers (MIT) are included, in `windows/third_party/fidelityfx/`.
- The game's files are never modified.

## Features
1. **Native Windows build** — `bash build_win.sh` builds the Windows package on Windows with MSYS2, no Linux/WSL
   (see that script's header for the MSYS2 packages). Its shaders and ACO records are byte-identical to
   upstream's v0.0.9m12 release (2231/2231 files).
2. **FSR 2 route** (`nr_fsr2_hook.cpp`) — games that ship FSR 2 as DLLs (`ffx_fsr2_api_x64.dll`, e.g. Red Dead
   Redemption 2) have `ffxFsr2ContextDispatch` hooked: NR runs before the upscaler, at render resolution, with
   the game's depth and motion vectors. Works in exclusive fullscreen.
3. **Upscaler swap** (`nr_upscaler_swap.cpp`) — the game's FSR 2 dispatch runs on AMD's current upscaler
   through the FidelityFX API instead: FSR 3.1, or FSR 4.1 where the driver offers it (RX 7000 with Adrenalin
   26.6.2 or later). Falls back to the game's FSR 2 if it cannot run.
4. **Frame generation** (`nr_framegen.cpp`) — AMD FSR frame generation on a game that has none: the game's swap
   chain is made as AMD's frame-generation swap chain, fed every frame from the FSR 2 dispatch. Experimental:
   the HUD is still interpolated (no HUD-less picture yet).
5. **In-game tools** — OSD lines (F7: fps, NR cost, upscaler, frame generation), an automatic round of settings
   (F8, `[OursSweep]`, results in `dlssnr-amd-sweep.csv`) and a per-kernel GPU profile (`dlssnr-amd-profile.csv`).

## Settings (`dlssnr-amd.ini`)
```
[Ours]
Fsr2Hook = 1          ; the FSR 2 route (0 = off)
Upscaler = fsr4       ; fsr2 (the game's) | fsr3 | fsr4 | best
FrameGen = 0          ; 1 = AMD frame generation on the game's swap chain (needs a game restart)
FrameGenOn = 0        ; generation at start
FrameGenKey = Insert  ; switches generation in game
OsdKey = F7
SweepKey = F8
```
In Red Dead Redemption 2 avoid F6 for NR's own toggle (`NRToggleKey`): F6 is the game's Photo Mode.

## Measurements (RX 7800 XT, 2560x1440, RDR2 FSR 2 Quality, CC_SMALL_FP8_EXPERIMENTAL, fast passes, NR at 0.70)
| Upscaler | NR cost | FPS (average of 9 rounds) |
|---|---|---|
| FSR 2 (the game's) | ~6.6 ms | ~55 |
| FSR 3.1 | ~6.6 ms | ~55 |
| FSR 4.1 | ~6.6 ms | ~52 |

## Credits
- [TheAutomatic/DLSSNR-AMD](https://github.com/TheAutomatic/DLSSNR-AMD): the project this is a fork of — the NR
  network on AMD, the routes, NR Control and everything outside this folder.
- mauri870: the RDNA3 work (INT4 layers, RDNA3 ACO records) the RDNA3 support builds on.
- AMD: FidelityFX API headers (MIT) and the runtime the upscaler swap and frame generation use.
