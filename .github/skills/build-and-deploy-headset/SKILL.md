---
name: build-and-deploy-headset
description: Build, hardware-test, and atomically deploy SteamFrame Super Resolution Layer (SRL) and its dashboard overlay to a Valve Steam Frame headset (over SSH or locally). Use when compiling C++/GLSL changes, running Vulkan/OpenXR/OpenVR/HUD conformance tests, or installing updated SRL binaries onto the headset.
---

# Build & Deploy SRL to Valve Steam Frame

Use `scripts/sf_vr_deploy.py` to sync sources, compile the Host `glibc`, Lepton Android `Bionic`, OpenVR, and Vulkan layers plus `sf_vr_hud`, execute all conformance tests on Adreno 750 hardware, and atomically stage binaries without `ETXTBSY` crashes.

## 1. Headset Connectivity & USB-NCM Gotcha

- Over USB-NCM, Steam Frame's default device IP is `10.86.200.233` (host USB interface `10.86.200.234/29`) as user `steamos`.
- **DNS warning:** Corporate/VPN DNS search suffixes frequently resolve bare `steamos@frame` to an unrelated host. Prefer explicit IP (`steamos@10.86.200.233`) or verify connectivity first:

```sh
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 check
# Or when running directly on the Steam Frame:
python3 scripts/sf_vr_deploy.py --local check
```

## 2. Sync, Build, & Run All 6 Conformance Suites

Always validate changes with `--test` before deploying:

```sh
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 build --test
```

This compiles `vr/build_vr.sh` into `~/sf-vr-upscale/build` and runs:
1. `sf_vr_hud_tests` (`506+` checks: JSON, live INI parity, discovery, LaunchOptions/CDP, layer staging, UI clicks, stock restoration audit)
2. `compositor_layer_test` (`VK_LAYER_SF_vr_compositor` fail-closed lease TTL/dead-PID fallback + `Calm` & `Crisp` pipeline execution on Turnip)
3. `msrtss_layer_test` (Source `$alphatest` SPIR-V patching + Turnip LRZ checks)
4. `openvr_shim_test` (`IVRCompositor_029` Zero-Copy `GetSubmitTexture`, `SGSR 1` / `SGSR 2`, `SE(3)` pose checks)
5. `vr_end_to_end_bench --conformance` (OpenXR swapchain virtualization, `XR_META_foveation_eye_tracked`, Quad UI layers, 5-scissor split)
6. `python3 -m unittest discover -s tests -v` (Lepton CLI & contributor helper scripts)

## 3. Atomic Deployment & Reload Rules

```sh
python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 deploy
```

- **Never overwrite `.so` or `sf_vr_hud` in place with `cp`:** Active processes `mmap` shared libraries; overwriting in place causes `ETXTBSY` or `SIGBUS`. `sf_vr_deploy.py` installs to `<target>.tmp` and `mv -f`s atomically.
- **When `vrcompositor` shaders (`vr/shaders/fsharp_vr_*.frag`) or `sf_vr_compositor_layer.cpp` change:** `vrcompositor` compiles its replacement pipelines once at startup. Wait until no VR game is running, then pass `--restart-steamvr` so `vrcompositor` maps the new inode (`check` reports `"compositor_layer_stale_deleted": false`):
  ```sh
  python scripts/sf_vr_deploy.py --ssh steamos@10.86.200.233 deploy --restart-steamvr
  ```
- **When game-side layers (`sf_vr_openxr_layer.cpp`, `sf_vr_openvr_upscale.cpp`, `upscale_foveated.frag`) change:** Restart the target game once after `deploy` so the container/Proton process loads the new `.so`. Live parameters (`mode`, `roi`, `sharpness`, `eyetrack`, `compfuse`) hot-reload every `~200 ms` with zero restart.

## 4. Non-Negotiable Build & ABI Invariants

1. **`vr/core/*.h` must stay freestanding & Android Bionic `-nostdinc` clean** (no `<string>`, `<vector>`, or `libstdc++` headers in `vr/core/`).
2. **OpenVR & Vulkan layers (`libsf_vr_openvr_upscale.so`, `libVkLayer_SF_vr_*.so`) link with `-fno-exceptions -fno-rtti` and zero `libstdc++`** so `pressure-vessel` / `SteamLinuxRuntime_4-arm64` loads them without container `GLIBCXX` clashes.
3. **`vrcompositor` runs `SCHED_FIFO` with `RLIMIT_RTTIME` (`SIGXCPU`):** Any shader/pipeline compilation inside `sf_vr_compositor_layer.cpp` **must** run on a detached `PTHREAD_EXPLICIT_SCHED` + `SCHED_OTHER` worker thread.
4. **Keep `FsharpBlock.edgeSharpness` (`+96`) live** in every `fsharp_vr_*.frag` shader (`uboAnchor`) so Mesa Turnip's UBO push layout matches `vrcompositor`'s descriptor set.
