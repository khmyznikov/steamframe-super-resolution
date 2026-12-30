# Copilot Instructions — SteamFrame Super Resolution Layer (`SRL`)

Follow [`AGENTS.md`](../AGENTS.md) and load the repository skills under [`.github/skills/`](./skills/) whenever building, profiling, or optimizing local/standalone VR titles on Valve Steam Frame for **SteamFrame Super Resolution Layer (`SRL`, `steamframe-super-resolution`)**:

- **Building, testing, or deploying to a Steam Frame headset:** use skill `build-and-deploy-headset` and `scripts/sf_vr_deploy.py`.
- **Inspecting a game's rendering pipeline, capturing FPS / GPU-ms / wattage / log artifacts, or recording 60 FPS showcase MP4 footage:** use skill `capture-vr-telemetry-and-pipeline` with `scripts/sf_vr_inspect_game.py`, `scripts/sf_vr_capture.py`, and `scripts/sf_vr_record.py`.
- **Collecting or triaging privacy-scrubbed user bug reports (`~/Downloads/srl-bugreport-*.zip`) without a dev/build setup:** use skill `investigate-bug-report` and `scripts/sf_vr_bugreport.py`.
- **Optimizing a new VR game or adding Curated Presets for a PR:** use skill `optimize-new-vr-game` and fill out `.github/pull_request_template.md` with Stock vs. Preset hardware captures.

## Key Invariants
1. Keep `vr/core/*.h` Bionic `-nostdinc` clean and link `libsf_vr_openvr_upscale.so` / `libVkLayer_SF_vr_*.so` without `libstdc++`.
2. Never overwrite running `.so` or `sf_vr_hud` binaries in place (`cp`); always stage atomically (`install` to `.tmp` + `mv -f`) via `scripts/sf_vr_deploy.py`.
3. Keep game/engine-specific tweaks isolated (`SF_VR_ENGINE_PROFILE` or `vr/engines/<engine>/`) and verify 100% stock restoration (`sf_vr_hud --verify-stock <appid>`).
4. Do not commit scratch `/artifacts/`, `/build/`, or game binaries; summarize telemetry in the PR and `docs/BENCHMARKS.md`.
