# Steam Frame VR Upscaler & Dashboard (`sf_vr_hud`)

Make VR games on your **Valve Steam Frame** look noticeably sharper while running at higher frame rates, cooler temperatures, and lower battery draw—all controlled from a native **Upscaler** button right inside your SteamVR dashboard.

Works across **Android / Lepton OpenXR**, **Proton / Linux OpenXR**, and **Proton OpenVR** games, with **100% safe, one-click restoration** back to stock settings whenever you turn it off.

---

## Why Try It? (Real-World Tested Gains)

Steam Frame's pancake lenses magnify the center of your view, stretching standard game resolutions across the `2160×2160` per-eye panels. Instead of wasting GPU power rendering millions of peripheral pixels you aren't looking at, this toolkit pairs **real-time `100 Hz` eye-tracked foveation** with **purpose-built VR upscalers** so your headset spends its budget right where your eyes focus.

### Highlights from Tested Games

* ***Pistol Whip* — Unlocked `120 FPS` + Razor-Sharp Edges & Text**
  * **Performance Preset (`120 Hz`):** Unlocks a rock-solid **`120.0 FPS`** (up from the stock `90 FPS` cap) with `0` dropped frames, crisp vector-like geometry & high-contrast fonts, quieter fans, and **less GPU power (`3.27 W`) than running at `90 Hz`**.
  * **Balanced Preset (`90 Hz`):** Upscales `1728² → 3024²` with our dedicated **Crisp** vector upscaler at a locked **`90.0 FPS` (`0.0%` reprojection)**.
* ***Half-Life 2: VR Mod* — Flicker-Free Clarity at `80–90 Hz`**
  * Stock *HL2VR* struggles above `72 Hz` and suffers from shimmering chain-link fences, flickering distant foliage, and right-eye shoreline water clipping.
  * **Curated Presets:** Choose **Performance (`90 Hz`)**, **Balanced (`80 Hz` temporal `SGSR 2` + refractive shoreline water + CPU-safe grass)**, or **Quality (`72 Hz` temporal `SGSR 2` + full grass & planar water reflections)**—eliminating fence/tree shimmer while holding locked frame rates at `~13.3–14.5 W` total headset draw.
* ***Synth Riders*, *Beat Saber*, & *Moss***
  * Delivers crisp optical `1:1` (`3024²`–`3408²`) clarity at **`90–120 FPS` with `0` dropped frames**, cutting total headset battery draw by up to **`14%` (`-2.5 W`)** in `90 Hz` battery-saver configurations.

👉 *Want full frame-time, reprojection, and wattage tables? See [**Benchmarks & Tested Games**](./docs/BENCHMARKS.md).*

---

## What You Get in the Headset

Installing the toolkit adds a lightweight **Upscaler** icon to the bottom bar of your SteamVR dashboard (`0%` CPU usage when closed; no browser or Decky required):

* **Curated 1-Click Presets:** Real hardware-tested presets for validated titles (*Pistol Whip* and *Half-Life 2: VR Mod*)—no fake global placeholder presets.
* **Live Tuning (Applies Instantly in VR):**
  * **Sharpness & Foveal ROI** sliders with live A/B split-screen comparison.
  * **4 Upscaling Modes:**
    * **`SGSR 1`** — Smooth, natural edge-directed upscaling for general 3D worlds.
    * **`Crisp`** — Vector-sharp RGB edge reconstruction built for stylized/geometric games and crisp text (*Pistol Whip*, *SUPERHOT VR*, *Beat Saber*).
    * **`bRCAS`** — 5-tap bicubic interpolation + AMD FidelityFX contrast-adaptive sharpening.
    * **`SGSR 2`** — Temporal super-resolution using depth & motion (*OpenVR titles such as Half-Life 2: VR Mod*).
  * **`1-Pass Fuse`:** Runs upscaling directly inside SteamVR's final lens pass—skipping the extra render target completely to save `~2–3 ms` of GPU time and `~30%` GPU power for `120 Hz` play.
* **Smart Per-Game Settings & `(i)` Tooltips:** Only shows options your selected game actually supports (**Hardware FDM** on Lepton Android games, **CPU Affinity** on Proton/Linux games, and **Engine Boost** on Source VR mods), with hover `(i)` explanations on every control.
* **100% Reversible:** Flipping **Upscaler OFF** for any game automatically restores its original Steam Launch Options, SteamVR resolution/refresh rate, and stock game configs.

---

## Quick Start (Install on Steam Frame)

Open a terminal (or SSH session) on your Steam Frame as the regular `steamos` user—no root/`sudo` or OS modifications required:

```sh
git clone https://github.com/khmyznikov/steamframe-generator.git ~/sf-vr-upscale
cd ~/sf-vr-upscale

# Build the VR layers + dashboard overlay and install the user service
./vr/build_vr.sh ~/sf-vr-upscale/build
SF_VR_HUD_ARGS="--layer-build-dir $HOME/sf-vr-upscale/build" \
  ./vr/hud/install_hud.sh ~/sf-vr-upscale/build/hud
```

### Using It in VR
1. Put on your headset and open the **SteamVR Dashboard**.
2. Select the **Upscaler** icon in the bottom bar.
3. Pick a game on the left, toggle **Upscaler ON**, choose a **Curated Preset** (or adjust settings), and press **Launch**!

### Clean Uninstall
1. Toggle **Upscaler OFF** on any enabled games in the dashboard (restores their stock Steam & SteamVR settings).
2. Remove the dashboard service and files:
   ```sh
   ~/sf-vr-upscale/vr/hud/install_hud.sh --uninstall
   ```

---

## Roadmap

* **User-Savable Presets (3 Slots per Game):** Save, load, and clear up to 3 custom presets (`Slot 1`–`Slot 3`) on any VR game directly from the dashboard.
* **Expanded Curated Game Library:** Hardware-tested curated presets for *Synth Riders*, *Beat Saber*, *SUPERHOT VR*, *Moss*, and more.
* **One-Step Release Bundles:** Prebuilt `arm64` release archives so you can install without compiling locally.

---

## Further Documentation

* [**Contributing & Optimizing New Games (Human + AI Agent Guide)**](./CONTRIBUTING.md) — Helper scripts, repository Agent Skills, and PR workflow for adding new VR titles.
* [**Benchmarks & Tested Game Matrix**](./docs/BENCHMARKS.md) — Detailed FPS, GPU frame times, reprojection rates, and hardware power-rail measurements.
* [**Architecture & Developer Guide**](./docs/ARCHITECTURE.md) — OpenXR/OpenVR/Vulkan layer design, shader math, eye-tracking plumbing, CLI flags, and test suites.
* [**Archived Prototypes & NPU Experiments**](./drafts/prototypes/README.md) — Early Snapdragon Hexagon v75 CDSP / QuickSRNet / `VRS2` NPU research and retired shader experiments.

---

## Inspired by projects

* [Qualcomm Snapdragon Game Super Resolution (`sgsr`)](https://github.com/SnapdragonStudios/snapdragon-gsr)
* [AMD FidelityFX (`RCAS` / `FSR`)](https://github.com/GPUOpen-Effects/FidelityFX-FSR)
* [OpenXR Toolkit](https://mbucchia.github.io/OpenXR-Toolkit/)
* [vela](https://github.com/zrprod9-cmyk/vela)
* [framenpu](https://github.com/NatTheDyke/framenpu) & [framenpu-cdsp](https://github.com/NatTheDyke/framenpu-cdsp)