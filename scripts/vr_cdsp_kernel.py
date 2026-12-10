"""Build, pack weights for, and emulate the Hexagon v75 uint8 s2d4 VR upscale kernel."""

import argparse
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from scripts import steamframe_cdsp as cdsp

VR_MAGIC = 0x56525332  # "VRS2"
VR_OPCODE = 110
VR_WGT_BYTES = 1216 * 128  # 155,648 bytes (64-ch, 2-block signed-residual VRS2)
KERNEL_SRC = REPO_ROOT / "vr" / "kernels" / "vr_s2d_u8.c"
KERNEL_LD = REPO_ROOT / "vr" / "kernels" / "vr_s2d_u8.ld"
SDK_INCLUDE = REPO_ROOT / "upstream" / "framenpu-cdsp" / "src" / "framenpu_cdsp" / "sdk" / "include"

HEXAGON_FLAGS = (
    "--target=hexagon",
    "-mcpu=hexagonv75",
    "-mhvx",
    "-mhvx-length=128b",
    "-Os",
    "-ffreestanding",
    "-fno-builtin",
    "-fno-stack-protector",
    "-fno-unwind-tables",
    "-fno-asynchronous-unwind-tables",
    "-ffp-contract=off",
    "-mllvm",
    "-spill-func-threshold=100",
    "-mllvm",
    "-spill-func-threshold-Os=100",
    "-G0",
    "-fno-jump-tables",
    "-fomit-frame-pointer",
)


@dataclass(frozen=True)
class VrS2DWeights:
    w_stem: Any  # [64][48] floats (acts on [0, 1] RGB -> Clip(0, 1))
    b_stem: Any  # [64] floats
    w_dw1: Any   # [64][9] floats (-> Clip(0, 1))
    b_dw1: Any   # [64] floats
    w_pw1: Any   # [64][64] floats (signed residual + a0 -> Clip(0, 1))
    b_pw1: Any   # [64] floats
    w_dw2: Any   # [64][9] floats (-> Clip(0, 1))
    b_dw2: Any   # [64] floats
    w_pw2: Any   # [64][64] floats (signed residual + a1 -> Clip(0, 1))
    b_pw2: Any   # [64] floats
    w_head: Any  # [192][64] floats (-> [0, 1] RGB CRD 3 x 8 x 8)
    b_head: Any  # [192] floats


def extract_elf32_section(elf_bytes, section_name=".payload", expected_entry=0x88FF0000):
    if len(elf_bytes) < 52 or elf_bytes[:7] != b"\x7fELF\x01\x01\x01":
        raise ValueError("expected a 32-bit little-endian ELF binary")
    e_machine = struct.unpack_from("<H", elf_bytes, 18)[0]
    e_entry, _, e_shoff, _, _, _, _, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
        "<4I6H", elf_bytes, 24
    )
    if e_machine != 164:
        raise ValueError(f"expected EM_HEXAGON (164), got {e_machine}")
    if e_entry != expected_entry:
        raise ValueError(f"expected ELF entry {expected_entry:#x}, got {e_entry:#x}")
    if e_shoff == 0 or e_shnum == 0 or e_shstrndx >= e_shnum:
        raise ValueError("ELF is missing section headers")

    def read_shdr(idx):
        off = e_shoff + idx * e_shentsize
        return struct.unpack_from("<10I", elf_bytes, off)

    str_shdr = read_shdr(e_shstrndx)
    strtab = elf_bytes[str_shdr[4] : str_shdr[4] + str_shdr[5]]

    payload = None
    for idx in range(e_shnum):
        sh_name, sh_type, _, sh_addr, sh_offset, sh_size, *_ = read_shdr(idx)
        end = strtab.find(b"\x00", sh_name)
        name = strtab[sh_name:end].decode("ascii", errors="replace")
        if name in (".data", ".bss", ".sdata", ".sbss") and sh_size != 0:
            raise ValueError(f"forbidden writable section {name!r} ({sh_size} bytes)")
        if name == section_name:
            if sh_type != 1 or sh_addr != expected_entry:
                raise ValueError(f"unexpected {section_name} header (type={sh_type}, addr={sh_addr:#x})")
            payload = bytes(elf_bytes[sh_offset : sh_offset + sh_size])

    if not payload or len(payload) > 0x4F80 or (len(payload) % 4) != 0:
        raise ValueError("invalid or oversized .payload section")
    return payload


def compile_vr_kernel(output_bin=None, *, source=KERNEL_SRC, ldscript=KERNEL_LD):
    clang = shutil.which(os.environ.get("CLANG", "clang"))
    lld = shutil.which(os.environ.get("LD_LLD", "ld.lld"))
    if not clang or not lld:
        raise ValueError("Hexagon build requires clang and ld.lld in PATH")
    targets = subprocess.run([clang, "--print-targets"], check=True, text=True, capture_output=True).stdout
    if "hexagon" not in targets.lower():
        raise ValueError("selected clang does not include the Hexagon target")

    with tempfile.TemporaryDirectory(prefix="sf-vr-hex-") as tmp:
        tmp_dir = Path(tmp)
        obj = tmp_dir / "vr_s2d_u8.o"
        elf = tmp_dir / "vr_s2d_u8.elf"
        subprocess.run(
            [clang, *HEXAGON_FLAGS, "-I", str(SDK_INCLUDE), "-c", str(source), "-o", str(obj)],
            check=True,
        )
        subprocess.run([lld, "-T", str(ldscript), str(obj), "-o", str(elf)], check=True)
        payload = extract_elf32_section(elf.read_bytes())

    if output_bin is not None:
        Path(output_bin).parent.mkdir(parents=True, exist_ok=True)
        Path(output_bin).write_bytes(payload)
    return payload


def _f32(x: float) -> float:
    return struct.unpack("<f", struct.pack("<f", float(x)))[0]


def _pack_tile_32x32(rows_32x32) -> bytes:
    out = bytearray()
    for p in range(16):
        r0 = rows_32x32[2 * p]
        r1 = rows_32x32[2 * p + 1]
        for col in range(32):
            out += struct.pack("<ee", float(r0[col]), float(r1[col]))
    return bytes(out)


def _splat_pairs_f16(vals, pairs: int) -> bytes:
    padded = [0.0] * (2 * pairs)
    for i, v in enumerate(vals[: 2 * pairs]):
        padded[i] = _f32(float(v))
    out = bytearray()
    for p in range(pairs):
        word = struct.pack("<ee", padded[2 * p], padded[2 * p + 1])
        out += word * 32
    return bytes(out)


def _pack_dw64(w_dw_64x9, scale: float = 1.0) -> bytes:
    dw_bytes = bytearray()
    for p in range(32):
        r0 = w_dw_64x9[2 * p]
        r1 = w_dw_64x9[2 * p + 1]
        for tap in range(9):
            word = struct.pack("<ee", float(r0[tap]) * scale, float(r1[tap]) * scale)
            dw_bytes += word * 32
    return bytes(dw_bytes)


def _pack_pw_64x64(w_64x64, cols_in: int = 64, scale: float = 1.0) -> bytes:
    parts = []
    for og in range(2):
        for ig in range(2):
            tile = [
                [
                    (float(w_64x64[32 * og + r][32 * ig + c]) * scale if 32 * ig + c < cols_in else 0.0)
                    for c in range(32)
                ]
                for r in range(32)
            ]
            parts.append(_pack_tile_32x32(tile))
    return b"".join(parts)


def make_default_weights() -> VrS2DWeights:
    """Construct CReLU oriented-gradient VRS2 residual weights centered at u8=128 (zero residual on flat).

    In ITO residual mode, vr_s2d_u8 outputs uint8 residual bytes around 128:
      final_rgb = clamp(catmull_rom5(lr) + (npu_u8 - 128) / 255.0, 0.0, 1.0)
    All 64 channels use zero-bias Split-ReLU (+/- pairs) so flat colors produce exact 0 activation
    and exact u8 = 128 (0.0 residual), while edges activate directional ReLU6 filters.
    """
    w_stem = [[0.0] * 48 for _ in range(64)]
    b_stem = [0.0] * 64
    luma_rgb = (0.299, 0.587, 0.114)

    # 32 Split-ReLU (+/-) intra-block gradient & Laplacian filters across the 4x4 patch (zero on flat!)
    pair_idx = 0
    # 1. 12 horizontal adjacent luma differences (sy=0..3, sx=0..2)
    for sy in range(4):
        for sx in range(3):
            b0 = (sy * 4 + sx) * 3
            b1 = (sy * 4 + sx + 1) * 3
            c_pos, c_neg = 2 * pair_idx, 2 * pair_idx + 1
            for c in range(3):
                v = 1.2 * luma_rgb[c]
                w_stem[c_pos][b1 + c] = _f32(v)
                w_stem[c_pos][b0 + c] = _f32(-v)
                w_stem[c_neg][b1 + c] = _f32(-v)
                w_stem[c_neg][b0 + c] = _f32(v)
            pair_idx += 1

    # 2. 12 vertical adjacent luma differences (sy=0..2, sx=0..3)
    for sy in range(3):
        for sx in range(4):
            b0 = (sy * 4 + sx) * 3
            b1 = ((sy + 1) * 4 + sx) * 3
            c_pos, c_neg = 2 * pair_idx, 2 * pair_idx + 1
            for c in range(3):
                v = 1.2 * luma_rgb[c]
                w_stem[c_pos][b1 + c] = _f32(v)
                w_stem[c_pos][b0 + c] = _f32(-v)
                w_stem[c_neg][b1 + c] = _f32(-v)
                w_stem[c_neg][b0 + c] = _f32(v)
            pair_idx += 1

    # 3. 4 diagonal (45/135 deg) + 4 chroma (R-G, B-G) differences -> total 32 pairs = 64 channels!
    diag_specs = [
        ((0, 0), (1, 1)),
        ((2, 2), (3, 3)),
        ((0, 3), (1, 2)),
        ((2, 1), (3, 0)),
    ]
    for (y0, x0), (y1, x1) in diag_specs:
        b0, b1 = (y0 * 4 + x0) * 3, (y1 * 4 + x1) * 3
        c_pos, c_neg = 2 * pair_idx, 2 * pair_idx + 1
        for c in range(3):
            v = 1.2 * luma_rgb[c]
            w_stem[c_pos][b1 + c] = _f32(v)
            w_stem[c_pos][b0 + c] = _f32(-v)
            w_stem[c_neg][b1 + c] = _f32(-v)
            w_stem[c_neg][b0 + c] = _f32(v)
        pair_idx += 1

    for qy in range(2):
        for qx in range(2):
            c_pos, c_neg = 2 * pair_idx, 2 * pair_idx + 1
            b0 = ((2 * qy) * 4 + (2 * qx)) * 3
            b1 = ((2 * qy + 1) * 4 + (2 * qx + 1)) * 3
            # Chroma edge difference (R - G) and (B - G) — zero on any flat color!
            for c in range(3):
                w_stem[c_pos][b1 + c] = _f32(0.8)
                w_stem[c_pos][b0 + c] = _f32(-0.8)
                w_stem[c_neg][b1 + c] = _f32(-0.8)
                w_stem[c_neg][b0 + c] = _f32(0.8)
            pair_idx += 1

    w_dw1 = [[0.0] * 9 for _ in range(64)]
    b_dw1 = [0.0] * 64
    w_pw1 = [[0.0] * 64 for _ in range(64)]
    b_pw1 = [0.0] * 64

    w_dw2 = [[0.0] * 9 for _ in range(64)]
    b_dw2 = [0.0] * 64
    w_pw2 = [[0.0] * 64 for _ in range(64)]
    b_pw2 = [0.0] * 64
    for ch in range(64):
        w_dw1[ch][4] = _f32(0.5)
        w_dw1[ch][1] = _f32(0.125)
        w_dw1[ch][3] = _f32(0.125)
        w_dw1[ch][5] = _f32(0.125)
        w_dw1[ch][7] = _f32(0.125)
        w_dw2[ch][4] = _f32(0.5)

    # Zero-residual neutral head (b_head = 128 / 255 -> exact u8 = 128 -> +0.0 over Catmull-Rom5)
    w_head = [[0.0] * 64 for _ in range(192)]
    b_head = [_f32(128.0 / 255.0)] * 192

    return VrS2DWeights(
        w_stem=w_stem,
        b_stem=b_stem,
        w_dw1=w_dw1,
        b_dw1=b_dw1,
        w_pw1=w_pw1,
        b_pw1=b_pw1,
        w_dw2=w_dw2,
        b_dw2=b_dw2,
        w_pw2=w_pw2,
        b_pw2=b_pw2,
        w_head=w_head,
        b_head=b_head,
    )


def pack_vr_weights(weights: VrS2DWeights) -> bytes:
    """Pack VrS2DWeights into the exact 1,216-vector (155,648 B) VTCM layout expected by vr_s2d_u8.c."""
    s_in = 255.0 / 128.0
    s_act = 6.0
    s_out = 255.0 / 128.0

    parts = [
        _pack_pw_64x64(weights.w_stem, cols_in=48, scale=s_act / s_in),
        _splat_pairs_f16([float(v) * s_act for v in weights.b_stem], 32),
        _pack_dw64(weights.w_dw1, scale=1.0),
        _splat_pairs_f16([float(v) * s_act for v in weights.b_dw1], 32),
        _pack_pw_64x64(weights.w_pw1, cols_in=64, scale=1.0),
        _splat_pairs_f16([float(v) * s_act for v in weights.b_pw1], 32),
        _pack_dw64(weights.w_dw2, scale=1.0),
        _splat_pairs_f16([float(v) * s_act for v in weights.b_dw2], 32),
        _pack_pw_64x64(weights.w_pw2, cols_in=64, scale=1.0),
        _splat_pairs_f16([float(v) * s_act for v in weights.b_pw2], 32),
    ]
    for o in range(6):
        for ig in range(2):
            tile = [
                [float(weights.w_head[32 * o + r][32 * ig + c]) * (s_out / s_act) for c in range(32)]
                for r in range(32)
            ]
            parts.append(_pack_tile_32x32(tile))
    parts.append(_splat_pairs_f16([float(v) * s_out for v in weights.b_head], 96))

    blob = b"".join(parts)
    if len(blob) != VR_WGT_BYTES:
        raise ValueError(f"packed VR weight blob size {len(blob)} != {VR_WGT_BYTES}")
    return blob


def pack_rgb8_to_s2d4_u8(rgb_hwc) -> tuple[bytes, int, int]:
    """Pack [H, W, 3] uint8 RGB image (H, W % 4 == 0) into vr_s2d_u8 DDR input layout."""
    import numpy as np
    if rgb_hwc.ndim != 3 or rgb_hwc.shape[2] != 3 or rgb_hwc.dtype != np.uint8:
        raise ValueError("expected H x W x 3 uint8 RGB array")
    h, w, _ = rgb_hwc.shape
    if h % 4 or w % 4:
        raise ValueError("H and W must be multiples of 4")
    mh, mw = h // 4, w // 4
    bpr = (mw + 31) // 32
    # DCR macro-channels: [mh, mw, 48] where ch = (sy * 4 + sx) * 3 + c
    macro = rgb_hwc.reshape(mh, 4, mw, 4, 3).transpose(0, 2, 1, 3, 4).reshape(mh, mw, 48)
    padded = np.zeros((mh, bpr * 32, 48), dtype=np.uint8)
    padded[:, :mw, :] = macro
    # Reshape into [mh, bpr, 32_cols, 24_pairs, 2_ch] -> [mh, bpr, 12_vecs, 2_subpairs, 32_cols, 2_ch]
    blocks = (
        padded.reshape(mh, bpr, 32, 12, 2, 2)
        .transpose(0, 1, 3, 4, 2, 5)
        .copy()
    )
    return blocks.tobytes(), mh, mw


def unpack_s2d4_u8_to_rgb8(raw: bytes, mh_out: int, mw: int):
    """Unpack vr_s2d_u8 DDR output bytes into [8 * mh_out, 8 * mw, 3] uint8 RGB image."""
    import numpy as np

    bpr = (mw + 31) // 32
    expected_bytes = mh_out * bpr * 6144
    if len(raw) != expected_bytes:
        raise ValueError(f"expected {expected_bytes} output bytes, got {len(raw)}")
    # [mh_out, bpr, 48_vecs, 2_subpairs, 32_cols, 2_ch] -> [mh_out, bpr * 32, 192]
    arr = (
        np.frombuffer(raw, dtype=np.uint8)
        .reshape(mh_out, bpr, 48, 2, 32, 2)
        .transpose(0, 1, 4, 2, 3, 5)
        .reshape(mh_out, bpr * 32, 192)[:, :mw, :]
    )
    # CRD 192 channels: [mh_out, mw, 3, 8, 8] -> [8 * mh_out, 8 * mw, 3]
    return arr.reshape(mh_out, mw, 3, 8, 8).transpose(0, 3, 1, 4, 2).reshape(mh_out * 8, mw * 8, 3).copy()


def emulate_vr_s2d_u8(
    rgb_hwc, weights: VrS2DWeights, *, y_keep0: int = 0, mh_out: int | None = None
):
    """Reference FP16/uint8 model of vr_s2d_u8.c (VRS2 64-ch 2-block) for conformance verification."""
    import numpy as np

    h, w, _ = rgb_hwc.shape
    mh, mw = h // 4, w // 4
    if mh_out is None:
        mh_out = mh - y_keep0

    s_in = 255.0 / 128.0
    s_act = 6.0
    s_out = 255.0 / 128.0

    macro_u8 = rgb_hwc.reshape(mh, 4, mw, 4, 3).transpose(0, 2, 1, 3, 4).reshape(mh, mw, 48)
    x_fp16 = (macro_u8.astype(np.float32) / 128.0).astype(np.float16)

    w_stem = (np.asarray(weights.w_stem, dtype=np.float64) * (s_act / s_in)).astype(np.float16)
    b_stem = (np.asarray(weights.b_stem, dtype=np.float64) * s_act).astype(np.float16)
    a0 = np.einsum("hwk,ok->hwo", x_fp16.astype(np.float64), w_stem.astype(np.float64)).astype(np.float16)
    a0 = np.clip((a0.astype(np.float64) + b_stem.astype(np.float64)).astype(np.float16), 0.0, 6.0)

    def run_res_block(a_in, w_dw_raw, b_dw_raw, w_pw_raw, b_pw_raw):
        w_dw = np.asarray(w_dw_raw, dtype=np.float64).astype(np.float16)
        b_dw = (np.asarray(b_dw_raw, dtype=np.float64) * s_act).astype(np.float16)
        a_pad = np.pad(a_in, ((1, 1), (1, 1), (0, 0)), mode="constant")
        d = np.zeros_like(a_in, dtype=np.float32)
        ah, aw, _ = a_in.shape
        for dy in range(3):
            for dx in range(3):
                patch = a_pad[dy : dy + ah, dx : dx + aw, :].astype(np.float32)
                d += patch * w_dw[:, 3 * dy + dx].astype(np.float32)
        d16 = np.clip((d.astype(np.float16).astype(np.float64) + b_dw.astype(np.float64)).astype(np.float16), 0.0, 6.0)

        w_pw = np.asarray(w_pw_raw, dtype=np.float64).astype(np.float16)
        b_pw = (np.asarray(b_pw_raw, dtype=np.float64) * s_act).astype(np.float16)
        p = np.einsum("hwk,ok->hwo", d16.astype(np.float64), w_pw.astype(np.float64)).astype(np.float16)
        p = (p.astype(np.float64) + b_pw.astype(np.float64)).astype(np.float16)
        p = (p.astype(np.float64) + a_in.astype(np.float64)).astype(np.float16)
        return np.clip(p, 0.0, 6.0)

    a1 = run_res_block(a0, weights.w_dw1, weights.b_dw1, weights.w_pw1, weights.b_pw1)
    a2 = run_res_block(a1, weights.w_dw2, weights.b_dw2, weights.w_pw2, weights.b_pw2)
    a2_keep = a2[y_keep0 : y_keep0 + mh_out]

    w_h = (np.asarray(weights.w_head, dtype=np.float64) * (s_out / s_act)).astype(np.float16)
    b_h = (np.asarray(weights.b_head, dtype=np.float64) * s_out).astype(np.float16)
    out16 = np.einsum("hwk,ok->hwo", a2_keep.astype(np.float64), w_h.astype(np.float64)).astype(np.float16)
    out16 = np.clip(
        (out16.astype(np.float64) + b_h.astype(np.float64)).astype(np.float16),
        0.0,
        np.float16(255.0 / 128.0),
    )
    plus_two = (out16.astype(np.float64) + 2.0).astype(np.float16).view("<u2").astype(np.int32)
    out_u8 = np.clip((plus_two - 0x3FFE) >> 2, 0, 255).astype(np.uint8)
    return out_u8.reshape(mh_out, mw, 3, 8, 8).transpose(0, 3, 1, 4, 2).reshape(mh_out * 8, mw * 8, 3)


class VrCdspSession:
    """Managed CDSP session for the cached uint8 vr_s2d_u8 image, mirroring MercuryLease cleanup."""

    CODE_BYTES = 0x5000

    def __init__(self, image_bytes: bytes, weight_blob: bytes, *, claim_timeout: float = 0.5):
        cdsp.ensure_upstream_paths()
        from framenpu_cdsp import Job
        from framenpu_cdsp import _mercury_common as C
        from framenpu_cdsp import mercury_device as D
        from framenpu_cdsp.resident import CONTROL, RECORD

        if not 0 < len(image_bytes) <= self.CODE_BYTES - 128 or (len(image_bytes) % 4) != 0:
            raise ValueError("invalid vr_s2d_u8 image size")
        if len(weight_blob) != VR_WGT_BYTES:
            raise ValueError("invalid vr_s2d_u8 weight blob size")
        self._C = C
        self._D = D
        self._CONTROL = CONTROL
        self._RECORD = RECORD
        self.loader = Job.load(D.BUNDLED_JOBS / "teacher_link_loader.fjob")
        self.image = bytes(image_bytes)
        self.weight_blob = bytes(weight_blob)
        self.claim_timeout = claim_timeout
        self.wgt_offset = C.WIN_LO
        self.io_base = C.WIN_LO + 0x30000
        self.win_hi = C.WIN_HI_WIDE
        self.device = None
        self.arena = None
        self.power = None
        self.owned = False
        self.sealed = False
        self.closed = False
        self.saved = []
        self.marker = RECORD + os.urandom(16) + hashlib.sha256(self.image).digest()
        unsealed = bytearray(self.image.ljust(self.CODE_BYTES, b"\0"))
        sealed = bytearray(unsealed)
        struct.pack_into("<I", sealed, self.CODE_BYTES - 128, D.SEAL)
        self._expect_unsealed = bytes(unsealed)
        self._expect_sealed = bytes(sealed)

    def __enter__(self):
        self.open()
        return self

    def __exit__(self, *exc):
        self.close()

    def _gate(self, fn):
        from framenpu_cdsp.errors import RecoveryRequired

        t = self.device._transport
        t.claim(self.device.claim_timeout)
        try:
            fn(t.memory)
        except RecoveryRequired:
            t.poisoned = True
            raise
        finally:
            if not t.poisoned:
                t.release_unsubmitted()

    def _check_reservation(self, sealed: bool):
        from framenpu_cdsp.errors import RecoveryRequired

        D = self._D
        mem = self.device._transport.memory
        expect = self._expect_sealed if sealed else self._expect_unsealed
        if mem[D.CODE : D.CODE + self.CODE_BYTES] != expect:
            raise RecoveryRequired("vr_s2d_u8 image or seal changed")
        if mem[self._CONTROL : self._CONTROL + len(self.marker)] != self.marker:
            raise RecoveryRequired("vr_s2d_u8 arena ownership changed")

    def _admin(self, cmd: int):
        from framenpu_cdsp.errors import RecoveryRequired

        D = self._D
        before = self.sealed
        after = cmd == 7

        def validate(res):
            D._completion(res, 256)
            m = struct.unpack("<64I", res.output)
            if (
                m[0] != D.ADMIN_MAGIC
                or not D.SLOT_UNCACHED <= m[1] < D.SLOT_UNCACHED + len(self.loader.code)
                or m[2] != (D.SEAL if after else 0)
                or any(m[3:])
            ):
                raise RecoveryRequired("vr_s2d_u8 seal/retire completion mismatch")
            self._check_reservation(after)
            self.sealed = after

        self.device._submit(
            self.loader,
            struct.pack("<4I", D.ADMIN_MAGIC, cmd, D.CODE, self.CODE_BYTES).ljust(128, b"\0"),
            opcode=D.ADMIN_OPCODE,
            params=(0,),
            output_size=256,
            use_direct=True,
            _prepare=lambda _t: self._check_reservation(before),
            _completion_validator=D._completion_guard(validate),
            _held_power=self.power,
        )

    def open(self):
        if self.closed:
            raise RuntimeError("session is closed")
        if self.device is not None:
            return
        import importlib.util
        from framenpu_cdsp import Device
        from framenpu_cdsp.errors import RecoveryRequired
        from framenpu_cdsp.power import HmxPower
        from framenpu_cdsp.resident import arena_lease

        C, D = self._C, self._D
        self.arena = arena_lease()
        pf = HmxPower if importlib.util.find_spec("numpy") is not None else (lambda: HmxPower(native=False))
        try:
            self.device = Device(dispatch="direct", claim_timeout=2.0, _power_factory=pf)
            self.device.__enter__()

            def install(mem):
                if bytes(mem[self._CONTROL : self._CONTROL + len(self._RECORD)]) == self._RECORD:
                    raise RecoveryRequired("resident refusal record present")
                self.saved = [
                    (C.WIN_LO, bytes(mem[C.WIN_LO : self.win_hi])),
                    (D.CODE, bytes(mem[D.CODE : D.CODE + self.CODE_BYTES])),
                    (self._CONTROL, bytes(mem[self._CONTROL : self._CONTROL + 128])),
                ]
                self.owned = True
                mem[self._CONTROL : self._CONTROL + len(self.marker)] = self.marker
                mem[D.CODE : D.CODE + self.CODE_BYTES] = self.image.ljust(self.CODE_BYTES, b"\0")
                mem[self.wgt_offset : self.wgt_offset + len(self.weight_blob)] = self.weight_blob
                self._check_reservation(False)

            self._gate(install)
            self._admin(7)
        except BaseException:
            self.close()
            raise

    @property
    def dmabuf_fd(self) -> int:
        return self.device._transport.fds[1]

    @property
    def memory(self):
        return self.device._transport.memory

    def featurenn_active(self) -> bool:
        return bool(self.device._transport.get(self._C.BLOB_FLAG))

    def ensure_power(self):
        if self.power is None:
            prev = self.device.claim_timeout
            self.device.claim_timeout = self.claim_timeout
            try:
                self.power = self.device._hold_power()
            finally:
                self.device.claim_timeout = prev

    def idle(self):
        if self.power is not None:
            power, self.power = self.power, None
            if self.device._transport.poisoned:
                power.abandon()
            else:
                prev = self.device.claim_timeout
                self.device.claim_timeout = 2.0
                try:
                    self.device._release_power(power)
                finally:
                    self.device.claim_timeout = prev

    def run_strip(self, mw: int, mh_in: int, y_keep0: int, mh_out: int, d_in: int, d_out: int) -> float:
        from framenpu_cdsp.errors import RecoveryRequired

        D = self._D
        self.open()
        self.ensure_power()
        ticks_holder = [0]

        def validate(res):
            D._completion(res, 256)
            self._check_reservation(True)
            m = struct.unpack("<8I", res.output[:32])
            if (
                m[0] != VR_MAGIC
                or not D.IMAGE_CACHED <= m[1] < D.IMAGE_CACHED + len(self.image)
                or m[2] != mh_out
                or m[3] == 0
                or m[4] == 0
            ):
                raise RecoveryRequired(f"unexpected vr_s2d_u8 metadata: {m}")
            ticks_holder[0] = m[4]

        desc = struct.pack(
            "<8I", VR_MAGIC, mw, mh_in, y_keep0, mh_out, self.wgt_offset, d_in, d_out
        ).ljust(128, b"\0")
        prev = self.device.claim_timeout
        self.device.claim_timeout = self.claim_timeout
        try:
            self.device._submit(
                self.loader,
                desc,
                opcode=VR_OPCODE,
                params=(1,),
                output_size=256,
                use_direct=True,
                _prepare=lambda _t: self._check_reservation(True),
                _completion_validator=D._completion_guard(validate),
                _held_power=self.power,
            )
        finally:
            self.device.claim_timeout = prev
        return ticks_holder[0] / 19200.0

    def close(self):
        if self.closed:
            return
        try:
            self.idle()
            if self.device is not None and self.owned and not self.device._transport.poisoned:
                if self.sealed:
                    self._admin(8)

                def restore(mem):
                    self._check_reservation(False)
                    for off, data in self.saved:
                        mem[off : off + len(data)] = data
                    self.owned = False

                self._gate(restore)
        except BaseException:
            if self.device is not None and self.owned:
                self.device._transport.poisoned = True
            raise
        finally:
            try:
                if self.device is not None:
                    self.device.close()
            finally:
                if self.arena is not None:
                    self.arena.close()
                self.closed = True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    bcmd = sub.add_parser("build", help="compile vr_s2d_u8.c into a raw cached Hexagon v75 image")
    bcmd.add_argument("--output", type=Path, required=True)
    wcmd = sub.add_parser("pack-weights", help="write default 55,296-byte VR weight blob")
    wcmd.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "build":
            code = compile_vr_kernel(args.output)
            print(
                json.dumps(
                    {
                        "bytes": len(code),
                        "sha256": hashlib.sha256(code).hexdigest(),
                        "output": str(args.output),
                    },
                    indent=2,
                )
            )
            return 0
        blob = pack_vr_weights(make_default_weights())
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(blob)
        print(
            json.dumps(
                {
                    "bytes": len(blob),
                    "sha256": hashlib.sha256(blob).hexdigest(),
                    "output": str(args.output),
                },
                indent=2,
            )
        )
        return 0
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"{args.command}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
