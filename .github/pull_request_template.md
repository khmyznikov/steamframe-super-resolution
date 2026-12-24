## Summary

- **Title & Steam AppID:** `e.g. SUPERHOT VR (617830)` *(or Core / HUD change)*
- **Runtime & Engine:** `e.g. Lepton Android (Unity, vulkan_turnip)`
- **Test Scene / Track Used for A/B Captures:** `e.g. Endless — Penthouse (active combat, 10s / 960+ frames)`

---

## 1. Rendering Pipeline Inspection (`sf_vr_inspect_game.py`)

<!-- Paste the output of `artifacts/<appid>/pipeline_<appid>.md` (or summarize runtime, graphics API, refresh-rate locks, and active layers) -->

---

## 2. Stock vs. Curated Preset Telemetry (`sf_vr_capture.py compare`)

<!-- Paste `artifacts/<appid>/SUMMARY.md` comparing clean Stock (`Upscaler OFF`) against each proposed Curated Preset in the exact same scene -->

---

## 3. In-Headset Visual & Comfort Check

- **Sharpness & Text Legibility:**
- **Eye-Tracked Foveation / Peripheral Transition:**
- **Motion Smoothness & Frame Pacing:**

---

## 4. Core Layer / Shader / HUD Changes (If Any)

- **Were any changes to `vr/` core layers or shaders required?** `No (preset-only) / Yes (explain below)`
- **How is this isolated from existing validated titles (`658920`, `1079800`, `885000`, `620980`, `846470`)?**

---

## 5. Verification Checklist

- [ ] `python scripts/sf_vr_deploy.py --ssh <headset> build --test` passes all 6 conformance suites (`sf_vr_hud_tests`, `compositor_layer_test`, `msrtss_layer_test`, `openvr_shim_test`, `vr_end_to_end_bench --conformance`, `unittest`)
- [ ] Disabling the game in `sf_vr_hud` and running `sf_vr_hud --verify-stock <appid>` reports `clean_stock: true`
- [ ] Updated `docs/BENCHMARKS.md` (and `README.md` if adding a newly curated title)
- [ ] Scratch `/artifacts/` and `/build/` files are **not** committed to Git (paste summaries above or attach `.json` / `.logs.txt` to the PR)
