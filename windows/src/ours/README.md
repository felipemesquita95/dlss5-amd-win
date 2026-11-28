# windows/src/ours — Windows additions (RX 7000 / RDR2 work)

Noncommercial fork of [TheAutomatic/DLSSNR-AMD](https://github.com/TheAutomatic/DLSSNR-AMD)
(PolyForm Noncommercial 1.0.0; upstream MIT parts by mochizuki0323). All original notices in
`LICENSE` and `NOTICE` are kept unchanged. Everything in this folder is ours; changes outside it are
kept as small as possible and listed below, so upstream releases can be merged.

No NVIDIA file is part of this repository: each user extracts the model from their own
`nvngx_dlssnr.dll` at install time, exactly as upstream does.

## 1. Native Windows build (done)
Builds the Windows package on Windows with MSYS2, no Linux/WSL:
`bash build_win.sh` (see the header of that script for the MSYS2 packages).
The network shaders and ACO records it produces are byte-identical to upstream's official
release (2231/2231 files checked against v0.0.9m12).

Upstream files touched: `windows/build/x86/build32.sh` (Windows.h shim uses `#include_next`,
because Windows file names are case-insensitive). New files: `build_win.sh`, `fetch_deps_win.sh`.

## 2. FSR 2 route — `fsr2_hook` (planned, next)
Many games (e.g. Red Dead Redemption 2) ship AMD FSR 2 as separate DLLs
(`ffx_fsr2_api_x64.dll`, `ffx_fsr2_api_dx12_x64.dll`). Hooking `ffxFsr2ContextDispatch` gives the
pre-upscale colour, depth, the engine's motion vectors, jitter and reset — the same inputs the
OptiScaler route gets — without OptiScaler, so it also works in exclusive fullscreen.
NR then runs at render resolution (cheaper) with real motion vectors (fixes ghosting on hair).

## 3. Reduced post-upscale — `post_reduced` (planned)
For games without a hookable upscaler (standalone route): downscale the final frame, run NR on
it, and add only NR's high-frequency delta back onto the full-resolution frame
(idea from xenmods/DLSSNR-Cost-Scaler, MIT).

## Settings (planned, `dlssnr-amd.ini`)
```
[Ours]
Position = auto      ; auto | pre (FSR 2 hook) | post | post-reduced
PostScale = 0.58     ; post-reduced: NR resolution relative to the output
```

## Measurements (RX 7800 XT, 1440p, RDR2, CC_SMALL_FP8)
| Path | NR resolution | NR cost | FPS |
|---|---|---|---|
| NR off | — | — | ~100 |
| standalone (post-upscale, today) | 2560x1440 | ~29–31 ms | ~35 |
| target: pre-upscale via FSR 2 (Balanced) | ~1506x847 | ~13 ms (est.) | ~45+ (est.) |
