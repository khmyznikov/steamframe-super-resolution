# Contributing & Optimizing Standalone VR Games for SRL

Contributions to **SteamFrame Super Resolution Layer (SRL)**—especially **hardware-verified Curated Presets** for standalone/local VR titles we haven't profiled yet—are super welcome!

> **Scope Reminder:** SRL targets **local / standalone VR games** running natively on the Steam Frame headset (Lepton Android OpenXR, Proton/Linux OpenXR, and Proton OpenVR)—not PCVR streaming.

This repository is designed from the ground up so you can either tune a game manually **or point your own AI coding agent** (GitHub Copilot, Claude Code, Codex, Cursor, etc.) at your connected Steam Frame and let it inspect the rendering pipeline, benchmark configurations, run conformance tests, and package a complete Pull Request for review.

---

## 1. Quickest Way: Charge Your AI Agent with a New Game

1. Connect your **Valve Steam Frame** over USB-NCM (or Wi-Fi) with SSH enabled (`steamos@10.86.200.233` is the standard USB-NCM address; prefer the IP over bare `frame` if you use a VPN).
2. Open a clone/fork of this repository in your agentic IDE or CLI. The agent will automatically discover:
   - [`AGENTS.md`](./AGENTS.md) & [`.github/copilot-instructions.md`](./.github/copilot-instructions.md)
   - [`.github/skills/build-and-deploy-headset/SKILL.md`](./.github/skills/build-and-deploy-headset/SKILL.md)
   - [`.github/skills/capture-vr-telemetry-and-pipeline/SKILL.md`](./.github/skills/capture-vr-telemetry-and-pipeline/SKILL.md)
   - [`.github/skills/optimize-new-vr-game/SKILL.md`](./.github/skills/optimize-new-vr-game/SKILL.md)
   - [`.github/skills/investigate-bug-report/SKILL.md`](./.github/skills/investigate-bug-report/SKILL.md)
3. Give your agent a prompt like:

```text
Use the repo's optimize-new-vr-game, capture-vr-telemetry-and-pipeline, and
build-and-deploy-headset skills. My Steam Frame is reachable via SSH at
steamos@10.86.200.233. Let's inspect and optimize "<Game Name>" on my headset:
1. Inspect its runtime/engine/graphics pipeline and capture a 10s Stock baseline
   while I'm in a demanding scene.
2. Find the best Curated Presets (e.g. 90 Hz / 120 Hz Performance, Balanced, or
   Quality) with <1% reprojection and 0 dropped frames, keeping any core changes
   strictly decoupled from already-validated games.
3. Wire the verified presets into sf_vr_hud, run all conformance tests + stock
   restoration check, generate the Markdown telemetry comparison + logs in
   artifacts/<appid>/, update docs/BENCHMARKS.md, and prepare a PR using the
   repo PR template.
```

---

## 2. Helper Scripts Reference (`scripts/`)

All helper scripts use **only the Python 3.11+ standard library** (zero `pip` dependencies) and work both remotely from Windows/macOS/Linux (`--ssh steamos@10.86.200.233`) and directly on the headset (`--local`):

### A. Build, Test, & Atomically Deploy (`scripts/sf_vr_deploy.py`)
```sh
# 1. Check headset SSH connectivity, GPU sysfs, vrcompositor maps, and HUD service:
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 check

# 2. Sync sources, build Host + Lepton Bionic + OpenVR + Vulkan layers + HUD, and run all 6 test suites:
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 build --test

# 3. Build, test, and atomically install binaries onto the headset:
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 deploy

# 4. If you modified vrcompositor shaders (vr/shaders/fsharp_vr_*.frag), reload SteamVR when no game is running:
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 deploy --restart-steamvr
```

### B. Inspect Game Runtime & Rendering Pipeline (`scripts/sf_vr_inspect_game.py`)
```sh
# List all installed VR / Lepton / Proton titles on the headset:
python scripts/sf_vr_inspect_game.py --ssh steamos@10.86.200.233 list

# Inspect a running game's XR/graphics API (Turnip Vulkan vs GLES/Zink), mapped layers, env vars, & hot threads:
python scripts/sf_vr_inspect_game.py --ssh steamos@10.86.200.233 inspect \
  --appid <APPID> --output-dir artifacts/<APPID>
```
Produces `artifacts/<APPID>/pipeline_<APPID>.json` and `pipeline_<APPID>.md`, automatically flagging common pitfalls (stale `sharpeningOverride`, missing Lepton `FDM_DEBUG=enable`, or `(deleted)` layer `.so` inodes).

### C. Capture Gameplay Telemetry, Logs, & PR Tables (`scripts/sf_vr_capture.py`)
```sh
# Capture 10s (5 x 2s windows) of Stock baseline in a live gameplay scene:
python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 \
  --appid <APPID> --label stock --duration 10 \
  --notes "Level/Track X, stock settings" --output-dir artifacts/<APPID>

# Capture 10s of your candidate preset(s) in the exact same scene:
python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 \
  --appid <APPID> --label perf_120hz --duration 10 \
  --notes "Level/Track X, 1728^2 1-Pass Fuse + FDM @ 120 Hz" --output-dir artifacts/<APPID>

# Generate a PR-ready Markdown comparison table with exact deltas vs Stock:
python scripts/sf_vr_capture.py compare \
  artifacts/<APPID>/stock.json \
  artifacts/<APPID>/perf_120hz.json \
  --markdown artifacts/<APPID>/SUMMARY.md
```

### D. Record Hardware-Encoded 60 FPS Showcase Footage (`scripts/sf_vr_record.py`)
Captures SteamVR's `system.HeadsetView` (including SRL's `Perf HUD`, Dashboard, Foveal Rings, and Split-Screen A/B modes) via a 3-slot async `PBO` ring + `ARMv8 NEON` on Little Cores (`CPU 0–1`) + Snapdragon 8 Gen 3's fixed-function **Qualcomm `Iris` hardware encoder (`/dev/video-enc0`)** + PipeWire stereo audio, with near-zero impact on game cores (`CPU 2–7`) or Adreno 3D shaders:
```sh
# Record 15s of 1080p60 widescreen H.264 High (30 Mbps) + stereo audio and pull to artifacts/recordings/:
python scripts/sf_vr_record.py record --ssh steamos@10.86.200.233 \
  --label <APPID>_showcase --duration 15

# Or max-density 2048x1152 16:9 (--preset max16x9) / uncropped 1280x1280 1:1 (--preset square):
python scripts/sf_vr_record.py record --ssh steamos@10.86.200.233 \
  --preset max16x9 --label <APPID>_split_ab --duration 12
```

---

## 3. Quality Bar & Architectural Rules for PRs

To keep **SRL** (`steamframe-super-resolution`) rock-solid as more titles are added:

1. **Real Gameplay Captures Only:** Benchmark inside an actual representative level or track (`8–10 s`, `720+` frames) with the headset worn/active—not on a static title screen.
2. **Curated Preset Standards:**
   - Target **`0` dropped frames** and **`< 1%` reprojection** at the preset's target refresh rate (`72` / `80` / `90` / `120 Hz`).
   - Verify visual comfort in-headset (clean text, no peripheral seam jump, no temporal ghosting or shimmer).
3. **Zero Cross-Game Coupling:**
   - Never hardcode game-specific hacks in `vr/core/*.h` or alter shaders in ways that regress already-validated titles (*Half-Life 2: VR Mod* `658920`, *Pistol Whip* `1079800`, *Synth Riders* `885000`, *Beat Saber* `620980`, *Moss* `846470`).
   - If an engine needs config/material automation, isolate it under `vr/engines/<engine>/` (like [`vr/engines/source/`](./vr/engines/source)) and gate layer behavior via `SF_VR_ENGINE_PROFILE`.
4. **100% Reversible Stock State:**
   - Toggling **Upscaler OFF** in `sf_vr_hud` must restore original Steam `LaunchOptions`, SteamVR settings, and any touched game config files (`~/.local/share/sf-vr-hud/bin/sf_vr_hud --verify-stock <APPID>` must exit `0`).
5. **What to Include in Your PR:**
   - Paste `pipeline_<APPID>.md` and `SUMMARY.md` into the PR description (following [`.github/pull_request_template.md`](./.github/pull_request_template.md)).
   - Do **not** commit `/artifacts/`, `/build/`, or game binaries into Git—attach raw `.json`/`.logs.txt` files to the GitHub PR description if reviewers request deeper inspection, and add the verified summary row to [`docs/BENCHMARKS.md`](./docs/BENCHMARKS.md).
