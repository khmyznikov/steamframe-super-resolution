<p align="left">
  <img src="./docs/assets/logo.svg" width="84" height="84" alt="SRL Logo" />
</p>

# Steam Frame Super Resolution Layer (SRL)

Make **standalone VR and flat (SteamVR Theater) games** running directly on your **Valve Steam Frame** look noticeably sharper while hitting higher frame rates, cooler temperatures, and lower battery draw—all controlled from a native **Upscaler** button right inside your SteamVR dashboard.

[**Video Demos**](https://www.youtube.com/playlist?list=PLaakXdEoGB7k) (*capture eats a bit of performance*)

> **🚧 Work in Progress — First POC Milestone:** This project is under active early development and has just reached its **very first proof-of-concept (POC) milestone**. Expect rapid iteration and breaking changes as we expand game support and polish the stack. **Contributions, game presets, bug reports, and ideas are very welcome!** Check out [**CONTRIBUTING.md**](./CONTRIBUTING.md) to get started (manual or AI-agent assisted).

> **Standalone / On-Headset Games Only (Not PCVR Streaming):** SRL accelerates both **VR and flat (SteamVR Theater) games** executing **locally on the Steam Frame's onboard Snapdragon 8 Gen 3 / Adreno 750 hardware** (**Android / Lepton OpenXR**, **Proton / Linux OpenXR**, **Proton OpenVR**, and **Proton / Linux Vulkan Theater**). It does **not** hook into or modify PCVR / Steam Link video streaming from a desktop PC.

Every setting is isolated per game, with **100% safe, one-click restoration** back to stock settings whenever you toggle SRL off.

Reddit posts:<br>
https://www.reddit.com/r/SteamFrame/s/KvJNJuuadr <br>
https://www.reddit.com/r/SteamFrame/s/nFu8x6pnUu

---

## Why Try SRL? (Real-World Tested Gains)

Steam Frame's pancake lenses magnify the center of your view, stretching standard standalone game resolutions across the `2160×2160` per-eye panels. Instead of wasting onboard GPU power rendering millions of peripheral pixels you aren't looking at, **SRL** pairs **real-time `100 Hz` eye-tracked foveation** with **purpose-built VR and Theater upscalers** so your headset spends its budget right where your eyes focus.

### Highlights from Tested Games

* ***Pistol Whip* — Unlocked `120 FPS` + Razor-Sharp Edges & Text**
  * **Performance Preset (`120 Hz`):** Unlocks a rock-solid **`120.0 FPS`** (up from the stock `90 FPS` cap) with `0` dropped frames, crisp vector-like geometry & high-contrast fonts, quieter fans, and **less GPU power (`3.27 W`) than running at `90 Hz`**.
  * **Balanced Preset (`90 Hz`):** Upscales `1728² → 3024²` with our dedicated **Crisp** vector upscaler at a locked **`90.0 FPS` (`0.0%` reprojection)**.
* ***Half-Life 2: VR Mod* — Flicker-Free Clarity at `80–90 Hz`**
  * Stock *HL2VR* struggles above `72 Hz` and suffers from shimmering chain-link fences, flickering distant foliage, and right-eye shoreline water clipping.
  * **Curated Presets:** Choose **Performance (`90 Hz`)**, **Balanced (`80 Hz` temporal `SGSR 2` + shoreline refraction & 3D cubemap water + CPU-safe grass)**, or **Quality (`72 Hz` temporal `SGSR 2` + full grass & planar/refractive water)**—eliminating fence/tree shimmer while holding locked frame rates at `~13.3–14.5 W` total headset draw.
* ***Beat Saber* — Unlocked `144 Hz` Performance + Optical `1:1` Quality**
  * **Curated Presets:** Choose **Performance (`144 Hz` · `1728²` `1-Pass Crisp` + `4×4` Eye-Tracked Scene VRS + `Boost Perf` `MSAA Off`)**, **Balanced (`120 Hz` · `2160²` `1-Pass Crisp` + `4×4` Eye-Tracked Scene VRS + `Boost Perf` `MSAA Off`)**, or **Quality (`90 Hz` · `2160² → 3024²` 2-Pass `Crisp` + `2× MSAA` + `Boost Qual`)**—with Unity 6 Burst `Job.Worker` `CPU 2–6` scheduling and `CPU 0–1` Proton helper isolation cutting worker runqueue stalls by **`7×–30×`**.
* ***Synth Riders* & *Moss***
  * **Curated Preset (*Synth Riders* `120 Hz` Balanced):** Upscales `1920² → 3024²` with eye-tracked **Crisp** vector reconstruction (`ROI 384 px`) at a locked **`120 FPS`**.
  * Delivers crisp optical `1:1` (`3024²`–`3408²`) clarity across *Moss* at **`90–120 FPS` with `0` dropped frames**, cutting total headset battery draw by up to **`14%` (`-2.5 W`)** in `90 Hz` battery-saver configurations.
* ***Flat Games in SteamVR Theater* (*Portal 2*, *Tetris Effect: Connected*, *LEGO Builder's Journey*, and more)**
  * **Eye-Tracked Theater VRS + `1-Pass` Screen Upscaling:** Maps your live gaze onto the virtual Theater screen so 3D scene passes render crisp `1×1` pixels where you look and `2×2`/`4×4` in the periphery (preserving `1×1` 2D HUD & menus across DXVK D3D11, vkd3d-proton D3D12, and native Vulkan), while reconstructing `720p`–`1080p` windows inside SteamVR's `120 Hz` Theater pass (**`SGSR 1`** or **`Crisp`**) with per-game Window Resolution, FPS Limiter, and hybrid VR/Theater switching.

*Want full frame-time, reprojection, and wattage tables? See [**Benchmarks & Tested Games**](./docs/BENCHMARKS.md).*


---

## What You Get in the Headset

Installing **SRL** adds a lightweight **Upscaler** icon to the bottom bar of your SteamVR dashboard (`0%` CPU usage when closed; no browser or Decky required):

* **Curated 1-Click Presets:** Real hardware-tested presets for validated VR and Theater titles (*Beat Saber*, *Pistol Whip*, *Synth Riders*, *Half-Life 2: VR Mod*, and *Tetris Effect: Connected* in both VR and Theater modes).
* **Live Tuning (Applies Instantly in VR):**
  * **Sharpness & Focus size** sliders with an optional live **`Eye-track debug`** circle.
  * **4 Upscaling Modes:**
    * **`SGSR 1`** — Smooth, natural edge-directed upscaling for general 3D worlds.
    * **`Crisp`** — Vector-sharp RGB edge reconstruction built for stylized/geometric games and crisp text (*Pistol Whip*, *SUPERHOT VR*, *Beat Saber*).
    * **`bRCAS`** — 5-tap bicubic interpolation + AMD FidelityFX contrast-adaptive sharpening.
    * **`SGSR 2`** — Temporal super-resolution using depth & motion (*OpenVR titles such as Half-Life 2: VR Mod*).
  * **`1-Pass Fuse`:** Runs upscaling directly inside SteamVR's final lens pass—skipping the extra render target completely to save `~2–3 ms` of GPU time and `~30%` GPU power for `120–144 Hz` play.
* **Smart Per-Game Settings & `(i)` Tooltips:** Only shows options your selected game actually supports (**`72–144 Hz` VR Refresh Rate**, **Hardware FDM** on Lepton Android games, **CPU Affinity** + **Stereo Eye-Tracked Scene VRS** (`Off` / `2x2 Bal` / `4x4 Perf`) on Proton/Linux VR games, **Theater VRS + 1-Pass Foveated Upscaler (`SGSR 1` / `Crisp`) + FPS Limiter** on flat desktop games, and optional **Game Config Boost** on *Half-Life 2: VR Mod* and *Beat Saber*), with hover `(i)` explanations on every control.
* **In-Game `Perf HUD` Bar + Frame-Time Graph:** Flip **Perf HUD** on in the top bar to float a compact translucent strip low in your view during gameplay—showing live **FPS**, **Reprojection %**, **GPU ms**, **Wattage**, and a color-coded **48-second GPU frame-time graph** without opening the dashboard.
* **100% Reversible & Zero Side Effects When OFF:** While **Upscaler** is **OFF**, games remain 100% untouched (clicking settings prompts you to turn **Upscaler ON** first). Flipping **Upscaler OFF**—or running **Uninstall**—automatically reverts Steam Launch Options, SteamVR resolution/refresh/sharpening overrides, and any optional Source `.cfg` files back to stock.

---

## Quick Start (Install on Steam Frame)

No Developer Mode, `sudo`, or PC is required. Launch the **Desktop** app right inside your VR Library (`Library -> Desktop`, or `Power -> Switch to Desktop`):

#### Option A — Prebuilt Graphical Install (Inside Headset)
1. Open [**Releases**](https://github.com/khmyznikov/steamframe-super-resolution/releases) in **Chromium** (click *Install Chromium* on Desktop if you haven't installed a browser yet).
2. Download `steamframe-super-resolution-<version>-linux-arm64.tar.gz` and `Install-SRL.desktop` into `~/Downloads`.
3. Double-click **`Install-SRL.desktop`** in Dolphin and choose **Execute**.

#### Option B — One-Line Konsole Install (Prebuilt)
Open **Konsole** in Desktop (or SSH) and run:

```sh
curl -fsSL https://github.com/khmyznikov/steamframe-super-resolution/releases/latest/download/install.sh | bash
```

#### Option C — Build from Source (Contributors)
```sh
git clone https://github.com/khmyznikov/steamframe-super-resolution.git ~/steamframe-super-resolution
cd ~/steamframe-super-resolution
./vr/build_vr.sh ~/steamframe-super-resolution/build
SF_VR_HUD_ARGS="--layer-build-dir $HOME/steamframe-super-resolution/build" \
  ./vr/hud/install_hud.sh ~/steamframe-super-resolution/build/hud
```

### Using SRL in VR
1. Put on your headset and open the **SteamVR Dashboard**.
2. Select the **Upscaler** icon in the bottom bar.
3. Pick an installed VR or flat game on the left, toggle **Upscaler ON**, choose a **Curated Preset** (or adjust settings), and press **Launch**!
4. Click **Settings** in the top bar to toggle **Start on boot**, **Unload App** (stops the background daemon without reverting game profiles), **Collect bug report data** (records up to 5 minutes of privacy-scrubbed logs & telemetry into `~/Downloads/srl-bugreport-*.zip`, auto-recovering across crashes and always resetting Off on boot), or check/install **GitHub Release Updates** (with optional **Auto-update** on startup).

### Clean Uninstall
Click **Uninstall SRL** in the Desktop Application Launcher, or run:
```sh
~/.local/share/sf-vr-hud/uninstall.sh
```
The uninstaller automatically runs `sf_vr_hud --restore-all-stock` across every game—reverting Steam Launch Options, SteamVR and Theater resolution overrides (`steamvr.vrsettings` / `localconfig.vdf`), and any Source `.cfg` tweaks back to original stock before removing SRL.

---

## Roadmap

* **User-Savable Presets (3 Slots per Game):** Save, load, and clear up to 3 custom presets (`Slot 1`–`Slot 3`) on any VR or flat game directly from the dashboard.
* **Expanded Curated Game Library:** Hardware-tested curated presets for *SUPERHOT VR*, *Moss*, and more VR & Theater titles.

---

## Further Documentation

* [**Contributing & Optimizing New Games (Human + AI Agent Guide)**](./CONTRIBUTING.md) — Helper scripts, repository Agent Skills, and PR workflow for adding new VR and Theater titles.
* [**Benchmarks & Tested Game Matrix**](./docs/BENCHMARKS.md) — Detailed FPS, GPU frame times, reprojection rates, and hardware power-rail measurements.
* [**Architecture & Developer Guide**](./docs/ARCHITECTURE.md) — OpenXR/OpenVR/Vulkan layer design, shader math, eye-tracking plumbing, CLI flags, and test suites.
* [**Archived Prototypes & NPU Experiments**](./drafts/prototypes/README.md) — Early Snapdragon Hexagon v75 CDSP / QuickSRNet / `VRS2` NPU research and retired shader experiments.

---

## Inspired by projects

* [Qualcomm Snapdragon Game Super Resolution (`sgsr`)](https://github.com/SnapdragonStudios/snapdragon-gsr)
* [AMD FidelityFX (`RCAS` / `FSR`)](https://github.com/GPUOpen-Effects/FidelityFX-FSR)
* [OpenXR Toolkit](https://mbucchia.github.io/OpenXR-Toolkit/)
* [frame-perf-overlay](https://github.com/sasaken1102r/frame-perf-overlay)
* [vela](https://github.com/zrprod9-cmyk/vela)
* [framenpu](https://github.com/NatTheDyke/framenpu) & [framenpu-cdsp](https://github.com/NatTheDyke/framenpu-cdsp)

---

## License

Licensed under the [Apache License, Version 2.0](./LICENSE). See [NOTICE](./NOTICE) for attribution.
