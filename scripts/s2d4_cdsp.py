"""Vela-style SpaceToDepth(4) + RS_TILES 1x1/HVX-DW 2x upscaler on stock Steam Frame CDSP."""

import argparse
import contextlib
from dataclasses import dataclass, field
import hashlib
import json
import math
from pathlib import Path
import secrets
import struct
import sys
import time
from types import SimpleNamespace

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from scripts import quicksrnet_cdsp as qcdsp
from scripts import quicksrnet_conformance as qsr
from scripts import steamframe_cdsp as cdsp

FP16_MAX = 65504.0
PW_GROUP = 8
DEFAULT_BATCH_TILES = 4


@dataclass(frozen=True)
class S2D4Op:
    name: str
    kind: str  # "pw" or "dw"
    weight: np.ndarray
    bias: np.ndarray
    clip_max: float

    @property
    def cin(self):
        return int(self.weight.shape[1] if self.kind == "pw" else self.weight.shape[0])

    @property
    def cout(self):
        return int(self.weight.shape[0])


@dataclass(frozen=True)
class LoweredOp:
    name: str
    kind: str  # "pw" or "dw"
    cpi: int
    cpo: int
    nk: int
    no: int
    lay: int
    tiles_fp16: np.ndarray | None
    dw_fp16: np.ndarray | None
    bias_fp32: np.ndarray


@dataclass
class CompiledS2D4:
    model_sha256: str
    input_name: str
    output_name: str
    frame: qsr.Frame
    macro_height: int
    macro_width: int
    ops: tuple[LoweredOp, ...]
    output_scale: float
    halo: int
    tile_height: int
    tile_width: int
    tile_rows: int
    tile_cols: int
    tiles: tuple[qcdsp.TileBox, ...]
    batch_tiles: int
    vtcm_peak: int
    resident_vectors: int
    window_bytes: int
    in_offsets: tuple[int, ...]
    out_offsets: tuple[int, ...]
    loader: object
    image: bytes
    features: object
    plan: object
    slot: int = 0
    tag: tuple[int, int, int, int] = field(default_factory=qcdsp._nonzero_tag)
    crop_ms: float = 0.0


def build_template_onnx(path, frame, *, mid_channels=32, blocks=2, seed=11):
    if frame.height % 4 or frame.width % 4:
        raise ValueError("SpaceToDepth(4) requires input width and height divisible by 4")
    if mid_channels not in (32, 64) or not 1 <= blocks <= 6:
        raise ValueError("mid_channels must be 32 or 64 and blocks in 1..6")
    try:
        from onnx import TensorProto, helper, numpy_helper
    except ImportError as error:
        raise ValueError("export-template requires the onnx package") from error

    rng = np.random.default_rng(seed)
    mh, mw = frame.height // 4, frame.width // 4
    nodes = [
        helper.make_node("SpaceToDepth", ["image"], ["s2d"], name="s2d4", blocksize=4)
    ]
    inits = []

    def add_conv_clip(src, dst_prefix, weight, bias, *, group=1, kernel=(1, 1), pads=(0, 0, 0, 0)):
        wn, bn = f"{dst_prefix}_w", f"{dst_prefix}_b"
        co, ko = f"{dst_prefix}_conv", f"{dst_prefix}_clip"
        cmin, cmax = f"{dst_prefix}_min", f"{dst_prefix}_max"
        inits.extend([numpy_helper.from_array(weight, wn), numpy_helper.from_array(bias, bn)])
        nodes.extend(
            [
                helper.make_node(
                    "Conv",
                    [src, wn, bn],
                    [co],
                    name=dst_prefix,
                    kernel_shape=list(kernel),
                    pads=list(pads),
                    strides=[1, 1],
                    dilations=[1, 1],
                    group=group,
                ),
                helper.make_node(
                    "Constant", [], [cmin], value=helper.make_tensor(cmin, TensorProto.FLOAT, [], [0.0])
                ),
                helper.make_node(
                    "Constant", [], [cmax], value=helper.make_tensor(cmax, TensorProto.FLOAT, [], [1.0])
                ),
                helper.make_node("Clip", [co, cmin, cmax], [ko], name=f"{dst_prefix}_act"),
            ]
        )
        return ko

    # Stem 48 -> mid_channels: pass-through first min(48, mid_channels) macro-channels + small learned perturbation.
    w_stem = rng.uniform(-0.04, 0.04, size=(mid_channels, 48, 1, 1)).astype(np.float32)
    for idx in range(min(mid_channels, 48)):
        w_stem[idx, idx, 0, 0] += 0.5
    b_stem = np.full(mid_channels, 0.02, dtype=np.float32)
    cur = add_conv_clip("s2d", "stem_pw", w_stem, b_stem)

    for blk in range(blocks):
        w_dw = rng.uniform(-0.05, 0.05, size=(mid_channels, 1, 3, 3)).astype(np.float32)
        w_dw[:, 0, 1, 1] += 1.0
        b_dw = np.zeros(mid_channels, dtype=np.float32)
        cur = add_conv_clip(
            cur, f"blk{blk}_dw", w_dw, b_dw, group=mid_channels, kernel=(3, 3), pads=(1, 1, 1, 1)
        )

        w_pw = rng.uniform(-0.04, 0.04, size=(mid_channels, mid_channels, 1, 1)).astype(np.float32)
        for idx in range(mid_channels):
            w_pw[idx, idx, 0, 0] += 1.0
        b_pw = np.zeros(mid_channels, dtype=np.float32)
        cur = add_conv_clip(cur, f"blk{blk}_pw", w_pw, b_pw)

    # Head mid_channels -> 192 (3 * 8 * 8 CRD channels for DepthToSpace(8)).
    w_head = rng.uniform(-0.03, 0.03, size=(192, mid_channels, 1, 1)).astype(np.float32)
    for out_ch in range(192):
        color = out_ch // 64
        sub_y = (out_ch % 64) // 8
        sub_x = out_ch % 8
        # ONNX SpaceToDepth is DCR: ((by * 4 + bx) * 3 + color).
        src_ch = (((sub_y // 2) * 4 + (sub_x // 2)) * 3 + color) % mid_channels
        w_head[out_ch, src_ch, 0, 0] += 1.0
    b_head = np.zeros(192, dtype=np.float32)
    cur = add_conv_clip(cur, "head_pw", w_head, b_head)

    nodes.append(
        helper.make_node(
            "DepthToSpace", [cur], ["upscaled_image"], name="d2s8", blocksize=8, mode="CRD"
        )
    )
    graph = helper.make_graph(
        nodes,
        f"s2d4_cdsp_{mid_channels}c_{blocks}b",
        [helper.make_tensor_value_info("image", TensorProto.FLOAT, list(frame.input_shape))],
        [
            helper.make_tensor_value_info(
                "upscaled_image", TensorProto.FLOAT, list(frame.output_shape)
            )
        ],
        inits,
    )
    _ = (mh, mw)
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 17)], ir_version=8)
    with path.open("xb") as stream:
        stream.write(model.SerializeToString())


def load_s2d4_model(model_path, frame):
    if frame.height % 4 or frame.width % 4:
        raise ValueError("SpaceToDepth(4) requires input width and height divisible by 4")
    cdsp.ensure_upstream_paths()
    from framenpu import onnx_graph
    from framenpu.errors import InvalidModel

    try:
        graph = onnx_graph.parse(model_path.read_bytes())
    except InvalidModel as error:
        raise ValueError(f"invalid ONNX model: {error}") from error

    if len(graph.inputs) != 1 or len(graph.outputs) != 1:
        raise ValueError("expected exactly one input and one output")
    inp, out = graph.inputs[0], graph.outputs[0]
    if inp.elem_type != onnx_graph.FLOAT or inp.shape != frame.input_shape:
        raise ValueError(f"input {inp.name!r}: expected float32 {frame.input_shape}, got {inp.shape}")
    if out.elem_type != onnx_graph.FLOAT or out.shape != frame.output_shape:
        raise ValueError(f"output {out.name!r}: expected float32 {frame.output_shape}, got {out.shape}")

    ops = [node for node in graph.nodes if node.op_type != "Constant"]
    if len(ops) < 3:
        raise ValueError("expected SpaceToDepth(4) -> Conv/Clip trunk -> DepthToSpace(8)")
    by_input = {}
    for idx, node in enumerate(ops):
        if not node.inputs or not node.inputs[0] or node.inputs[0] in by_input:
            raise ValueError(f"unsupported branching or missing input at {node.name or node.op_type!r}")
        by_input[node.inputs[0]] = (idx, node)

    visited = set()
    first_idx, s2d = by_input.get(inp.name, (None, None))
    if s2d is None or s2d.op_type != "SpaceToDepth":
        raise ValueError("input must feed SpaceToDepth(blocksize=4)")
    visited.add(first_idx)
    if s2d.attrs.get("blocksize") != 4 or set(s2d.attrs) - {"blocksize"}:
        raise ValueError("SpaceToDepth must use blocksize=4")

    cursor = s2d.outputs[0]
    expected_cin = 48
    conv_ops = []
    while True:
        if cursor not in by_input:
            raise ValueError(f"disconnected tensor {cursor!r}")
        idx, node = by_input[cursor]
        if node.op_type == "DepthToSpace":
            visited.add(idx)
            if (
                node.attrs.get("blocksize") != 8
                or node.attrs.get("mode", b"DCR") != b"CRD"
                or node.outputs != (out.name,)
            ):
                raise ValueError("terminal node must be DepthToSpace(blocksize=8, mode='CRD') feeding graph output")
            break
        if node.op_type != "Conv":
            raise ValueError(f"expected Conv or terminal DepthToSpace, got {node.op_type}")
        visited.add(idx)
        w_tensor = graph.tensor(node.inputs[1])
        if w_tensor.dtype != onnx_graph.FLOAT or len(w_tensor.dims) != 4:
            raise ValueError(f"Conv {node.name!r} weights must be 4D float32")
        weight = w_tensor.array()
        cout = w_tensor.dims[0]
        bias = (
            graph.tensor(node.inputs[2]).array()
            if len(node.inputs) == 3 and node.inputs[2]
            else np.zeros(cout, dtype=np.float32)
        )
        if not np.isfinite(weight).all() or not np.isfinite(bias).all():
            raise ValueError(f"Conv {node.name!r} has nonfinite parameters")

        group = node.attrs.get("group", 1)
        strides = tuple(node.attrs.get("strides", (1, 1)))
        dilations = tuple(node.attrs.get("dilations", (1, 1)))
        pads = tuple(node.attrs.get("pads", (0, 0, 0, 0)))
        kh, kw = w_tensor.dims[2], w_tensor.dims[3]
        if strides != (1, 1) or dilations != (1, 1):
            raise ValueError(f"Conv {node.name!r} must have stride 1 and dilation 1")
        if group == 1 and (kh, kw) == (1, 1) and pads == (0, 0, 0, 0):
            if w_tensor.dims[1] != expected_cin:
                raise ValueError(f"1x1 Conv {node.name!r} cin={w_tensor.dims[1]} != {expected_cin}")
            kind = "pw"
        elif group == expected_cin == cout and w_tensor.dims[1] == 1 and (kh, kw) == (3, 3) and pads == (1, 1, 1, 1):
            if cout % 32 != 0:
                raise ValueError(f"depthwise Conv {node.name!r} channels ({cout}) must be a multiple of 32")
            kind = "dw"
        else:
            raise ValueError(f"Conv {node.name!r} must be 1x1 dense or 3x3 padding-1 depthwise")

        act_cursor = node.outputs[0]
        if act_cursor not in by_input or by_input[act_cursor][1].op_type != "Clip":
            raise ValueError(f"Conv {node.name!r} must be followed by Clip(0, max)")
        clip_idx, clip_node = by_input[act_cursor]
        visited.add(clip_idx)
        cmin = qcdsp._scalar_float(graph, clip_node.inputs[1], "Clip min")
        cmax = qcdsp._scalar_float(graph, clip_node.inputs[2], "Clip max")
        if cmin != 0.0 or not math.isfinite(cmax) or cmax <= 0.0:
            raise ValueError(f"Clip {clip_node.name!r} requires min=0 and finite positive max")
        conv_ops.append(S2D4Op(node.name or f"op_{len(conv_ops)}", kind, weight, bias, cmax))
        expected_cin = cout
        cursor = clip_node.outputs[0]

    if len(visited) != len(ops) or not conv_ops or expected_cin != 192:
        raise ValueError("trunk must consume all nodes linearly and end at 192 channels before DepthToSpace(8)")
    return graph.sha256, inp.name, out.name, tuple(conv_ops)


def lower_s2d4_ops(ops, nj):
    lowered = []
    prev_scale = 1.0
    prev_tile_out = False
    for idx, op in enumerate(ops):
        next_op = ops[idx + 1] if idx + 1 < len(ops) else None
        next_scale = 6.0 / op.clip_max
        w_scaled = op.weight.astype(np.float64) * (next_scale / prev_scale)
        b_scaled = op.bias.astype(np.float64) * next_scale
        if np.max(np.abs(w_scaled)) > FP16_MAX or np.max(np.abs(b_scaled)) > FP16_MAX:
            raise ValueError(f"op {op.name!r} scaled parameters exceed FP16 range")

        cin_pad = ((op.cin + 31) // 32) * 32 if idx == 0 else (op.cin + (op.cin & 1))
        cout_pad = op.cout + (op.cout & 1)
        cpi, cpo = cin_pad // 2, cout_pad // 2
        can_tile_out = next_op is not None and next_op.kind == "pw" and (cpo % 16 == 0)

        if op.kind == "pw":
            nk, no = (cpi + 15) >> 4, (cpo + 15) >> 4
            tile_in = prev_tile_out and (cpi % 16 == 0)
            lay = (1 if tile_in else 0) | (2 if can_tile_out else 0)
            if tile_in and no <= nk and nj >= 64:
                lay |= 8
            mat = np.zeros((no * 32, nk * 32), dtype=np.float16)
            mat[: op.cout, : op.cin] = w_scaled.reshape(op.cout, op.cin).astype(np.float16)
            bias_pad = np.zeros(cout_pad, dtype=np.float32)
            bias_pad[: op.cout] = b_scaled.astype(np.float32)
            lowered.append(
                LoweredOp(op.name, "pw", cpi, cpo, nk, no, lay, mat, None, bias_pad)
            )
        else:
            lay = 2 if can_tile_out else 0
            dw16 = w_scaled.reshape(op.cout, 9).astype(np.float16)
            lowered.append(
                LoweredOp(op.name, "dw", cpi, cpo, 3, 0, lay, None, dw16, b_scaled.astype(np.float32))
            )
        prev_tile_out = bool(lay & 2)
        prev_scale = next_scale
    return tuple(lowered), prev_scale


def _s2d4_vtcm_layout(ops, grid):
    from framenpu_cdsp import _mercury_common as C

    # Intermediate buffers hold max intermediate cpi/cpo; final output (96 pairs) reuses the dead partner slot!
    inter_pairs = max([ops[0].cpi] + [op.cpo for op in ops[:-1]] + [16])
    final_pairs = ops[-1].cpo
    slot0_vecs = ((inter_pairs * grid.nbin + 15) // 16) * 16
    slot1_vecs = ((max(inter_pairs, final_pairs) * grid.nbin + 15) // 16) * 16
    buf_a = 16
    buf_b = buf_a + slot0_vecs
    rscr = ((buf_b + slot1_vecs + 15) // 16) * 16
    scratches = []
    for op in ops:
        if op.kind == "pw":
            scr = PW_GROUP * (op.nk + op.no) * 16
            if op.lay & 8:
                scr = max(scr, 32 * op.no * 16)
            scratches.append(scr)
        else:
            scratches.append(op.cpi * 9)
    vtcm_end = rscr + max(scratches)
    max_cpo_check = max(
        op.cpo + (grid.nj4 if op.kind == "dw" else grid.nj) for op in ops
    )
    if vtcm_end > C.SPAN or max_cpo_check > C.XB_N:
        return None
    return buf_a, buf_b, rscr, vtcm_end


def compile_s2d4(model_path, frame, *, batch_tiles=DEFAULT_BATCH_TILES):
    cdsp.ensure_upstream_paths()
    from framenpu_cdsp import _mercury_common as C
    from framenpu_cdsp import mercury_device as D

    model_sha256, input_name, output_name, raw_ops = load_s2d4_model(model_path, frame)
    loader, image, features = D.open_image(D.BUNDLED_JOBS)
    mh, mw = frame.height // 4, frame.width // 4
    halo = sum(1 for op in raw_ops if op.kind == "dw")

    # Search optimal macro-tile shape (th, tw) minimizing tile count, then VTCM nbin.
    probe_ops, _ = lower_s2d4_ops(raw_ops, 64)
    best = None
    whole_grid = C.Grid(mw, mh)
    whole_ops, _ = lower_s2d4_ops(raw_ops, whole_grid.nj)
    if _s2d4_vtcm_layout(whole_ops, whole_grid) is not None:
        th, tw = mh, mw
    else:
        min_h = 2 * halo + 1 if mh > 2 * halo + 1 else mh
        min_w = 2 * halo + 1 if mw > 2 * halo + 1 else mw
        for cand_h in range(min_h, mh + 1):
            for cand_w in range(min_w, mw + 1):
                if (cand_h < mh and cand_h <= 2 * halo) or (cand_w < mw and cand_w <= 2 * halo):
                    continue
                g = C.Grid(cand_w, cand_h)
                if g.nbin > 140:
                    break
                l_ops, _ = lower_s2d4_ops(raw_ops, g.nj)
                if _s2d4_vtcm_layout(l_ops, g) is not None:
                    cnt = qcdsp._axis_tile_count(mh, cand_h, halo) * qcdsp._axis_tile_count(mw, cand_w, halo)
                    key = (cnt, g.nbin, -cand_h, -cand_w)
                    if best is None or key < best[0]:
                        best = (key, (cand_h, cand_w))
        if best is None:
            raise ValueError("cannot fit s2d4 model into CDSP VTCM")
        th, tw = best[1]
    del probe_ops

    grid = C.Grid(tw, th)
    ops, output_scale = lower_s2d4_ops(raw_ops, grid.nj)
    layout_info = _s2d4_vtcm_layout(ops, grid)
    assert layout_info is not None
    buf_a, buf_b, rscr, vtcm_end = layout_info
    vtcm_peak = vtcm_end - C.VTCM_FIRST

    tile_rows, tile_cols, tiles = qcdsp.build_tile_boxes(mh, mw, th, tw, halo)
    batch = min(batch_tiles, len(tiles), features.max_crops)

    res_top = C.RES_SPAN - C.XB_N
    res_cursor = C.RES_LO
    win_cursor = C._al(C.WIN_LO + 4096, 4096)
    fixed = {}
    par_at, vpar_at, npar_at = [], [], []
    pw_masks = grid.mask_bytes()[: grid.nj * 128]
    dw_masks = grid.mask_bytes()

    for op in ops:
        if op.kind == "pw":
            tiles_bytes = b"".join(
                C.pack(op.tiles_fp16[32 * o : 32 * o + 32, 32 * t : 32 * t + 32]).tobytes()
                for o in range(op.no)
                for t in range(op.nk)
            )
            param_img = tiles_bytes + C._packed_pairs(op.bias_fp32, op.cpo) + pw_masks
            param_img += bytes(-len(param_img) % 2048)
            align = 2048
        else:
            h_u32 = op.dw_fp16.view("<u2").astype("<u4")
            coef = np.zeros(((op.cpi * 9 + 31) // 32) * 32, "<u4")
            coef[: op.cpi * 9] = (h_u32[0::2] | (h_u32[1::2] << 16)).reshape(-1)
            param_img = coef.tobytes() + C._packed_pairs(op.bias_fp32, op.cpo) + dw_masks
            param_img += bytes(-len(param_img) % 128)
            align = 128
        npar = len(param_img) // 128
        vpar = C._al(res_cursor * 128, align) // 128
        if vpar + npar > res_top:
            raise ValueError("s2d4 resident parameters exceed blob region")
        res_cursor = vpar + npar
        dpar = C._al(win_cursor, 4096)
        fixed[dpar] = param_img
        win_cursor = dpar + len(param_img)
        par_at.append(dpar)
        vpar_at.append(vpar)
        npar_at.append(npar)

    in_slot_bytes = C._al(ops[0].cpi * grid.nbin * 128, 4096)
    out_slot_bytes = C._al(ops[-1].cpo * grid.nbin * 128, 4096)
    slot_pair_bytes = in_slot_bytes + out_slot_bytes
    io_base = C._al(win_cursor, 4096)
    max_win_batch = (features.win_hi - io_base) // slot_pair_bytes
    if max_win_batch < 1:
        raise ValueError("s2d4 single-tile I/O exceeds shared CDSP DDR window")
    if slot_pair_bytes > (features.win_hi - C.WIN_LO) // 2:
        max_win_batch = 1
    batch = min(batch, max_win_batch)
    stride = slot_pair_bytes if batch > 1 else 0
    window_end = io_base + batch * slot_pair_bytes

    in_offsets = tuple(io_base + k * (in_slot_bytes + out_slot_bytes) for k in range(batch))
    out_offsets = tuple(off + in_slot_bytes for off in in_offsets)

    vin, vout = (buf_b, buf_a) if (len(ops) % 2 == 0) else (buf_a, buf_b)
    rows = [
        C._words(
            C.KIND["load"], 0, 0, 0, 0, 0, 0, 0, 0,
            in_offsets[0], ops[0].cpi * grid.nbin, 0, 0, 0, vin,
        )
    ]
    for idx, op in enumerate(ops):
        if op.kind == "pw":
            rows.append(
                C._words(
                    C.KIND["pw"], op.cpi, op.cpo, op.nk, 1,
                    grid.nbin, grid.blk0, grid.nj, grid.ws,
                    par_at[idx], npar_at[idx], vin, vout, 0, vpar_at[idx],
                    op.lay, 0, 0, 0, 0, 0, rscr,
                )
            )
        else:
            rows.append(
                C._words(
                    C.KIND["dw"], op.cpi, op.cpo, 3, 1,
                    grid.nbin, grid.blk0, grid.nj4, grid.ws,
                    par_at[idx], npar_at[idx], vin, vout, 0, vpar_at[idx],
                    op.lay, 0, 0, 0, 0, 0, rscr,
                )
            )
        vin, vout = vout, vin
    rows.append(
        C._words(
            C.KIND["store"], 0, 0, 0, 0, 0, 0, 0, 0,
            out_offsets[0], ops[-1].cpo * grid.nbin, 0, 0, 0, vin,
        )
    )

    for crop_idx in range(batch):
        for raw_row in rows:
            replayed = C.replay_row(struct.unpack("<32I", raw_row), crop_idx, stride, features.win_hi)
            if not C.native_ok(
                replayed,
                s2_direct=0,
                pw_group=PW_GROUP,
                mheads=features.heads,
                resident=True,
                tiles=features.tiles,
                deep8=features.deep8,
                cbias=features.cbias,
                win_hi=features.win_hi,
            ):
                raise ValueError(f"s2d4 descriptor rejected by native_ok: {replayed}")

    job = C.Job("rs", first=0, end=len(rows), ops=[op.name for op in ops], stores=[output_name])
    job.vtcm_peak = vtcm_peak
    low_plan = C.Plan(
        mode="merged",
        jobs=[job],
        table=b"".join(rows),
        table_at=C.WIN_LO,
        fixed=fixed,
        where={input_name: in_offsets[0], output_name: out_offsets[0]},
        end=window_end,
        ops=list(ops),
        shape_of={input_name: (2 * ops[0].cpi, th, tw), output_name: (2 * ops[-1].cpo, th, tw)},
        max_crops=batch,
        crop_stride=stride,
    )
    return CompiledS2D4(
        model_sha256=model_sha256,
        input_name=input_name,
        output_name=output_name,
        frame=frame,
        macro_height=mh,
        macro_width=mw,
        ops=ops,
        output_scale=output_scale,
        halo=halo,
        tile_height=th,
        tile_width=tw,
        tile_rows=tile_rows,
        tile_cols=tile_cols,
        tiles=tiles,
        batch_tiles=batch,
        vtcm_peak=vtcm_end - C.VTCM_FIRST,
        resident_vectors=res_cursor - C.RES_LO,
        window_bytes=window_end - C.WIN_LO,
        in_offsets=in_offsets,
        out_offsets=out_offsets,
        loader=loader,
        image=image,
        features=features,
        plan=SimpleNamespace(plan=low_plan),
    )


def space_to_depth_4_dcr(tensor):
    _, c, h, w = tensor.shape
    return (
        tensor.reshape(1, c, h // 4, 4, w // 4, 4)
        .transpose(0, 3, 5, 1, 2, 4)
        .reshape(1, c * 16, h // 4, w // 4)
    )


def depth_to_space_8_crd(tensor):
    _, c, mh, mw = tensor.shape
    out_c = c // 64
    return np.ascontiguousarray(
        tensor.reshape(1, out_c, 8, 8, mh, mw)
        .transpose(0, 1, 4, 2, 5, 3)
        .reshape(1, out_c, mh * 8, mw * 8),
        dtype=qsr.FLOAT32,
    )


class _S2D4BatchStager:
    def __init__(self, compiled, grid, patches, layout_host=None, grid_idx=None):
        self.compiled = compiled
        self.grid = grid
        self.layout_host = layout_host
        self.grid_idx = grid_idx
        self.nwords = grid.nbin * 32
        self.encoded = []
        cpi_channels = 2 * compiled.ops[0].cpi
        for patch in patches:
            padded = np.zeros((cpi_channels, compiled.tile_height, compiled.tile_width), dtype=np.float16)
            padded[: patch.shape[0]] = patch.astype(np.float16)
            if layout_host is not None:
                packed = np.empty(cpi_channels * self.nwords, dtype=np.uint16)
                layout_host.grid_pack(
                    np.ascontiguousarray(padded).view(np.uint16),
                    cpi_channels,
                    grid_idx,
                    self.nwords,
                    packed,
                )
                self.encoded.append(memoryview(packed).cast("B"))
            else:
                self.encoded.append(grid.to_bytes(padded))
        self.outputs = [None] * len(patches)

    def stage(self, mem):
        for index, raw in enumerate(self.encoded):
            at = self.compiled.in_offsets[index]
            mem[at : at + len(raw)] = raw

    def read(self, get, index):
        cpo_channels = 2 * self.compiled.ops[-1].cpo
        nbytes = self.grid.tensor_bytes(cpo_channels)
        raw_bytes = get(self.compiled.out_offsets[index], nbytes)
        if self.layout_host is not None:
            raw16 = np.frombuffer(raw_bytes, dtype=np.uint16).copy()
            unpacked = np.empty(
                (cpo_channels, self.compiled.tile_height, self.compiled.tile_width), dtype=np.float32
            )
            stats = np.zeros(2, dtype=np.int32)
            stray, nonfinite = self.layout_host.grid_unpack(
                raw16, cpo_channels, self.grid_idx, self.nwords, unpacked, stats
            )
            if stray or nonfinite:
                return False
            self.outputs[index] = (
                unpacked[:192].astype(np.float64) / self.compiled.output_scale
            ).astype(np.float32)
            return True
        decoded, stray = self.grid.from_bytes(raw_bytes, cpo_channels)
        if stray or not np.isfinite(decoded).all():
            return False
        self.outputs[index] = (decoded[:192] / self.compiled.output_scale).astype(np.float32)
        return True


class _S2D4Request:
    def __init__(self, compiled, grid, patches, layout_host=None, grid_idx=None):
        self.sl = compiled
        self.count = len(patches)
        self.staged = _S2D4BatchStager(compiled, grid, patches, layout_host, grid_idx)
        self.timing = None
        self.marks = {}
        self._t0 = time.monotonic_ns()

    def restart(self):
        self.marks = {}
        self._t0 = time.monotonic_ns()

    def mark(self, name):
        now = time.monotonic_ns()
        self.marks[name] = (now - self._t0) / 1e6
        self._t0 = now


def execute_s2d4(compiled, input_tensor, *, on_device=False, warmup=0, repeats=1):
    cdsp.ensure_upstream_paths()
    from framenpu_cdsp import _layout_native
    from framenpu_cdsp import _mercury_common as C
    from framenpu_cdsp import mercury_device as D

    qsr.require_tensor(input_tensor, compiled.frame.input_shape, "input")
    grid = C.Grid(compiled.tile_width, compiled.tile_height)
    layout_host = _layout_native.bundled() if sys.platform == "linux" else None
    grid_idx = (
        np.ascontiguousarray(C._grid_index(grid.w, grid.h)[0], dtype=np.int32)
        if layout_host is not None
        else None
    )
    macro_out = np.empty((1, 192, compiled.macro_height, compiled.macro_width), dtype=qsr.FLOAT32)
    sim_holder = {}

    if on_device:
        lease = D.MercuryLease(
            compiled.loader, compiled.image, compiled.features, [compiled], resident=True
        )
    else:
        def make_sim(dispatch, **kwargs):
            dev = qcdsp._SimDevice(compiled, use_upstream_oracle=True)
            sim_holder["dev"] = dev
            return dev

        lease = D.MercuryLease(
            compiled.loader,
            compiled.image,
            compiled.features,
            [compiled],
            resident=True,
            device_factory=make_sim,
            lease_factory=qcdsp._DummyLease,
        )

    def run_pass():
        t0 = time.monotonic()
        macro_in = space_to_depth_4_dcr(input_tensor)
        pass_timings = []
        for start in range(0, len(compiled.tiles), compiled.batch_tiles):
            chunk = compiled.tiles[start : start + compiled.batch_tiles]
            patches = [
                macro_in[
                    0,
                    :,
                    box.crop_y : box.crop_y + compiled.tile_height,
                    box.crop_x : box.crop_x + compiled.tile_width,
                ]
                for box in chunk
            ]
            req = _S2D4Request(compiled, grid, patches, layout_host, grid_idx)
            lease.run_frame([req])
            pass_timings.append(req.timing)
            for box, tile_out in zip(chunk, req.staged.outputs):
                macro_out[0, :, box.out_y0 : box.out_y1, box.out_x0 : box.out_x1] = tile_out[
                    :, box.local_y0 : box.local_y1, box.local_x0 : box.local_x1
                ]
        upscaled_pass = depth_to_space_8_crd(macro_out)
        return upscaled_pass, pass_timings, (time.monotonic() - t0) * 1000.0

    measured_walls, measured_dsp, timings, upscaled = [], [], [], None
    with contextlib.closing(lease):
        for _ in range(warmup):
            run_pass()
        for _ in range(repeats):
            upscaled, timings, wall = run_pass()
            measured_walls.append(wall)
            measured_dsp.append(sum(item["body_ms"] for item in timings))
        lease.idle()

    if not on_device:
        dev = sim_holder["dev"]
        restored = bytearray(dev._transport.memory)
        restored[C.BLOB_FLAG : C.BLOB_FLAG + 4] = bytes(4)
        if any(restored):
            raise RuntimeError("simulated CDSP arena was not restored cleanly on close")

    qsr.require_tensor(upscaled, compiled.frame.output_shape, "s2d4 upscaled output")
    mid = len(measured_walls) // 2
    report = {
        "mode": "device" if on_device else "simulate",
        "native_layout": layout_host is not None,
        "model_sha256": compiled.model_sha256,
        "image_sha256": compiled.features.sha256,
        "frame_shape": list(compiled.frame.input_shape),
        "macro_shape": [1, 48, compiled.macro_height, compiled.macro_width],
        "output_shape": list(compiled.frame.output_shape),
        "tile_shape": [compiled.tile_height, compiled.tile_width],
        "tile_grid": [compiled.tile_rows, compiled.tile_cols],
        "tiles": len(compiled.tiles),
        "batch_tiles": compiled.batch_tiles,
        "requests": len(timings),
        "warmup": warmup,
        "repeats": repeats,
        "params_copied_requests": sum(1 for item in timings if item.get("params_copied")),
        "dsp_body_ms_total": round(sorted(measured_dsp)[mid], 3),
        "dsp_body_ms_max_request": round(max(item["body_ms"] for item in timings), 3),
        "frame_wall_ms_median": round(sorted(measured_walls)[mid], 3),
        "upscaled_sha256": hashlib.sha256(upscaled.tobytes()).hexdigest(),
    }
    return upscaled, report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    exp = sub.add_parser("export-template", help="write a portable s2d4 2x ONNX model")
    exp.add_argument("--output", type=Path, required=True)
    exp.add_argument("--mid-channels", type=int, default=32, choices=(32, 64))
    exp.add_argument("--blocks", type=int, default=2)
    qsr.add_frame_arguments(exp)

    pln = sub.add_parser("plan", help="validate s2d4 ONNX model and show CDSP RS_TILES plan")
    pln.add_argument("--model", type=Path, required=True)
    pln.add_argument("--batch-tiles", type=int, default=DEFAULT_BATCH_TILES)
    qsr.add_frame_arguments(pln)

    for name in ("simulate", "run"):
        cmd = sub.add_parser(name, help=f"{name} s2d4 2x model on CDSP")
        if name == "run":
            cmd.add_argument("--run-on-device", action="store_true", required=True)
        cmd.add_argument("--model", type=Path, required=True)
        cmd.add_argument("--input", type=Path, required=True)
        cmd.add_argument("--output", type=Path, required=True)
        cmd.add_argument("--report", type=Path, default=None)
        cmd.add_argument("--batch-tiles", type=int, default=DEFAULT_BATCH_TILES)
        cmd.add_argument("--warmup", type=int, default=0)
        cmd.add_argument("--repeats", type=int, default=1)
        qsr.add_frame_arguments(cmd)

    args = parser.parse_args(argv)
    try:
        frame = qsr.Frame(args.width, args.height)
        if args.command == "export-template":
            build_template_onnx(
                args.output, frame, mid_channels=args.mid_channels, blocks=args.blocks
            )
            print(f"Exported s2d4 template: {args.output}")
            return 0
        compiled = compile_s2d4(args.model, frame, batch_tiles=args.batch_tiles)
        if args.command == "plan":
            print(
                json.dumps(
                    {
                        "model_sha256": compiled.model_sha256,
                        "macro_shape": [1, 48, compiled.macro_height, compiled.macro_width],
                        "tile_shape": [compiled.tile_height, compiled.tile_width],
                        "tile_grid": [compiled.tile_rows, compiled.tile_cols],
                        "tiles": len(compiled.tiles),
                        "batch_tiles": compiled.batch_tiles,
                        "requests": math.ceil(len(compiled.tiles) / compiled.batch_tiles),
                        "vtcm_peak_vectors": compiled.vtcm_peak,
                        "resident_param_vectors": compiled.resident_vectors,
                        "window_bytes": compiled.window_bytes,
                        "ops": [
                            {"name": op.name, "kind": op.kind, "cpi": op.cpi, "cpo": op.cpo, "lay": op.lay}
                            for op in compiled.ops
                        ],
                    },
                    indent=2,
                )
            )
            return 0

        for target in (args.output, args.report):
            if target is not None and target.exists():
                raise ValueError(f"refusing to overwrite existing file: {target}")
        inp = qsr.load_tensor(args.input, frame.input_shape)
        if args.command == "run":
            status = cdsp.probe(require_qcom=True, require_hmx_mem=True)
            if status:
                return status
            from framenpu_cdsp import DeviceBusy, FrameNPUError, RecoveryRequired

            try:
                out, report = execute_s2d4(
                    compiled, inp, on_device=True, warmup=args.warmup, repeats=args.repeats
                )
            except DeviceBusy as error:
                print(f"BUSY CDSP: {error}", file=sys.stderr)
                return 1
            except (RecoveryRequired, FrameNPUError) as error:
                print(f"FAIL CDSP: {error}", file=sys.stderr)
                return 1
        else:
            out, report = execute_s2d4(
                compiled, inp, on_device=False, warmup=args.warmup, repeats=args.repeats
            )

        qcdsp._save_new_npy(args.output, out)
        if args.report is not None:
            with args.report.open("xt", encoding="utf-8") as stream:
                stream.write(json.dumps(report, indent=2) + "\n")
        print(
            f"S2D4 {report['mode']}: {args.output} "
            f"({report['tiles']} tiles in {report['requests']} requests, "
            f"DSP {report['dsp_body_ms_total']} ms)"
        )
        return 0
    except (OSError, ValueError) as error:
        print(f"{args.command}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
