# steamframe-generator

Research port of Vela upscaling and frame generation to Valve Steam Frame. The
first milestone is a read-only SteamOS compatibility probe and an opt-in
standalone QNN HTP graph test. This is **not** a working Vela, Decky, stereo,
compositor, or frame-generation port. No Steam Frame was available for this work.

## What is and isn't shared

| Path | Contract |
| --- | --- |
| [Vela daemon][vela-daemon] | `fsr4npud` loads the QNN HTP and System libraries and `libcdsprpc`; it serves per-graph Unix `SOCK_SEQPACKET` sockets. Clients exchange dma-buf descriptors, which the daemon registers with QNN. The daemon restores serialized contexts and executes the graphs. Its [checker][vela-checker] can also succeed against the non-NPU stub, so `RESULT OK` alone is not hardware evidence. |
| [armadaOS deployment][vela-bundle] | The rootless bundle relies on the OS FastRPC client, CDSP root-PD listener, and unsigned-PD shell/runtime. The [system deployment][vela-service] also expects a user-facing FastRPC device and configures DMA allocation (system heap or Vulkan). These are OS/firmware requirements, not properties of the SoC. |
| [framenpu][framenpu-contract] / [framenpu-cdsp][cdsp] | The tracker session/plugin uses model manifests and a versioned service protocol. The device backend targets Valve's firmware-specific CDSP ABI 9 via `@dsp_service` and shared descriptors on the verified SteamOS 0.5.8 profile. Neither interface is a FastRPC service or a QNN serialized-context loader. This milestone does not connect to or modify Valve's tracker service. |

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

## Host-only checks

```sh
python3 -m unittest discover -s tests -v
```

These tests use fixture files and a mocked runner. They never load QAIRT or
open devices. The three upstream repositories remain pinned git submodules;
their build products, firmware, models, and Qualcomm runtime are not added to
this wrapper.

[vela-daemon]: https://github.com/zrprod9-cmyk/vela/blob/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/src/fsr4npud.cpp
[vela-checker]: https://github.com/zrprod9-cmyk/vela/blob/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/src/fsr4npu_check.c
[vela-bundle]: https://github.com/zrprod9-cmyk/vela/blob/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/mk_user_tarball.sh
[vela-service]: https://github.com/zrprod9-cmyk/vela/tree/e1a70d9a4fce218abeb9988c2907c8424f219576/npu/units
[framenpu-contract]: https://github.com/NatTheDyke/framenpu/blob/dbff6abf02f62ce3a95e7710b979f29163ca2cf2/docs/CONTRACTS.md
[cdsp]: https://github.com/NatTheDyke/framenpu-cdsp/tree/252090d87090610d116139bf7064db989c6db892
[qnn-run]: https://docs.qualcomm.com/bundle/publicresource/topics/80-70014-15B/qnn-run-model.html
