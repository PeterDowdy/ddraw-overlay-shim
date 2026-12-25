# ddraw-overlay-shim

A lightweight 32-bit DirectDraw 7 hardware overlay shim (`ddraw.dll`) for running legacy PC game cutscenes under **Wine / Proton / Lutris** (and modern Windows 10/11).

## Why this exists

Many late-90s and mid-2000s Windows games — including GOG releases that use `theovorb.dll` (such as *Heroes of Annihilated Empires*), older Bink overlay players, and DirectShow Overlay Mixer video players — render cutscenes using **DirectDraw 7 hardware overlays** (`DDCAPS_OVERLAY`, `DDSCAPS_OVERLAY`, `UpdateOverlay`, `Flip`) with YUV surfaces (`YV12`, `I420`, `YUY2`, `UYVY`).

Neither Wine/Proton's built-in `ddraw.dll` nor modern Windows 10/11 advertises `DDCAPS_OVERLAY`, and common wrappers like DXVK/DxWrapper either don't wrap DirectDraw or reject planar YUV formats like `YV12`. As a result, cutscenes silently skip or show a black screen.

`ddraw-overlay-shim` bridges that gap:
- Forwards `DirectDrawCreate` directly to the real system `ddraw.dll` so normal game startup checks aren't disturbed.
- Implements `DirectDrawCreateEx` (`IDirectDraw7`) advertising `DDCAPS_OVERLAY` and FourCC support (`YV12`, `I420`/`IYUV`, `YUY2`, `UYVY`, plus `RGB565`/`RGB555`/`RGB32`).
- Converts overlay frames to BGRA32 and presents them via Direct3D 9 (`StretchRect`, hardware bilinear scaling, with automatic GDI fallback) on a borderless, click-through, topmost overlay window (`WS_EX_NOACTIVATE | WS_EX_TRANSPARENT`) with black letterboxing so DXVK/D3D9 and DirectDraw never fight over the game window.

## Usage (Proton / Wine / Lutris)

1. Download `ddraw.dll` from the [Releases](../../releases) page.
2. Place `ddraw.dll` next to the game executable (for *Heroes of Annihilated Empires*, inside `drive_c/game/Data/`).
3. Configure Wine/Proton to load the local DLL first:
   - **Steam / Proton launch options:**
     ```bash
     WINEDLLOVERRIDES="ddraw=n,b" %command%
     ```
   - **Lutris:** Runner options → DLL overrides → Key: `ddraw`, Value: `n,b`.

### Optional Debug Logging

Set `DDRAW_OVERLAY_LOG=1` in the game's environment to write diagnostic logs to `ddraw_overlay_shim.log` in the working directory.

## Building from source

Requires a 32-bit MinGW-w64 cross-compiler (`mingw32-gcc` on Fedora, `mingw-w64` on Debian/Ubuntu):

```bash
make
```

This produces a self-contained 32-bit `ddraw.dll` with no external runtime DLL dependencies.

## License

MIT License — Copyright (c) 2026 Peter Dowdy. See [LICENSE](LICENSE).
