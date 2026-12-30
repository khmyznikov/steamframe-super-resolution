# AI Agent Guide — SteamFrame Super Resolution Layer (`SRL`)

**Repository:** `khmyznikov/steamframe-super-resolution`

**SteamFrame Super Resolution Layer (SRL)** provides eye-tracked VR super-resolution layers (`OpenXR` Host `glibc` + Lepton Android `Bionic`, `OpenVR` Proton/Host, and `vrcompositor` `1-Pass Fuse`) and a native SteamVR dashboard overlay for **local / standalone VR games** running on **Valve Steam Frame** (`Snapdragon 8 Gen 3` / `Adreno 750` / `SteamOS arm64`). SRL does **not** target PCVR streaming.

## Available Agent Skills (`.github/skills/`)

Load the matching skill before starting work:

1. **[`build-and-deploy-headset`](.github/skills/build-and-deploy-headset/SKILL.md)** — Connect over SSH/USB-NCM (`10.86.200.233`), sync sources, build `vr/build_vr.sh`, run all 6 C++/Vulkan/OpenXR/OpenVR/HUD/Python conformance suites, and atomically deploy binaries (`scripts/sf_vr_deploy.py`).
2. **[`capture-vr-telemetry-and-pipeline`](.github/skills/capture-vr-telemetry-and-pipeline/SKILL.md)** — Inspect a game's runtime, engine, graphics API (`vulkan_turnip` vs `gles_zink`), and loaded layers (`scripts/sf_vr_inspect_game.py`), capture passive `IVRCompositor` + `MAX34417` power-rail gameplay telemetry & logs, and build Markdown A/B comparison tables (`scripts/sf_vr_capture.py`).
3. **[`optimize-new-vr-game`](.github/skills/optimize-new-vr-game/SKILL.md)** — Full end-to-end playbook to profile an unexplored VR game against Stock, select upscalers (`SGSR 1`, `Crisp`, `bRCAS`, `SGSR 2`) and hardware levers (`1-Pass Fuse`, `Hardware FDM`, `CPU Affinity`, engine adapters), wire `kCuratedPresets`, verify 100% stock restoration, and prepare an evidence-backed Pull Request.
4. **[`investigate-bug-report`](.github/skills/investigate-bug-report/SKILL.md)** — Collect or inspect privacy-scrubbed `srl-bugreport-*.zip` diagnostic bundles from Steam Frame's `~/Downloads` folder (**App Settings -> Collect bug report data** or `scripts/sf_vr_bugreport.py`) for non-development issue triage.

## Helper Scripts (`scripts/`)

- `scripts/sf_vr_deploy.py`: Cross-platform (`--ssh` or `--local`) `check`, `build --test`, and atomic `deploy` (`--restart-steamvr` when compositor shaders change).
- `scripts/sf_vr_inspect_game.py`: `list` installed VR titles or `inspect --appid <ID> --output-dir artifacts/<ID>` (static binaries + live `/proc/<pid>/maps`, `environ`, CPU threads, and `steamvr.vrsettings` audit).
- `scripts/sf_vr_capture.py`: `capture` standardized multi-window gameplay FPS/reprojection/GPU-ms/wattage/log artifacts and `compare` multiple JSON runs into a PR-ready Markdown table.
- `scripts/sf_vr_bugreport.py`: `inspect` user-submitted `srl-bugreport-*.zip` bundles, `latest` to fetch/analyze the newest headset report from `~/Downloads`, or `collect` to trigger a bounded report via the installed `sf_vr_hud` binary without compiling code.
- `scripts/sf_vr_record.py`: `record` near-zero-overhead `60 FPS` hardware-encoded (`Qualcomm Iris` `/dev/video-enc0` + `CPU 0-1` `NEON` + PipeWire audio) `.mp4` showcase clips (including `Perf HUD` & Split-Screen A/B).
- `scripts/sf_vr_lepton.py`: Lepton Android staging, live INI updates, and Steam CEF `SetAppLaunchOptions` CLI helper.

## Critical Architectural & Safety Rules

- **Strict Per-Game Isolation:** Never couple game-specific workarounds into `vr/core/*.h` or break validated games (`658920` *Half-Life 2: VR Mod*, `1079800` *Pistol Whip*, `885000` *Synth Riders*, `620980` *Beat Saber*, `846470` *Moss*). Gate engine-specific logic via `SF_VR_ENGINE_PROFILE` or isolated modules under `vr/engines/<engine>/`.
- **Freestanding / Container ABI:** `vr/core/*.h` must compile under Android Bionic `-nostdinc`. `libsf_vr_openvr_upscale.so` and `libVkLayer_SF_vr_*.so` must link without `libstdc++`.
- **Compositor Safety (`vrcompositor`):** `vrcompositor` runs `SCHED_FIFO` with `RLIMIT_RTTIME` (`SIGXCPU`)—pipeline compilation must stay on `SCHED_OTHER` background threads, `FsharpBlock.edgeSharpness` (`+96`) must stay live in `fsharp_vr_*.frag`, and `compositor_lease.bin` must remain fail-closed.
- **100% Stock Reversibility:** Disabling a game in `sf_vr_hud` must restore stock LaunchOptions, SteamVR settings, and game files (`sf_vr_hud --verify-stock <appid>`).
- **Archived Prototypes:** Early Hexagon v75 CDSP / QuickSRNet / `VRS2` NPU experiments live in `drafts/prototypes/` and are decoupled from the main `vr/` build.
