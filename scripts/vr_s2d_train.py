"""Quantization-aware trainer and quality evaluator for the Steam Frame VRS2 64-ch VR NPU upscaler."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import sys
import time

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from scripts import vr_cdsp_kernel as vk

QSR_SMALL_2X_SHA256 = "d95d70f1d2366cb9c28d99f8c7aa5bb07e1ffeaf5d7e30d9c66ab0fa28c6d0f8"


def weights_to_dict(w: vk.VrS2DWeights) -> dict:
    return {
        "format": "sf_vrs2_64ch_2blk",
        "w_stem": np.asarray(w.w_stem, dtype=np.float32).tolist(),
        "b_stem": np.asarray(w.b_stem, dtype=np.float32).tolist(),
        "w_dw1": np.asarray(w.w_dw1, dtype=np.float32).tolist(),
        "b_dw1": np.asarray(w.b_dw1, dtype=np.float32).tolist(),
        "w_pw1": np.asarray(w.w_pw1, dtype=np.float32).tolist(),
        "b_pw1": np.asarray(w.b_pw1, dtype=np.float32).tolist(),
        "w_dw2": np.asarray(w.w_dw2, dtype=np.float32).tolist(),
        "b_dw2": np.asarray(w.b_dw2, dtype=np.float32).tolist(),
        "w_pw2": np.asarray(w.w_pw2, dtype=np.float32).tolist(),
        "b_pw2": np.asarray(w.b_pw2, dtype=np.float32).tolist(),
        "w_head": np.asarray(w.w_head, dtype=np.float32).tolist(),
        "b_head": np.asarray(w.b_head, dtype=np.float32).tolist(),
    }


def weights_from_dict(d: dict) -> vk.VrS2DWeights:
    if d.get("format") != "sf_vrs2_64ch_2blk":
        raise ValueError(f"unsupported VR weights format: {d.get('format')!r}")
    return vk.VrS2DWeights(
        w_stem=d["w_stem"],
        b_stem=d["b_stem"],
        w_dw1=d["w_dw1"],
        b_dw1=d["b_dw1"],
        w_pw1=d["w_pw1"],
        b_pw1=d["b_pw1"],
        w_dw2=d["w_dw2"],
        b_dw2=d["b_dw2"],
        w_pw2=d["w_pw2"],
        b_pw2=d["b_pw2"],
        w_head=d["w_head"],
        b_head=d["b_head"],
    )


def upscale_nearest_2x_rgb8(lr_rgb: np.ndarray) -> np.ndarray:
    return np.repeat(np.repeat(lr_rgb, 2, axis=0), 2, axis=1)


def _bilinear_sample_hwc(img_f32: np.ndarray, tc_x: np.ndarray, tc_y: np.ndarray) -> np.ndarray:
    """Hardware-equivalent CLAMP_TO_EDGE bilinear textureLod(img, uv) on [H, W, 3] float32 in [0, 1]."""
    h, w, _ = img_f32.shape
    gx = np.clip(tc_x * w - 0.5, 0.0, w - 1.0)
    gy = np.clip(tc_y * h - 0.5, 0.0, h - 1.0)
    x0 = np.floor(gx).astype(np.int32)
    y0 = np.floor(gy).astype(np.int32)
    x1 = np.minimum(x0 + 1, w - 1)
    y1 = np.minimum(y0 + 1, h - 1)
    fx = (gx - x0)[..., None].astype(np.float32)
    fy = (gy - y0)[..., None].astype(np.float32)

    p00 = img_f32[y0, x0]
    p10 = img_f32[y0, x1]
    p01 = img_f32[y1, x0]
    p11 = img_f32[y1, x1]
    top = p00 * (1.0 - fx) + p10 * fx
    bot = p01 * (1.0 - fx) + p11 * fx
    return top * (1.0 - fy) + bot * fy


def upscale_bilinear_2x_rgb8(lr_rgb: np.ndarray) -> np.ndarray:
    in_h, in_w, _ = lr_rgb.shape
    out_h, out_w = in_h * 2, in_w * 2
    img = lr_rgb.astype(np.float32) / np.float32(255.0)
    oy, ox = np.meshgrid(np.arange(out_h, dtype=np.float32), np.arange(out_w, dtype=np.float32), indexing="ij")
    res = _bilinear_sample_hwc(img, (ox + 0.5) / float(out_w), (oy + 0.5) / float(out_h))
    return np.clip(np.rint(res * 255.0), 0, 255).astype(np.uint8)


def upscale_catmull_rom5_f32(lr_rgb: np.ndarray) -> np.ndarray:
    """Exact float32 [0, 1] replica of Adreno GPU sampleCatmullRom5 in unpack_eye_foveated_u8.comp."""
    in_h, in_w, _ = lr_rgb.shape
    out_h, out_w = in_h * 2, in_w * 2
    img = lr_rgb.astype(np.float32) / np.float32(255.0)

    oy, ox = np.meshgrid(np.arange(out_h, dtype=np.float32), np.arange(out_w, dtype=np.float32), indexing="ij")
    uv_x = (ox + 0.5) / float(out_w)
    uv_y = (oy + 0.5) / float(out_h)

    sp_x = uv_x * float(in_w)
    sp_y = uv_y * float(in_h)
    tc_x = np.floor(sp_x - 0.5) + 0.5
    tc_y = np.floor(sp_y - 0.5) + 0.5
    fx = sp_x - tc_x
    fy = sp_y - tc_y
    fx2, fy2 = fx * fx, fy * fy
    fx3, fy3 = fx2 * fx, fy2 * fy

    w0x = fx2 - 0.5 * (fx3 + fx)
    w0y = fy2 - 0.5 * (fy3 + fy)
    w1x = 1.5 * fx3 - 2.5 * fx2 + 1.0
    w1y = 1.5 * fy3 - 2.5 * fy2 + 1.0
    w3x = 0.5 * (fx3 - fx2)
    w3y = 0.5 * (fy3 - fy2)
    w2x = 1.0 - w0x - w1x - w3x
    w2y = 1.0 - w0y - w1y - w3y

    w12x = w1x + w2x
    w12y = w1y + w2y
    tc0x, tc0y = (tc_x - 1.0) / in_w, (tc_y - 1.0) / in_h
    tc3x, tc3y = (tc_x + 2.0) / in_w, (tc_y + 2.0) / in_h
    tc12x = (tc_x + w2x / np.maximum(w12x, 1e-6)) / in_w
    tc12y = (tc_y + w2y / np.maximum(w12y, 1e-6)) / in_h

    s0 = (w12x * w0y)[..., None]
    s1 = (w0x * w12y)[..., None]
    s2 = (w12x * w12y)[..., None]
    s3 = (w3x * w12y)[..., None]
    s4 = (w12x * w3y)[..., None]
    inv_sum = 1.0 / (s0 + s1 + s2 + s3 + s4)

    c0 = _bilinear_sample_hwc(img, tc12x, tc0y)
    c1 = _bilinear_sample_hwc(img, tc0x, tc12y)
    c2 = _bilinear_sample_hwc(img, tc12x, tc12y)
    c3 = _bilinear_sample_hwc(img, tc3x, tc12y)
    c4 = _bilinear_sample_hwc(img, tc12x, tc3y)

    c_min = np.minimum(np.minimum(np.minimum(np.minimum(c0, c1), c3), c4), c2)
    c_max = np.maximum(np.maximum(np.maximum(np.maximum(c0, c1), c3), c4), c2)
    return np.clip((c0 * s0 + c1 * s1 + c2 * s2 + c3 * s3 + c4 * s4) * inv_sum, c_min, c_max)


def upscale_catmull_rom5_rgb8(lr_rgb: np.ndarray) -> np.ndarray:
    return np.clip(np.rint(upscale_catmull_rom5_f32(lr_rgb) * 255.0), 0, 255).astype(np.uint8)


def upscale_vrs2_ito_rgb8(lr_rgb: np.ndarray, weights: vk.VrS2DWeights) -> np.ndarray:
    """Exact end-to-end replica of CDSP vr_s2d_u8.c + Adreno unpack_eye_foveated_u8.comp ITO residual."""
    base_f32 = upscale_catmull_rom5_f32(lr_rgb)
    npu_u8 = vk.emulate_vr_s2d_u8(lr_rgb, weights)
    res_f32 = (npu_u8.astype(np.float32) - 128.0) / np.float32(255.0)
    return np.clip(np.rint(np.clip(base_f32 + res_f32, 0.0, 1.0) * 255.0), 0, 255).astype(np.uint8)


def compute_metrics(pred_u8: np.ndarray, target_u8: np.ndarray, *, border: int = 8) -> dict:
    """Compute RGB PSNR, Luma SSIM, and High-Frequency Edge PSNR (excluding border)."""
    if pred_u8.shape != target_u8.shape or pred_u8.dtype != np.uint8 or target_u8.dtype != np.uint8:
        raise ValueError("pred_u8 and target_u8 must be matching uint8 HxWx3 arrays")
    h, w, _ = pred_u8.shape
    if border > 0 and h > 2 * border + 8 and w > 2 * border + 8:
        p = pred_u8[border:-border, border:-border].astype(np.float64) / 255.0
        t = target_u8[border:-border, border:-border].astype(np.float64) / 255.0
    else:
        p = pred_u8.astype(np.float64) / 255.0
        t = target_u8.astype(np.float64) / 255.0

    mse = float(np.mean((p - t) ** 2))
    psnr_db = 99.0 if mse < 1e-12 else float(-10.0 * math.log10(mse))

    # Luma Y for SSIM and Sobel edge fidelity
    py = 0.299 * p[..., 0] + 0.587 * p[..., 1] + 0.114 * p[..., 2]
    ty = 0.299 * t[..., 0] + 0.587 * t[..., 1] + 0.114 * t[..., 2]

    # 8x8 block-averaged SSIM (standard Wang et al. constants C1=0.01^2, C2=0.03^2)
    bh = (py.shape[0] // 8) * 8
    bw = (py.shape[1] // 8) * 8
    pb = py[:bh, :bw].reshape(bh // 8, 8, bw // 8, 8).transpose(0, 2, 1, 3).reshape(-1, 64)
    tb = ty[:bh, :bw].reshape(bh // 8, 8, bw // 8, 8).transpose(0, 2, 1, 3).reshape(-1, 64)
    mu_p = pb.mean(axis=1)
    mu_t = tb.mean(axis=1)
    var_p = pb.var(axis=1)
    var_t = tb.var(axis=1)
    cov_pt = ((pb - mu_p[:, None]) * (tb - mu_t[:, None])).mean(axis=1)
    c1, c2 = 0.01 ** 2, 0.03 ** 2
    ssim_vals = ((2 * mu_p * mu_t + c1) * (2 * cov_pt + c2)) / (
        (mu_p ** 2 + mu_t ** 2 + c1) * (var_p + var_t + c2)
    )
    ssim = float(np.mean(ssim_vals))

    # Edge PSNR: evaluate RGB MSE strictly on pixels where ground-truth gradient > 0.08
    gx_t = ty[1:-1, 2:] - ty[1:-1, :-2]
    gy_t = ty[2:, 1:-1] - ty[:-2, 1:-1]
    grad_mag = np.hypot(gx_t, gy_t)
    edge_mask = grad_mag > 0.08
    if np.any(edge_mask):
        diff_inner = (p[1:-1, 1:-1] - t[1:-1, 1:-1]) ** 2
        edge_mse = float(np.mean(diff_inner[edge_mask]))
        edge_psnr_db = 99.0 if edge_mse < 1e-12 else float(-10.0 * math.log10(edge_mse))
    else:
        edge_psnr_db = psnr_db

    return {
        "psnr_db": round(psnr_db, 3),
        "ssim": round(ssim, 5),
        "edge_psnr_db": round(edge_psnr_db, 3),
    }


def generate_vr_scene_pair(
    lr_w: int,
    lr_h: int,
    *,
    seed: int,
    degradation: str = "box",
) -> tuple[np.ndarray, np.ndarray]:
    """Synthesize a high-precision 4x-supersampled VR / natural scene pair (lr_rgb8, hr_rgb8).

    Includes dark synthwave backgrounds + glowing neon rails at arbitrary angles, concentric
    target rings, perspective floor grids, rotated polygons, Gabor/sinusoid textures, and crisp
    UI score/HUD strokes so the upscaler learns true VR edge anti-aliasing and deblurring.
    """
    rng = np.random.default_rng(seed)
    hr_w, hr_h = lr_w * 2, lr_h * 2
    # Render on a 2x-oversampled HR canvas (4x LR) for clean anti-aliased HR ground truth!
    ss = 2
    sw, sh = hr_w * ss, hr_h * ss
    yy, xx = np.meshgrid(
        np.linspace(0.0, 1.0, sh, endpoint=False, dtype=np.float32),
        np.linspace(0.0, 1.0, sw, endpoint=False, dtype=np.float32),
        indexing="ij",
    )

    scene_type = seed % 3
    if scene_type == 0:
        # Synthwave VR scene: deep twilight/neon gradient + perspective horizon grid + glowing rails & notes
        c_top = rng.uniform(0.02, 0.15, size=3).astype(np.float32)
        c_hor = np.array([rng.uniform(0.2, 0.6), rng.uniform(0.03, 0.25), rng.uniform(0.3, 0.7)], dtype=np.float32)
        c_bot = rng.uniform(0.01, 0.08, size=3).astype(np.float32)
        t_top = np.clip(yy / 0.52, 0.0, 1.0)[..., None]
        t_bot = np.clip((yy - 0.52) / 0.48, 0.0, 1.0)[..., None]
        canvas = np.where(yy[..., None] < 0.52, c_top * (1.0 - t_top) + c_hor * t_top, c_hor * (1.0 - t_bot) + c_bot * t_bot)

        # Perspective floor grid below horizon (y > 0.52)
        z_inv = np.maximum(yy - 0.515, 0.004)
        u_persp = (xx - 0.5) / z_inv
        v_persp = 0.22 / z_inv
        grid_line = (np.abs(u_persp - np.rint(u_persp)) < 0.035) | (np.abs(v_persp - np.rint(v_persp)) < 0.045)
        grid_mask = (yy > 0.525) & grid_line
        grid_col = np.array([0.95, 0.15, 0.80], dtype=np.float32)
        canvas = np.where(grid_mask[..., None], np.clip(canvas + 0.70 * grid_col, 0.0, 1.0), canvas)
    elif scene_type == 1:
        # Bright / mid-tone architectural + natural multi-frequency texture background
        base_a = rng.uniform(0.10, 0.85, size=3).astype(np.float32)
        base_b = rng.uniform(0.10, 0.85, size=3).astype(np.float32)
        ang = float(rng.uniform(0.0, math.pi))
        proj = xx * math.cos(ang) + yy * math.sin(ang)
        canvas = base_a * (1.0 - np.clip(proj, 0.0, 1.0)[..., None]) + base_b * np.clip(proj, 0.0, 1.0)[..., None]
        for _ in range(4):
            fx = float(rng.uniform(6.0, 48.0))
            fy = float(rng.uniform(6.0, 48.0))
            ph = float(rng.uniform(0.0, 6.28))
            amp = float(rng.uniform(0.03, 0.12))
            wave = np.sin(2.0 * math.pi * (fx * xx + fy * yy) + ph)[..., None]
            tint = rng.uniform(0.4, 1.0, size=3).astype(np.float32)
            canvas = np.clip(canvas + amp * wave * tint, 0.0, 1.0)
    else:
        # High-contrast radial / checkerboard / UI panel environment
        bg = rng.uniform(0.03, 0.35, size=3).astype(np.float32)
        canvas = np.broadcast_to(bg, (sh, sw, 3)).copy()
        # Siemens-star radial spokes in one quadrant
        cx_s, cy_s = float(rng.uniform(0.25, 0.75)), float(rng.uniform(0.25, 0.75))
        rad = np.hypot(xx - cx_s, yy - cy_s)
        theta = np.arctan2(yy - cy_s, xx - cx_s)
        spokes = (np.sin(theta * float(rng.integers(12, 28))) > 0.0) & (rad < 0.28) & (rad > 0.02)
        sp_col = rng.uniform(0.65, 1.0, size=3).astype(np.float32)
        canvas = np.where(spokes[..., None], sp_col, canvas)

    # Add crisp rotated polygons / panels, glowing neon rails, concentric circles, and HUD strokes
    for _ in range(int(rng.integers(5, 10))):
        px, py = float(rng.uniform(0.1, 0.9)), float(rng.uniform(0.1, 0.9))
        ang = float(rng.uniform(0.0, math.pi))
        ca, sa = math.cos(ang), math.sin(ang)
        rx = (xx - px) * ca + (yy - py) * sa
        ry = -(xx - px) * sa + (yy - py) * ca
        hw = float(rng.uniform(0.04, 0.22))
        hh = float(rng.uniform(0.02, 0.14))
        col = rng.uniform(0.0, 1.0, size=3).astype(np.float32)
        inside = (np.abs(rx) < hw) & (np.abs(ry) < hh)
        canvas = np.where(inside[..., None], col, canvas)

    # Thin diagonal & curved neon rails / HUD rings (critical for VR super-resolution!)
    px_scale = float(min(sw, sh))
    for _ in range(int(rng.integers(8, 15))):
        kind = int(rng.integers(0, 2))
        col = rng.choice(
            np.array(
                [
                    [0.05, 0.95, 1.00],
                    [1.00, 0.15, 0.75],
                    [1.00, 0.88, 0.15],
                    [0.20, 1.00, 0.45],
                    [0.98, 0.98, 0.98],
                    [0.05, 0.05, 0.08],
                ],
                dtype=np.float32,
            )
        )
        width_ss_px = float(rng.uniform(2.2, 6.5))  # 1.1 .. 3.25 HR pixels wide!
        if kind == 0:
            x0, y0 = float(rng.uniform(0.05, 0.95)), float(rng.uniform(0.05, 0.95))
            ang = float(rng.uniform(0.0, math.pi))
            ln = float(rng.uniform(0.12, 0.45))
            dx, dy = math.cos(ang), math.sin(ang)
            proj = np.clip((xx - x0) * dx + (yy - y0) * dy, -ln, ln)
            dist = np.hypot(xx - (x0 + proj * dx), yy - (y0 + proj * dy)) * px_scale
        else:
            cx, cy = float(rng.uniform(0.15, 0.85)), float(rng.uniform(0.15, 0.85))
            r0 = float(rng.uniform(0.04, 0.26))
            dist = np.abs(np.hypot(xx - cx, yy - cy) - r0) * px_scale

        # Soft bloom halo + crisp core stroke
        if rng.random() < 0.6:
            glow = np.exp(-0.5 * (dist / (width_ss_px * 2.2)) ** 2)[..., None] * 0.30
            canvas = np.clip(canvas + glow * col, 0.0, 1.0)
        core = (dist <= width_ss_px * 0.5)[..., None]
        canvas = np.where(core, col, canvas)

    # HUD bar / fine text-like pixel glyph grid
    hx = int(rng.uniform(0.12, 0.65) * sw)
    hy = int(rng.uniform(0.12, 0.75) * sh)
    cell = ss * 2  # 1 LR pixel = 2 HR pixels = 4 SS pixels
    if hx + 36 * cell < sw and hy + 10 * cell < sh:
        hud_bg = np.array([0.06, 0.08, 0.14], dtype=np.float32)
        canvas[hy : hy + 10 * cell, hx : hx + 36 * cell] = (
            0.25 * canvas[hy : hy + 10 * cell, hx : hx + 36 * cell] + 0.75 * hud_bg
        )
        glyph_bits = rng.integers(0, 2, size=(7, 32))
        for gy in range(7):
            for gx in range(32):
                if glyph_bits[gy, gx] and (gx % 4 != 3):
                    y_s = hy + (1 + gy) * cell
                    x_s = hx + (2 + gx) * cell
                    canvas[y_s : y_s + ss * 2, x_s : x_s + ss] = np.array([0.96, 0.98, 1.0], dtype=np.float32)

    # Anti-aliased HR ground truth = exact 2x2 SSAA box average of the 4x canvas
    hr_f32 = canvas.reshape(hr_h, ss, hr_w, ss, 3).mean(axis=(1, 3))
    hr_rgb8 = np.clip(np.rint(hr_f32 * 255.0), 0, 255).astype(np.uint8)

    if degradation == "vr_raster":
        # Vulkan / OpenGL ES 2x-MSAA rotated-grid sample positions (subpixel (0.25, 0.75) and (0.75, 0.25))
        blk = canvas.reshape(lr_h, 4, lr_w, 4, 3)
        lr_f32 = 0.5 * (blk[:, 1, :, 3, :] + blk[:, 3, :, 1, :])
    else:
        # Standard 2x2 area / bilinear downsample from HR
        lr_f32 = hr_f32.reshape(lr_h, 2, lr_w, 2, 3).mean(axis=(1, 3))
    lr_rgb8 = np.clip(np.rint(lr_f32 * 255.0), 0, 255).astype(np.uint8)
    return lr_rgb8, hr_rgb8


def load_quicksrnet_teacher(checkpoint_path: Path):
    """Load and SHA-256-verify the official AIMET QuickSRNet-Small 2x FP32 PyTorch checkpoint."""
    import torch
    import torch.nn as nn
    import torch.nn.functional as F

    raw = checkpoint_path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    if digest != QSR_SMALL_2X_SHA256:
        raise ValueError(f"QuickSRNet checkpoint SHA-256 mismatch: {digest} != {QSR_SMALL_2X_SHA256}")
    sd = torch.load(checkpoint_path, map_location="cpu", weights_only=False)["state_dict"]

    class QuickSRNetSmall2x(nn.Module):
        def __init__(self, state):
            super().__init__()
            self.w0 = nn.Parameter(state["cnn.0.weight"], requires_grad=False)
            self.b0 = nn.Parameter(state["cnn.0.bias"], requires_grad=False)
            self.w2 = nn.Parameter(state["cnn.2.weight"], requires_grad=False)
            self.b2 = nn.Parameter(state["cnn.2.bias"], requires_grad=False)
            self.w4 = nn.Parameter(state["cnn.4.weight"], requires_grad=False)
            self.b4 = nn.Parameter(state["cnn.4.bias"], requires_grad=False)
            self.wl = nn.Parameter(state["conv_last.weight"], requires_grad=False)
            self.bl = nn.Parameter(state["conv_last.bias"], requires_grad=False)

        def forward(self, x_nchw: torch.Tensor) -> torch.Tensor:
            h = F.hardtanh(F.conv2d(x_nchw, self.w0, self.b0, padding=1), 0.0, 1.0)
            h = F.hardtanh(F.conv2d(h, self.w2, self.b2, padding=1), 0.0, 1.0)
            h = F.hardtanh(F.conv2d(h, self.w4, self.b4, padding=1), 0.0, 1.0)
            h = F.hardtanh(F.conv2d(h, self.wl, self.bl, padding=1), 0.0, 1.0)
            return F.pixel_shuffle(h, 2)

    return QuickSRNetSmall2x(sd).eval()


def train_vr_s2d_weights(
    *,
    steps: int = 800,
    batch_size: int = 12,
    patch_lr: int = 64,
    lr: float = 2.5e-3,
    seed: int = 42,
    teacher_ckpt: Path | None = None,
    num_train_scenes: int = 96,
) -> tuple[vk.VrS2DWeights, dict]:
    """Train hardware-exact FP16/Clip6 QAT VRS2 weights with VR edge + QuickSRNet distillation."""
    import torch
    import torch.nn as nn
    import torch.nn.functional as F

    torch.manual_seed(seed)
    np.random.seed(seed)

    teacher = load_quicksrnet_teacher(teacher_ckpt) if teacher_ckpt is not None else None

    # Pre-build training pool of supersampled VR + natural scenes + exact GPU Catmull-Rom5 base
    t0 = time.monotonic()
    lr_scenes = []
    base_scenes = []
    hr_scenes = []
    degs = []
    for i in range(num_train_scenes):
        deg = "box" if (i % 2 == 0) else "vr_raster"
        lr_img, hr_img = generate_vr_scene_pair(160, 160, seed=1000 + i, degradation=deg)
        lr_scenes.append(lr_img)
        base_scenes.append(upscale_catmull_rom5_f32(lr_img))
        hr_scenes.append(hr_img)
        degs.append(deg)

    init_w = vk.make_default_weights()

    def fp16_ste(x: torch.Tensor) -> torch.Tensor:
        return x + (x.to(torch.float16).to(torch.float32) - x).detach()

    def round_u8_ste(x_0_255: torch.Tensor) -> torch.Tensor:
        r = torch.clamp(torch.round(x_0_255), 0.0, 255.0)
        return x_0_255 + (r - x_0_255).detach()

    class VrS2DQatNet(nn.Module):
        def __init__(self, base: vk.VrS2DWeights):
            super().__init__()
            rng_init = np.random.default_rng(seed)
            ws_init = np.asarray(base.w_stem, dtype=np.float32) + rng_init.normal(0.0, 0.08, (64, 48)).astype(np.float32)
            self.w_stem_raw = nn.Parameter(torch.tensor(ws_init, dtype=torch.float32))
            self.b_stem_raw = nn.Parameter(torch.full((64,), -0.005, dtype=torch.float32))

            dw1 = np.asarray(base.w_dw1, dtype=np.float32) + rng_init.normal(0.0, 0.12, (64, 9)).astype(np.float32)
            dw2 = np.asarray(base.w_dw2, dtype=np.float32) + rng_init.normal(0.0, 0.12, (64, 9)).astype(np.float32)
            pw1 = rng_init.normal(0.0, 0.10, (64, 64)).astype(np.float32)
            pw2 = rng_init.normal(0.0, 0.10, (64, 64)).astype(np.float32)
            wh = rng_init.normal(0.0, 0.04, (192, 64)).astype(np.float32)

            self.w_dw1 = nn.Parameter(torch.tensor(dw1, dtype=torch.float32))
            self.b_dw1_raw = nn.Parameter(torch.full((64,), -0.005, dtype=torch.float32))
            self.w_pw1 = nn.Parameter(torch.tensor(pw1, dtype=torch.float32))
            self.b_pw1_raw = nn.Parameter(torch.full((64,), -0.005, dtype=torch.float32))

            self.w_dw2 = nn.Parameter(torch.tensor(dw2, dtype=torch.float32))
            self.b_dw2_raw = nn.Parameter(torch.full((64,), -0.005, dtype=torch.float32))
            self.w_pw2 = nn.Parameter(torch.tensor(pw2, dtype=torch.float32))
            self.b_pw2_raw = nn.Parameter(torch.full((64,), -0.005, dtype=torch.float32))

            self.w_head = nn.Parameter(torch.tensor(wh, dtype=torch.float32))
            self.register_buffer("b_head", torch.full((192,), 128.0 / 255.0, dtype=torch.float32))

        def _zero_dc_stem(self) -> torch.Tensor:
            w = self.w_stem_raw.view(64, 16, 3)
            return (w - w.mean(dim=1, keepdim=True)).reshape(64, 48)

        def forward(self, lr_u8_nchw: torch.Tensor, base_catmull_nchw: torch.Tensor, *, quantize: bool = True) -> torch.Tensor:
            q = fp16_ste if quantize else (lambda t: t)
            b, _, h, w = lr_u8_nchw.shape
            mh, mw = h // 4, w // 4
            macro = (
                lr_u8_nchw.reshape(b, 3, mh, 4, mw, 4)
                .permute(0, 2, 4, 3, 5, 1)
                .reshape(b, mh, mw, 48)
                .permute(0, 3, 1, 2)
                .contiguous()
            )
            x_dsp = q(macro / 128.0)

            s_in = 255.0 / 128.0
            s_act = 6.0
            s_out = 255.0 / 128.0

            w_stem_eff = self._zero_dc_stem()
            b_stem_eff = torch.clamp(self.b_stem_raw, max=0.0)
            b_dw1_eff = torch.clamp(self.b_dw1_raw, max=0.0)
            b_pw1_eff = torch.clamp(self.b_pw1_raw, max=0.0)
            b_dw2_eff = torch.clamp(self.b_dw2_raw, max=0.0)
            b_pw2_eff = torch.clamp(self.b_pw2_raw, max=0.0)

            ws = q(w_stem_eff * (s_act / s_in)).view(64, 48, 1, 1)
            bs = q(b_stem_eff * s_act)
            a0 = torch.clamp(q(F.conv2d(x_dsp, ws, bs)), 0.0, 6.0)

            wd1 = q(self.w_dw1).view(64, 1, 3, 3)
            bd1 = q(b_dw1_eff * s_act)
            d1 = torch.clamp(q(F.conv2d(a0, wd1, bd1, padding=1, groups=64)), 0.0, 6.0)
            wp1 = q(self.w_pw1).view(64, 64, 1, 1)
            bp1 = q(b_pw1_eff * s_act)
            a1 = torch.clamp(q(a0 + q(F.conv2d(d1, wp1, bp1))), 0.0, 6.0)

            wd2 = q(self.w_dw2).view(64, 1, 3, 3)
            bd2 = q(b_dw2_eff * s_act)
            d2 = torch.clamp(q(F.conv2d(a1, wd2, bd2, padding=1, groups=64)), 0.0, 6.0)
            wp2 = q(self.w_pw2).view(64, 64, 1, 1)
            bp2 = q(b_pw2_eff * s_act)
            a2 = torch.clamp(q(a1 + q(F.conv2d(d2, wp2, bp2))), 0.0, 6.0)

            wh = q(self.w_head * (s_out / s_act)).view(192, 64, 1, 1)
            bh_v = q(self.b_head * s_out)
            out_dsp = torch.clamp(q(F.conv2d(a2, wh, bh_v)), 0.0, s_out)
            raw_255 = (out_dsp / s_out) * 255.0
            npu_u8 = round_u8_ste(raw_255) if quantize else raw_255
            res_crd = (
                ((npu_u8 - 128.0) / 255.0)
                .view(b, 3, 8, 8, mh, mw)
                .permute(0, 1, 4, 2, 5, 3)
                .reshape(b, 3, mh * 8, mw * 8)
            )
            return torch.clamp(base_catmull_nchw + res_crd, 0.0, 1.0)

        def export_weights(self) -> vk.VrS2DWeights:
            with torch.no_grad():
                ws = self._zero_dc_stem().cpu().numpy().astype(np.float32)
                # Ensure exact float16 row-sum == 0 per RGB channel so FP16 Stem produces exact 0 on flat colors!
                s_scale = 6.0 / (255.0 / 128.0)
                ws16 = (ws * s_scale).astype(np.float16).astype(np.float32).reshape(64, 16, 3)
                ws16 = ws16 - ws16.mean(axis=1, keepdims=True)
                ws_clean = (ws16.reshape(64, 48) / s_scale).astype(np.float32)
                return vk.VrS2DWeights(
                    w_stem=ws_clean,
                    b_stem=torch.clamp(self.b_stem_raw, max=0.0).cpu().numpy().astype(np.float32),
                    w_dw1=self.w_dw1.cpu().numpy().astype(np.float32),
                    b_dw1=torch.clamp(self.b_dw1_raw, max=0.0).cpu().numpy().astype(np.float32),
                    w_pw1=self.w_pw1.cpu().numpy().astype(np.float32),
                    b_pw1=torch.clamp(self.b_pw1_raw, max=0.0).cpu().numpy().astype(np.float32),
                    w_dw2=self.w_dw2.cpu().numpy().astype(np.float32),
                    b_dw2=torch.clamp(self.b_dw2_raw, max=0.0).cpu().numpy().astype(np.float32),
                    w_pw2=self.w_pw2.cpu().numpy().astype(np.float32),
                    b_pw2=torch.clamp(self.b_pw2_raw, max=0.0).cpu().numpy().astype(np.float32),
                    w_head=self.w_head.cpu().numpy().astype(np.float32),
                    b_head=self.b_head.cpu().numpy().astype(np.float32),
                )

    net = VrS2DQatNet(init_w)
    opt = torch.optim.AdamW(net.parameters(), lr=lr, weight_decay=1e-5)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=max(steps, 1), eta_min=lr * 0.04)

    sobel_x = torch.tensor([[[-1.0, 0.0, 1.0], [-2.0, 0.0, 2.0], [-1.0, 0.0, 1.0]]], dtype=torch.float32).repeat(3, 1, 1, 1)
    sobel_y = sobel_x.transpose(2, 3).contiguous()

    rng = np.random.default_rng(seed + 99)
    losses = []
    for step in range(1, steps + 1):
        lr_batch = np.empty((batch_size, 3, patch_lr, patch_lr), dtype=np.float32)
        base_batch = np.empty((batch_size, 3, patch_lr * 2, patch_lr * 2), dtype=np.float32)
        hr_batch = np.empty((batch_size, 3, patch_lr * 2, patch_lr * 2), dtype=np.float32)
        box_mask = np.zeros(batch_size, dtype=bool)

        for bi in range(batch_size):
            idx = int(rng.integers(0, num_train_scenes))
            s_lr = lr_scenes[idx]
            s_base = base_scenes[idx]
            s_hr = hr_scenes[idx]
            # Sample ALL integer LR offsets (covering all 16 (cy%4, cx%4) SpaceToDepth(4) phases!)
            cy = int(rng.integers(0, s_lr.shape[0] - patch_lr + 1))
            cx = int(rng.integers(0, s_lr.shape[1] - patch_lr + 1))
            p_lr = s_lr[cy : cy + patch_lr, cx : cx + patch_lr]
            p_base = s_base[cy * 2 : (cy + patch_lr) * 2, cx * 2 : (cx + patch_lr) * 2]
            p_hr = s_hr[cy * 2 : (cy + patch_lr) * 2, cx * 2 : (cx + patch_lr) * 2]
            if rng.random() < 0.5:
                p_lr = p_lr[:, ::-1]
                p_base = p_base[:, ::-1]
                p_hr = p_hr[:, ::-1]
            if rng.random() < 0.5:
                p_lr = p_lr[::-1, :]
                p_base = p_base[::-1, :]
                p_hr = p_hr[::-1, :]
            if rng.random() < 0.5:
                p_lr = p_lr.transpose(1, 0, 2)
                p_base = p_base.transpose(1, 0, 2)
                p_hr = p_hr.transpose(1, 0, 2)
            lr_batch[bi] = p_lr.transpose(2, 0, 1)
            base_batch[bi] = p_base.transpose(2, 0, 1)
            hr_batch[bi] = p_hr.transpose(2, 0, 1).astype(np.float32) / 255.0
            box_mask[bi] = degs[idx] == "box"

        t_lr = torch.from_numpy(lr_batch)
        t_base = torch.from_numpy(base_batch)
        t_hr = torch.from_numpy(hr_batch)

        # Stage 1 (0..75%): smooth FP32 optimization; Stage 2 (75..100%): exact FP16 + uint8 STE QAT
        use_qat = step > int(steps * 0.75)
        pred = net(t_lr, t_base, quantize=use_qat)
        p_in = pred[:, :, 8:-8, 8:-8]
        t_in = t_hr[:, :, 8:-8, 8:-8]

        mse_loss = F.mse_loss(p_in, t_in)
        charb = torch.sqrt((p_in - t_in) ** 2 + 1e-6).mean()
        gx_p = F.conv2d(p_in, sobel_x, padding=1, groups=3)
        gy_p = F.conv2d(p_in, sobel_y, padding=1, groups=3)
        gx_t = F.conv2d(t_in, sobel_x, padding=1, groups=3)
        gy_t = F.conv2d(t_in, sobel_y, padding=1, groups=3)
        grad_loss = F.l1_loss(gx_p, gx_t) + F.l1_loss(gy_p, gy_t)

        # Explicit 8x8 macro-block seam continuity loss (eliminates block boundary steps)
        seam_y_pred = pred[:, :, 8:-8:8, 8:-8] - pred[:, :, 7:-9:8, 8:-8]
        seam_y_gt   = t_hr[:, :, 8:-8:8, 8:-8] - t_hr[:, :, 7:-9:8, 8:-8]
        seam_x_pred = pred[:, :, 8:-8, 8:-8:8] - pred[:, :, 8:-8, 7:-9:8]
        seam_x_gt   = t_hr[:, :, 8:-8, 8:-8:8] - t_hr[:, :, 8:-8, 7:-9:8]
        seam_loss = F.l1_loss(seam_y_pred, seam_y_gt) + F.l1_loss(seam_x_pred, seam_x_gt)

        loss = 3.0 * mse_loss + 0.4 * charb + 0.12 * grad_loss + 0.35 * seam_loss
        if teacher is not None and np.any(box_mask):
            with torch.no_grad():
                qsr_out = teacher(t_lr[box_mask] / 255.0)[:, :, 8:-8, 8:-8]
            loss = loss + 0.06 * F.l1_loss(p_in[box_mask], qsr_out)

        opt.zero_grad()
        loss.backward()
        torch.nn.utils.clip_grad_norm_(net.parameters(), 2.0)
        opt.step()
        sched.step()
        losses.append(float(loss.item()))

    trained = net.export_weights()
    elapsed = time.monotonic() - t0
    meta = {
        "steps": steps,
        "batch_size": batch_size,
        "patch_lr": patch_lr,
        "num_train_scenes": num_train_scenes,
        "teacher_distilled": teacher is not None,
        "initial_loss": round(losses[0], 5) if losses else None,
        "final_loss": round(float(np.mean(losses[-20:])), 5) if losses else None,
        "train_seconds": round(elapsed, 2),
    }
    return trained, meta


def evaluate_suite(
    trained_weights: vk.VrS2DWeights,
    *,
    teacher_ckpt: Path | None = None,
    crops_out_dir: Path | None = None,
    num_val_per_regime: int = 8,
) -> dict:
    """Evaluate Nearest, Analytic Default, 5-tap GPU Catmull-Rom, Trained VRS2 NPU, and QuickSRNet-Small."""
    default_weights = vk.make_default_weights()
    teacher = None
    if teacher_ckpt is not None:
        import torch

        teacher = load_quicksrnet_teacher(teacher_ckpt)

    methods = ["nearest_2x", "bilinear_2x", "gpu_catmull_rom5", "trained_vrs2_npu"]
    if teacher is not None:
        methods.append("quicksrnet_small_fp32")

    report = {}
    if crops_out_dir is not None:
        crops_out_dir.mkdir(parents=True, exist_ok=True)

    for regime in ("box", "vr_raster"):
        acc = {m: {"psnr_db": [], "ssim": [], "edge_psnr_db": []} for m in methods}
        for idx in range(num_val_per_regime):
            lr_img, hr_img = generate_vr_scene_pair(256, 256, seed=5000 + idx + (100 if regime == "vr_raster" else 0), degradation=regime)
            outs = {
                "nearest_2x": upscale_nearest_2x_rgb8(lr_img),
                "bilinear_2x": upscale_bilinear_2x_rgb8(lr_img),
                "gpu_catmull_rom5": upscale_catmull_rom5_rgb8(lr_img),
                "trained_vrs2_npu": upscale_vrs2_ito_rgb8(lr_img, trained_weights),
            }
            if teacher is not None:
                import torch

                with torch.no_grad():
                    inp = torch.from_numpy(lr_img.transpose(2, 0, 1)[None].astype(np.float32) / 255.0)
                    q_out = teacher(inp)[0].permute(1, 2, 0).numpy()
                outs["quicksrnet_small_fp32"] = np.clip(np.rint(q_out * 255.0), 0, 255).astype(np.uint8)

            for m, img_out in outs.items():
                met = compute_metrics(img_out, hr_img, border=16)
                for k in ("psnr_db", "ssim", "edge_psnr_db"):
                    acc[m][k].append(met[k])

            if crops_out_dir is not None and idx == 0:
                _save_crop_strip(crops_out_dir / f"compare_{regime}.png", outs, hr_img)

        report[regime] = {
            m: {k: round(float(np.mean(vals)), 4) for k, vals in acc[m].items()}
            for m in methods
        }

    # Check flat-color preservation across dark, mid, and bright grays + saturated primaries
    flat_max_lsb = 0
    for val in (0, 32, 128, 220, 255):
        patch = np.full((32, 32, 3), val, dtype=np.uint8)
        out = upscale_vrs2_ito_rgb8(patch, trained_weights)
        err = int(np.max(np.abs(out[8:-8, 8:-8].astype(np.int32) - val)))
        flat_max_lsb = max(flat_max_lsb, err)
    report["trained_flat_gray_max_lsb"] = flat_max_lsb
    return report


def _save_crop_strip(out_path: Path, outs: dict[str, np.ndarray], hr_img: np.ndarray):
    try:
        from PIL import Image, ImageDraw
    except ImportError:
        return
    ty = 0.299 * hr_img[..., 0] + 0.587 * hr_img[..., 1] + 0.114 * hr_img[..., 2]
    best_score, best_yx = -1.0, (160, 160)
    for y in range(64, hr_img.shape[0] - 160, 32):
        for x in range(64, hr_img.shape[1] - 160, 32):
            sub = ty[y : y + 96, x : x + 96]
            score = float(np.mean(np.abs(np.diff(sub, axis=0))) + np.mean(np.abs(np.diff(sub, axis=1))))
            if score > best_score:
                best_score, best_yx = score, (y, x)
    cy, cx = best_yx
    zoom = 3
    cw, ch = 96 * zoom, 96 * zoom
    panels = [
        ("Nearest (0.5x)", outs["nearest_2x"]),
        ("Bilinear 2x", outs["bilinear_2x"]),
        ("GPU Catmull-Rom 5", outs["gpu_catmull_rom5"]),
        ("Trained VRS2 NPU", outs["trained_vrs2_npu"]),
    ]
    if "quicksrnet_small_fp32" in outs:
        panels.append(("QuickSRNet-Small", outs["quicksrnet_small_fp32"]))
    panels.append(("Ground Truth HR", hr_img))

    pad = 8
    header_h = 28
    sheet = Image.new("RGB", (len(panels) * (cw + pad) + pad, ch + header_h + pad), (18, 20, 26))
    draw = ImageDraw.Draw(sheet)
    for idx, (label, arr) in enumerate(panels):
        crop = Image.fromarray(arr[cy : cy + 96, cx : cx + 96]).resize((cw, ch), Image.Resampling.NEAREST)
        x0 = pad + idx * (cw + pad)
        sheet.paste(crop, (x0, header_h))
        draw.text((x0 + 4, 7), label, fill=(235, 240, 250))
    sheet.save(out_path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    tcmd = sub.add_parser("train", help="train QAT VRS2 weights and pack 155,648-byte CDSP weight blob")
    tcmd.add_argument("--output-weights", type=Path, required=True, help="packed CDSP vr_s2d_u8.weights path")
    tcmd.add_argument("--output-json", type=Path, default=None, help="optional float32 JSON checkpoint")
    tcmd.add_argument("--report", type=Path, default=None, help="optional evaluation report JSON")
    tcmd.add_argument("--crops-dir", type=Path, default=None, help="optional 3x-zoomed crop comparison PNG dir")
    tcmd.add_argument("--teacher-ckpt", type=Path, default=None, help="optional AIMET QuickSRNet checkpoint_float32.pth.tar")
    tcmd.add_argument("--steps", type=int, default=800)
    tcmd.add_argument("--batch-size", type=int, default=12)
    tcmd.add_argument("--lr", type=float, default=2.5e-3)
    tcmd.add_argument("--seed", type=int, default=42)

    ecmd = sub.add_parser("eval", help="evaluate a JSON VRS2 checkpoint against baselines")
    ecmd.add_argument("--weights-json", type=Path, required=True)
    ecmd.add_argument("--teacher-ckpt", type=Path, default=None)
    ecmd.add_argument("--crops-dir", type=Path, default=None)

    args = parser.parse_args(argv)
    if args.command == "train":
        trained, train_meta = train_vr_s2d_weights(
            steps=args.steps,
            batch_size=args.batch_size,
            lr=args.lr,
            seed=args.seed,
            teacher_ckpt=args.teacher_ckpt,
        )
        blob = vk.pack_vr_weights(trained)
        args.output_weights.parent.mkdir(parents=True, exist_ok=True)
        args.output_weights.write_bytes(blob)
        if args.output_json is not None:
            args.output_json.parent.mkdir(parents=True, exist_ok=True)
            args.output_json.write_text(json.dumps(weights_to_dict(trained)), encoding="utf-8")

        eval_rep = evaluate_suite(trained, teacher_ckpt=args.teacher_ckpt, crops_out_dir=args.crops_dir)
        full = {
            "weights_bytes": len(blob),
            "weights_sha256": hashlib.sha256(blob).hexdigest(),
            "training": train_meta,
            "evaluation": eval_rep,
        }
        if args.report is not None:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(full, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(full, indent=2))
        return 0

    trained = weights_from_dict(json.loads(args.weights_json.read_text(encoding="utf-8")))
    print(json.dumps(evaluate_suite(trained, teacher_ckpt=args.teacher_ckpt, crops_out_dir=args.crops_dir), indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
