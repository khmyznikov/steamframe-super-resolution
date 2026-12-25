# SteamFrame Super Resolution Layer (SRL) — Benchmarks & Tested Games

All measurements below were captured directly on physical **Valve Steam Frame** hardware (`Snapdragon 8 Gen 3` / `Adreno 750` / `SteamOS arm64`) during live **standalone / on-headset** VR gameplay using `IVRCompositor::GetCumulativeStats` frame counters and onboard `MAX34417` hardware power-rail telemetry (`VPH` total headset draw, `gfx` Adreno GPU rail, CPU rails, temperature, and fan RPM).

---

## 1. Tested VR Titles Overview

| AppID | Title | Runtime / Engine | Graphics & XR Path | Verified Result |
| ---: | :--- | :--- | :--- | :--- |
| `1079800` | ***Pistol Whip*** | Lepton Android (`arm64`) / Unity | `XR_KHR_vulkan_enable2` (`RGBA8_SRGB` multiview) | **`120.0 FPS / 0.1% reproj`** (`1728²` `1-Pass Fuse Crisp` + Hardware FDM, `5.80 ms` GPU, `3.27 W` GPU) & **`90.0 FPS / 0.0% reproj`** (`1728² → 3024²` In-Layer `Crisp`, `8.62 ms` GPU) |
| `658920` | ***Half-Life 2: VR Mod*** | Proton 11.0 (`ARM64` + FEX) / Source `i386` | D3D9 $\to$ `dxvk_d3d9` $\to$ `IVRCompositor_029` Vulkan | **`90.0 FPS / 0.0% reproj`** (`1536² → 2880²/3024²` Zero-Copy `SGSR 1` + Boost `Perf`, `5.94 ms` GPU), **`80 Hz` Balanced** (`1600² → 2880²` `SGSR 2` + `2×2` VRS shoreline refraction + `350u` grass), & **`72 Hz` Quality** (`1728² → 2880²`, full `1200u` grass + planar water) |
| `885000` | ***Synth Riders*** | Lepton Android (`arm64`) / Unity | `XR_KHR_opengl_es_enable` (`Zink`, `SRGB8_ALPHA8`) | **`120.1 FPS / 0 drops`** (`1920² → 3024²` Direct GLES `SGSR 1`) & **`90.1 FPS`** (`-2.54 W` / `-14%` headset power vs stock) |
| `620980` | ***Beat Saber*** | Proton 11.0 (`ARM64` + FEX) / Unity `x86_64` | D3D11 $\to$ DXVK $\to$ Host `XR_KHR_vulkan_enable2` | **`120 FPS / 0 drops`** (`1920² → 3024² @ 120 Hz`, `0.46 ms` `xrEndFrame`) |
| `846470` | ***Moss*** | Lepton Android (`arm64`) / Unreal Engine 4 | `VulkanRHI` + `XR_KHR_vulkan_enable` | **`90 FPS / 0 drops`** (`1920²/2160² → 3024² @ 90 Hz` vs `2160²` stock) |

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
