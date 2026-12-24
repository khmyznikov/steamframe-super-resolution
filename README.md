# steamframe-generator

Eye-tracked VR super-resolution, compositor-fused upscaling, and a native SteamVR
dashboard HUD (`sf_vr_hud`) for Valve Steam Frame (`Snapdragon 8 Gen 3` /
`Adreno 750` / `SteamOS arm64`), supporting **Lepton Android OpenXR**, **Host /
Proton OpenXR**, and **Proton / Legacy OpenVR** titles.

> **Archived NPU Research:** Early Hexagon v75 CDSP (`@dsp_service`) / QuickSRNet /
> `VRS2` super-resolution experiments and standalone tests live under
> [`drafts/prototypes/`](./drafts/prototypes). The main [`vr/`](./vr) stack
> builds purely with `g++`/`gcc`, `clang++` (Bionic), and `glslc` with zero
> external submodules or Python ML dependencies.

## What is and isn't shared

| Path | Contract |
| --- | --- |
| [Vela daemon][vela-daemon] | `fsr4npud` loads the QNN HTP and System libraries and `libcdsprpc`; it serves per-graph Unix `SOCK_SEQPACKET` sockets. Clients exchange dma-buf descriptors, which the daemon registers with QNN. The daemon restores serialized contexts and executes the graphs. Its [checker][vela-checker] can also succeed against the non-NPU stub, so `RESULT OK` alone is not hardware evidence. |
| [armadaOS deployment][vela-bundle] | The rootless bundle relies on the OS FastRPC client, CDSP root-PD listener, and unsigned-PD shell/runtime. The [system deployment][vela-service] also expects a user-facing FastRPC device and configures DMA allocation (system heap or Vulkan). These are OS/firmware requirements, not properties of the SoC. |
| [framenpu][framenpu-contract] / [framenpu-cdsp][cdsp] | The tracker session/plugin uses model manifests and a versioned service protocol. The device backend targets Valve's firmware-specific CDSP ABI 9 via `@dsp_service` and shared descriptors on the verified SteamOS 0.5.8 profile. Neither interface is a FastRPC service or a QNN serialized-context loader. Stock-firmware CDSP scripts reuse the pinned submodule's packaged Hexagon v75 binaries without modifying firmware files or upstream submodules. |

SM8650's Hexagon v75 matches Vela's listed v75 runtime architecture. That does
not show that a stock SteamOS build exposes `/dev/fastrpc-cdsp` to an ordinary
user, supports the required FastRPC ioctls and unsigned process domain, has
compatible listener/shell support, or lets the v75 skeleton load alongside
tracking. A node with usable mode bits is not proof of any of those contracts.
Vela's bundle listing v75 runtime files also does not qualify its separately
compiled graph contexts for v75. The smoke test uses the stock Qualcomm CLI
instead of Vela's daemon to isolate context restore and execution from Vela's
socket, dma-buf and service setup.

## Run on an authorized target

Use a regular user on the stock OS with Python 3.11+. Do not use `sudo`, install
Vela, change permissions, or start/replace a service for this test. From the
checkout:

```sh
git submodule update --init
git submodule status
python3 scripts/steamframe_htp.py probe
```

The probe reads host, OS, SoC and device metadata only: it never opens a device
node, connects to a service, or writes settings. Exit `2` means the native
aarch64 Linux, SM8650-family, regular-user or `/dev/fastrpc-cdsp` check was
blocked. The secure node and system DMA heap are reported for comparison, not
required or used by the probe. Exit `0` means the metadata checks passed, not
that a FastRPC session opened.

If the probe passes, use one official Qualcomm AI Runtime SDK tree, such as
QAIRT **2.47.0.260601** (the version used by pinned Vela). Obtain it from
Qualcomm under its license; do not copy it out of an installed Vela bundle. The
launcher expects `bin/aarch64-oe-linux-gcc11.2/qnn-net-run`, the QNN HTP, System
and v75 stub libraries under `lib/aarch64-oe-linux-gcc11.2`, and the v75
skeleton/runtime in `lib/hexagon-v75/unsigned`. It checks ELF architecture, not
provenance, SDK version, or context compatibility.

Start with a small, known-good QNN **serialized HTP context** built for
SM8650/v75 and the same QAIRT release, not an ONNX model, a framenpu job, or an
assumed-compatible Vela release blob. Supply its QNN input-list file with exactly
one sample row and matching raw inputs (use absolute paths or paths relative to
the list's directory). The runner uses QNN's default input/output datatype
handling. Keep assets and captures **outside the checkout**.

```sh
python3 scripts/steamframe_htp.py smoke --run-on-device \
  --qairt-root "$HOME/qairt/2.47.0.260601" \
  --context "$HOME/npu-smoke/htp-v75.bin" \
  --input-list "$HOME/npu-smoke/input_list.txt"
```

The launcher uses [Qualcomm's `qnn-net-run`][qnn-run] with only the explicit
`libQnnHtp.so` backend and `--retrieve_context`, without a CPU, GPU or stub
retry. It sets the runtime search paths only for that child, does not install
FastRPC or start a listener, and times out after 60 seconds. Only exit `0`
and nonempty `.raw` outputs from the fresh run count as a smoke pass. It prints
output SHA-256 hashes and deletes the temporary outputs; a pass is not a
numerical correctness or tracking coexistence result. Runner errors remain
visible; exits are `1` for failed execution/outputs and `2` for blocked metadata
checks or invalid/unreadable assets.

**Next hardware gate:** Record the stock SteamOS build, kernel and probe
result, then, only with authorization, run one known-good context as the
normal user and compare its output hashes with a reference from that same
context, runtime and input. If blocked, stop at the first failing stage:
device missing/inaccessible, host library load, CDSP session/unsigned-PD or
skeleton load, context restore, or execution/output. Keep raw logs and
captures local; report only the relevant error and stage. A QNN pass would
justify a separate Vela daemon/checker trial with a verified context and
dma-buf path. It would still not qualify concurrent tracking or VR integration.

## Offline QuickSRNet 2× conformance

This applies framenpu's model-level approach: fix the tensor contract, make
staging explicit, and compare a backend against a separate correctness
reference. The model is **QuickSRNet-Small 2×**, from the same model family as
Vela's QuickSRNet spatial path, **not** Vela's tuned QSR context. Vela does not
publish the tuned context's export recipe. CPU ONNX Runtime is an offline
reference only, not a deployed substitute or evidence of NPU execution.

The CLI accepts a self-contained ONNX graph with exactly one input and one
output. The default shapes are `[1,3,540,960]` and `[1,3,1080,1920]` (batch,
RGB channels, height, width); both graph endpoints must be static `float32`
NCHW. Override `--width` and `--height` on both commands only for a graph
exported at another fixed size. Staging converts a deterministic synthetic
uint8 RGB image from HWC to contiguous NCHW and divides by 255, matching
[Qualcomm's source model contract][qsr-io]. A graph with internal 8-bit
quantization can still have float endpoints. This harness accepts that boundary
but does not infer or certify the internal precision; it rejects integer
endpoints instead of guessing their scale and zero point.

With Python 3.11+ and an ONNX model outside the checkout:

```sh
python -m pip install -r requirements-quicksrnet.txt
python scripts/quicksrnet_conformance.py reference \
  --model "$HOME/quicksrnet/quicksrnet-small-2x-fp32.onnx" \
  --output-dir "$HOME/quicksrnet/reference-540p"
python scripts/quicksrnet_conformance.py compare \
  --expected "$HOME/quicksrnet/reference-540p/expected.npy" \
  --candidate "$HOME/quicksrnet/backend-output.npy" --atol 0.00001
```

`reference` creates a new directory with `input.npy`, `expected.npy` and
`manifest.json` (model SHA-256, endpoint names/shapes, layout and runtime).
Run the other backend separately with that exact graph and `input.npy`, then
save its output as a contiguous, little-endian float32 NCHW `.npy` tensor.
If it exposes a different layout or quantization, convert explicitly using its
documented contract before comparing. `compare` only reads files; it does not
load a model or invoke any execution provider. It validates both tensors and
reports mismatch count, max and mean absolute error. By default it requires
exact numerical equality; choose a nonzero absolute threshold deliberately.
Exit `0` is within threshold, `1` is a numerical mismatch, and `2` is an
invalid graph, tensor, argument or I/O failure. Keep models and outputs
outside the checkout.

### Which public artifact was verified?

- **Actual 2× FP32:** Used `checkpoint_float32.pth.tar` (SHA-256
  `d95d70f1d2366cb9c28d99f8c7aa5bb07e1ffeaf5d7e30d9c66ab0fa28c6d0f8`)
  from the [official AIMET Small 2× release][qsr-checkpoint]. Locally exported
  [pinned AIMET source][qsr-source] at 960×540 with CPU PyTorch `2.9.1+cpu`,
  ONNX opset 17, and endpoints `image` and `upscaled_image`. The generated
  ONNX SHA-256 was `09b5671e161f593571f20f4dfa95271812c9c5081237a092f6e33c3fb126fa6a`.
  On aarch64 Linux, CPU ONNX Runtime `1.32.0` matched independent upstream
  PyTorch CPU execution on all 6,220,800 output values (max absolute error `0`).
- **W8A8 2× not verified:** The same AIMET release provides a QAT checkpoint
  and encodings, not a ready-made 2× ONNX file. The separately published
  [AI Hub v0.57.1 W8A8 ONNX][qsr-aihub] was inspected locally: its endpoints
  are `uint8` and its shape is 128×128 → 512×512 (4×), not this contract.
  A synthetic Q/DQ ONNX fixture tests float endpoints with internal
  quantization; it does not qualify the real W8A8 2× graph.

To reproduce the FP32 export, obtain the linked archive and pinned source in
a local scratch directory and install CPU PyTorch `2.9.1` alongside the
reference dependencies. Run this from the extracted release directory with
the source's `aimet_zoo_torch/quicksrnet` directory on `PYTHONPATH`. This
imports the network without initializing AIMET's CUDA quantization wrapper:

```python
from collections import defaultdict

import torch
from model.models import QuickSRNetBase

model = QuickSRNetBase(2, 32, 2, use_ito_connection=False).eval()
with torch.serialization.safe_globals([dict, defaultdict, torch.optim.Adam]):
    checkpoint = torch.load("checkpoint_float32.pth.tar", map_location="cpu", weights_only=True)
model.load_state_dict(checkpoint["state_dict"])
torch.onnx.export(
    model, (torch.zeros(1, 3, 540, 960),), "quicksrnet-small-2x-fp32.onnx",
    input_names=["image"], output_names=["upscaled_image"], opset_version=17, dynamo=False,
)
```

### Split the CNN from the spatial repack

The pinned 2× FP32 export ends in `DepthToSpace(blocksize=2, mode="CRD")`.
The split is taken at the tensor that feeds that node, not at a fixed node
index. The trunk keeps all four convolutions and the final clip. The tail
keeps the original `DepthToSpace` node and no weights.

| Endpoint | Name in the pinned export | Float32 NCHW shape |
| --- | --- | --- |
| Trunk input | `image` | `[1,3,540,960]` |
| Trunk output / tail input | `/clip_output/Clip_output_0` | `[1,12,540,960]` |
| Tail output | `upscaled_image` | `[1,3,1080,1920]` |

Generate the full-graph `reference-540p` bundle as above, then run:

```sh
root="$HOME/quicksrnet"
python -m scripts.quicksrnet_split split \
  --model "$root/quicksrnet-small-2x-fp32.onnx" --output-dir "$root/split-540p"
```

The new directory contains ordinary `trunk.onnx` and `tail.onnx` models and a
manifest with their SHA-256 hashes, tensor contract and repack mode. Run
`trunk.onnx` with the exact `reference-540p/input.npy` using a backend that
supports its ONNX operators. Write its boundary tensor as `features.npy`
in contiguous little-endian float32 NCHW. Then run the standalone host tail:

```sh
python -m scripts.quicksrnet_split repack \
  --tail "$root/split-540p/tail.onnx" \
  --features "$root/features.npy" --output "$root/repacked.npy"
python scripts/quicksrnet_conformance.py compare \
  --expected "$root/reference-540p/expected.npy" --candidate "$root/repacked.npy"
```

For CPU-only parity, run the trunk with ONNX Runtime `CPUExecutionProvider`
and `SessionOptions.intra_op_num_threads = 1`, matching the reference and
repack helpers. On aarch64 Linux, the real split matched the unsplit graph
and upstream PyTorch output at zero tolerance across 6,220,800 values.
The splitter accepts static, self-contained FP32 `Conv`/`Clip`/`Constant`
trunks with a single terminal 2× `DepthToSpace`; it preserves either
CRD or DCR, including ONNX's omitted-mode default. It rejects other
operators, dynamic or incompatible tensor contracts, and external weights.
This does not qualify a particular accelerator or an NPU implementation.
Keep generated ONNX pieces and tensors outside the checkout.

### Stock-firmware CDSP probe and trunk execution

On stock SteamOS `0.5.11` (`7.2.0-g72c2485b7cd2`), `steamframe_htp.py probe`
confirmed that `/dev/fastrpc-cdsp` and `/dev/fastrpc-cdsp-secure` are absent,
blocking unmodified QAIRT/Vela FastRPC execution. Instead, stock SteamOS
exposes Valve's `@dsp_service` CDSP stack. Before running any CDSP workload on
a headset, check whether the installed OS matches `framenpu-cdsp`'s verified
CDSP ABI 9 firmware profile (`SteamOS 0.5.8` baseline) using only the Python
3.11+ standard library:

```sh
python3 scripts/steamframe_cdsp.py probe
```

`probe` opens no device nodes or sockets: it checks native `aarch64` Linux,
SM8650 SoC metadata, SHA-256 and dispatch-window digests of
`/opt/steamvr/drivers/cv/bin/linuxarm64/cdsp_sm8650.mbn`, SHA-256 and HMX
sequencer presence in `/usr/lib/firmware/qcom/sm8650/cdsp.mbn`, `@dsp_service`
in `/proc/net/unix`, `/dev/mem` permissions (informational unless
`--require-hmx-mem` is set), and packaged `framenpu-cdsp` kernel hashes. On
stock SteamOS `0.5.11` (`7.2.0-g72c2485b7cd2`), `probe` exited `0`: both
`cdsp_sm8650.mbn` (`4f9fd567…`, dispatch `ce08493d…`) and `cdsp.mbn`
(`1b0d96ff…`) match the verified ABI 9 / SM8650 HMX profile byte-for-byte, and
`@dsp_service` is listed in `/proc/net/unix`. If a newer SteamOS build changes
either `.mbn` image, `probe` prints the observed digests and exits `2` before
any CDSP connection is attempted.

If `probe` passes on an authorized headset, verify read-only gate status and
bounded known-answer dispatch (no CPU fallback; exits `1` with `BUSY` if
tracking holds the operation gate):

```sh
python3 scripts/steamframe_cdsp.py info --run-on-device
python3 scripts/steamframe_cdsp.py smoke --run-on-device
# Optional 32x32 HMX matrix check (requires /dev/mem access for HMX power):
sudo python3 scripts/steamframe_cdsp.py smoke --run-on-device --dispatch direct --hmx
```

#### Stock-firmware CDSP trunk execution

`scripts/quicksrnet_cdsp.py` lowers `trunk.onnx` directly onto the
hash-verified Hexagon v75 resident operator image (`1bcbbdd8…`) already shipped
in pinned `upstream/framenpu-cdsp`—requiring no custom Hexagon C compilation or
submodule edits:

- **Operators and precision:** Maps each 3×3 stride-1 padding-1 `Conv` +
  `Clip(0, max)` onto `KIND_P3 = 8` (3-worker pooled HVX 3×3 gather + inline
  HMX FP16 matrix multiply + QFloat16 bias/clip6 postprocessing) with exact
  algebraic parameter scaling (`Clip(0, 1) ↔ Clip(0, 6)`), resident parameter
  caching (`RS_RESIDENT` + `RS_CBIAS`) in VTCM, and `RS_REPLAY` multi-tile
  batching.
- **Zero-seam halo tiling:** Partitions `960×540` into a `5×9` grid of `45`
  fixed `114×115` tiles (`23` replay requests at `--batch-tiles 2`, peak
  `15,276 / 15,296` borrowed VTCM vectors, `1.13 MiB` of the `5.69 MiB` shared
  DDR window). Interior boundaries carry a 4-pixel receptive-field halo while
  outer tiles align flush with the frame border, matching unsplit single-tile
  FP16 CDSP execution bit-for-bit (`0` seam error).
- **Minimal target dependencies:** Uses `framenpu.onnx_graph` and optional
  NumPy `DepthToSpace` repacking, so on-device execution needs only Python
  3.11+ and `numpy` (no `onnx` or `onnxruntime` on the headset).

Inspect the plan and run the full `MercuryLease` lifecycle offline against the
Hexagon lane simulator, then compare against the FP32 conformance reference:

```sh
root="$HOME/quicksrnet"
python -m scripts.quicksrnet_cdsp plan --trunk "$root/split-540p/trunk.onnx"
python -m scripts.quicksrnet_cdsp simulate \
  --trunk "$root/split-540p/trunk.onnx" \
  --input "$root/reference-540p/input.npy" \
  --output "$root/cdsp-features.npy" \
  --tail "$root/split-540p/tail.onnx" \
  --upscaled "$root/cdsp-upscaled.npy" \
  --report "$root/cdsp-sim-report.json"
python scripts/quicksrnet_conformance.py compare \
  --expected "$root/reference-540p/expected.npy" \
  --candidate "$root/cdsp-upscaled.npy" --atol 0.005
```

On the official AIMET QuickSRNet-Small 2× FP32 checkpoint at `960×540 →
1920×1080`, the simulated CDSP FP16 HMX trunk + host repack matched the CPU
FP32 reference across all 6,220,800 output values with `max_abs = 0.002488792`
and `mean_abs = 0.000303828` (`< 0.64 / 255`), and standalone `--tail`
repacking matched ONNX Runtime `DepthToSpace(2, CRD)` at zero tolerance.

Once `steamframe_cdsp.py probe --require-hmx-mem` and `smoke --hmx` pass on the
headset, run the same plan on hardware:

```sh
sudo python3 -m scripts.quicksrnet_cdsp run --run-on-device \
  --batch-tiles 4 --warmup 1 --repeats 5 \
  --trunk "$root/split-540p/trunk.onnx" \
  --input "$root/reference-540p/input.npy" \
  --output "$root/cdsp-device-features.npy" \
  --tail "$root/split-540p/tail.onnx" \
  --upscaled "$root/cdsp-device-upscaled.npy" \
  --report "$root/cdsp-device-report.json"
```

#### Measured on stock SteamOS `0.5.11` (`7.2.0-g72c2485b7cd2`)

All four gates passed on a stock Steam Frame (`dsp_service` PID unchanged
across all runs, gate restored to `[1, 0, 1]`, `callback = 0`, live dispatch
window restored to `ce08493d…`):

1. **Transport & smoke:** Unprivileged `info` and `smoke --dispatch benchmark`
   passed as `steamos`; `sudo` 32×32 HMX `smoke --hmx` passed on both
   `benchmark` and `direct` dispatch.
2. **Full `960×540 → 1920×1080` QuickSRNet-Small 2× CDSP conformance:**
   Matched the full-graph CPU FP32 ONNX Runtime reference across all 6,220,800
   output values with `max_abs = 0.003392041` (`0.86 / 255`) and
   `mean_abs = 0.000353579` (`0.09 / 255`). Every batch size (`1`, `2`, `4`)
   and clock configuration produced bit-identical outputs (`features_sha256`
   `92ae7c21…`, `upscaled_sha256` `a3c21926…`), with `params_copied_requests =
   0` on warm frames.
3. **Warm timing (`45` tiles of `114×115`, `--batch-tiles 4` = `12` requests,
   `layout_aarch64.so` NEON staging, `1` warmup + `5` measured frames):**

| Operating point | Total DSP body (`45` tiles) | Max single request (budget `20 ms`) | Median warm frame wall |
| --- | --- | --- | --- |
| Default (`192 MHz` HMX, crystal AXI) | `69.55 ms` | `6.54 ms` | `140.29 ms` |
| `FNPU_HMX_MHZ=499.2` | `69.34 ms` | `6.42 ms` | `138.42 ms` |
| `FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8` | **`50.30 ms`** | **`4.53 ms`** | **`111.87 ms`** |

Raising HMX alone barely moves latency while raising the Q6 AXI master saves
`19.25 ms` (`27.7%`), showing that generic 3×3 `KIND_P3` execution is bounded
by DDR↔VTCM window copies and 9-tap unaligned HVX gathers rather than HMX MAC
throughput.

### VR pipeline feasibility gates (Gates 1–4) on stock SteamOS `0.5.11`

Three companion commands isolate the remaining requirements for real-time VR
game integration without modifying upstream submodules or firmware:

#### Gate 2 — Sub-4 ms `SpaceToDepth(4)` + `RS_TILES` CDSP upscaler (`scripts/s2d4_cdsp.py`)

Following Vela's `pack_s2d4` layout (`[1,3,H,W] → SpaceToDepth(4) → 1×1 HMX +
3×3 HVX depthwise trunk → DepthToSpace(8) → [1,3,2H,2W]`), `s2d4_cdsp.py`
runs at `1/16` spatial grid (`240×135` for `540p → 1080p`) using `RS_TILES`
zero-gather `1×1` HMX (`KIND = 1`) and 3-worker HVX depthwise (`KIND = 2`) on
the same bundled `1bcbbdd8…` resident image:

```sh
python -m scripts.s2d4_cdsp export-template --output "$root/s2d4-540p.onnx"
sudo FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8 \
  python3 -m scripts.s2d4_cdsp run --run-on-device --warmup 1 --repeats 5 \
  --model "$root/s2d4-540p.onnx" --input "$root/ref/input.npy" \
  --output "$root/s2d4-out.npy" --report "$root/s2d4-report.json"
```

Measured on the Steam Frame (`FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8`, `0`
elements exceeding `atol=0.006` vs CPU FP32 ONNX Runtime across all cases):

| Target | Input → Output | Tiles / Requests | Total DSP body | Max request (`20 ms` cap) | NPU budget share |
| --- | --- | ---: | ---: | ---: | ---: |
| Theater Full HD (`32c`) | `960×540 → 1920×1080` | `12 / 4` | **`3.24 ms`** (`15.5×` faster) | **`0.81 ms`** | `19.5%` @ 60 FPS |
| Theater Full HD (`64c`) | `960×540 → 1920×1080` | `12 / 4` | **`3.98 ms`** | **`1.04 ms`** | `23.8%` @ 60 FPS |
| SteamVR app eye (`32c`) | `864×864 → 1728×1728` (1 eye) | `18 / 6` | **`4.72 ms`** (`9.43 ms` stereo) | **`0.81 ms`** | `67.9%` stereo @ 72 Hz |
| Native panel eye (`32c`) | `1080×1080 → 2160×2160` (1 eye) | `28 / 10` | **`7.31 ms`** (`14.61 ms` stereo) | **`0.80 ms`** | `105%` stereo @ 72 Hz |

Note: untrained template weights verify CDSP operator/layout throughput and FP16
numerical conformance (`mean_abs ≈ 0.00030`); visual upscaling quality requires
training/distilling `s2d4` weights (as Vela does for its QSR/CuNNy graphs).

#### Gate 3 — Zero-copy Adreno 750 Turnip Vulkan ↔ CDSP `dma-buf` bridge (`scripts/steamframe_vk_bridge.py`)

`@dsp_service` `fds[1]` (`32 MiB`) is exported by Linux `udmabuf`, and Mesa
Turnip (`Vulkan 1.4.363`, Adreno 750) exposes `VK_EXT_external_memory_dma_buf`.
`zerocopy` imports `dup(fds[1])` directly into `VkDeviceMemory` (memory type `0`:
`DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT`, `64 B` alignment) and runs 50
iterations of **Adreno compute write → Hexagon v75 HMX `1×1` → Adreno compute
read** with `0` CPU `memcpy` bytes:

```sh
sudo FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8 \
  python3 scripts/steamframe_vk_bridge.py zerocopy --run-on-device --repeats 50
```

Measured on SteamOS `0.5.11`: `PASS` (`gpu_cdsp_bit_exact_coherency = true`,
`gpu_write = 0.50 ms`, `gpu_read = 0.84 ms`, `roundtrip_max_abs_error =
0.003906` = 1 QFloat16 ULP).

#### Gate 4 & Gate 1 — VR pipeline topology and live tracking coexistence telemetry

```sh
# Inspect Vulkan/OpenXR layers and vrcompositor display/render-target modes:
python3 scripts/steamframe_vk_bridge.py vr-probe
# Passive ~1.7 kHz read-only CDSP occupancy sampler (run while wearing headset):
python3 scripts/steamframe_cdsp.py coexist --run-on-device --seconds 15
# Optional non-blocking 72 Hz HMX interleave (1.5 ms claim timeout; yields on DeviceBusy):
sudo python3 scripts/steamframe_cdsp.py coexist --run-on-device --seconds 15 --hz 72 --interleave-hmx
```

On SteamOS `0.5.11`, live process and compositor inspection identifies three VR/game stacks:
1. **2D games in VR theater (`gamescope --backend openvr` + `VK_LAYER_FROG_gamescope_wsi_aarch64`):**
   Standard `VkSwapchainKHR` → `1920×1080` overlay (`3.24 ms` single-view CDSP
   budget).
2. **Linux / Proton stereo 6DoF VR (`/opt/steamvr/bin/linuxarm64/vrclient.so` → `vrcompositor`):**
   `4320×2160` @ `72–144 Hz`, default app eye target `1728×1728`, with
   `VK_LAYER_VALVE_fdm_injection` and `eyetracking -b CDSP`.
3. **Android / Lepton native ARM64 VR (`libopenxr_loader.so` → `/data/steamvr/runtime/bin/androidarm64/vrclient.so` + `vulkan.freedreno.so`):**
   Containerized Android OpenXR builds submitting stereo eye buffers directly to
   host `vrcompositor`.

**Measured during live 120 Hz VR gameplay** (*Synth Riders*, AppID `885000`,
`XRService` + `eyetracking -b CDSP` active, passthrough camera off):
- **Passive CDSP gate occupancy:** `FeatureNN` loaded its VTCM blob (`blob_flag = 1`)
  during passthrough setup, then dropped to **`0.0%` CDSP gate busy** across
  both `10 s` (`17,687` samples) and `5 s` (`178,749` samples @ `35.8 kHz`) in
  immersive VR (`nsp1 + nsp2 = 0.256 W` idle vs `gfx = 4.78–5.42 W`, `vph =
  19.5–20.1 W`).
- **Live coexistence & sustained `s2d4` execution:** `72 Hz` non-blocking HMX
  interleave completed **`360 / 360`** jobs (`0` `DeviceBusy` yields). Running
  `22` consecutive `864×864 → 1728×1728` VR-eye frames (`4.76 ms` DSP body,
  `+0.05 ms` vs idle) and `22` Full HD frames (`3.28 ms` DSP body) produced
  bit-identical SHA-256 outputs with **`0` VTCM blob evictions**, **`+0.05–0.08 W`**
  incremental NPU power (`0.305 W` median / `0.339 W` peak), and zero
  `vrcompositor` errors or service restarts. (Passthrough / mixed-reality mode,
  where `[CTrackedCamera]` depth-mesh queues run `FeatureNN`, remains a separate
  coexistence case.)

### End-to-end Immersive VR OpenXR prototype (`VRS2` ITO-Residual + GLES/Vulkan)

`vr/`, `scripts/sf_vr_cdspd.py`, and `scripts/vr_s2d_train.py` implement the
complete zero-copy stereo VR pipeline and QAT weight trainer on stock SteamOS
`0.5.11`:

1. **Cached Hexagon v75 `VRS2` 64-ch 2-block ITO-Residual kernel (`vr/kernels/vr_s2d_u8.c`, `scripts/vr_cdsp_kernel.py`):**
   `2,916`-byte freestanding HMX + HVX image linked at `0x88ff0000` (`48 → 64`
   `1×1` HMX stem + two `3×3` HVX `qf16` depthwise / `64 → 64` signed `1×1` HMX
   residual blocks + `64 → 192` `1×1` HMX head, `25,216` weights = `155,648 B`,
   `15,184 / 15,296` borrowed VTCM vectors; never touches `FeatureNN`'s
   `0x311e0000` blob span). Predicts `128`-centered signed `uint8` edge residuals
   (`0` LSB flat-color error; **`2.58 ms`/eye** at `ROI=384`, **`4.61 ms`/eye**
   at `ROI=512` on physical Hexagon v75).
2. **Privileged CDSP `udmabuf` daemon (`scripts/sf_vr_cdspd.py`, `vr/include/sf_vr_proto.h`):**
   Multiplexes client sockets, passes `dup(fds[1])` (`32 MiB` `udmabuf`) via
   `SCM_RIGHTS`, enforces a non-blocking `1.2 ms` `claim_timeout`, releases HMX
   clocks on idle, and returns `SF_VR_STATUS_BUSY` immediately if passthrough /
   tracking holds the gate.
3. **OpenXR API layer + zero-stall `GL_EXT_semaphore_fd` / Vulkan bridge (`vr/openxr_layer/sf_vr_openxr_layer.cpp`, `vr/shaders/*.comp`):**
   Supports both `XR_KHR_vulkan_enable(2)` and `XR_KHR_opengl_es_enable` (Zink
   `OPAQUE_FD` textures + `GL_EXT_semaphore_fd` ↔ `VK_KHR_external_semaphore_fd`
   GPU-to-GPU sync: `3.31 ms` / `234 FPS` in GPU mode at `3120×3120×2`), 3D
   cyclopean cant/roll stereo projection (`R_eye_to_head`), and Input-To-Output
   residual fusion (`clamp(catmullRom5 + (npu_u8 - 128)/255, 0, 1)`).
4. **Progressive FP16/uint8 QAT + QuickSRNet distillation trainer (`scripts/vr_s2d_train.py`):**
   Trains DC-invariant `VRS2` residual weights across 16-phase `SpaceToDepth(4)`
   shifts + `8×8` seam continuity + AIMET `QuickSRNet-Small` teacher distillation:

```sh
python -m scripts.vr_s2d_train train \
  --steps 4000 --batch-size 16 --lr 0.003 \
  --teacher-ckpt "$HOME/quicksrnet/checkpoint_float32.pth.tar" \
  --output-weights /tmp/sf-vr-build/vr_s2d_u8.weights \
  --report /tmp/sf-vr-build/eval_report.json
```

**Measured visual quality across held-out `512×512` VR / multi-frequency scenes (`0` LSB flat-gray error):**

| Upscaler | NPU Time / Eye (`ROI=384`) | Box/Mipmap PSNR (`Edge PSNR` / `SSIM`) | VR `2×`-MSAA Raster PSNR (`Edge PSNR` / `SSIM`) |
| --- | ---: | ---: | ---: |
| `Nearest 2×` (`0.5×` baseline) | — | `25.76 dB` (`18.25 dB` / `0.9446`) | `25.08 dB` (`18.10 dB` / `0.9272`) |
| `Bilinear 2×` | — | `26.28 dB` (`19.09 dB` / `0.9435`) | `26.64 dB` (`19.90 dB` / `0.9404`) |
| `5-tap GPU Catmull-Rom` (`mode gpu`) | — | `27.11 dB` (`19.83 dB` / `0.9551`) | `26.94 dB` (`20.07 dB` / `0.9468`) |
| **`Trained VRS2 NPU` (`64ch 2-blk ITO`)** | **`2.58 ms`** | **`27.82 dB` (`20.60 dB` / `0.9614`)** | **`27.11 dB` (`20.23 dB` / `0.9495`)** |
| `QuickSRNet-Small 2× FP32` (teacher) | `~25–50 ms` | `29.50 dB` (`22.69 dB` / `0.9766`) | `26.14 dB` (`19.33 dB` / `0.9437`, MSAA haloing) |

Build and run the stereo OpenXR + Turnip + CDSP benchmark on an authorized
Steam Frame (keeping build products in `/tmp` outside the checkout):

```sh
./vr/build_vr.sh /tmp/sf-vr-build
sudo FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8 \
  python3 -m scripts.sf_vr_cdspd --run-on-device \
  --socket /tmp/sf-vr-cdsp.sock \
  --kernel /tmp/sf-vr-build/vr_s2d_u8.bin \
  --weights /tmp/sf-vr-build/vr_s2d_u8.weights &
SF_VR_DAEMON_SOCK=/tmp/sf-vr-cdsp.sock SF_VR_MODE=foveated SF_VR_ROI_SIZE=512 \
  /tmp/sf-vr-build/vr_end_to_end_bench \
  --layer /tmp/sf-vr-build/libXrApiLayer_SF_vr_upscale.so --eye-size 1728
```

**Measured end-to-end stereo (`Left + Right` eyes combined, `864×864 → 1728×1728` per eye) `xrEndFrame` latency on Steam Frame:**

| Stereo VR Profile | NPU Coverage / Eye | GPU Pack (2 eyes) | CDSP + IPC (2 eyes) | GPU Unpack + Periphery (2 eyes) | Total Stereo `xrEndFrame` Median (`p95`) | Target Rate Fit |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| **Foveated `120 Hz`** (`SF_VR_ROI_SIZE=384`) | `768×768` gaze ROI + `1728²` GPU periphery | `0.62 ms` | `4.12 ms` (`2.06 ms`/eye) | `2.66 ms` | **`7.51 ms`** (`8.95 ms`) | **`120 Hz` (`8.33 ms`)** |
| **Foveated `90 Hz`** (`SF_VR_ROI_SIZE=512`) | `1024×1024` gaze ROI + `1728²` GPU periphery | `0.62 ms` | `6.45 ms` (`3.23 ms`/eye) | `2.49 ms` | **`9.59 ms`** (`10.42 ms`) | **`90 Hz` (`11.11 ms`)** |
| **Full-Eye NPU** (`SF_VR_MODE=fulleye`) | `100%` `1728×1728` (2 strips/eye, `0` seam err) | `1.79 ms` | `16.85 ms` | `4.17 ms` | **`22.68 ms`** (`24.05 ms`) | Offline / `45→90` reproj |
| **Passthrough `BUSY` Fallback** | `0%` NPU (`100%` GPU Catmull-Rom) | — | — | `2.52 ms` | **`3.38 ms`** (`4.43 ms`) | **`120–144 Hz` (`0` drops)** |

#### Live Lepton Android VR upscaling & verified `90 Hz` / `120 Hz` profiles (`scripts/sf_vr_lepton.py`)

`vr/build_vr.sh` builds an Android Bionic (`aarch64-linux-android29`) OpenXR API
layer (`android/libXrApiLayer_SF_vr_upscale.so`) with both a **Direct GLES 3.2
Zero-Copy FBO fast-path** (`sgsr1` default: 1-pass circular foveated Qualcomm
SGSR v1 12-tap anisotropic edge-directed Lanczos + `edgeVote` flat-pixel early
exit + wave-coherent 1-tap hardware bilinear periphery, `0` staging copies,
`2 µs` CPU draw overhead; plus `fgpu` 5-tap Catmull-Rom + RCAS) and the
**Vulkan ↔ Hexagon v75 CDSP `VRS2` NPU path**:

```sh
./vr/build_vr.sh /tmp/sf-vr-build
python3 -m scripts.sf_vr_lepton install --build-dir /tmp/sf-vr-build --appid 885000

# Default verified 120 Hz Optical-1:1 profile (sgsr1, 1920² -> 3024² @ 120 Hz, 120.1 FPS, 0 drops):
python3 -m scripts.sf_vr_lepton mode sgsr1 --roi 684 --sharpness 0.45 --hud 0 \
  --render-px 1920 --target-px 3024 --hz 120 --appid 885000

# Verified 90 Hz profiles (battery headroom 3024², max-clarity 3408², or 100% factory-input 2160² -> 3024²):
python3 -m scripts.sf_vr_lepton mode sgsr1 --roi 684 --sharpness 0.45 --hud 0 \
  --render-px 1920 --target-px 3024 --hz 90 --appid 885000
python3 -m scripts.sf_vr_lepton mode sgsr1 --roi 684 --sharpness 0.45 --hud 0 \
  --render-px 1920 --target-px 3408 --hz 90 --appid 885000
python3 -m scripts.sf_vr_lepton mode sgsr1 --roi 768 --sharpness 0.45 --hud 0 \
  --render-px 2160 --target-px 3024 --hz 90 --appid 885000

# Live side-by-side stereo split comparison (e.g. Left = fgpu Catmull+RCAS vs Right = sgsr1 Edge-Directed):
python3 -m scripts.sf_vr_lepton mode sgsr1_split --compare fgpu --roi 684 --sharpness 0.45 --hud 1
python3 -m scripts.sf_vr_lepton status --watch
# Clean up and restore previous Launch Options when finished:
python3 -m scripts.sf_vr_lepton uninstall --appid 885000
```

**Measured live in *Synth Riders* (`885000`, onboard `MAX34417` power rails + `IVRCompositor` counters):**

| Profile | Game Render $\to$ Compositor | Target Hz | **Real App FPS** (Drops) | Adreno `gfx` | **Total Headset `VPH`** | $\Delta$ Power vs Factory |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| **Factory Default (Stock + Valve FDM)** | `2160²` $\to$ `2160²` (`4.67 MP`) | `120 Hz` | `119.9 FPS` (`0`) | `5.20 W` | **`18.73 W`** | *baseline* |
| **Stock Optical-1:1 (Stock + Valve FDM)** | `3024²` $\to$ `3024²` (`9.14 MP`) | `90 Hz` | `48.2 FPS` (`47%` reproj) | `5.05 W` | `17.28 W` | `-1.45 W` *(fails 90 Hz)* |
| **Direct GLES `sgsr1` *(Default, `120 Hz`)*** | **`1920²` $\to$ `3024²` (`9.14 MP`)** | **`120 Hz`** | **`120.1 FPS` (`0`)** | **`5.17 W`** | **`18.57 W`** | **`-0.16 W` (`+7 mW` `gfx` vs `fgpu`, best edges)** |
| **Direct GLES `fgpu` (`120 Hz` Catmull+RCAS)** | **`1920²` $\to$ `3024²` (`9.14 MP`)** | **`120 Hz`** | **`119.9 FPS` (`0 / 14,963`)** | **`4.97–5.16 W`** | **`17.59–18.33 W`** | **`-0.40 to -1.14 W` (`100%` song 120 Hz)** |
| **`fgpu` / `sgsr1` (`90 Hz` Battery / Headroom)** | **`1920²` $\to$ `3024²` (`9.14 MP`)** | **`90 Hz`** | **`90.1 FPS` (`0`)** | **`4.45 W`** | **`16.19 W`** | **`-2.54 W` (`-14%`)** |
| **`fgpu` / `sgsr1` (`90 Hz` Max Clarity `3408²`)** | **`1920²` $\to$ `3408²` (`11.61 MP`)** | **`90 Hz`** | **`89.7 FPS` (`0`)** | **`4.92 W`** | **`17.07 W`** | **`-1.66 W` (`-9%`)** |
| **`fgpu` / `sgsr1` (`90 Hz` Zero-Input-Loss)** | **`2160²` $\to$ `3024²` (`9.14 MP`)** | **`90 Hz`** | **`88.8 FPS` (`0`)** | `5.05 W` | **`17.28 W`** | **`-1.45 W` (`-8%`)** |

#### Architectural observations, native Vulkan game matrix, and roadmap

1. **Why `1920² → 3024²` (`sgsr1`) outperforms Factory `2160² → 2160²` visually and electrically:**
   - **VR lens distortion resampling:** Steam Frame pancake optics magnify the lens center by `~1.45×`. Submitting a `2160²` eye buffer causes `vrcompositor` to stretch the central `~1500²` texels across `2160²` physical panel pixels with a 1-pass bilinear warp + scalar `hwSharpening: 0.4`, softening high-frequency diagonals. Pre-upscaling `1920² → 3024²` (`1:1` optical center density) with 12-tap anisotropic edge-directed `SGSR v1` inside the central `~35°` foveal cone aligns edges *before* barrel distortion while cutting game + MSAA + bloom shading by `-21%`.
   - **Why stock `VK_LAYER_VALVE_fdm_injection` misses GLES/Zink & offscreen-HDR titles:** On containerized Unity OpenGL ES 3.2 games running over Mesa Zink (such as *Synth Riders*, `Foveated Rendering API: Legacy`), 3D rendering, MSAA, and bloom execute in internal offscreen GL FBOs before resolving to the OpenXR swapchain—causing stock `3024²` with `fdm_injection` to fall to `48.2 FPS` (`47%` reprojection). Scaling `xrEnumerateViewConfigurationViews` shrinks *every* internal engine FBO automatically.

2. **Spatial GPU (`SGSR v1`) vs Temporal GPU (`SGSR v2`) vs Hexagon v75 NPU (`VRS2`):**
   - **Single-pass Spatial + Anti-Shimmer Stack (`sgsr1` + `alphass=1` + `fxaa=1`):** Ideal universal OpenXR & OpenVR default (`0` engine/asset modifications, `0` temporal history/depth barriers, locked `~90–120 Hz`):
     - **Shared Freestanding Core (`vr/core/`) & Decoupled Activation:** [`vr/core/`](./vr/core) provides freestanding C++17 headers (`config_schema.h`, `compositor_lease.h`, `upscale_params.h`, `eye_geometry.h`, `gaze_filter.h`) shared across Host `glibc`, Lepton Android `Bionic` (`-nostdinc`), OpenVR, and `sf_vr_hud`, with strictly decoupled activation environment variables (`SF_VR_ENABLE_OPENXR=1`, `SF_VR_ENABLE_OPENVR=1`, `SF_VR_ENABLE_VK_OPT=1` + `SF_VR_ENGINE_PROFILE=source_dxvk9|unity|unreal|generic`) and isolated per-app `live_<appid>.ini` configs so optimizing one game never leaks state or layers into another.
     - **SPIR-V `$alphatest` 8-Rook Supersampling (`VK_LAYER_SF_vr_msrtss`):** [`vr/vulkan_layer/sf_vr_msrtss_layer.cpp`](./vr/vulkan_layer/sf_vr_msrtss_layer.cpp) (`libVkLayer_SF_vr_msrtss.so`, freestanding implicit Vulkan layer gated on `SF_VR_ENABLE_VK_OPT=1`, with Source `$alphatest` SPIR-V patching gated on `SF_VR_ENGINE_PROFILE=source_dxvk9` and hardware UBWC preserved when `msrtss=0`) intercepts DXVK `vkCreateShaderModule` and inline `VK_KHR_maintenance5` fragment pipelines, patching `$alphatest` (`OpDemoteToHelperInvocation`) shaders with a 1-tap opaque fast-path, 8-Rook UV-footprint sub-pixel supersampling (`Grad 2^-1.75`, `max(meanA, 0.88 * maxA)`) that prevents distant sub-pixel railings and towers from blinking out, and deterministic UV-Jacobian footprint suppression (`OpImageQuerySizeLod` `trace`) that eliminates high-frequency `$alphatest` chain-link Moiré buzzing beyond resolve distance.
     - **Calm Silhouette-Aware `SGSR v1` + Texel-Snapped Ridge `FXAA` (`mode=sgsr1`):** [`vr/shaders/upscale_foveated.frag`](./vr/shaders/upscale_foveated.frag) combines single-frame 12-tap edge-directed `SGSR v1` (`1.05×` / `±7/255` gain damping on high-contrast silhouettes vs `2.0×` on surface detail) with a texel-center-snapped Ridge `FXAA` pass (`fxaa=1`) inside the eye-tracked fovea (`1-tap` bilinear periphery) and renders **directly into `IVRCompositor_029::GetSubmitTexture`** (`zerocopy=1`, `0` intermediate `outImgs`, `0` `vkCmdCopyImage`, `0` camera jitter).
     - **Crisp Vector Edge Reconstruction (`mode=crisp`, Vulkan + GLES 3.2 + `fsharp_vr_crisp`):** [`vr/shaders/upscale_foveated.frag`](./vr/shaders/upscale_foveated.frag), [`vr/shaders/sgsr1_calm_gles.h`](./vr/shaders/sgsr1_calm_gles.h), and [`vr/shaders/fsharp_vr_crisp.frag`](./vr/shaders/fsharp_vr_crisp.frag) (`SF_DISP_CRISP = 13` / `SF_DISP_CRISP_SPLIT = 14`, `"Crisp"` in `sf_vr_hud`) target geometric / flat-shaded / high-contrast font VR titles (*Pistol Whip*, *SUPERHOT VR*, *Beat Saber*) using a 3-channel RGB structure tensor (handling isoluminant neon boundaries and 1-px font stems), bilinearly blended per-vertex 5-tap FP16 envelopes + $C^0$-continuous windowed anisotropic Lanczos2 (`0.0003/255` max cell-boundary jump), a rotation-invariant 2nd-difference Laplacian ramp gate (`0.0000/255` smooth-gradient error), pre-`sqrt` variance early-exit, and collinear $L_\infty$ box steepening (`FXAA` bypassed). Paired in OpenXR Vulkan with a **zero-overdraw 5-scissor specialized GMEM split** (`kSpecMode=0` 4-GPR peripheral strips + `kSpecMode=2` `32×32`-aligned `scFovea`) and single-submit stereo batching—cutting `1728² → 3024²` stereo Adreno 750 (`903 MHz`) hardware GPU time by **`4.4×`** (`5.81 ms → 1.32 ms` at `ROI=616`, **`1.10 ms`** at `ROI=448`, faster than `SGSR 1`'s `1.41 ms`, with `0/255` seam error).
     - **Zero-Copy Eye-Tracked Foveal Temporal `SGSR v2` (`mode=sgsr2`, OpenVR):** [`vr/shaders/sgsr2_convert.frag`](./vr/shaders/sgsr2_convert.frag), [`vr/shaders/sgsr2_upscale.frag`](./vr/shaders/sgsr2_upscale.frag), and [`vr/shaders/sgsr2_composite.frag`](./vr/shaders/sgsr2_composite.frag) pair `32×32`-tile-aligned ROI-scissored half-res `RGBA16F` depth motion (`innerNearZ` `2×2` footprint when unjittered + `0.12 px` `4×4` parallax `depthclip` so foreground motion never drags adjacent horizon rocks, `Pass 1`) with owned `10-bit` perceptual (`A2B10G10R10_UNORM`) foveal ping-pong history rendered **only** over `scFovea` (`-89%` heavy shader invocations, `0` 8-bit quantization deadband, exact linear-in-perceptual Catmull-Rom filtering, `Pass 2A`), and a single-pass GMEM composite (`Pass 2B`, 4-GPR fullscreen 1-tap periphery + scissored foveal history blit + non-polluting HUD) directly into `IVRCompositor_029::GetSubmitTexture` (`zerocopy=1`, `~5.9 ms` App GPU @ `2496²`). Camera projection jitter defaults **OFF** in VR (`SF_VR_SGSR2_JITTER=1` opt-in 4-phase antithetic `RGSS4` with always-on `projFifo`), with `qPrev` core-history gating on eye saccades, VOR-safe continuous binocular gaze filtering + post-blink freeze, matched `±0.5`-px `antiSmudge` reactivity, lock-free Vulkan submission outside `SpinGuard`, and a `0.45` pre-TAA sharpness cap paired with Phase 4 `Comp Fuse`.
     - **Archived Design Note — 1-Pass Foveated Thin-Feature Persistence (`sgsr1_hold`, commit `0b19224`, removed):** Before universal SPIR-V `AlphaSS` + texel-snapped Ridge `FXAA` + Zero-Copy `3024²–3408²` spatial `SGSR v1` eliminated sub-pixel shimmering natively, commit `0b19224` prototyped a zero-jitter 1-pass temporal thin-feature persistence shader (`vr/shaders/sgsr1_hold.frag`) inside the foveal cone: (1) **7-tap foreground depth dilation** (`±1` cross + `±2` horizontal, linearizing `invZ = invZ0 + invZ1 * rawDepth` from `VRTextureDepthInfo_t::mProjection`) so 1-px wires/poles in front of sky reprojected with foreground depth instead of sky depth; (2) **`SE(3)` pose rigidity validation (`isRigidPose34`)** against corrupt Proton `vrclient` struct-return thunks (`|R^T R - I|_max < 0.05`, `|det(R) - 1| < 0.05`), falling back cleanly to `WaitGetPoses`; (3) **`blob2D` 4-corner (`±3` render-texel) neighborhood discriminator** so 2D moving objects (barrels, NPCs) released history immediately (`0%` wake) while 1D sub-pixel wires persisted across standing micro-sway (`< 3.4 px/frame`); and (4) **`IVRInput_004..011` locomotion cut** (`GetActionHandle` / `GetDigitalActionData` / `GetAnalogActionData` at `linuxarm64` vtable slots `2/5/6`, `24 B` digital & `48 B` analog structs) dropping persistence to `0%` on thumbstick strafing/turning. Removed once Zero-Copy spatial `SGSR v1` + `AlphaSS` achieved clean sub-pixel stability without temporal history buffers (`~293 MB` saved) or copy overhead.
   - **Hexagon v75 CDSP NPU (`VRS2`):** Verified rock-solid on stock firmware (`+150–250 mW` NPU rail draw, `0` tracking drops), but synchronous single-frame spatial SR adds serial `xrEndFrame` latency (`~6.8 ms`) for `< 0.8 dB` over `SGSR v1`. High-ROI future NPU targets are **asynchronous NPU Optical Flow / SpaceWarp** (overlapping GPU rendering with `0 ms` serial stall) and **temporal NPU SR** when motion vectors are available.

3. **Installed Steam Frame titles — OpenXR (Lepton + Proton) & OpenVR (`VRClientCoreFactory` shim):**
   - **OpenXR titles:** `libXrApiLayer_SF_vr_upscale.so` (host `glibc` `aarch64`, via `~/.local/share/openxr/1/api_layers/implicit.d/`) and `android/libXrApiLayer_SF_vr_upscale.so` (Lepton `Bionic` `aarch64`) intercept `XR_KHR_opengl_es_enable`, `XR_KHR_vulkan_enable`, and `XR_KHR_vulkan_enable2` with **Dual-Real-Swapchain virtualization** (returning a genuine runtime `XrSwapchain` to the game so `XrCompositionLayerQuad` UI menus and `mode=passthru` work natively), lazy CDSP staging allocation (`~70–89 MiB` VRAM saved on `vk_direct`/`gl_direct`), `subImage.imageRect` + packed `dstOff` subrect support, zero-overdraw 5-scissor specialized `Crisp` / `SGSR v1` / `Catmull` pipelines + single-submit stereo batching + hardware `VkQueryPool` GPU timestamps (`last_gpu_upscale_ms`), and **live stereo eye tracking (`eyetrack=1`) via `XR_META_foveation_eye_tracked` (`xrGetFoveationEyeTrackedStateMETA`, `-Y` corrected)** + 100 Hz hidden-HUD `gaze_broker.bin` fallback.
   - **OpenVR titles (*Half-Life 2: VR Mod*, etc.):** [`vr/openvr_shim/sf_vr_openvr_upscale.cpp`](./vr/openvr_shim/sf_vr_openvr_upscale.cpp) builds `libsf_vr_openvr_upscale.so`, a freestanding `aarch64` C++17 interceptor (`NEEDED`: `libc.so.6` / `libm.so.6` only — zero `libstdc++` or link-time `libvulkan`, so `SteamLinuxRuntime_4-arm64` / `pressure-vessel` preloads it cleanly without container ABI clashes). Because Proton 11 ARM64's `aarch64-unix/vrclient.so` already translates 32-bit/64-bit Windows D3D9/D3D11 eye textures (DXVK) into native `aarch64` Turnip `VRVulkanTextureData_t` (`VK_FORMAT_B8G8R8A8_SRGB`) before `dlopen`ing `/opt/steamvr/bin/linuxarm64/vrclient.so`, intercepting `dlopen` on SteamVR's `vrclient.so` (leaving `dlsym` untouched so `gameoverlayrenderer.so`'s `RTLD_NEXT` hooks never collide) scales `IVRSystem::GetRecommendedRenderTargetSize` (`VRApplication_Scene` only) and runs the exact same zero-copy `VkRenderPass` `SGSR v1` shader inside `IVRCompositor::Submit` (`IVRCompositor_029` slot `6` / `015..028` slot `5`, preserving `Submit_TextureWithPose`, D3D9 Y-flipped `VRTextureBounds_t`, side-by-side `2W × H` stereo-atlas cropping with seam-clamped `SGSR v1` taps, MSAA resolve, and non-mutable UBWC `SRGB` image views).
     - **Zero-Copy `GetSubmitTexture`, Live Eye-Tracked Foveation, & Source Engine FEX optimizations:**
       - **Phase 1 (`mode=passthru` & `72/80/90/120 Hz`):** `mode=passthru` (`Pass` in `sf_vr_hud` Advanced) scales `GetRecommendedRenderTargetSize` (`e.g. 1536²`) and submits the raw render target directly to SteamVR's native `DrawSceneFoveated` (`fsharp_vr_ps.spv`) with zero intermediate upscale (`4.58 ms` App GPU, `11.68 W` `VPH` on *Half-Life 2: VR Mod* `d1_canals_13`), while `sf_vr_hud` exposes Steam Frame's native `72 / 80 / 90 / 120 Hz` modes (`80 Hz` raises the `0.90×` VSync cliff ceiling from `10.00 ms` to `11.25 ms`). Also dispatches `IVRSystem_026::GetEyeToHeadTransform` at slot `5` (vs `<026` slot `4`).
       - **Phase 2 (`eyetrack=0|1|2` & `alphagaze=0|1`):** Queries live per-eye hardware gaze via `IVRSystem_026` slot `35` (`GetEyeTrackedFoveationCenter`, with 18-frame blink hold and off-head optical-center fallback) to steer `upscale_foveated.frag` and `sgsr2_upscale.frag` dynamically (`ROI=384–448`), while `libVkLayer_SF_vr_msrtss.so` gates 8-Rook `$alphatest` supersampling to the live gaze cone (`1-tap` explicit `Grad` outside, full UV-Jacobian mesh suppression everywhere).
       - **Phase 3 (`zerocopy=0|1` via `IVRCompositor_029::GetSubmitTexture`):** Acquires `vrclient.so`'s 3-ring `CVRSharedVulkanTexture` (`slot 5`) and renders `SGSR v1 + Ridge FXAA` directly into the shared `VkImage` (`finalLayout = VK_IMAGE_LAYOUT_GENERAL`, skipping `8 × W²` internal `outImgs` allocation and eliminating `vrclient.so`'s `vkCmdCopyImage`), while keeping `OPAQUE_FD` external images free of `MSRTSS` flags so Turnip preserves UBWC compression—dropping *Half-Life 2: VR Mod* (`d1_canals_13`) App GPU time to **`5.94 ms` (`13.26 W` `VPH`, `90.0 FPS`, `0.0%` reproj) at `3024²`** and **`6.80 ms` (`13.74 W` `VPH`, `90.0 FPS`, `0.0%` reproj, vs `45.0 FPS` / `12.81 ms` with `zerocopy=0`) at maximum `3408²`**.
       - **Phase 4 (`compfuse=0|1` via `VK_LAYER_SF_vr_compositor` — Fail-Closed Lease + `Calm` & `Crisp` Variants):** [`vr/vulkan_layer/sf_vr_compositor_layer.cpp`](./vr/vulkan_layer/sf_vr_compositor_layer.cpp) + [`vr/shaders/fsharp_vr_calm.frag`](./vr/shaders/fsharp_vr_calm.frag) + [`vr/shaders/fsharp_vr_crisp.frag`](./vr/shaders/fsharp_vr_crisp.frag) (`libVkLayer_SF_vr_compositor.so`, freestanding implicit Vulkan layer active *only* in `vrcompositor`) matches Valve's `shaders/vulkan/fsharp_vr_ps.spv` (`DrawSceneFoveated`) by exact 64-bit FNV-1a allowlist (`SF_VR_COMP_ALLOW_HEURISTIC=1` opt-in), asynchronously compiles 12 pre-specialized `Calm SGSR v1 + Texel-Snapped Ridge FXAA` variants (`compAlgo=0`, default for *HL2VR*) and 6 `inAlpha`-gated `Crisp Vector` variants (`compAlgo=1`, for `mode=passthru` + `compfuse=1` on geometric titles) on an explicit `SCHED_OTHER` background thread (avoiding `vrcompositor`'s `SCHED_FIFO` `RLIMIT_RTTIME` `SIGXCPU` watchdog), and polls a fail-closed, active-scene-scoped `SfCompositorLeasePacket` (`compositor_lease.bin`, `2.5 s` TTL + live `scenePid` liveness check) off-lock on `SCHED_OTHER` so `vkCmdBindPipeline` reads a single atomic state word with zero syscalls and reverts immediately to stock Valve `fsharp_vr_ps.spv` whenever an unconfigured game runs or `sf_vr_hud` exits. Automatically restricts compositor `Ridge FXAA` to `Calm` `mode=passthru` so `Crisp`, `SGSR 1`, and `SGSR 2` never suffer double-FXAA softening.
       - **Per-thread Snapdragon 8 Gen 3 affinity & `softapmanager` LP pinning:** Pinning `Main -> CPU 7` (Cortex-X4 Prime), critical render/DXVK threads (`Submit/Render`, `dxvk-cs`, `dxvk-submit`, `dxvk-queue`) `-> CPU 2–6` (`2.96–3.15 GHz` Cortex-A720 pool, avoiding single-core preemption from `XRServiceLoopTh` / `vrserver`), non-render helpers `-> CPU 5–6`, and confining `softapmanager` to LP cores `CPU 0–1` (`vr/hud/pin_softap_lp.sh`) keeps 32-bit `i386` Source Engine frame pacing free of `16 ms` CPU preemption spikes.

   | AppID | Installed Title | Runtime / Engine | Graphics & XR Binding | Status |
   | --- | --- | --- | --- | --- |
   | `885000` | *Synth Riders* | Lepton Android (`arm64`) / Unity | `XR_KHR_opengl_es_enable` (`Zink`, `GL_SRGB8_ALPHA8`, `arraySize=2`) | **Verified (`120.1 FPS` @ `3024²`)** — reference Direct GLES 3.2 FBO title |
   | `1079800` | ***Pistol Whip*** | Lepton Android (`arm64`) / Unity | **`XR_KHR_vulkan_enable2`** (`VK_FORMAT_R8G8B8A8_SRGB`, `arraySize=2`, offscreen Vulkan swapchain) | **Verified @ `120.0 FPS / 0.1% reproj` (`1728²` 1-Pass `Comp Fuse Crisp` + Hardware Adreno Eye-Tracked FDM [`5.80 ms` GPU, `3.27 W` GPU, `0` drops], *Performance*) & `90.0 FPS / 0.0% reproj` (`1728² → 3024²` 5-Scissor FP16 In-Layer `Crisp` [`8.62 ms` GPU, `0` drops], *Balanced*)** |
   | `846470` | ***Moss VR*** | Lepton Android (`arm64`) / **Unreal Engine 4** | **`VulkanRHI` + OpenXR** (`XR_KHR_vulkan_enable`) | **Verified (`vk_direct: true`, `50 µs` draw, `0` drops)** — UE4 per-frame `xrEnumerateViewConfigurationViews` cached (`1920²/2160² → 3024² @ 90 Hz` sweet spot vs `2160²` stock) |
   | `620980` | ***Beat Saber*** | Proton 11.0 (`ARM64` + FEX) / Unity `x86_64` | D3D11 $\to$ DXVK $\to$ `wineopenxr.so` $\to$ **Host Linux `XR_KHR_vulkan_enable(2)`** | **Verified (`vk_direct: true`, `1920² → 3024² @ 120 Hz`, `0.46 ms` `xrEndFrame`, `0` drops)** — Host `glibc` + Proton 11 ARM64 via `~/.local/share/openxr/1/api_layers/implicit.d/` |
   | `658920` | ***Half-Life 2: VR Mod*** | Proton 11.0 (`ARM64` + FEX) / Source `i386` | D3D9 $\to$ `dxvk_d3d9` $\to$ `openvr_api.dll` $\to$ **`IVRCompositor_029` Vulkan (`BGRA8_SRGB` `2W×H` atlas)** | **Verified (`90.0 FPS`, `0%` reproj, `0` drops @ `1536² → 3024²` [`5.94 ms` GPU] & `3408²` [`6.80 ms` GPU] @ `90 Hz`)** — Zero-Copy `GetSubmitTexture` + Eye-Tracked `SGSR v1` via `sf_vr_hud` |

   *(GLES 3.2 OpenXR via Direct FBO, Native/Proton Vulkan OpenXR via `libXrApiLayer_SF_vr_upscale.so`, and Proton/Host OpenVR via `libsf_vr_openvr_upscale.so` all share the zero-copy GMEM/UBWC 1-pass foveated `SGSR v1` shader and `live_<appid>.ini` / `telemetry_<appid>.json` protocol.)*

4. **On-device UI & upstream paths:**
   - **Native SteamVR dashboard flyout:** Per-game tuning, presets and live telemetry are provided by the native [`sf_vr_hud`](#native-steamvr-dashboard-flyout-vrhud) overlay described below. It replaces the earlier Decky/Python web UI, which has been removed.
   - **Upstream proposal to Valve (`vrcompositor`):** While `/opt/steamvr/bin/linuxarm64/vrcompositor` (`deckard-steamvr-rel`) is proprietary, its lens warp + `hwSharpening` executes in `/opt/steamvr/resources/shaders/vulkan/distort_cs.spv` (`distort_cs_mc.spv`). Because Qualcomm `SGSR v1` is `BSD-3-Clause`, Valve could fuse 12-tap `SGSR v1` directly inside `distort_cs.spv`'s eye-tracked foveal gaze cone—eliminating even the intermediate `3024²` swapchain write (`~1 W` additional savings).

#### Native SteamVR dashboard flyout (`vr/hud/`)

`sf_vr_hud` is a native C++17 `aarch64` binary (no Python, Node, browser or
CEF runtime) that puts an **Upscaler** icon in the Steam Frame SteamVR
dashboard bottom bar. Selecting it opens a SteamOS-dark flyout for tuning
every OpenXR super-resolution setting and watching live telemetry with the
laser pointer.

- **Official OpenVR overlay path:** `dlopen("/opt/steamvr/bin/linuxarm64/libopenvr_api.so")`,
  `VR_InitInternal2(VRApplication_Overlay)`, and
  `IVROverlay::CreateDashboardOverlay`. The bottom-bar thumbnail is set with
  `SetOverlayFromFile`, and input uses `VROverlayInputMethod_Mouse`,
  `SetOverlayMouseScale`, smooth scroll, and `PollNextOverlayEvent`. The binary
  registers its `.vrmanifest` with `IVRApplications::AddApplicationManifest` +
  `SetApplicationAutoLaunch`.
- **ABI with no SDK download:** [`vr/include/openvr_min.h`](./vr/include/openvr_min.h)
  declares the C `FnTable:` interfaces pinned to the SteamOS `0.5.11` SDK
  generation (`IVROverlay_027`, `IVRApplications_007`, `IVRSettings_003`,
  `IVRCompositor_027`, `IVRSystem_022`) and Linux `pack(4)` structs.
  `vr/hud/tests/abi_check.cpp` matches it against Valve's `openvr.h` /
  `openvr_capi.h` slot offsets. On the device, run
  `sf_vr_hud --verify-abi` to check the runtime's own `openvr_api.json`.
- **Vulkan renderer:** One instanced draw renders analytic anti-aliased SDF
  shapes and an SDF font atlas into double-buffered `R8G8B8A8` images. Text
  uses Steam's own client UI font (GoNotoKurrent on Steam Frame, or Motiva
  Sans), then Noto/DejaVu, then a built-in face. The layout uses large,
  Steam Deck-style type and touch targets for laser use. The images stay in
  `TRANSFER_SRC_OPTIMAL` and are
  submitted as `VRVulkanTextureData_t` / `TextureType_Vulkan`. Instance and
  device extensions plus the physical device come from
  `IVRCompositor::GetVulkan*ExtensionsRequired` and
  `IVRSystem::GetOutputDevice`. `libvulkan.so.1` is also loaded with `dlopen`.
- **Idle cost:** While `IVROverlay::IsOverlayVisible` is false, the HUD only
  polls visibility every `250 ms`. It does not render, read files or sample
  telemetry, and measured `0` CPU ticks over 3 s. While visible, it redraws
  on input or animation and otherwise at the `2 Hz` telemetry rate.
- **Controls:** The live ini is byte-identical to `scripts/sf_vr_lepton.py`
  (test-enforced):
  - **Live (instant):** foveal ROI and sharpness, each with hoverable `(i)`
    tooltips. An **Advanced settings** toggle reveals only the controls supported
    by the selected game's runtime/engine: **Mode** (`SGSR 1` | `Crisp` | `bRCAS`,
    plus `SGSR 2` on OpenVR titles), **A/B compare** (`Off` | `Split`),
    **Split / Foveal HUD**, **Eye Track**, **Gaze AlphaSS** (Source Engine only),
    **Zero-Copy** (OpenVR only — OpenXR is always direct), and **1-Pass Fuse**
    (fuses `SGSR 1` / `Crisp` directly into SteamVR `vrcompositor`'s final lens
    warp in 1 pass, or applies `Calm` lens reconstruction on `SGSR 2`). Per-app
    changes are written atomically (`tmp` + `rename`, `0644`) to isolated
    `live_<appid>.ini` files without mutating global `live.ini`, and disabling
    a game restores both its original Steam `LaunchOptions` and its original
    SteamVR `resolutionOverride` / `preferredRefreshRate` (`sf_vr_hud --verify-stock <appid>`
    audits 100% stock restoration). Source Engine boost logic is isolated in
    [`vr/engines/source/`](./vr/engines/source).
  - **Next launch & per-runtime optimizations:** `render_px` (`1440`–`2160`) plus
    SteamVR `IVRSettings::SetInt32("steam.app.<appid>", "resolutionOverride" | "preferredRefreshRate")`
    (`2160` / `2496` / `2880` / `3024` / `3408` px, `72` / `80` / `90` / `120` Hz),
    plus **Hardware FDM** on Lepton Android titles (`ENABLE_VULKAN_FDM_INJECTION_LAYER=1`
    + `LEPTON_ENV_FDM_DEBUG=enable` + `LEPTON_ENV_FOVE_LEVEL=med` eye-tracked Adreno
    Fragment Density Map), **CPU Affinity** on Host/Proton Linux titles (pins main
    thread to Cortex-X4 Prime `CPU 7` and balances critical render / DXVK threads
    across Cortex-A720 `CPU 2–6` avoiding `softapmanager`), and a 4-way **Boost**
    preset picker on Source Engine titles (`Off` / `Perf` / `Bal` / `Qual` — writes or cleanly restores
    Source VR `sf_vr_boost.cfg` with Adreno LRZ `r_fastzreject 0`, `45 Hz`
    interpolated server ticks, `9×`-pixel `1.5×` shared 3D skybox, `Bal` VPK-extracted
    `env_cubemap` + `_rt_WaterRefraction` shoreline water overrides, tiered
    HL2 planar-water/grass/aniso/LUT settings (`800u` CPU-safe grass on `Bal`,
    full `1200u` grass on `Qual`), and `<mod>/dxsupport_override.cfg`
    `NoUserClipPlanes 1` / `-nouserclip` so `shaderapivk.dll` uses oblique
    near-plane `FastClipping` across map loads without `sv_cheats`, avoiding
    Right-Eye `IDirect3DDevice9::SetClipPlane` shoreline refraction clipping).
  - **Direct Launch button:** launches the selected VR game directly from the
    flyout (`IVRApplications::LaunchApplication("steam.app.<appid>")` with
    Steam CEF fallback), applying its current Upscaler, CPU Affinity, and Boost
    Config toggles beforehand. (`sudo ./vr/hud/pin_softap_lp.sh` optionally
    confines `softapmanager` to LP efficiency cores `0–1` across reboots.)
  - **Curated per-title presets & user preset roadmap:** Untested global placeholder
    presets have been removed. `sf_vr_hud` now shows **Curated Presets** only for
    real-life hardware-validated titles:
    - ***Half-Life 2: VR Mod* (`658920`):** `90 Hz Performance` (`1536² → 2880²`, `SGSR 1` + Boost `Perf`), `80 Hz Balanced` (`1728² → 2880²`, `SGSR 2` + Boost `Bal` CPU-safe grass & Fresnel shoreline water), and `72 Hz Quality` (`1728² → 2880²`, `SGSR 2` + Boost `Qual` full `1200u` grass & planar reflections).
    - ***Pistol Whip* (`1079800`):** `120 Hz Performance` (`1728²` 1-pass `passthru` + Compositor-Fused `Crisp` + Hardware Adreno Eye-Tracked FDM `FDM_DEBUG=enable / FOVE_LEVEL=med` — `119.99 FPS`, `5.80 ms` GPU, `3.27 W`) and `90 Hz Balanced` (`1728² → 3024²` 5-scissor FP16 In-Layer `Crisp`, `fdm=0` — `89.98 FPS`, `0.0%` reproj).
    - **Roadmap — User-Savable Presets (3 per-game slots):** Add 3 persistent per-AppID user preset slots (`Slot 1`–`Slot 3`) in `toolkit_profiles.json` (`user_presets.<appid>[0..2]`) so users can snapshot, rename, load, or clear any custom combination of `LiveConfig` + `target_px` + `hz` + `fdm` + `boost_preset` on any VR title directly from `sf_vr_hud`.
  - **Per-game layer toggle:** stages the Lepton Bionic layer, host glibc OpenXR
    layer, Proton/host OpenVR `libsf_vr_openvr_upscale.so` shim, and implicit
    Vulkan `libVkLayer_SF_vr_msrtss.so` layer (`VkLayer_SF_vr_msrtss.json`),
    preserving extra per-app live config keys (`alphass`, `fxaa`, `hold`,
    `affinity`) across HUD resolution/preset edits, then sets or restores Steam Launch
    Options through a pure C++ WebSocket client for the local CEF DevTools
    endpoint (`http://127.0.0.1:8080/json` → `SharedJSContext` →
    `SteamClient.Apps.SetAppLaunchOptions`). The original options are kept
    in `toolkit_profiles.json` in the shared layer state directory.
- **Game selection & telemetry:** The library is scanned from
  `appmanifest_*.acf` (plus `libraryfolders.vdf`) and tags each title as
  `Android · Lepton`, `Proton / Host` (OpenXR), or `OpenVR · Proton`. The running title is
  selected automatically through
  `GetCurrentSceneProcessId` → `GetApplicationKeyByProcessId` (`steam.app.<appid>`).
  The header shows:
  - the backend (`Direct GLES 3.2`, `Direct Vulkan`, `Hexagon NPU`, `Layer GPU`, or `Stock`) and `app_eye → compositor_eye` from `telemetry_<appid>.json`;
  - app, reprojected and dropped FPS from `GetCumulativeStats`, plus `m_flTotalRenderGpuMs` from `GetFrameTiming`;
  - `MAX34417` Total `VPH`, GPU, CPU and NSP power, Adreno MHz, GPU temperature and fan RPM.

```sh
# Build (also step 6 of ./vr/build_vr.sh -> $OUT_DIR/hud; SF_VR_BUILD_HUD=0 skips it)
./vr/hud/build_hud.sh /tmp/sf-vr-build/hud
# Install as a systemd user service (~/.config/systemd/user/sf-vr-hud.service) + icon + .vrmanifest
SF_VR_HUD_ARGS="--layer-build-dir /tmp/sf-vr-build" ./vr/hud/install_hud.sh /tmp/sf-vr-build/hud
journalctl --user -u sf-vr-hud -f
./vr/hud/install_hud.sh --uninstall        # stop service, unregister from SteamVR, remove files
```

The service runs `sf_vr_hud --service`. It waits for `vrcompositor` and
copies `VR_OVERRIDE`, `OPENVR_CONFIG_PATH`, `XDG_RUNTIME_DIR`,
`STEAM_RUNTIME`, `LD_LIBRARY_PATH`, `PATH` and `HOME` from
`/proc/<pid>/environ`, the same pattern as `set_steamvr_app_video`. It then
re-execs once so `LD_LIBRARY_PATH` takes effect. A per-user `flock` keeps
SteamVR auto-launch and systemd from running duplicate instances. Other useful
tools are `--status` (JSON games and telemetry), `--set-live APPID k=v,...`,
`--print-launch-options APPID lepton|host|openvr`, `--headless-png OUT.png` and
`--dump-layout`.

**Headset-free verification (aarch64 WSL2 / any Linux):**
`./vr/hud/build_hud.sh /tmp/sf-vr-build/hud --test` builds `sf_vr_hud`, the
unit tests and a mock `libopenvr_api.so`. It then runs:

- C++ unit tests for the live ini, ACF/VDF parsing, layer staging, telemetry,
  profiles DB, CDP over a real loopback WebSocket server, and UI clicks and
  drags through the real layout.
- A headless Vulkan render (lavapipe) of the flyout and icon to PNG.
- A full VR session against the mock runtime. A scripted laser click on a
  preset produces the expected `live_<appid>.ini` and `IVRSettings` writes
  plus `TextureType_Vulkan` submits, with no submits while hidden.
- An idle-CPU measurement, an install/uninstall smoke test in a sandboxed
  `HOME`, and a live ini byte-parity check against `scripts/sf_vr_lepton.py`.

Build products only go to `OUT_DIR`/`/tmp`. Set `OPENVR_SDK_INCLUDE` to an
OpenVR SDK `headers/` directory to add the compile-time ABI cross-check. Use
`VULKAN_INCLUDE` / `GLSLC` when the Vulkan headers or `glslc` are not on the
default paths. When cross-building on a newer distro (e.g. aarch64 Ubuntu WSL)
for the headset, add `LDFLAGS="-static-libstdc++ -static-libgcc"`; the result
needs only glibc ≤ 2.43, which matches SteamOS `0.5.11`. The generated
`.vrmanifest` sets `binary_path_linux_arm`, which is the key SteamVR's
`linuxarm64` vrserver reads, alongside `binary_path_linux`.

### Host-only checks

```sh
# Lepton installer & live-config Python tests (stdlib only)
python3 -m unittest discover -s tests -v
# Native SteamVR flyout: C++ unit tests + headless Vulkan + mock-OpenVR session (needs g++, glslc, Vulkan headers)
./vr/hud/build_hud.sh /tmp/sf-vr-build/hud --test
# Optional archived Hexagon v75 CDSP / QuickSRNet prototype tests
PYTHONPATH=drafts/prototypes python3 -m unittest discover -s drafts/prototypes/tests -v
```

No build products, firmware, weights, models, or reference captures are tracked
in the repository.

[vela-daemon]: https://github.com/zrprod9-cmyk/vela/blob/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/src/fsr4npud.cpp
[vela-checker]: https://github.com/zrprod9-cmyk/vela/blob/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/src/fsr4npu_check.c
[vela-bundle]: https://github.com/zrprod9-cmyk/vela/blob/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/mk_user_tarball.sh
[vela-service]: https://github.com/zrprod9-cmyk/vela/tree/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/units
[framenpu-contract]: https://github.com/NatTheDyke/framenpu/blob/dbff6abf02f62ce3a95e7710b979f29163ca2cf2/docs/CONTRACTS.md
[cdsp]: https://github.com/NatTheDyke/framenpu-cdsp/tree/252090d87090610d116139bf7064db989c6db892
[qnn-run]: https://docs.qualcomm.com/bundle/publicresource/topics/80-70014-15B/qnn-run-model.html
[qsr-io]: https://github.com/qualcomm/ai-hub-models/blob/64ad02d74b39c62f830cda2c5e07834601b74b91/src/qai_hub_models/models/templates/super_resolution/model.py
[qsr-checkpoint]: https://github.com/quic/aimet-model-zoo/releases/tag/quicksrnet-checkpoint-pytorch
[qsr-source]: https://github.com/quic/aimet-model-zoo/tree/1bd2bf5b17cdda9251437c444009b29e1a25054b/aimet_zoo_torch/quicksrnet
[qsr-aihub]: https://huggingface.co/qualcomm/QuickSRNetSmall/commit/a370ede675621d9c00e538d95ad11bc2c2fc3d9d
