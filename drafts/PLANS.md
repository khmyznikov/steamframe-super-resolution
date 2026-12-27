# SteamFrame Super Resolution Layer (`SRL`) — Compatibility Roadmap & Architectural Plans

**Last Updated:** December 26, 2026  
**Baseline Commit:** `abb259b` (`main`)

This document preserves our full hardware compatibility scan across 24 installed Steam Frame titles alongside the architectural decisions for **Native ARM64 Source 2 (*Half-Life: Alyx*)**, **MSAA / `XR_KHR_vulkan_enable` v1 OpenXR (*BONELAB*)**, and the **Curated Presets Queue**.

---

## 1. Recorded Architectural Decisions

### Decision 1 — *Half-Life: Alyx* (`546560`, Native Linux `aarch64` Source 2)

- **Context & Hardware Findings:**
  - Valve ships a first-party native `aarch64` Linux build (`game/bin/linuxsteamrtarm64/hlvr` + `librendersystemvulkan.so` + `libopenvr_api.so` `IVRCompositor_029`, submitting `2304×2016` RGBA8 color `fmt=43` and `D24S8` depth `fmt=129` on `100%` of frames).
  - `game/hlvr.sh` explicitly executes `export LD_PRELOAD=""` on `aarch64` before `exec ${GAME_DEBUGGER} ./hlvr`, and overrides `VK_ICD_FILENAMES` to load a custom bundled Mesa driver (`libvulkan_freedreno_hlvr.so`).
  - Valve's `vrpreferences.json` sets `"preferHalfFramerate": true` (`36 FPS` rendered → `72 Hz` motion-reprojected; Stock `app_gpu = 9.98 ms`, `app_cpu = 4.13 ms`, `11.01 W` VPH), while Source 2's `vr_fidelity_level_auto 1` dynamically adjusts internal viewport scale and `2×/4× MSAA` (`vr_fidelity_level 0..8`) to consume available GPU headroom.

- **Active Plan — Option `1B` (`1-Pass Fuse` + Reversible Source 2 Launch Flags, Zero `.cfg` Edits):**
  1. **Upscaling Path:** Use `vrcompositor` **`1-Pass Fuse`** (`mode=passthru`, `compfuse=1`, `Calm SGSR 1` via [fsharp_vr_calm.frag](../vr/shaders/fsharp_vr_calm.frag) or `Crisp` via [fsharp_vr_crisp.frag](../vr/shaders/fsharp_vr_crisp.frag), `sharpeningOverride=1`, fail-closed `compositor_lease.bin`). Zero `.so` preloading into `hlvr`, avoiding any ABI/driver conflict with `libvulkan_freedreno_hlvr.so`.
  2. **Deterministic Source 2 Fidelity Pinning:** Append reversible command-line parameters *after* `%command%` in Steam LaunchOptions (e.g. `+vr_fidelity_level_auto 0 +vr_fidelity_level <N>`) so Source 2 does not absorb SRL's GPU savings by silently raising internal supersampling/MSAA.
  3. **In-Headset Validation Matrix:** Profile both:
     - **Cool/Sharp `36 → 72 Hz` Reprojected Tier:** Lower wattage/thermals with steady `1:1` foveal sharpness.
     - **Native Un-Reprojected `72 FPS` Tier:** Test whether lowering eye target (`1728²`–`1920²`, projecting `~6.8–7.5 ms` GPU from Stock `9.98 ms`) + overriding `preferHalfFramerate` holds locked `72.0 FPS` without motion reprojection.
  4. **100% Stock Guarantee:** Zero files written inside `Half-Life Alyx/`. Toggling Upscaler `OFF` in `sf_vr_hud` strips LaunchOptions and SteamVR per-app keys cleanly (`sf_vr_hud --verify-stock 546560` must pass).

- **Follow-Up R&D Track — Option `1C` (In-Process `GAME_DEBUGGER` OpenVR Shim + Temporal `SGSR 2`):**
  - Tracked as a separate, experimental follow-up **only after `1B` is shipped and benchmarked**.
  - Scope if pursued later: inject [sf_vr_openvr_upscale.cpp](../vr/openvr_shim/sf_vr_openvr_upscale.cpp) via `GAME_DEBUGGER="env LD_PRELOAD=..."`, isolate compatibility with `libvulkan_freedreno_hlvr.so`, handle dynamic Source 2 sub-viewport `VRTextureBounds_t` + MSAA depth/color resolves, and reconcile Halton projection jitter against Source 2's internal camera jitter.

---

### Decision 2 — *BONELAB* (`1592190`) & MSAA OpenXR Swapchains (`Option 2C`)

- **Context & Code Findings:**
  - [sf_vr_openxr_layer.cpp](../vr/openxr_layer/sf_vr_openxr_layer.cpp) already supports `XR_KHR_vulkan_enable` v1 session binding (`XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR`) and `xrGetVulkanDeviceExtensionsKHR`.
  - After `abb259b` auto-injected `XR_FB_swapchain_update_state` alongside `XR_FB_foveation`, *BONELAB* boots cleanly in `18.6 s` and scales `xrEnumerateViewConfigurationViews` (`render_scale = 0.60` → `1728²`, hitting **`89.83 FPS` with `0` drops**).
  - Because Stress Level Zero's Marrow / URP Forward renderer creates an **MSAA OpenXR swapchain (`sampleCount > 1`)**, `layer_xrCreateSwapchain` (`createInfo->sampleCount == 1`) intentionally routes the scaled `1728²` MSAA swapchain through zero-copy passthrough to `vrcompositor`.
  - On **Adreno 750 (`GMEM` tiled GPU)**, `2×/4× MSAA` resolved in on-chip tile memory costs `~0.3 ms`, whereas resolving MSAA + writing an extra `2880²` 2-pass OpenXR swapchain to LPDDR5X + re-reading in `vrcompositor` would add `+2.0–2.5 ms` GPU and `~1.5 W`.

- **Active Plan — Option `2C` (Ship `2A` `1-Pass Fuse` Routing Now; Defer `2B` In-Layer MSAA Resolve):**
  1. **Now (`2A`):** Keep `sampleCount > 1` OpenXR swapchains on zero-copy passthrough in [sf_vr_openxr_layer.cpp](../vr/openxr_layer/sf_vr_openxr_layer.cpp) and pair *BONELAB* (and similar URP Forward MSAA OpenXR titles) with **`1-Pass Fuse` (`compfuse=1`, `Calm SGSR 1` / `Crisp`)** so `vrcompositor` performs single-pass eye-tracked upscaling directly on the hardware-MSAA-resolved `1728²` swapchain.
  2. **Telemetry / HUD Polish:** Expose swapchain `sampleCount` in OpenXR `telemetry_<appid>.json` so `sf_vr_hud` and `sf_vr_inspect_game.py` clearly indicate when an MSAA swapchain is using `1-Pass Fuse` passthrough.
  3. **Deferred (`2B`):** Only implement per-eye `vkCmdResolveImage` + v1 non-`image_format_list` fallback inside `sf_vr_openxr_layer.cpp` if a future MSAA OpenXR title demonstrably needs 2-pass in-layer modes (`bRCAS` / `>3024²`).

---

### Decision 3 — Flat (Non-VR) Games in SteamVR Theater (`VK_LAYER_SF_vr_flat_vrs`, Astra 6.3 High Reviewed)

- **Context & Hardware Capabilities (`Adreno 750` / `Mesa Turnip` / `Gamescope`):**
  - Flat games on Steam Frame run under `gamescope --backend openvr --vr-overlay-physical-width 2.67 --virtual-connector-strategy PerAppId --vr-app-overlay-key valve.steam.desktopgame` (`DXVK` / native Vulkan + `VK_LAYER_FROG_gamescope_wsi_aarch64`) and present onto an `IVROverlay` (`valve.steam.desktopgame.<appid>`), bypassing `vrcompositor`'s `DrawSceneFoveated`.
  - On an `80°–95°` giant virtual theater screen (`~1720–2040` physical headset pixels at `~21.5 PPD`), a `15°` half-angle (`30°` diameter) foveal zone covers only **`~9–12%`** of the screen.
  - Adreno 750 Turnip supports `VK_KHR_fragment_shading_rate` with `attachmentFragmentShadingRate = true`, mandatory **`8×8` attachment texel size** (`min == max == {8, 8}`), `maxFragmentSize = {4, 4}`, `fragmentShadingRateWithShaderDepthStencilWrites = true`, and `VK_EXT_graphics_pipeline_library = true`.

- **Active Plan (Reviewed & Refined with Astra 6.3 High — Conditional GO):**
  1. **Dedicated Layer (`VK_LAYER_SF_vr_flat_vrs`), Zero WSI Virtualization:** Never replace `VkSwapchainKHR` underneath `VK_LAYER_FROG_gamescope_wsi_aarch64`, and never enable `VK_EXT_fragment_density_map` alongside KHR VRS (`VUID-04481..04483`).
  2. **Static Pipeline FSR Injection (`B1`, `B2`, `B3`, `B7`):** Inject static `VkPipelineFragmentShadingRateStateCreateInfoKHR` (`fragmentSize = {1,1}`, `combinerOps = {KEEP, REPLACE}`) + `VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR` (preserving `Maintenance5` `flags2`) across monolithic dynamic-rendering pipelines and `VK_EXT_graphics_pipeline_library` (`PreRaster` + `Fragment` + `Linked`), supporting DXVK's `VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT` passes while defaulting unattached/UI passes cleanly to `1×1`. Pass through unchanged if the application already uses VRS/FDM (`vkd3d-proton` D3D12 deferred to follow-up).
  3. **Command-Buffer-Owned Rate Maps (`B4`):** Bind a per-primary-command-buffer-recording `FlatRateResource` (`VK_FORMAT_R8_UINT` `8×8`-tile image + mapped staging buffer, `ONE_TIME_SUBMIT`) on conservative depth-bearing scene passes, and populate gaze-driven tile rates (`1×1` fovea, `2×2` periphery default, optional experimental `4×4`) right inside `vkQueueSubmit` / `vkQueueSubmit2` with zero extra submissions and zero `vkQueueWaitIdle`.
  4. **Independent HUD `FlatSessionManager` & OpenVR Theater Geometry (`B5`, `B6`):** Keep flat sessions completely independent of `activeSceneAppId()` / VR video overrides / `compositor_lease.bin`. Reconstruct per-eye rays via `GetProjectionMatrix` / `GetProjectionRaw` + `GetEyeToHeadTransform` + `GetDeviceToAbsoluteTrackingPose(TrackingUniverseStanding)`, intersect `valve.steam.desktopgame.<appid>` via `IVROverlay::ComputeOverlayIntersection`, classify tiles by 3D angular dot product (`cos(theta)`), and publish a `192`-byte seqlock snapshot under `logs/sf-vr-openxr/flat/<appid>/`.
  5. **Strict Release Gates (ALL VERIFIED ON HARDWARE — Dec 26, 2026):**
     - **Probe A (`flat_vrs_probe` on Adreno 750 Turnip):** `1×1` `7.117 ms` → `2×2` **`1.799 ms` (`3.96×` speedup)** → `4×4` **`0.660 ms` (`10.79×` speedup)** → Mixed foveated `GPL + Secondary CB` **`1.765 ms` (`4.03×` speedup)**.
     - **Probe B (`theater_overlay_probe` on SteamVR `2.19.5`):** Confirmed Gamescope pre-allocates `valve.steam.desktopgame.0` (`DashboardTab` `xt=5`), `center_err = 0.000000`, `v_origin = bottom_left` (`v_vulkan = 1.0 - v_overlay`).
     - **Live Game Benchmark (*LEGO Builder's Journey* `1544360`, DX11/DXVK @ `120.0 FPS`):**
       - `observe` (`1×1`): `119.99 FPS`, `gpu_w = 0.90 W`, `vph_w = 6.52 W`, `gpl = true`, `90%` secondary-CB rendering instances (`3` scene passes selected / `~21` total passes per frame).
       - `neutral` (`1×1` attached): `120.08 FPS`, `gpu_w = 0.85 W`, `vph_w = 6.33 W`, `cpu_map_us = 0.6 µs`.
       - `2×2` foveated (`10.2%` `1×1` + `89.8%` `2×2`): `119.96 FPS`, **`gpu_w = 0.52 W` (`-42%` GPU power)**, **`vph_w = 5.70 W` (`-0.82 W` system VPH)**, `cpu_map_us = 18.6 µs`.
       - `4×4` foveated (`10.2%` `1×1` + `25.5%` `2×2` + `64.3%` `4×4`): `119.99 FPS`, **`gpu_w = 0.44 W` (`-51%` GPU power)**, `cpu_map_us = 56.5 µs`.
       - `theater_vrs` (idle headset / no eye): automatically neutralized to **`100%` `1×1` (`reason = gaze_unavailable_1x1`)**; `sf_vr_hud --verify-stock 1544360` passed `100%`.

---

### Next Curated Presets Queue (Ready for In-Headset Visual Sign-Off)

1. **`617830` — *SUPERHOT VR*** (Lepton Unity · `120 Hz` `Crisp` + `1-Pass Fuse` / `Hardware FDM`)
2. **`1462520` — *BRINK Traveler*** (Lepton Unity 6 · `90 Hz` `SGSR 1`, locked `90.0 FPS`, `0.0%` reproj)
3. **`2059670` — *Moss: Book II*** (Lepton UE4 · `90/120 Hz` `SGSR 1`, `-0.63 W` cooler than stock at `90 Hz`)
4. **`2878270` — *Metal: Hellsinger VR*** (Proton OpenXR · `90/120 Hz` `SGSR 1`, locked `90.0 FPS`, `0.0%` reproj)
5. **`2669410` — *Metro Awakening*** (Lepton UE5 · `90 Hz` `SGSR 1`, locked `90.0 FPS`, `0.0%` reproj)
6. **`494150` — *The Thrill of the Fight*** (Proton OpenVR `<029` Zero-Copy · `90/120 Hz` `SGSR 1`, locked `90.0 FPS`, `0.0%` reproj)
7. **`1341490` — *Hellsweeper VR*** (Proton OpenXR, healed from stock `xrCreateInstance` crash → `~90 FPS`)
8. **`1592190` — *BONELAB*** (Proton OpenXR MSAA + `1-Pass Fuse` @ `80/90 Hz` per Decision `2C`)
9. **`1003590` (*Tetris Effect: Connected*) & `1345820` (*Ragnarock*)** (Proton UE4 OpenVR `<029` Zero-Copy + auto VR `nIndex=1`)

---

## 2. Full Compatibility Scan & Live Hardware Probe Report (Dec 26, 2026)

*(5 previously validated titles untouched: `1079800` Pistol Whip, `885000` Synth Riders, `658920` Half-Life 2: VR Mod, `620980` Beat Saber, `846470` Moss VR; plus `4427310` Proton Experimental ARM64 filtered as a non-game runtime tool).*

### 2.1 Ranked Compatibility Matrix (`"Easy Pick"` $\to$ `"No-Go"`)

| Rank | Tier | AppID | Title | Runtime & Engine | Stock Baseline | SRL Live Probe Result | Verdict |
|---:|---|---:|---|---|---|---|---|
| **1** | **Easy Pick** | `617830` | **SUPERHOT VR** | Lepton Android ARM64 · Unity `2022.3.54f1` IL2CPP · Vulkan Multiview (`array=2`) | `117.5 FPS` (`2.9%` reproj), `3.72 ms` GPU, `9.23 W` | **`120.0 FPS`** (`1920²→3024²` `Crisp`, `0` drops, `0.98 ms` upscale, `10.27 W`) | **Ready for Curated `120 Hz` Preset** (`Crisp` + `1-Pass Fuse`/`FDM`) |
| **2** | **Easy Pick** | `1462520` | **BRINK Traveler** | Lepton Android ARM64 · **Unity `6000.6` (`Unity 6`)** + Swappy · Vulkan (`array=2`) | `87.0 FPS` (`5.2%` reproj @ `90 Hz`), `5.84 ms` GPU | **`90.01 FPS` (`0.0%` reproj, `0` drops)** (`1920²→3024²` `SGSR 1`, `0.59 ms` upscale) | **Ready for Curated `90 Hz` Preset** (`SGSR 1` locks `90 Hz` from `87 FPS`) |
| **3** | **Easy Pick** | `2059670` | **Moss: Book II** | Lepton Android ARM64 · UE4 (`libUE4.so`) · Vulkan Multiview (`array=2`) | `90.0 FPS` (`0.37%` reproj), `6.11 ms` GPU, `11.01 W` | **`90.00 FPS` (`0.18%` reproj, `0` drops)** (`1920²→3024²` `SGSR 1`, **`10.38 W` = `-0.63 W` cooler**) | **Ready for Curated `90/120 Hz` Preset** |
| **4** | **Easy Pick** | `2878270` | **Metal: Hellsinger VR** | Proton x86_64 · Unity `2022.3` IL2CPP · **Pure OpenXR** + DXVK (`array=2`) | `72.0 FPS` (`0%` reproj), `3.43 ms` GPU, `7.78 W` | **`90.02 FPS` (`0.0%` reproj, `0` drops)** (`1728²→2880²` `SGSR 1`, `0.78 ms` upscale, `7.58 W`) | **Ready for Curated `90/120 Hz` Preset** |
| **5** | **Easy Pick** *(Fixed!)* | `2669410` | **Metro Awakening** | Lepton Android ARM64 · **Unreal Engine 5 (`libUnreal.so`)** + `libopenxr_loader_valve.so` | `72.0 FPS` (`0.23%` reproj), `3.77 ms` GPU, `8.59 W` | **`90.02 FPS` (`0.0%` reproj, `0` drops)** (`1920²→3024²` `SGSR 1`, `0.66 ms` upscale, `7.59 W`) | **Works cleanly after swapchain cap fix** (caught & fixed `4764²` blow-up) |
| **6** | **Easy–Med** *(Fixed!)* | `494150` | **The Thrill of the Fight** | Proton x86_64 · Unity `2021.3` IL2CPP · OpenVR `XRSDKOpenVR.dll` (`<029`) | `85.5 FPS` (`5.5%` reproj @ `90 Hz`), `6.53 ms` GPU | **`90.00 FPS` (`0.0%` reproj, `0` drops)** (`1728²→2880²` `SGSR 1`, `zerocopy_active: true`, `0.11 ms` CPU) | **Works great after `<029` Zero-Copy bridge** (was `77 FPS` before fix!) |
| **7** | **Medium** *(Healed!)* | `1341490` | **Hellsweeper VR** | Proton x86_64 · Unity `2022.3` IL2CPP · Dual OpenXR (`idx=0`) + OpenVR (`idx=1`) | **Crashes on startup in Stock SteamVR!** (`XR_FB_foveation` missing `XR_FB_swapchain_update_state`) | **HEALED BY SRL → `89.86 FPS`** (`1556²→2594²` `SGSR 1`, `0.52 ms` upscale, `7.89 ms` GPU) | **High-value showcase!** SRL heals a broken Steam Frame title into `~90 FPS` |
| **8** | **Medium** *(Fixed!)* | `1592190` | **BONELAB** | Proton x86_64 · Unity `2021.3` Marrow · Pure OpenXR (`sampleCount > 1` MSAA) | `72.0 FPS` (`0.23%` reproj, `0` drops), `6.83 ms` GPU, `5.06 ms` CPU | **Boots & runs `89.83 FPS` (`0` drops)** via MSAA passthrough; pairs with **`1-Pass Fuse` (`Decision 2C`)** | **Playable @ `80–90 Hz` (`1-Pass Fuse`)** |
| **9** | **Medium** *(Fixed!)* | `1003590` | **Tetris Effect: Connected** | Proton x86_64 · UE4.26 · Dual Flat (`idx=0`) + OpenVR (`idx=1` `-vr hmd=SteamVR`) | `57 s` 1st-run DXVK shader warm; `100%` depth submitted | **`89.7 FPS`** (`1235²→2880²`, `1.04 ms` `EndFrame`), **submits depth (`SGSR 2` candidate!)** + `<029` Zero-Copy + auto VR `idx=1` | **Good `72/80/90 Hz` candidate** (test `SGSR 2` + `1-Pass Fuse`) |
| **10** | **Medium** *(Fixed!)* | `1345820` | **Ragnarock** | Proton x86_64 · UE4 · Dual Flat (`idx=0`) + OpenVR (`idx=1` `-vr`) | `72.0 FPS` (`0%` reproj), `7.66 ms` GPU, `3.64 ms` CPU | **`90.1 FPS` in-layer / `76.8 FPS` @ `90 Hz`** (`1728²→2880²`, `zerocopy_active: true`, **`0.14 ms` `EndFrame`** vs `5.65 ms` pre-fix!) | **Ready for `80 Hz` In-Layer or `90 Hz` `1-Pass Fuse`** + auto VR `idx=1` |
| **11** | **Medium** | `858260` | **Until You Fall** | Proton x86_64 · Unity `2019.3` IL2CPP · Legacy OpenVR (`<029`) | `65.6 FPS` (`7.8%` reproj; stock SteamVR drops res to `864²`!), `9.20 ms` GPU | Attaches cleanly (`libsf_vr_openvr_upscale.so`); directly benefits from `<029` Zero-Copy bridge + `72 Hz` `1-Pass Fuse` | **Good `72 Hz` `1-Pass Fuse` candidate** |
| **12** | **Medium** | `1318090` | **Vertigo Remastered** | Proton x86_64 · Unity `2019.4` Mono · Legacy OpenVR | `72.0 FPS` (`0%` reproj), `3.62 ms` GPU (menu) | Shim maps cleanly (`90.0 FPS` menu); multi-stage `VR_Init` cycle before gameplay | **Likely Easy–Medium** once profiled inside an active campaign chapter |
| **13** | **Med–Hard** | `2421750` | **Gunman Contracts - Stand Alone** | Proton x86_64 · **Unity `6000.0` (`Unity 6`)** · OpenXR + DXVK D3D11 (`array=2`) | `59.0 FPS` (`23.7%` reproj @ `72 Hz`), `9.37 ms` GPU, **`11.68 ms` CPU** | SRL attaches cleanly (`1728²→2880²`, `0.57 ms` GPU upscale), FEX CPU-limited (`~57 FPS`) | **Playable @ `72 Hz` with `CPU Affinity` + `1-Pass Fuse`** |
| **14** | **Major Arch** | `546560` | **Half-Life: Alyx** | **Native Linux `aarch64` (`linuxsteamrtarm64/hlvr`)** · **Source 2** + `IVRCompositor_029` | **Boots natively in `6.2 s`!** `37.9 FPS` (`36/72 Hz` `preferHalfFramerate`), `9.98 ms` GPU, `4.13 ms` CPU, `11.01 W` | `hlvr.sh` clears `LD_PRELOAD=""` and ships custom `libvulkan_freedreno_hlvr.so` + dynamic `vr_fidelity_level` | **Planned via Decision `1B` (`1-Pass Fuse` + Fidelity Launch Flags), `1C` follow-up** |
| **15** | **Hard (GPU)** | `1265800` | **Hubris** | Proton x86_64 · UE4.27 · OpenXR (`-Runtime=OpenXRHMD`, `array=1` SBS atlas) | `36.0 FPS` (`27.8 ms` GPU) | SRL Host OpenXR cut GPU `27.8 → 22.0 ms` (`36 → 45 FPS`, `3112×1556 → 5188×2594`), still heavy PCVR | **Works technically** (HUD runtime fixed to `Proton / Host`), `36/72 Hz` reprojected |
| **16** | **Hard (GPU)** | `1683340` | **Kayak VR: Mirage** | Proton x86_64 · UE4.27 · OpenVR (`openvr_api.dll` + dormant `openxr_loader.dll`) | Boots in `10.3 s` (`89.7 FPS` splash); heavy water/foliage shaders in level | Fixed dormant-DLL HUD misclassification → `OpenVR · Proton` | **Heavy PCVR showcase** (needs aggressive scale + `72 Hz` `1-Pass Fuse`) |
| **17** | **Hard (GPU)** | `1103860` | **The Wizards - Dark Times** | Proton x86_64 · UE4 · OpenVR (dormant `openxr_loader.dll`) | `36.0 FPS` (`23.9 ms` GPU) | Fixed HUD classification → `OpenVR · Proton`; OpenVR shim attaches (`0.33 ms` `EndFrame`), GPU-bound `~36 FPS` | **Works technically**, PCVR GPU-bound (`36/72 Hz`) |
| **18** | **Hard (RAM/CPU)** | `916840` | **TWD: Saints & Sinners** | Proton x86_64 · 31 GB UE4 · OpenVR | Boots (`42.5 s` startup, `72.0 FPS` initial scene) | Needs manual 1-time Steam VC redist step (`Install=1`) before gameplay profiling | **Deferred manual in-headset check** |
| **19** | **Hard (CPU/GPU)** | `629730` | **Blade & Sorcery** | Proton x86_64 · 24 GB Unity `2021.3` Mono · OpenVR (`Submit_VulkanTextureWithArrayData`) | Ships **Steam Frame bindings (`binding_frame_hmd.json`)** & auto Low quality, but `35.2 ms` GPU / `33.4 ms` CPU | Fixed both `Managed/Unity.XR.OpenXR.dll` misclassification & `60`-byte `#pragma pack(4)` struct ABI | **Playable only after long shader/asset warm**, very heavy CPU/GPU |
| **20** | **Hard / Legacy** | `450390` | **The Lab** | Proton x86_64 · Hybrid Unity (`TheLab.exe`) + Sub-Exe Source 2 (`robotrepair.exe`) · OpenVR | `36.0 FPS` (`21.6 ms` GPU — Valve adaptive `4×/8× MSAA`) | Multi-exe launcher + dynamic MSAA; use `1-Pass Fuse` (`mode=passthru, compfuse=1`) rather than `LD_PRELOAD` | **Use `1-Pass Fuse` only** |
| **—** | **No-Go (Timeout)** | `1707990` | **Skydance's BEHEMOTH** | Proton x86_64 · **48 GB UE5 PCVR** · OpenXR + DXVK | Spawns `BHM-Win64-Shipping.exe -hmd=OpenXR` (`21%` CPU), never reaches VR within `55 s` on 16 GB shared RAM | Not viable on standalone 16 GB budget (prefer Lepton Android ports like *Metro Awakening*) | **No-Go (PCVR 48 GB UE5)** |
| **—** | **No-Go (Stock Crash)** | `559330` | **A Fisherman's Tale** | Proton x86_64 · Unity / UE4 · OpenVR | Exits immediately on startup even in **100% Stock Proton 11 ARM64** (`scene_pid=0`) | Fixed HUD classification (`OpenVR · Proton`), blocked upstream by Proton/SteamVR | **No-Go in Stock Proton** |
| **—** | **No-Go (Flat Launch)** | `517710` | **Redout: Enhanced Edition** | Proton x86_64 · UE4 · Optional `-vr` | All 3 Steam launch options have `bIsVRLaunchOption=0` (boots flatscreen `scene_pid=0`) | Requires custom `-vr` launch argument or Game Theater flat mode | **No-Go without custom `-vr` arg** |
| **—** | **No-Go (Non-VR)** | `1544360` | **LEGO Builder's Journey** | Proton x86_64 · Unity D3D11/D3D12 **Flatscreen** | **Zero VR/OpenXR/OpenVR DLLs** on disk (`bIsVRLaunchOption=0` only — Steam PC build is flat-only) | Candidate only for future SteamVR Game Theater flat-foveation research | **No-Go for VR Layer (Flatscreen Only)** |

---

### 2.2 Novel Architectures & Engines Uncovered

1. **Native Linux `aarch64` Source 2 (`546560` — *Half-Life: Alyx*):** Native `linuxsteamrtarm64/hlvr` + `librendersystemvulkan.so` + `IVRCompositor_029` + custom `libvulkan_freedreno_hlvr.so` + `vr_fidelity_level_auto`.
2. **Lepton Android ARM64 Unreal Engine 5 + `libopenxr_loader_valve.so` (`2669410` — *Metro Awakening*):** Routes UE5 (`libUnreal.so`) via `gles_zink → vulkan.freedreno.so` while presenting `vk_direct: true` `array_size=2` Vulkan multiview OpenXR swapchains (`90.02 FPS`, `0.0%` reproj, `7.59 W`).
3. **Lepton Android ARM64 Unity 6 (`6000.6.0b3`) + Swappy (`1462520` — *BRINK Traveler*):** First Unity 6 + `libswappywrapper.so` Android title; lifted `87.0 FPS` (`5.2%` reproj) to `90.01 FPS` (`0.0%` reproj).
4. **Proton x86_64 Unity 6 (`6000.0.41f1`) with `D3D12Core.dll` (`2421750` — *Gunman Contracts*):** Defaults under Proton 11 ARM64 to D3D11 → DXVK → `wineopenxr` (`0.57 ms` GPU upscale).
5. **Proton OpenXR MSAA / `XR_KHR_vulkan_enable` v1 (`1592190` — *BONELAB*) & `array_size=1` SBS Atlas (`1265800` — *Hubris*):** Validated MSAA passthrough (`Decision 2C`) and `2W × H` side-by-side single-slice OpenXR swapchains (`3112×1556 → 5188×2594`).
6. **Proton UE4.26 OpenVR with `100%` Depth Submission (`1003590` — *Tetris Effect: Connected*):** First non-Source OpenVR game confirmed submitting per-frame depth (`depth_frames=100%`), eligible for temporal `SGSR 2`.

---

### 2.3 Compatibility Fixes Shipped in `abb259b`

1. **Auto-Inject `XR_FB_swapchain_update_state` Alongside `XR_FB_foveation`** ([sf_vr_openxr_layer.cpp](../vr/openxr_layer/sf_vr_openxr_layer.cpp)): Fixes *BONELAB* startup and heals *Hellsweeper VR*'s stock SteamVR `xrCreateInstance` crash.
2. **Cap OpenXR Compositor Swapchain Extents (`maxCompW`/`maxCompH`)** ([sf_vr_openxr_layer.cpp](../vr/openxr_layer/sf_vr_openxr_layer.cpp)): Prevents UE5 full-res swapchains (*Metro Awakening* `3024²`) from dividing by `scale` into `4764²`.
3. **OpenVR `<029` → `IVRCompositor_029` Zero-Copy Bridge + `#pragma pack(4)` (`60`-Byte `VRVulkanTextureData_t`) + `<384px` LUT Guard** ([sf_vr_openvr_upscale.cpp](../vr/openvr_shim/sf_vr_openvr_upscale.cpp)): Boosted *The Thrill of the Fight* from `77.1 → 90.0 FPS` (`0.0%` reproj), slashed *Ragnarock* `Submit` CPU stall `5.65 → 0.14 ms` (`40×`), and matched Linux `60`-byte `VRVulkanTextureData_t` packing for *Blade & Sorcery*.
4. **Runtime Classification & VR Launch-Option Selection** ([model.cpp](../vr/hud/src/model.cpp), [steam_cdp.cpp](../vr/hud/src/steam_cdp.cpp), [hud_app.cpp](../vr/hud/src/hud_app.cpp), [sf_vr_inspect_game.py](../scripts/sf_vr_inspect_game.py)): Filtered Proton/Steam runtime tools (`4427310`), excluded `Managed/Unity.XR.OpenXR.dll` and dormant UE4 `ThirdParty/OpenXR` DLLs, enriched dual-DLL games via Steam CEF `eType`, and auto-selected `bIsVRLaunchOption == 1` on CEF launch.
