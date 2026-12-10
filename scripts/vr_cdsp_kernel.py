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

VR_MAGIC = 0x56525331  # "VRS1"
VR_OPCODE = 110
VR_WGT_BYTES = 432 * 128  # 55,296 bytes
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
    w_stem: Any  # [32][48] floats (acts on [0, 1] RGB)
    b_stem: Any  # [32] floats
    c_stem: float       # clip max (> 0)
    w_dw: Any    # [32][9] floats
    b_dw: Any    # [32] floats
    c_dw: float
    w_pw: Any    # [32][32] floats
    b_pw: Any    # [32] floats
    c_pw: float
    w_head: Any  # [192][32] floats -> [0, 1] RGB CRD (3 x 8 x 8)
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


def make_default_weights():
    """Construct YCbCr-preserving 2x bilinear + cross-block sharpening prototype weights.

    Stdlib-only (no numpy required on target SteamOS) so the VR daemon starts out-of-the-box.
    Channel map in 32-ch bottleneck:
      - ch 0..15:  4x4 Luma Y in [0, 1]
      - ch 16..23: 2x4 (0.5 + 0.5 * Cb) in [0, 1]
      - ch 24..31: 2x4 (0.5 + 0.5 * Cr) in [0, 1]
    Input macro-pixel has 48 DCR channels: ((sy * 4 + sx) * 3 + c).
    Output macro-pixel has 192 CRD channels: (c * 64 + oy * 8 + ox).
    """
    w_stem = [[0.0] * 48 for _ in range(32)]
    b_stem = [0.0] * 32

    for sy in range(4):
        for sx in range(4):
            base = (sy * 4 + sx) * 3
            y_ch = sy * 4 + sx
            w_stem[y_ch][base + 0] = _f32(0.299)
            w_stem[y_ch][base + 1] = _f32(0.587)
            w_stem[y_ch][base + 2] = _f32(0.114)

    for cy in range(2):
        for sx in range(4):
            cb_ch = 16 + cy * 4 + sx
            cr_ch = 24 + cy * 4 + sx
            for dy in range(2):
                base = ((2 * cy + dy) * 4 + sx) * 3
                w_stem[cb_ch][base + 0] = _f32(w_stem[cb_ch][base + 0] + 0.5 * 0.5 * (-0.168736))
                w_stem[cb_ch][base + 1] = _f32(w_stem[cb_ch][base + 1] + 0.5 * 0.5 * (-0.331264))
                w_stem[cb_ch][base + 2] = _f32(w_stem[cb_ch][base + 2] + 0.5 * 0.5 * 0.500000)
                w_stem[cr_ch][base + 0] = _f32(w_stem[cr_ch][base + 0] + 0.5 * 0.5 * 0.500000)
                w_stem[cr_ch][base + 1] = _f32(w_stem[cr_ch][base + 1] + 0.5 * 0.5 * (-0.418688))
                w_stem[cr_ch][base + 2] = _f32(w_stem[cr_ch][base + 2] + 0.5 * 0.5 * (-0.081312))
            b_stem[cb_ch] = _f32(0.5)
            b_stem[cr_ch] = _f32(0.5)

    w_dw = [[0.0] * 9 for _ in range(32)]
    for ch in range(16):
        w_dw[ch][4] = _f32(0.25)
        for tap in (1, 3, 5, 7):
            w_dw[ch][tap] = _f32(-0.0625)
    b_dw = [_f32(0.10)] * 32

    w_pw = [[0.0] * 32 for _ in range(32)]
    for idx in range(16):
        w_pw[idx][idx] = _f32(0.20)
    b_pw = [0.0] * 32

    w_head = [[0.0] * 32 for _ in range(192)]
    b_head = [0.0] * 192
    for oy in range(8):
        fy = (oy + 0.5) * 0.5 - 0.5
        fl_y = math.floor(fy)
        y0 = max(0, min(3, fl_y))
        y1 = max(0, min(3, y0 + 1))
        wy1 = max(0.0, min(1.0, fy - fl_y)) if 0 <= fl_y < 3 else 0.0
        wy0 = 1.0 - wy1
        cy = min(1, oy // 4)
        for ox in range(8):
            fx = (ox + 0.5) * 0.5 - 0.5
            fl_x = math.floor(fx)
            x0 = max(0, min(3, fl_x))
            x1 = max(0, min(3, x0 + 1))
            wx1 = max(0.0, min(1.0, fx - fl_x)) if 0 <= fl_x < 3 else 0.0
            wx0 = 1.0 - wx1

            taps = [
                (y0 * 4 + x0, wy0 * wx0),
                (y0 * 4 + x1, wy0 * wx1),
                (y1 * 4 + x0, wy1 * wx0),
                (y1 * 4 + x1, wy1 * wx1),
            ]
            cb_taps = [(16 + cy * 4 + x0, wx0), (16 + cy * 4 + x1, wx1)]
            cr_taps = [(24 + cy * 4 + x0, wx0), (24 + cy * 4 + x1, wx1)]

            r_out = 0 * 64 + oy * 8 + ox
            g_out = 1 * 64 + oy * 8 + ox
            b_out = 2 * 64 + oy * 8 + ox
            for ch_y, wt in taps:
                w_head[r_out][ch_y] = _f32(w_head[r_out][ch_y] + wt)
                w_head[g_out][ch_y] = _f32(w_head[g_out][ch_y] + wt)
                w_head[b_out][ch_y] = _f32(w_head[b_out][ch_y] + wt)
            for ch_cr, wt in cr_taps:
                w_head[r_out][ch_cr] = _f32(w_head[r_out][ch_cr] + 2.0 * 1.402 * wt)
                w_head[g_out][ch_cr] = _f32(w_head[g_out][ch_cr] + 2.0 * (-0.714136) * wt)
            b_head[r_out] = _f32(b_head[r_out] - 1.402)
            b_head[g_out] = _f32(b_head[g_out] + 0.344136 + 0.714136)
            b_head[b_out] = _f32(b_head[b_out] - 1.772)
            for ch_cb, wt in cb_taps:
                w_head[g_out][ch_cb] = _f32(w_head[g_out][ch_cb] + 2.0 * (-0.344136) * wt)
                w_head[b_out][ch_cb] = _f32(w_head[b_out][ch_cb] + 2.0 * 1.772 * wt)

    for c in range(3):
        for i in range(c * 64, (c + 1) * 64):
            b_head[i] = _f32(b_head[i] - 0.02)
    return VrS2DWeights(
        w_stem=w_stem,
        b_stem=b_stem,
        c_stem=1.0,
        w_dw=w_dw,
        b_dw=b_dw,
        c_dw=1.0,
        w_pw=w_pw,
        b_pw=b_pw,
        c_pw=1.0,
        w_head=w_head,
        b_head=b_head,
    )


def pack_vr_weights(weights: VrS2DWeights) -> bytes:
    """Pack VrS2DWeights into the exact 432-vector (55,296 B) VTCM layout expected by vr_s2d_u8.c."""
    s_in = 255.0 / 128.0
    s1 = 6.0 / weights.c_stem
    s2 = 6.0 / weights.c_dw
    s3 = s1
    s_out = 255.0 / 128.0

    w_stem_0 = [[float(weights.w_stem[r][c]) * (s1 / s_in) for c in range(32)] for r in range(32)]
    w_stem_1 = [
        [(float(weights.w_stem[r][32 + c]) * (s1 / s_in) if 32 + c < 48 else 0.0) for c in range(32)]
        for r in range(32)
    ]
    b_stem_s = [float(v) * s1 for v in weights.b_stem]

    dw_bytes = bytearray()
    for p in range(16):
        r0 = weights.w_dw[2 * p]
        r1 = weights.w_dw[2 * p + 1]
        for tap in range(9):
            word = struct.pack("<ee", float(r0[tap]) * (s2 / s1), float(r1[tap]) * (s2 / s1))
            dw_bytes += word * 32
    b_dw_s = [float(v) * s2 for v in weights.b_dw]

    w_pw_s = [[float(weights.w_pw[r][c]) * (s3 / s2) for c in range(32)] for r in range(32)]
    b_pw_s = [float(v) * s3 for v in weights.b_pw]

    parts = [
        _pack_tile_32x32(w_stem_0),
        _pack_tile_32x32(w_stem_1),
        _splat_pairs_f16(b_stem_s, 16),
        bytes(dw_bytes),
        _splat_pairs_f16(b_dw_s, 16),
        _pack_tile_32x32(w_pw_s),
        _splat_pairs_f16(b_pw_s, 16),
    ]
    for o in range(6):
        tile = [
            [float(weights.w_head[32 * o + r][c]) * (s_out / s1) for c in range(32)]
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
    """Reference FP16/uint8 model of vr_s2d_u8.c for conformance verification."""
    import numpy as np

    h, w, _ = rgb_hwc.shape
    mh, mw = h // 4, w // 4
    if mh_out is None:
        mh_out = mh - y_keep0

    s_in = 255.0 / 128.0
    s1 = 6.0 / weights.c_stem
    s2 = 6.0 / weights.c_dw
    s_out = 255.0 / 128.0

    macro_u8 = rgb_hwc.reshape(mh, 4, mw, 4, 3).transpose(0, 2, 1, 3, 4).reshape(mh, mw, 48)
    x_fp16 = (macro_u8.astype(np.float32) / 128.0).astype(np.float16)

    w1 = (np.asarray(weights.w_stem, dtype=np.float64) * (s1 / s_in)).astype(np.float16)
    b1 = (np.asarray(weights.b_stem, dtype=np.float64) * s1).astype(np.float16)
    a = np.einsum("hwk,ok->hwo", x_fp16.astype(np.float64), w1.astype(np.float64)).astype(np.float16)
    a = np.clip((a.astype(np.float64) + b1.astype(np.float64)).astype(np.float16), 0.0, 6.0)

    # Pad A with 1 zero macro-row/col on all sides (per 36-row band boundaries match whole-image when y_keep0..mh_out uses iy in [0, mh)).
    w_dw = (np.asarray(weights.w_dw, dtype=np.float64) * (s2 / s1)).astype(np.float16)
    b_dw = (np.asarray(weights.b_dw, dtype=np.float64) * s2).astype(np.float16)
    a_pad = np.pad(a, ((1, 1), (1, 1), (0, 0)), mode="constant")
    d = np.zeros((mh_out, mw, 32), dtype=np.float32)
    for dy in range(3):
        for dx in range(3):
            patch = a_pad[y_keep0 + dy : y_keep0 + dy + mh_out, dx : dx + mw, :].astype(np.float32)
            d += (patch * w_dw[:, 3 * dy + dx].astype(np.float32)).astype(np.float32)
    d16 = np.clip(
        (d.astype(np.float16).astype(np.float64) + b_dw.astype(np.float64)).astype(np.float16),
        0.0,
        6.0,
    )

    w_pw = (np.asarray(weights.w_pw, dtype=np.float64) * (s1 / s2)).astype(np.float16)
    b_pw = (np.asarray(weights.b_pw, dtype=np.float64) * s1).astype(np.float16)
    p = np.einsum("hwk,ok->hwo", d16.astype(np.float64), w_pw.astype(np.float64)).astype(np.float16)
    p = np.clip((p.astype(np.float64) + b_pw.astype(np.float64)).astype(np.float16), 0.0, 6.0)
    p = (p.astype(np.float64) + a[y_keep0 : y_keep0 + mh_out].astype(np.float64)).astype(np.float16)

    w_h = (np.asarray(weights.w_head, dtype=np.float64) * (s_out / s1)).astype(np.float16)
    b_h = (np.asarray(weights.b_head, dtype=np.float64) * s_out).astype(np.float16)
    out16 = np.einsum("hwk,ok->hwo", p.astype(np.float64), w_h.astype(np.float64)).astype(np.float16)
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
        self.io_base = C.WIN_LO + 0x10000
        self.win_hi = C.WIN_HI_WIDE
        self.device = None
        self.arena = None
        self.power = None
        self.owned = False
        self.sealed = False
        self.closed = False
        self.saved = []
        self.marker = RECORD + os.urandom(16) + hashlib.sha256(self.image).digest()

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
        expect = bytearray(self.image.ljust(self.CODE_BYTES, b"\0"))
        struct.pack_into("<I", expect, self.CODE_BYTES - 128, D.SEAL if sealed else 0)
        if bytes(mem[D.CODE : D.CODE + self.CODE_BYTES]) != expect:
            raise RecoveryRequired("vr_s2d_u8 image or seal changed")
        if bytes(mem[self._CONTROL : self._CONTROL + len(self.marker)]) != self.marker:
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
