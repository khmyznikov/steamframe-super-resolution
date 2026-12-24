# Archived Hexagon v75 CDSP / NPU Prototypes (`drafts/prototypes/`)

This folder archives the early Snapdragon 8 Gen 3 (SM8650) **Hexagon v75 CDSP (`@dsp_service`)** super-resolution prototypes developed before our production GPU + Compositor-Fused VR stack (`vr/`).

## Summary of Hardware Findings

- **Stock-firmware CDSP execution verified:** Zero-copy Vulkan external `udmabuf` $\leftrightarrow$ Hexagon v75 HVX/HMX (`VRS2` 64-ch signed-residual `s2d4` kernel) ran reliably alongside SteamVR eye/hand tracking at only `+150–250 mW` NPU rail draw (`0` tracking drops).
- **Why the main VR stack (`vr/`) uses Adreno 750 GPU + Compositor Fusion instead:** Synchronous single-frame spatial SR over CDSP adds `~4.1–6.5 ms` of serial `xrEndFrame` latency for `< 0.8 dB` PSNR gain over specialized foveated GPU shaders (`1.10–1.32 ms` 5-scissor FP16 `Crisp` / `SGSR 1`, or **`0.19 ms` 1-Pass Compositor-Fused `Crisp` / `Calm SGSR 1`** inside `vrcompositor`).
- **Best future NPU candidates:** Asynchronous NPU Optical Flow / SpaceWarp (overlapping GPU rendering with `0 ms` serial stall) or temporal NPU SR.

## Contents

- `kernels/`: Hexagon v75 freestanding C kernel (`vr_s2d_u8.c`) and linker script (`vr_s2d_u8.ld`).
- `shaders/`: Adreno compute pack/unpack shaders (`pack_eye_s2d4_u8.comp`, `unpack_eye_foveated_u8.comp`) used when building `vr/build_vr.sh` with `SF_ENABLE_NPU_PROTOTYPE=1`.
- `scripts/`:
  - `steamframe_htp.py`, `steamframe_cdsp.py`, `steamframe_vk_bridge.py`: read-only FastRPC/CDSP probes and Vulkan `udmabuf` bridge helpers.
  - `quicksrnet_conformance.py`, `quicksrnet_split.py`, `quicksrnet_cdsp.py`, `s2d4_cdsp.py`: QuickSRNet 2× ONNX splitting and CDSP HMX tile conformance runners.
  - `vr_cdsp_kernel.py`, `vr_s2d_train.py`, `sf_vr_cdspd.py`: `VRS2` Hexagon kernel builder, synthetic scene trainer, and Unix-socket CDSP daemon.
- `tests/`: Unit tests for the archived CDSP/QuickSRNet/`VRS2` prototypes (`PYTHONPATH=drafts/prototypes python3 -m unittest discover -s drafts/prototypes/tests -v`).
