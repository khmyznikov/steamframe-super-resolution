# SteamFrame Super Resolution Layer (SRL) — Benchmarks & Tested Games

All measurements below were captured directly on physical **Valve Steam Frame** hardware (`Snapdragon 8 Gen 3` / `Adreno 750` / `SteamOS arm64`) during live **standalone / on-headset** VR gameplay using `IVRCompositor::GetCumulativeStats` frame counters and onboard `MAX34417` hardware power-rail telemetry (`VPH` total headset draw, `gfx` Adreno GPU rail, CPU rails, temperature, and fan RPM).

---

## 1. Tested VR Titles Overview

| AppID | Title | Runtime / Engine | Graphics & XR Path | Verified Result |
| ---: | :--- | :--- | :--- | :--- |
| `1079800` | ***Pistol Whip*** | Lepton Android (`arm64`) / Unity | `XR_KHR_vulkan_enable2` (`RGBA8_SRGB` multiview) | **`120.0 FPS / 0.1% reproj`** (`1728²` `1-Pass Fuse Crisp` + Hardware FDM, `5.80 ms` GPU, `3.27 W` GPU) & **`90.0 FPS / 0.0% reproj`** (`1728² → 3024²` In-Layer `Crisp`, `8.62 ms` GPU) |
| `658920` | ***Half-Life 2: VR Mod*** | Proton 11.0 (`ARM64` + FEX) / Source `i386` | D3D9 $\to$ `dxvk_d3d9` $\to$ `IVRCompositor_029` Vulkan | **`90.0 FPS / 0.0% reproj`** (`1536² → 2880²/3024²` Zero-Copy `SGSR 1` + Boost `Perf`, `5.94 ms` GPU), **`80 Hz` Balanced** (`1600² → 2880²` `SGSR 2` + `2×2` VRS shoreline refraction + `350u` grass), & **`72 Hz` Quality** (`1728² → 2880²`, full `1200u` grass + planar water) |
| `885000` | ***Synth Riders*** | Lepton Android (`arm64`) / Unity | `XR_KHR_opengl_es_enable` (`Zink`, `SRGB8_ALPHA8`) | **`120.1 FPS / 0 drops`** (`1920² → 3024²` Direct GLES `SGSR 1`) & **`90.1 FPS`** (`-2.54 W` / `-14%` headset power vs stock) |
| `620980` | ***Beat Saber*** | Proton 11.0 (`ARM64` + FEX) / Unity 6 `x86_64` | D3D11 $\to$ DXVK $\to$ Host `XR_KHR_vulkan_enable2` | **`144.0 FPS` Perf** (`1728²` `1-Pass Crisp` + `4×4` VRS + `Boost Perf`, `1.95 ms` GPU busy / `2.18 W`), **`120 Hz` Balanced** (`2160²` `1-Pass Crisp` + `4×4` VRS + `Boost Perf`), & **`90 Hz` Quality** (`2160² → 3024²` 2-Pass `Crisp` + `2× MSAA` + `Boost Qual`, `1.44 ms` layer GPU) |
| `846470` | ***Moss*** | Lepton Android (`arm64`) / Unreal Engine 4 | `VulkanRHI` + `XR_KHR_vulkan_enable` | **`90 FPS / 0 drops`** (`1920²/2160² → 3024² @ 90 Hz` vs `2160²` stock) |
| `1003590` | ***Tetris Effect: Connected*** | Proton 11.0 (`ARM64` + FEX) / Unreal Engine 4.26 | Hybrid D3D11 $\to$ DXVK (`IVRCompositor_029` VR & SteamVR Theater) | **Theater `Balanced`:** `720p` + `SGSR 1` + `2×2` VRS @ **`90.0 FPS`** (`6.9–10.4 ms` GPU) · **VR `Balanced`:** `1440² → 2880² @ 80 Hz` Zero-Copy `SGSR 1` + `Scene VRS 4×4` |

---

## 2. Why Eye-Tracked Upscaling Beats Stock `2160²` Rendering on Steam Frame

1. **Pancake Lens Center Magnification (`~1.45×`):** Steam Frame's physical panels are `2160×2160` per eye (`4320×2160`), so `1:1` optical pixel density at the lens center requires a **`~3024×3024`** compositor buffer—or **direct `1-Pass Fuse` reconstruction** at final lens-warped panel coordinates inside `vrcompositor`. Submitting a stock `2160²` buffer stretches the central `~1500²` texels across `2160²` panel pixels with a basic bilinear filter, softening text and distant edges.
2. **Offscreen Engine Render Targets:** On GLES/Zink and HDR/MSAA deferred pipelines, heavy 3D shading and bloom happen in offscreen framebuffers before resolving to the swapchain. Scaling the OpenXR/OpenVR recommended eye size (`1536²`–`1920²`) shrinks every internal pass, MSAA resolve, and post-effect automatically while concentrating directional/temporal reconstruction inside your real-time `100 Hz` eye gaze.

---

## 3. Detailed Title Benchmarks

### A. *Pistol Whip* (`1079800`) — Live Action Track Telemetry

Stock *Pistol Whip* on Steam Frame caps at `90 Hz`. Clearing `preferredRefreshRate: 90` to `120` unlocks `120 Hz` natively (`Application.targetFrameRate = -1`), and pairing **`1-Pass Fuse` (`Crisp`)** with **Adreno Hardware Eye-Tracked FDM (`fdm=1`)** achieves a locked `120.0 FPS` at **lower GPU power than `90 Hz`**:

| Configuration | Refresh | Real App FPS | Reprojection | Drops | `app_gpu` | `comp_gpu` | GPU Power | Total `VPH` | Temp / Fan |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Balanced (`Crisp` 2-Pass In-Layer, `1728² → 3024²`, `fdm=0`)** | `90 Hz` | **`89.98 FPS`** | **`0.00%`** (`0/720`) | `0` | `8.62 ms` | `0.70 ms` | `3.72 W` | `17.1 W` | `74.8 °C` |
| 2-Pass In-Layer `Crisp` (`1536² → 2880²`, `fdm=0`) | `120 Hz` | `111.7 FPS` | `50.9%` | `0` | `8.64 ms` | `0.70 ms` | `4.49 W` | `19.05 W` | `83.7 °C` |
| `1-Pass Fuse Crisp` (`1728²`, `fdm=0`) | `120 Hz` | `119.36 FPS` | `35.6%` | `0` | `7.88 ms` | `0.93 ms` | `3.97 W` | `17.97 W` | `76.3 °C` / `10,994 RPM` |
| **Performance (`1-Pass Fuse Crisp` + Hardware FDM, `1728²`)** | **`120 Hz`** | **`119.99 FPS`** | **`0.10%`** (`1/960`) | **`0`** | **`5.80 ms`** | **`0.92 ms`** | **`3.27 W`** | **`16.31 W`** | **`78.3 °C` / `9,440 RPM`** |

*Standalone stereo `1728² → 3024²` OpenXR layer pass (`VK_QUERY_TYPE_TIMESTAMP` @ `903 MHz` Adreno 750):* 5-scissor specialized FP16 `Crisp` cut stereo upscale GPU time **`4.4×`** (`5.81 ms → 1.32 ms` at `ROI=616`, **`1.10 ms`** at `ROI=448`, `0/255` pixel diff vs full-frame reference).

---

### B. *Half-Life 2: VR Mod* (`658920`) — Canals, City 17, & `d1_canals_13` Dam Vista

| Profile | Render $\to$ Target | Refresh | Real App FPS | Reprojection | `app_gpu` / True GPU Busy | Total `VPH` | Notes |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| Stock HL2VR (`17xx²`, no middleware) | `~1728²` stock | `80–90 Hz` | Unstable (`72 Hz` ceiling) | Frequent | `>10 ms` | `~16–18 W` | Shimmering `$alphatest` fences/trees, right-eye shoreline water clip |
| **Performance (`hl2vr_perf`)** | **`1536² → 2880²/3024²`** | **`90 Hz`** | **`90.0 FPS`** *(typical)* / **`86.0–88.2 FPS`** *(dam vista)* | **`0.0%`** *(typical)* | **`5.94 ms`** *(city)* / **`6.55 ms` busy** *(dam)* | **`13.3–18.3 W`** | Zero-Copy `SGSR 1` + `Gaze AlphaSS` + `sv_alternateticks 0` + `FEX_PROFILESTATS=0` |
| Max Spatial Clarity (`3408²`) | `1536² → 3408²` | `90 Hz` | **`90.0 FPS`** | **`0.0%`** | `6.80 ms` | `13.74 W` | Zero-Copy `GetSubmitTexture` (`vs 45 FPS / 12.81 ms` with copy) |
| **Balanced (`hl2vr_bal`)** | **`1600² → 2880²`** | **`80 Hz`** | **`80.0 FPS`** *(typical)* / **`74.5–78.3 FPS`** *(dam vista)* | **`0.0%`** *(typical)* | **`~7.8 ms`** *(city)* / **`7.46 ms` busy** *(dam)* | **`14.5–20.1 W`** | Temporal `SGSR 2` (`roi=400`) + `1-Pass Fuse Calm` + `2×2` VRS shoreline refraction (`250..600u`) + `350u` grass + `dxvk-cs` `{2–6}` pool |
| **Quality (`hl2vr_qual`)** | **`1728² → 2880²`** | **`72 Hz`** | **`72.0 FPS`** | **`0.0%`** | **`~9.5 ms`** | **`~14.2 W`** | Temporal `SGSR 2` + full `1200u` grass + full stereo planar & refractive water |

> **Heavy Outdoor CPU Torture Scene (`d1_canals_13` Wide-Open Dam & Lake Vista):**
> Kernel `drm-engine-gpu` (`fdinfo`) and Source `VPROF` telemetry show Adreno 750 GPU busy stays at just **`6.55–6.73 ms` (`2.7–3.1 W`)** on `Perf` and **`7.46–7.84 ms` (`3.8–4.0 W`)** on `Balanced` (even with `5` rendered views/frame including stereo `1024²` `2×2`-VRS `_rt_WaterRefraction`), while single-threaded `i386` x86 `Main CPU` (`CPU 7` @ `3.05 GHz` under FEX) becomes the sole ceiling (`~10.2–11.4 ms` across `6.5–8.4 ms` stereo scene traversal + `2.67 ms` `66.7 Hz` server ticks).
> - Dropping refresh rate to **`72 Hz`** on that vista locks **`72.14 FPS` / `0.00%` reprojection / `0` excess presents (`17.01 W`)**.
> - **Optional Player Tip:** Enabling HL2VR's aim-assist laser (`hlvr_lasersights 1`) adds two per-frame `MASK_SHOT` raycasts + a full-span `C_Beam` leaf update (`~0.42 ms` `Main CPU` / `~2.2 FPS` when aiming across large outdoor arenas); turning the laser sight off in HL2VR's Gameplay menu recovers `+2.2 FPS` on CPU-bound vistas (`78.3 FPS` with weapon lowered on `Balanced @ 80 Hz`).

---

### C. *Synth Riders* (`885000`) — Full-Song Power & Clarity Comparison

| Profile | Game Render $\to$ Compositor | Refresh | Real App FPS (Drops) | Adreno `gfx` | Total `VPH` | $\Delta$ Power vs Factory |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| Factory Default (Stock + Valve FDM) | `2160² → 2160²` (`4.67 MP`) | `120 Hz` | `119.9 FPS` (`0`) | `5.20 W` | `18.73 W` | *baseline* |
| Stock Optical `1:1` (Stock + Valve FDM) | `3024² → 3024²` (`9.14 MP`) | `90 Hz` | `48.2 FPS` (`47%` reproj) | `5.05 W` | `17.28 W` | Fails `90 Hz` |
| **Direct GLES `SGSR 1` (`120 Hz`)** | **`1920² → 3024²` (`9.14 MP`)** | **`120 Hz`** | **`120.1 FPS` (`0`)** | **`5.17 W`** | **`18.57 W`** | **`-0.16 W` (`2×` optical density)** |
| **Direct GLES `bRCAS` (`120 Hz`)** | **`1920² → 3024²` (`9.14 MP`)** | **`120 Hz`** | **`119.9 FPS` (`0`)** | **`4.97–5.16 W`** | **`17.59–18.33 W`** | **`-0.40 to -1.14 W`** |
| **Battery Saver (`90 Hz` `SGSR 1`)** | **`1920² → 3024²` (`9.14 MP`)** | **`90 Hz`** | **`90.1 FPS` (`0`)** | **`4.45 W`** | **`16.19 W`** | **`-2.54 W` (`-14%`)** |
| **Max Clarity `3408²` (`90 Hz`)** | **`1920² → 3408²` (`11.61 MP`)** | **`90 Hz`** | **`89.7 FPS` (`0`)** | **`4.92 W`** | **`17.07 W`** | **`-1.66 W` (`-9%`)** |

---

### D. Stereo Eye-Tracked VR Scene VRS (`VK_LAYER_SF_vr_scene_vrs`) — Proton OpenVR & Host OpenXR

On Proton/Host OpenVR and Host OpenXR titles—where Valve's Lepton-only `Hardware FDM` layer is inert—**`Scene VRS`** (`Off` / `2×2 Bal` / `4×4 Perf`) injects Adreno 750 `8×8` `VK_KHR_fragment_shading_rate` maps directly into depth-backed 3D stereo eye passes (supporting separate per-eye passes, `2×W × H` Unreal Side-by-Side atlases with `r.ScreenPercentage` scaling, `VK_KHR_multiview` `0x3`, and Unity/DXVK D3D11 Single-Pass Instanced `layerCount=2` stereo arrays, with automatic `2×2` capping on `2×`/`4×` MSAA and fail-closed `app_owned_vrs` passthrough on titles like *Half-Life 2: VR Mod* whose `mobile.cfg` already enables native `hlvr_enable_foveated_rendering 1`).

#### 1. *Beat Saber* (`620980`, Host OpenXR Unity 6 — `144 Hz` Perf, `120 Hz` Bal, & `90 Hz` Qual)

With full 3-image OpenXR swapchain-ring tracking (`submitRingImgs[8]`, keeping `vrs_y_flip=false` and `4×4` VRS on `1×` direct-to-swapchain passes while flipping `Y` and capping to `2×2` on offscreen `2×/4× MSAA` Unity `RenderTexture`s), Beat Saber `Boost` (`settings.ini` `mirror=off` + `1.0×` menu/VR scale + `--customSettings`), and Unity 6 Burst `Job.Worker 0..3` `CPU 2–6` + `CPU 0–1` Proton helper isolation (cutting `Job.Worker` runqueue wait **`7×–30×`**):

| Curated / Test Profile | Internal Stereo Target | Refresh | Real App FPS | Reprojection | `app_gpu` / True Busy | GPU Power | Total `VPH` |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Performance (`bs_perf`: `1728²` `1-Pass Crisp` + `4×4` VRS + `Boost Perf` `MSAA Off`)** | **`2 × 1728²` (`1×`)** | **`144 Hz`** | **`143.95–144.25 FPS`** | **`0.0%` *(menu)* / locked w/ `Job.Worker` `CPU 2–6`** | **`4.55 ms` / `1.95 ms`** | **`2.18 W`** | **`16.52 W`** |
| **Balanced (`bs_bal`: `2160²` `1-Pass Crisp` + `4×4` VRS + `Boost Perf` `MSAA Off`)** | **`2 × 2160²` (`1×`, `4×4` VRS)** | **`120 Hz`** | **`120.0 FPS`** | **`0.00%`** | **`~2.5 ms` busy** | **`~2.3 W`** | **`~16.5 W`** |
| **Quality (`bs_qual`: `2160² → 3024²` 2-Pass `Crisp` + `2× MSAA` + `Boost Qual`)** | **`2 × 2160² → 3024²` (`2× MSAA`, `2×2` VRS)** | **`90 Hz`** | **`89.0–90.0 FPS`** | **`0.00%`** | **`1.44 ms` layer GPU** | **`~2.6 W`** | **`~16.4 W`** |
| `2160²` `1-Pass Fuse Crisp`, `Scene VRS Off` *(4× MSAA stress)* | `2 × 2592²` (`4× MSAA`) | `120 Hz` | `120.8 FPS` | `32.47%` | `5.99 ms` / `3.91 ms` | `3.11 W` | `18.28 W` |
| **`2160²` `1-Pass Fuse Crisp` + `Scene VRS 2×2 Bal`** *(4× MSAA stress)* | **`2 × 2592²` (`4× MSAA`)** | **`120 Hz`** | **`120.8 FPS`** | **`0.00%`** | **`4.33 ms` / `3.22 ms`** | **`2.53 W` (`-18.6%`)** | **`16.86 W` (`-1.42 W`)** |

#### 2. Fragment-Heavy Unreal Engine SBS & Unity URP — *Kayak VR: Mirage* (`1683340`) & *BONELAB* (`1592190`)

| Title & Stereo Topology | Configuration | Real App FPS | `app_gpu` / True Busy | P50 Frame | $\Delta$ vs `Scene VRS Off` (`1-Pass Fuse`) |
| :--- | :--- | ---: | ---: | ---: | :--- |
| ***Kayak VR: Mirage* (`1683340`)** — UE4 Deferred `2663×1331` SBS Atlas (`OpenVR`) | Stock (`native`) | `27.81 FPS` | `34.08 ms` / `31.90 ms` | `36.30 ms` | *stock baseline* |
| | `1728²` `1-Pass Fuse`, `Scene VRS Off` | `30.50 FPS` | `31.17 ms` / `28.94 ms` | `32.65 ms` | *`1-Pass Fuse` baseline* |
| | `1728²` `1-Pass Fuse` + **`Scene VRS 2×2 Bal`** | **`37.78 FPS`** | **`25.45 ms` / `23.35 ms`** | **`26.61 ms`** | **`+23.9%` FPS, `-5.72 ms` (`-18.4%`) GPU** |
| | `1728²` `1-Pass Fuse` + **`Scene VRS 4×4 Perf`** | **`41.01 FPS`** | **`23.48 ms` / `21.49 ms`** | **`24.68 ms`** | **`+34.5%` FPS (`+47.5%` vs Stock), `-7.69 ms` (`-24.7%`) GPU** |
| ***BONELAB* (`1592190`)** — Unity URP `2 × 1902²` `4× MSAA` `layerCount=2` (`OpenXR`) | `1728²` `1-Pass Fuse`, `Scene VRS Off` *(3D cave)* | `18.98 FPS` | `52.40 ms` / `45.41 ms` | `55.49 ms` | *`1-Pass Fuse` baseline* |
| | `1728²` `1-Pass Fuse` + **`Scene VRS 2×2`** *(auto-capped)* | **`21.29 FPS`** | **`46.36 ms` / `40.66 ms`** | **`44.35 ms`** | **`+12.2%` FPS, `-11.14 ms` (`-20.1%`) P50 GPU** |
| ***Half-Life 2: VR Mod* (`658920`)** — Source `d1_canals_01` (`OpenVR`) | `1728²` `1-Pass Fuse` + `AlphaSS` + `watervrs` | **`90.25 FPS`** (`0.0%` reproj) | **`4.20 ms` / `3.69 ms`** | **`4.52 ms`** | Auto-detects `mobile.cfg` `hlvr_enable_foveated_rendering 1` (`app_owned_vrs`) & passes through cleanly (`1.20 W` GPU, `9.50 W` `VPH`) |

---

### E. Flat Theater `720p` Base + Eye-Tracked VRS + 1-Pass `fsharp_2d` Foveated Upscaling

For flat desktop games played on SteamVR's virtual Theater screen (`valve.steam.desktopgame.<appid>[.layer1]`), `VK_LAYER_SF_vr_compositor` fuses **`Calm SGSR 1`** (+ Ridge FXAA) or **`Crisp`** RGB vector reconstruction directly into `vrcompositor`'s `120 Hz` `DrawOverlays` foveal pass (`fsharp_2d_*.spv`, gated by an independent fail-closed `theater_compositor_lease.bin` that revokes immediately when the SteamVR Dashboard opens) while `VK_LAYER_SF_vr_flat_vrs` shades peripheral 3D passes at `2×1`/`2×2`:

| *Portal 2* (`620`, `sp_a2_bridge_intro`, `4× MSAA`) | Swapchain | Present FPS | Game GPU | `1×1` / `2×2` VRS | GPU Power | Total `VPH` |
| :--- | :---: | ---: | ---: | :---: | ---: | ---: |
| `1080p` Cinema + Foveated VRS (`Stock` overlay filter) | `1920 × 1080` | `120.0 FPS` | `4.68 ms` | `10.2%` / `89.8%` | `3.79 W` | `17.00 W` |
| `720p` Unfoveated (`Observe`, `100% 1×1`) | `1280 × 720` | `120.0 FPS` | `2.89 ms` | `100%` / `0%` | `3.08 W` | `15.50 W` |
| **`720p` Perf + Foveated VRS + 1-Pass `Crisp` Upscaler** | **`1280 × 720`** | **`120.1 FPS`** | **`2.41 ms` (`-48.5%` vs `1080p`)** | **`10.2%` / `89.8%`** | **`2.64 W` (`-30.3%`)** | **`14.49 W` (`-2.51 W`)** |

*Curated Theater Preset (`1003590` **Tetris Effect: Connected** — `tetris_flat_bal`):* For titles without an in-game resolution dropdown (only an internal UE4 `Render Size` slider that pre-stretches into the window swapchain), setting SRL `Window res = 720p (Perf)` (`1280 × 720`) + `100%` in-game Render Size + `1-Pass SGSR 1 (Med)` + `2×2` VRS @ `90 FPS` feeds raw un-blurred `720p` texels directly into `vrcompositor`'s `120 Hz` `fsharp_2d` reconstruction pass (`89.94–90.06 FPS`, `6.92–10.41 ms` GPU).

---

## 4. Snapdragon 8 Gen 3 (`SM8650`) & Adreno 750 Hardware Optimization Pass

Targeted SoC, SIMD, Vulkan queue-submission, and Adreno 750 half-GPR (`mediump` / `RelaxedPrecision`) optimizations measured back-to-back on physical Steam Frame hardware:

### A. Live *Half-Life 2: VR Mod* (`658920`, City 17 3D Scene, `1600² → 2880² @ 80 Hz`, `roi=400`, Gaze `(0.18, -0.10)`)

| Mode (`1600² → 2880² @ 80 Hz`) | Metric | Before (`main`) | After (`10-Item Pass`) | Measured Delta |
| :--- | :--- | ---: | ---: | :--- |
| **OpenVR Spatial `SGSR 1`** (`compfuse=0`) | `app_gpu` / True GPU Busy | `8.66 ms` / `7.64 ms` | **`6.60 ms` / `5.61 ms`** | **`-2.06 ms` / `-2.03 ms` (`-26.6%` GPU busy), `-0.48 W` GPU** |
| **OpenVR Spatial `Crisp`** (`compfuse=0`) | `app_gpu` / True GPU Busy | `8.98 ms` / `7.95 ms` | **`6.88 ms` / `5.90 ms`** | **`-2.09 ms` / `-2.05 ms` (`-25.8%` GPU busy), `-0.48 W` GPU** |
| **OpenVR Temporal `SGSR 2`** (`compfuse=1`) | `comp_gpu` / `dxvk-submit` CPU | `1.05 ms` / `1.89 ms` | **`0.97 ms` / `1.51 ms`** | **`-7.7%` compositor GPU, `-0.38 ms` (`-20.2%`) `dxvk-submit` CPU** |
| **`1-Pass Fuse Calm`** (`passthru`) | `comp_gpu` / `dxvk-submit` CPU | `1.04 ms` / `1.68 ms` | **`0.94 ms` / `1.32 ms`** | **`-9.1%` compositor GPU, `-0.36 ms` (`-21.3%`) `dxvk-submit` CPU, `-1.30 ms` Frame Max** |

### B. Component Microbenchmarks & Binary Metrics on Steam Frame

| Subsystem | Before | After | Gain |
| :--- | ---: | ---: | :--- |
| **OpenXR Stereo `upscale_foveated` (`VkQueryPool` median)** | `1.022 ms` | **`0.763 ms`** | **`-25.3%` GPU pass time (`477–730` `RelaxedPrecision` ops)** |
| **`VK_LAYER_SF_vr_scene_vrs` 10-Batch `vkQueueSubmit` (A720)** | `623.8 µs/frame` (`3N` submits) | **`208.6 µs/frame` (`1N` submits)** | **`-415.1 µs/frame` (`-66.6%` submit CPU overhead)** |
| **NEON 4-Lane VRS Tile Gen (`3456×1728` SBS, X4 / A720)** | `125.5 µs` / `172.2 µs` | **`30.9 µs` / `53.0 µs`** | **`4.06×` / `3.25×` faster (`100%` bit-identical tiles)** |
| **NEON 4-Lane Angular Theater VRS (`1080p`, X4 / A720)** | `72.0 µs` / `109.2 µs` | **`41.4 µs` / `68.1 µs`** | **`1.74×` / `1.60×` faster (`0 ns` global spinlock hold)** |
| **Host ARMv8.2+ LSE Atomics (`-march=armv8.2-a+lse+fp16+dotprod`)** | `204` outlined `__aarch64_*` calls | **`0` outlined (`215` inline LSE)** | **`-100%` outlined atomic PLT/helper branches** |
| **`MAP_SHARED` Seqlock Gaze Broker (`sf_vr_hud` $\leftrightarrow$ XR/OpenVR)** | `~2,800` VFS syscalls / `5 s` | **`0` steady-state VFS syscalls** | **Direct shared-inode `mmap` (`rw-s` / `r--s`)** |
| **`sf_vr_record` Paired-Row NEON `1080p` RGBA$\to$NV12 (A520)** | `3.807 ms` (`46.9 FPS`) | **`1.726 ms` (`58.8–60.2 FPS`)** | **`2.21×` faster (`-54.7%`), byte-identical H.264** |
| **Zero-Init `.bss` Vulkan Layer `DeviceSlot` Tables** | `13.8 MB` `.so` (`14.0 MB` `.data`) | **`440 KB` `.so` (`96 KB` `.data`)** | **`-96.9%` disk size (`-13.4 MB`), `~12.2 MB` un-faulted RSS** |



