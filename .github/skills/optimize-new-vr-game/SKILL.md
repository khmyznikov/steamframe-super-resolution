---
name: optimize-new-vr-game
description: End-to-end workflow for optimizing an unexplored standalone/local VR game on Valve Steam Frame with SteamFrame Super Resolution Layer (SRL), selecting upscalers and hardware levers, adding hardware-verified Curated Presets without coupling game hacks into shared code, and packaging a complete Pull Request with telemetry artifacts. Use when asked to support, profile, or optimize a new standalone VR title for SRL.
---

# Optimize a Standalone VR Game with SRL & Package a Pull Request

> **Scope:** SteamFrame Super Resolution Layer (**SRL**) optimizes **local / standalone VR games** running natively on the Steam Frame headset—never PCVR / Steam Link video streaming.

Follow this workflow whenever optimizing an unexplored VR game on Valve Steam Frame so your resulting presets and code changes are clean, decoupled, reversible, and backed by hardware evidence.

## Phase 1 — Establish a Clean Stock Baseline

1. **Inspect the title's runtime & rendering stack** (see skill `capture-vr-telemetry-and-pipeline`):
   ```sh
   python scripts/sf_vr_inspect_game.py --ssh steamos@10.86.200.233 inspect \
     --appid <APPID> --output-dir artifacts/<APPID>
   ```
2. **Verify 100% stock state first:** Ensure Upscaler is **OFF** for `<APPID>` (`sf_vr_hud --verify-stock <APPID>` returns `clean_stock: true`).
3. **Capture Stock Gameplay Baseline:** Run a `10 s` capture in a repeatable, demanding gameplay scene (not an empty menu):
   ```sh
   python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 \
     --appid <APPID> --label stock --duration 10 --output-dir artifacts/<APPID>
   ```

## Phase 2 — Choose Upscaler & Optimization Levers by Architecture

Use `pipeline_<APPID>.md` (`runtime`, `engine`, `detected_graphics_stack`) and visual style to pick candidate tiers:

1. **Visual Style → Upscaler (`Mode`):**
   - **Clean geometric / cel-shaded / high-contrast UI & fonts** (*Pistol Whip*, *SUPERHOT VR*, *Beat Saber*): Use **`Crisp`** (`sharpness = 0.85–1.00`, `fxaa = 0`).
   - **Natural textured 3D worlds & smooth lighting gradients** (*Synth Riders*, *Moss*, *Alyx*-style scenes): Use **`SGSR 1`** (`sharpness = 0.45–0.65`, `fxaa = 1`).
   - **OpenVR titles submitting depth + projection matrices** (*Half-Life 2: VR Mod*, etc.): Test **`SGSR 2`** (`mode=sgsr2`, `zerocopy=1`, `compfuse=1` `Calm` lens pass) for `72/80 Hz` Balanced/Quality, and **`SGSR 1`** (`zerocopy=1`) for `90 Hz` Performance.

2. **Frame-Rate & Power Levers:**
   - **Unlocking `120 Hz` (`< 7.35 ms` `app_gpu` target):**
     - Enable **`1-Pass Fuse`** (`mode=passthru`, `compfuse=1`, `compalgo=crisp|calm`) to eliminate the intermediate `2880²/3024²` upscale render target (`saves ~2.0–2.9 ms` GPU + `~25–30%` GPU power).
     - On **Lepton Android Vulkan** titles (`runtime == lepton_android`, `vulkan_turnip`), pair `1-Pass Fuse` with **`Hardware FDM`** (`fdm=1` → `ENABLE_VULKAN_FDM_INJECTION_LAYER=1 LEPTON_ENV_FDM_DEBUG=enable LEPTON_ENV_FOVE_LEVEL=med`), which cuts peripheral shading cost by another `~1.5–2.1 ms` while keeping `1:1` native gaze density.
   - **Optical `1:1` `90 Hz` (`< 9.9 ms` `app_gpu` target):**
     - Test 2-Pass In-Layer `1728² → 3024²` or `1920² → 3024²` (`ROI = 448–684`, `eyetrack = 1`) vs `1-Pass Fuse` and verify visual sharpness + `0.0%` reprojection in-headset.
   - **Proton / Host Linux CPU-bound titles (`app_cpu_ms` near frame budget):**
     - Enable **`CPU Affinity`** (`affinity=1`) to pin the main thread to Cortex-X4 Prime (`CPU 7`) and render/DXVK threads to Cortex-A720 (`CPU 2–6`) away from `softapmanager`.

## Phase 3 — Strict Architectural Guardrails (If Core Code Changes Are Needed)

If the new game exposes a runtime quirk or needs an engine-specific optimization:
- **Never break already-validated titles** (*Half-Life 2: VR Mod* `658920`, *Pistol Whip* `1079800`, *Synth Riders* `885000`, *Beat Saber* `620980`, *Moss* `846470`). Do not alter `Calm SGSR 1` (`fsharp_vr_calm.frag`) when tuning `Crisp`, and do not change OpenVR `projFifo` / `GetSubmitTexture` contracts without running `openvr_shim_test`.
- **Keep engine-specific file/cfg adapters out of generic layers:** Place engine config adapters under `vr/engines/<engine>/` (following `vr/engines/source/source_boost.*`) and gate SPIR-V / Vulkan layer behavior behind `SF_VR_ENGINE_PROFILE` (`vr/core/config_schema.h`).
- **Guaranteed Stock Restoration:** Turning **Upscaler OFF** in `sf_vr_hud` must restore 100% stock LaunchOptions, SteamVR settings, and any managed game config files (`sf_vr_hud --verify-stock <APPID>` must pass!).

## Phase 4 — Wire Curated Presets, Test, & Package the PR

1. **Add Hardware-Verified Curated Presets (`kCuratedPresets` in `vr/hud/src/model.h`):**
   - Only add presets (`Performance`, `Balanced`, and/or `Quality`) that achieved stable target FPS (`< 1%` reprojection, `0` drops) in real gameplay captures.
2. **Add Focused Unit Tests (`vr/hud/tests/test_hud.cpp`):**
   - Assert `curatedPresetsForApp(<APPID>)` count, preset switching, `matchingPreset()`, and any new engine/layer behavior.
3. **Build, Run All Conformance Suites, & Verify Stock Restoration** (see skill `build-and-deploy-headset`):
   ```sh
   python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 deploy
   ```
4. **Generate Final PR Artifact Bundle:**
   - Capture final `10 s` runs for each curated preset (`perf_*.json`, `bal_*.json`, etc.) and build `SUMMARY.md`:
     ```sh
     python scripts/sf_vr_capture.py compare \
       artifacts/<APPID>/stock.json artifacts/<APPID>/perf_*.json artifacts/<APPID>/bal_*.json \
       --markdown artifacts/<APPID>/SUMMARY.md
     ```
5. **Update Documentation & Open the PR:**
   - Add the verified title & telemetry table to `docs/BENCHMARKS.md` and a concise player-facing bullet in `README.md`.
   - Fill out every section of `.github/pull_request_template.md`, pasting `pipeline_<APPID>.md` and `SUMMARY.md` directly into the PR description (and attaching raw `.json`/`.logs.txt` if helpful, keeping `/artifacts/` uncommitted out of Git).
