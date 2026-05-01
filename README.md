# OBS Conditional Render Delay

A C++ OBS filter plugin that adds a video render delay to a source — but **only when a configured "trigger" source is visible in the current program scene**. When the trigger isn't present, the filter passes through with no delay.

## Use case

You have a scene with a [camera] + [intro browser source on top]. The intro takes ~50 ms to render its first opaque frame on cut, so during those 50 ms the camera flashes through underneath.

Add this filter to the camera, set the trigger to the intro source, set the delay to ~80–150 ms. On cut to that scene the camera is suppressed during the delay window, the intro covers the canvas with no flash, and after the delay the camera output begins (delayed by N ms while the scene is live). In other scenes (no intro) the filter is fully passthrough — camera is live.

## How it works

- Each frame the filter walks the current program scene's source items (recursing through nested scenes/groups) and checks whether the configured trigger source is present *and* visible (eyeball icon).
- **Trigger not visible:** `obs_source_skip_video_filter` (passthrough). Buffer texrenders are reset to empty so the next engagement is instant.
- **Trigger visible:** standard render-delay buffering — capture the source's video into the back of a circular buffer of `delay_ms / frame_interval` GPU texrenders, draw the front. Empty buffer slots draw a transparent quad with `(GS_BLEND_ONE, GS_BLEND_ZERO)` blend, which actively overwrites the framebuffer to fully transparent (otherwise OBS leaves the previous filter's output visible — that was the source of the "filter doesn't hide camera" bug during development).
- Visibility is checked in both `video_tick` AND `video_render` so the filter engages on the very first frame of the new scene regardless of which fires first.

## Required setup

1. **Add the filter to the source you want to delay** (e.g. your video capture device): right-click → Filters → + → **Conditional Render Delay**.
2. **Trigger Source** dropdown: pick the source whose visibility activates the delay (e.g. your intro browser source).
3. **Delay (ms)**: how long to suppress / buffer. 80–150 ms is usually enough to mask a browser intro flash. Range 0–10000 ms.

## Build

```powershell
cmake -S . -B build -G "Visual Studio 16 2019" -A x64
cmake --build build --config Release --parallel
```

OBS deps and Qt6 are downloaded automatically via `buildspec.json` on first configure.

## Install

Run from an **elevated** PowerShell:

```powershell
& 'C:\Users\griff\dev\obs-conditional-delay\install-admin.ps1'
```

The script auto-kills `obs64.exe`, copies `build\Release\obs-conditional-delay.dll` to `C:\Program Files\obs-studio\obs-plugins\64bit\`. This OBS install only scans Program Files — per-user paths are not used.

## Files

- `conditional-delay-filter.c` — the entire filter: source enumeration, visibility detection, GPU frame buffer (adapted from OBS's built-in `gpu_delay`), passthrough/engage/transparent-clear paths, frontend event hook for change-of-program-scene re-evaluation.

## Known cosmetic warning

`Failed to load 'en-US' text for module: 'obs-conditional-delay.dll'` — the install script doesn't copy `data/locale/`. Harmless because the plugin doesn't use `obs_module_text()` for any user-visible strings (settings labels are inline).
