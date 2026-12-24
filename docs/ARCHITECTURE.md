# SteamFrame Super Resolution Layer (SRL) — Architecture & Developer Guide

This document covers the internal design of **SteamFrame Super Resolution Layer (SRL)**—our local/standalone Steam Frame VR super-resolution layers, shaders, eye-tracking pipeline, and native SteamVR dashboard overlay.

---

## 1. Repository Layout & Strict Decoupling

```text
vr/
├── core/             # Freestanding C++17 headers (glibc + Bionic -nostdinc clean)
│   ├── config_schema.h       # Shared live_<appid>.ini parser, env keys, engine profiles
│   ├── compositor_lease.h    # Binary fail-closed vrcompositor lease protocol
│   ├── eye_geometry.h        # Stereo projection, 32x32 tile-aligned foveal scissor math
│   ├── gaze_filter.h         # VOR-safe binocular gaze smoothing & blink hold
│   └── upscale_params.h      # Shader mode IDs & push-constant layouts
├── openxr_layer/     # Host glibc + Lepton Android Bionic OpenXR API layer (Vulkan & GLES 3.2)
├── openvr_shim/      # Freestanding Proton/Host OpenVR dlopen interceptor (zero libstdc++)
├── vulkan_layer/
│   ├── sf_vr_compositor_layer.cpp  # vrcompositor DrawSceneFoveated 1-Pass Fuse replacement
│   └── sf_vr_msrtss_layer.cpp      # Source DXVK9 SPIR-V Gaze AlphaSS & Turnip LRZ fixes
├── engines/source/   # Isolated Source Engine sf_vr_boost.cfg + VPK shoreline water adapter
├── shaders/          # GLSL/SPIR-V & GLES 3.2 shaders (SGSR 1, Crisp, bRCAS, SGSR 2, 1-Pass Fuse)
├── hud/              # Native OpenVR overlay + Vulkan SDF dashboard UI (sf_vr_hud)
└── tests/            # Hardware Vulkan/OpenXR/OpenVR/Compositor conformance & benchmark suites
scripts/
├── sf_vr_deploy.py        # Cross-platform sync, build, hardware test, & atomic headset deployer
├── sf_vr_inspect_game.py  # Game runtime, engine, XR/graphics stack, & process inspector
├── sf_vr_capture.py       # Standardized IVRCompositor + MAX34417 telemetry/log capturer & PR table builder
└── sf_vr_lepton.py        # CLI helper for Lepton Android staging, LaunchOptions, & live INI edits
drafts/prototypes/    # Archived Hexagon v75 CDSP / QuickSRNet / VRS2 NPU research
```

### Isolation Guarantees
- **Explicit per-runtime activation:** Layers stay completely inert unless explicitly activated for a configured AppID (`SF_VR_ENABLE_OPENXR=1`, `SF_VR_ENABLE_OPENVR=1`, `SF_VR_ENABLE_VK_OPT=1` + `SF_VR_ENGINE_PROFILE=source_dxvk9|unity|unreal|generic`).
- **Per-AppID config files:** Each game reads/writes its own atomic `live_<appid>.ini` and `telemetry_<appid>.json` inside `~/.local/share/Steam/logs/sf-vr-openxr/` (mounted identically into Lepton containers via `STEAMVR_LOGPATH`).
- **Fail-closed compositor lease:** `VK_LAYER_SF_vr_compositor` only activates inside `vrcompositor` when `compositor_lease.bin` has a fresh `< 2.5 s` monotonic heartbeat **and** `kill(scenePid, 0) == 0` for the active scene process, reverting instantaneously to Valve's stock `fsharp_vr_ps.spv` otherwise.

---

## 2. Upscaling Pipelines & Shaders

### A. `SGSR 1` (`Calm` Silhouette-Aware Spatial + Ridge FXAA)
- Implemented in `vr/shaders/upscale_foveated.frag`, `vr/shaders/sgsr1_calm_gles.h`, and `vr/shaders/fsharp_vr_calm.frag`.
- 12-tap anisotropic edge-directed Lanczos reconstruction with silhouette gain damping (`1.05×` / `±7/255` cap on `span > 0.42` high-contrast edges vs `2.0×` on surface detail) paired with texel-center-snapped Ridge `FXAA` to prevent sub-pixel shimmer on foliage and distant geometry.

### B. `Crisp` (Anisotropic RGB Vector Reconstruction)
- Purpose-built for clean geometric / cel-shaded / high-contrast font VR titles (*Pistol Whip*, *SUPERHOT VR*, *Beat Saber*) in `vr/shaders/upscale_foveated.frag`, `vr/shaders/sgsr1_calm_gles.h`, and `vr/shaders/fsharp_vr_crisp.frag`.
- Full 3-channel RGB structure tensor (detects isoluminant neon edges & 1-px font stems), bilinearly blended per-vertex 5-tap `FP16` bounds + $C^0$-continuous windowed anisotropic Lanczos2 (`0.0003/255` max cell-boundary jump), rotation-invariant 2nd-difference Laplacian ramp gate (`0.0000/255` smooth-gradient error), pre-`sqrt` variance early-exit, and collinear $L_\infty$ box steepening (`FXAA` bypassed).
- **5-Scissor Specialized `VkPipeline` Split (`sf_vr_openxr_layer.cpp`):** Renders 4 disjoint outer peripheral rectangles with a 4-GPR pure-bilinear specialized pipeline (`kSpecMode=0`) and only invokes the specialized `Crisp`/`SGSR 1`/`bRCAS` pipeline (`kSpecMode=1..3`) inside the `32×32` Adreno GMEM tile-aligned `scFovea` box in a single batched stereo `vkQueueSubmit` (`4.4×` faster on Adreno 750).

### C. `bRCAS` (Bicubic + AMD FidelityFX RCAS)
- 5-tap Catmull-Rom bicubic interpolation followed by local contrast-adaptive sharpening (`sampleCatmullRom5Rcas`). Runs in-layer (`mode=fgpu`).

### D. `SGSR 2` (3-Pass Foveal Temporal Super-Resolution — OpenVR)
- Implemented in `vr/shaders/sgsr2_convert.frag`, `sgsr2_upscale.frag`, and `sgsr2_composite.frag` for OpenVR titles submitting depth + projection matrices (`IVRCompositor_029`).
- `32×32`-tile-aligned ROI-scissored half-res `RGBA16F` depth motion (`Pass 1`), `A2B10G10R10_UNORM` perceptual foveal ping-pong history (`Pass 2A`), and single-pass GMEM composite (`Pass 2B`) directly into `IVRCompositor_029::GetSubmitTexture` (`zerocopy=1`).

### E. `1-Pass Fuse` (`VK_LAYER_SF_vr_compositor`)
- Matches Valve's `fsharp_vr_ps.spv` (`DrawSceneFoveated`) by 64-bit FNV-1a hash and compiles 12 `Calm` + 6 `Crisp` specialized `VkPipeline` variants on an explicit `SCHED_OTHER` worker thread (avoiding `vrcompositor`'s `SCHED_FIFO` `RLIMIT_RTTIME` `SIGXCPU` watchdog).
- Keeps `FsharpBlock.edgeSharpness` (`+96`) live so Mesa Turnip's UBO push layout matches `vrcompositor`'s descriptor set, while governing `Crisp` steepening (`k = 1.72 / 2.10 / 2.54`) purely via the HUD sharpness tier and gating `Crisp` taps to `inAlpha > 0.02` (`< 0.2 ms` compositor cost at `120 Hz`).

---

## 3. Eye Tracking, Hardware FDM, & Platform Plumbing

- **OpenXR Eye Tracking (`XR_META_foveation_eye_tracked`):** Appends `XR_FB_foveation` + `XR_META_foveation_eye_tracked` at instance creation and negates `eyeState.foveationCenter[e].y` to match `vrclient.so`'s `-Y` convention, backed by `sf_vr_hud`'s `100 Hz` (`10 ms`) hidden-mode `gaze_broker.bin` publisher when a game lacks eye-tracking permissions.
- **OpenVR Eye Tracking & Zero-Copy (`libsf_vr_openvr_upscale.so`):** Hooks `dlopen` on `vrclient.so` (leaving `dlsym` untouched for Steam's overlay), queries `IVRSystem_026` slot `5` (`GetEyeToHeadTransform`) and slot `35` (`GetEyeTrackedFoveationCenter`), validates `SE(3)` pose rigidity, and renders directly into `IVRCompositor_029::GetSubmitTexture` (slot `5`, shared 2-layer `VkImage` after a 4-frame warmup).
- **Lepton Adreno Hardware FDM (`fdm=1`):** On Lepton Android titles taking desktop Unity code paths (`CurrentConcretePlatform() == 0`), `libVkLayer_VALVE_fdm_injection.so` leaves its internal `.bss` `enable` bit `0` unless `ENABLE_VULKAN_FDM_INJECTION_LAYER=1` is accompanied by `LEPTON_ENV_FDM_DEBUG=enable` and `LEPTON_ENV_FOVE_LEVEL=med`.
- **Source Engine Adapter (`vr/engines/source/` & `sf_vr_msrtss_layer.cpp`):** Patches DXVK9 `$alphatest` SPIR-V (`OpDemoteToHelperInvocation`) with gaze-gated 8-Rook UV-footprint supersampling + Moiré Jacobian damping (explicitly forcing the 1-tap fast path on auxiliary sky/water/scope RTs), applies `2×2` `VK_KHR_fragment_shading_rate` (`-75%` fragment invocations) to `1024²` `_rt_WaterRefraction` passes while keeping MSRTSS restricted to VR eye extents (`1300..2200`), sets `NoUserClipPlanes 1` (`FastClipping`) to fix right-eye shoreline clipping, skips unused `1280×720` desktop mirror passes (`hlvr_skip_mirror_view 1`), and stages shoreline-bounded (`250..600 u`, `WaterLOD` stripped, `$blurrefract 0`, `$forcecheap 1` preserved) refractive + world-cubemap water VMTs for `Balanced`.
- **Snapdragon 8 Gen 3 Thread Affinity:** Pins main game threads to Cortex-X4 Prime (`CPU 7`), render/DXVK threads to Cortex-A720 (`CPU 2–6` steering around `softapmanager`), and both auxiliary workers and sibling Proton/Wine helper processes (`SteamAppId=<id>`, `wineserver`) to `CPU 5–6` (`vr/hud/pin_softap_lp.sh` optionally confines `softapmanager` to LP `CPU 0–1`).

---

## 4. Building, CLI Tools, & Running Tests

```sh
# Build all OpenXR (Host + Android Bionic), OpenVR, & Vulkan layers + sf_vr_hud + C++ tests
./vr/build_vr.sh /tmp/sf-vr-build

# Install or uninstall the SteamVR dashboard service (~/.config/systemd/user/sf-vr-hud.service)
SF_VR_HUD_ARGS="--layer-build-dir /tmp/sf-vr-build" ./vr/hud/install_hud.sh /tmp/sf-vr-build/hud
./vr/hud/install_hud.sh --uninstall

# Useful sf_vr_hud CLI diagnostics on the headset
~/.local/share/sf-vr-hud/bin/sf_vr_hud --status
~/.local/share/sf-vr-hud/bin/sf_vr_hud --list-presets
~/.local/share/sf-vr-hud/bin/sf_vr_hud --verify-abi
~/.local/share/sf-vr-hud/bin/sf_vr_hud --verify-stock 658920

# Run full HUD unit + headless Vulkan + mock-OpenVR test suite (506 checks)
./vr/hud/build_hud.sh /tmp/sf-vr-build/hud --test

# Run hardware Vulkan / OpenXR / OpenVR / Compositor conformance suites on Steam Frame
SF_VR_COMPOSITOR_TEST=1 /tmp/sf-vr-build/compositor_layer_test \
  /tmp/sf-vr-build/spv/fsharp_test_vert.spv /opt/steamvr/resources/shaders/vulkan/fsharp_vr_ps.spv
/tmp/sf-vr-build/msrtss_layer_test /tmp/sf-vr-build/libVkLayer_SF_vr_msrtss.so
SF_VR_ENABLE_OPENXR=1 SF_VR_LIVE_FILE=/tmp/conf.ini \
  /tmp/sf-vr-build/vr_end_to_end_bench --layer /tmp/sf-vr-build/libXrApiLayer_SF_vr_upscale.so --conformance

# Run Python Lepton installer tests (stdlib only)
python3 -m unittest discover -s tests -v
```
