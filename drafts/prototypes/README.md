# SRL Archived Prototypes & Experiments (`drafts/prototypes/`)

This directory archives early **Hexagon v75 CDSP / NPU** super-resolution experiments, external NPU runtime evaluations, and retired shader prototypes developed prior to **SteamFrame Super Resolution Layer (SRL)**'s main GPU + Compositor-Fused VR stack in [`vr/`](../../vr).

---

## 1. Key Takeaways (Why the Main VR Stack Uses GPU + `1-Pass Fuse`)

- **Stock-firmware CDSP execution works cleanly:** Zero-copy Vulkan external `udmabuf` $\leftrightarrow$ Hexagon v75 HVX/HMX (`VRS2` 64-ch signed-residual `s2d4` kernel via `@dsp_service`) ran reliably alongside SteamVR eye/hand tracking at only `+150–250 mW` incremental NPU power with `0` tracking drops.
- **Latency vs. visual gain for single-frame spatial SR:** Synchronous spatial NPU inference adds `~4.1–6.5 ms` of serial `xrEndFrame` latency for `< 0.8 dB` PSNR gain over our specialized foveated GPU shaders (`1.10–1.32 ms` 5-scissor FP16 `Crisp` / `SGSR 1`, or **`0.19 ms` `1-Pass Fuse`** directly inside `vrcompositor`).
- **Best future NPU candidates:** Asynchronous NPU Optical Flow / SpaceWarp (overlapping GPU rendering with `0 ms` serial stall) or multi-frame temporal NPU reconstruction.

---

## 2. Directory Contents

- `kernels/`: Hexagon v75 freestanding C kernel (`vr_s2d_u8.c`) and linker script (`vr_s2d_u8.ld`).
- `shaders/`: Adreno compute pack/unpack shaders (`pack_eye_s2d4_u8.comp`, `unpack_eye_foveated_u8.comp`) used when building `vr/build_vr.sh` with `SF_ENABLE_NPU_PROTOTYPE=1`.
- `scripts/`:
  - `steamframe_htp.py`, `steamframe_cdsp.py`, `steamframe_vk_bridge.py`: read-only FastRPC/CDSP firmware probes and zero-copy Vulkan `udmabuf` bridge helpers.
  - `quicksrnet_conformance.py`, `quicksrnet_split.py`, `quicksrnet_cdsp.py`, `s2d4_cdsp.py`: QuickSRNet-Small 2× ONNX graph splitting and CDSP HMX tile conformance runners.
  - `vr_cdsp_kernel.py`, `vr_s2d_train.py`, `sf_vr_cdspd.py`: `VRS2` Hexagon kernel builder, QAT + distillation trainer, and Unix-socket CDSP daemon.
- `tests/`: Standalone unit tests (`PYTHONPATH=drafts/prototypes python3 -m unittest discover -s drafts/prototypes/tests -v`).

---

## 3. Stock SteamOS FastRPC vs. `@dsp_service` CDSP Probe Notes

- On stock SteamOS `0.5.11` (`7.2.0-g72c2485b7cd2`), `steamframe_htp.py probe` confirmed that `/dev/fastrpc-cdsp` and `/dev/fastrpc-cdsp-secure` are absent, blocking unmodified QAIRT / FastRPC user-space daemons.
- Instead, stock SteamOS exposes Valve's `@dsp_service` CDSP ABI 9 stack (`cdsp_sm8650.mbn` `4f9fd567…`, dispatch `ce08493d…`; `cdsp.mbn` `1b0d96ff…`).
- During live `120 Hz` VR gameplay (`XRService` + `eyetracking -b CDSP` active, passthrough camera off), `FeatureNN` kept its VTCM blob resident (`blob_flag = 1`) with **`0.0%` CDSP gate contention** across `178,749` samples at `35.8 kHz`.
- Importing `dup(fds[1])` (`32 MiB` `udmabuf`) into Mesa Turnip (`VK_EXT_external_memory_dma_buf`) verified bit-exact GPU compute $\leftrightarrow$ Hexagon HMX coherency (`gpu_write = 0.50 ms`, `gpu_read = 0.84 ms`, `0` CPU `memcpy` bytes).

### Measured CDSP & `VRS2` Prototype Timings on Steam Frame

- **QuickSRNet-Small 2× (`960×540 → 1920×1080`, `45` haloed `114×115` tiles, `FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8`):** `50.30 ms` DSP body (`max_abs = 0.00339` vs FP32 ONNX Runtime across `6,220,800` values, `0` seam error).
- **`SpaceToDepth(4)` `RS_TILES` (`s2d4_cdsp.py`):** `3.24 ms` (`960×540 → 1920×1080` `32c`), `4.72 ms`/eye (`864² → 1728²` `32c`).
- **Cached `VRS2` 64-ch 2-block ITO-Residual Kernel (`vr_s2d_u8.c`, `2,916 B` @ `0x88ff0000`):**
  - `2.58 ms`/eye (`ROI=384`) / `4.61 ms`/eye (`ROI=512`), `0` LSB flat-color error, `27.82 dB` PSNR vs `27.11 dB` Catmull-Rom on `512²` held-out scenes.
  - Stereo end-to-end `xrEndFrame` (`864² → 1728²`/eye): **`7.51 ms` median** at `ROI=384` (`0.62 ms` pack + `4.12 ms` CDSP + `2.66 ms` unpack) and **`9.59 ms` median** at `ROI=512`.

```sh
# Run offline unit tests for the archived NPU prototypes
python3 -m pip install -r drafts/prototypes/requirements-quicksrnet.txt
PYTHONPATH=drafts/prototypes python3 -m unittest discover -s drafts/prototypes/tests -v

# Opt-in build of the legacy NPU compute shaders + kernel inside vr/build_vr.sh
SF_ENABLE_NPU_PROTOTYPE=1 ./vr/build_vr.sh /tmp/sf-vr-build
```

---

## 4. Archived Shader Experiment: 1-Pass Foveated Thin-Feature Persistence (`sgsr1_hold`, commit `0b19224`)

Before SPIR-V `Gaze AlphaSS` + texel-snapped Ridge `FXAA` + Zero-Copy `SGSR 1` / `SGSR 2` eliminated sub-pixel shimmering natively, commit `0b19224` prototyped a zero-jitter 1-pass temporal persistence shader (`vr/shaders/sgsr1_hold.frag`) inside the foveal cone:

1. **7-tap foreground depth dilation** (`±1` cross + `±2` horizontal, linearizing `invZ = invZ0 + invZ1 * rawDepth` from `VRTextureDepthInfo_t::mProjection`) so 1-px wires/poles in front of sky reprojected at foreground depth rather than sky depth.
2. **`SE(3)` pose rigidity validation (`isRigidPose34`)** against corrupt Proton `vrclient` struct-return thunks (`|R^T R - I|_max < 0.05`, `|det(R) - 1| < 0.05`), falling back to `WaitGetPoses`.
3. **`blob2D` 4-corner (`±3` texel) neighborhood discriminator** so 2D moving objects (barrels, NPCs) released history immediately (`0%` wake) while 1D sub-pixel wires persisted across standing micro-sway (`< 3.4 px/frame`).
4. **`IVRInput_004..011` locomotion cut** (`GetActionHandle` / `GetDigitalActionData` / `GetAnalogActionData` at `linuxarm64` vtable slots `2/5/6`, `24 B` digital & `48 B` analog structs) dropping persistence to `0%` during thumbstick movement.

Retired once Zero-Copy `SGSR 1` + `Gaze AlphaSS` and 3-pass `SGSR 2` delivered superior sub-pixel stability without `~293 MB` of extra full-res ping-pong buffers.

