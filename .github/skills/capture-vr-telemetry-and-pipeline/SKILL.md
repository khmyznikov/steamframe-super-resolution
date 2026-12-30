---
name: capture-vr-telemetry-and-pipeline
description: Inspect a standalone VR game's runtime, engine, graphics API, and loaded SRL layers, capture standardized live gameplay FPS/reprojection/GPU-ms/wattage telemetry and logs on Valve Steam Frame, and generate PR-ready Markdown comparison tables. Use when profiling a local VR game, diagnosing low FPS or reprojection, verifying SRL layer attachment, or collecting PR evidence artifacts.
---

# Capture SRL Pipeline, Telemetry, & Log Artifacts

Use `scripts/sf_vr_inspect_game.py` and `scripts/sf_vr_capture.py` to inspect how a VR game renders on Steam Frame and collect reproducible, apples-to-apples performance & power evidence.

## 1. Discover Installed Games & Inspect the Rendering Pipeline

First, list installed titles on the headset to find the exact Steam `AppID`, runtime, and engine classification:

```sh
python scripts/sf_vr_inspect_game.py --ssh steamos@10.86.200.233 list
```

Next, launch the game into a real scene/lobby and run `inspect` to capture its live `/proc/<pid>/maps`, `/proc/<pid>/environ`, graphics API (`vulkan_turnip` vs `gles_zink`), hot CPU threads, and `steamvr.vrsettings`:

```sh
python scripts/sf_vr_inspect_game.py --ssh steamos@10.86.200.233 inspect \
  --appid <APPID> --output-dir artifacts/<APPID>
```

This writes `artifacts/<APPID>/pipeline_<APPID>.json` and `artifacts/<APPID>/pipeline_<APPID>.md`. Check **Section 4 (`Diagnostics & Warnings`)** carefully:
- **Valve built-in SGSR (`sharpeningOverride` in `steamvr.vrsettings`):** Steam Frame enables `steamvr.sharpening = true` globally by default. In `vrcompositor`, `sharpeningOverride = 2` forces Valve's built-in SGSR **OFF** (required for all 2-pass In-Layer SRL modes so it never double-sharpens), whereas `sharpeningOverride = 1` forces `DrawSceneFoveated` **ON** (required when `1-Pass Fuse` is active so SRL's fused shader runs in place of Valve's). `sf_vr_hud` manages and restores this automatically.
- **Hidden refresh-rate caps:** Check `preferredRefreshRate` in `steamvr.vrsettings` (`72` / `80` / `90` / `120`) and `android_playerprefs` / engine `.cfg` files if FPS caps below the display rate.
- **Lepton Hardware FDM verification:** On Lepton Android titles with `fdm=1`, confirm `/proc/<pid>/environ` shows `ENABLE_VULKAN_FDM_INJECTION_LAYER=1`, `FDM_DEBUG=enable`, and `FOVE_LEVEL=med` (if `sf_vr_hud` or Steam launched with stale options, `DISABLE_VULKAN_FDM_INJECTION_LAYER=1` / `FOVE_LEVEL=0` leaves the layer inert!).
- **Deleted `.so` check:** If any mapped layer shows `(deleted)`, restart the game (or `steamvr.service` for `vrcompositor`) before benchmarking.

## 2. Capture Controlled Gameplay Telemetry & Logs

Always capture **in an actual representative level/track** (not just a blank loading screen), holding the headset on-head (or triggering proximity/eye-tracking active state) for at least `8–10 seconds` (`4–5 × 2.0 s` windows = `720–1200` frames):

```sh
# 1. Stock baseline (Upscaler OFF in HUD, verified via sf_vr_hud --verify-stock <APPID>)
python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 \
  --appid <APPID> --label stock --duration 10 --window 2 \
  --notes "Track/Map name, stock settings" --output-dir artifacts/<APPID>

# 2. Candidate preset(s) in the exact same scene/track
python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 \
  --appid <APPID> --label perf_120hz --duration 10 --window 2 \
  --notes "Same track, 1728^2 1-Pass Fuse Crisp + FDM @ 120 Hz" --output-dir artifacts/<APPID>
```

Each capture produces:
- `artifacts/<APPID>/<label>.json`: Per-window & total `IVRCompositor` counters (`fps`, `reproj_pct`, `dropped_frames`, `app_gpu_ms`, `app_cpu_ms`, `comp_gpu_ms`), OpenXR/OpenVR layer GPU timestamps (`layer_gpu_ms`), `delta_fused_binds` vs `delta_orig_binds`, and `MAX34417` power rails (`total_vph_w`, `gpu_w`, `cpu_w`, `npu_w`, `gpu_mhz`, `gpu_temp_c`, `fan_rpm`).
- `artifacts/<APPID>/<label>.logs.txt`: Bounded `sf-vr-hud` systemd journal + `vrcompositor.txt` tail for debugging.

> **Important Note on OpenVR `last_unpack_ms`:** In OpenVR telemetry, `last_unpack_ms` measures CPU submission wall time, **not** GPU shader time. Always rely on `app_gpu_ms` / `comp_gpu_ms` from `sf_vr_capture.py` (`IVRCompositor`) or Vulkan `last_gpu_upscale_ms` hardware timestamps!

## 3. Generate the PR Comparison Table

```sh
python scripts/sf_vr_capture.py compare \
  artifacts/<APPID>/stock.json \
  artifacts/<APPID>/perf_120hz.json \
  artifacts/<APPID>/bal_90hz.json \
  --markdown artifacts/<APPID>/SUMMARY.md
```

## 4. Interpreting Frame Budgets & VSync Cliffs on Steam Frame

SteamVR requires the game to finish rendering ~`0.8–1.0 ms` before VSync so `vrcompositor` can warp to scanout:
- **`120 Hz` (`8.33 ms` period):** Keep `app_gpu_ms <= ~7.35 ms` (and `app_cpu_ms <= ~7.5 ms`) for `< 1%` reprojection.
- **`90 Hz` (`11.11 ms` period):** Keep `app_gpu_ms <= ~9.9 ms` for `0%` reprojection.
- **`80 Hz` (`12.50 ms` period):** Keep `app_gpu_ms <= ~11.2 ms` for `0%` reprojection.
- **`72 Hz` (`13.89 ms` period):** Keep `app_gpu_ms <= ~12.5 ms` for `0%` reprojection.

## 5. Recording 60 FPS Hardware-Encoded Showcase Clips (`scripts/sf_vr_record.py`)

When recording visual A/B or `Perf HUD` showcase `.mp4` footage on Steam Frame, **never** use software `ffmpeg -c:v libx264` on `/dev/video99` (which saturates CPU cores and triggers `v4l2cam`'s per-frame `/proc` scan) or stage recordings in RAM-backed `/tmp`. Use `scripts/sf_vr_record.py`, which runs `sf_vr_record` pinned strictly to Little Cores `CPU 0–1` (`EGL` 3-slot async `PBO` + `ARMv8 NEON` `RGBA→NV12` + Qualcomm `Iris` `/dev/video-enc0` hardware H.264/HEVC ASIC + PipeWire stereo audio, staged in `~/.cache/sf-vr-record/`):

```sh
python scripts/sf_vr_record.py record --ssh steamos@10.86.200.233 \
  --preset 1080p60 --label showcase_clip --duration 12
```
- **In-Layer 2-Pass & Split-Screen modes (`sgsr1`, `crisp`, `fgpu`, `sgsr2`, `*_split`):** `system.HeadsetView` captures 100% of the upscaled output, Split-Screen divider, Foveal Rings, and `Perf HUD`.
- **`1-Pass Fuse` (`passthru` + `compfuse=1`):** `fsharp_vr_*.frag` runs during HMD lens scanout after `HeadsetView`; use `HeadsetView` to demonstrate locked `120 FPS` + `Perf HUD` frame-time graphs, and toggle `crisp_split` / `sgsr1_split` briefly to demonstrate shader pixel sharpness side-by-side.

## 6. Privacy-Scrubbed User Bug Reports (`scripts/sf_vr_bugreport.py`)

For non-development triage (or when helping a non-technical user capture crashes, SteamVR restarts, or layer issues without compiling code), use **App Settings -> Collect bug report data** (up to 5 minutes, crash-recoverable, always OFF on startup, saved to `~/Downloads/srl-bugreport-*.zip`) and skill `investigate-bug-report`:

```sh
python scripts/sf_vr_bugreport.py latest --ssh steamos@10.86.200.233
# Or inspect a user-attached .zip directly:
python scripts/sf_vr_bugreport.py inspect path/to/srl-bugreport-*.zip
```

