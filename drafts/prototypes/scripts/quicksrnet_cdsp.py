"""Plan, simulate, or execute a split QuickSRNet trunk on the stock Steam Frame CDSP."""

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

from scripts import quicksrnet_conformance as qsr
from scripts import steamframe_cdsp as cdsp

FP16_MAX = 65504.0
KIND_P3 = 8
PW_GROUP = 8
DEFAULT_BATCH_TILES = 2


@dataclass(frozen=True)
class ConvLayer:
    name: str
    weight: np.ndarray
    bias: np.ndarray
    clip_max: float | None

    @property
    def cin(self):
        return int(self.weight.shape[1])

    @property
    def cout(self):
        return int(self.weight.shape[0])


@dataclass(frozen=True)
class ScaledLayer:
    name: str
    cpi: int
    cpo: int
    nk: int
    no: int
    clip: int
    tiles_fp16: np.ndarray
    bias_fp32: np.ndarray


@dataclass(frozen=True)
class TileBox:
    crop_y: int
    crop_x: int
    out_y0: int
    out_y1: int
    out_x0: int
    out_x1: int
    local_y0: int
    local_y1: int
    local_x0: int
    local_x1: int


@dataclass
class CompiledTrunk:
    trunk_sha256: str
    input_name: str
    output_name: str
    frame: qsr.Frame
    layers: tuple[ScaledLayer, ...]
    output_scale: float
    tile_height: int
    tile_width: int
    tile_rows: int
    tile_cols: int
    tiles: tuple[TileBox, ...]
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
    tag: tuple[int, int, int, int] = field(default_factory=lambda: _nonzero_tag())
    crop_ms: float = 0.0


def _nonzero_tag():
    words = (0, 0, 0, 0)
    while not words[0]:
        words = struct.unpack("<4I", secrets.token_bytes(16))
    return words


def _scalar_float(graph, name, label):
    tensor = graph.tensor(name)
    if tensor.dtype != 1 or tensor.count != 1:
        raise ValueError(f"{label} {name!r} must be a scalar float32 constant")
    (value,) = struct.unpack("<f", tensor.data)
    return float(value)


def load_trunk(trunk_path, frame):
    cdsp.ensure_upstream_paths()
    from framenpu import onnx_graph
    from framenpu.errors import InvalidModel

    payload = trunk_path.read_bytes()
    try:
        graph = onnx_graph.parse(payload)
    except InvalidModel as error:
        raise ValueError(f"invalid ONNX trunk: {error}") from error

    if len(graph.inputs) != 1 or len(graph.outputs) != 1:
        raise ValueError("trunk must have exactly one input and one output")
    inp, out = graph.inputs[0], graph.outputs[0]
    expected_out = (1, 12, frame.height, frame.width)
    if inp.elem_type != onnx_graph.FLOAT or inp.shape != frame.input_shape:
        raise ValueError(f"trunk input {inp.name!r}: expected float32 {frame.input_shape}, got {inp.shape}")
    if out.elem_type != onnx_graph.FLOAT or out.shape != expected_out:
        raise ValueError(f"trunk output {out.name!r}: expected float32 {expected_out}, got {out.shape}")

    ops = [node for node in graph.nodes if node.op_type != "Constant"]
    if not ops:
        raise ValueError("trunk contains no Conv operators")
    for node in ops:
        if node.op_type not in {"Conv", "Clip"}:
            raise ValueError(f"unsupported trunk operator: {node.op_type}")

    by_input = {}
    for index, node in enumerate(ops):
        if not node.inputs or not node.inputs[0]:
            raise ValueError(f"node {node.name or node.op_type!r} is missing its data input")
        src = node.inputs[0]
        if src in by_input:
            raise ValueError(f"branching trunk graphs are unsupported at tensor {src!r}")
        by_input[src] = (index, node)

    visited = set()
    layers = []
    cursor = inp.name
    expected_cin = 3
    while cursor != out.name:
        if cursor not in by_input:
            raise ValueError(f"disconnected trunk tensor {cursor!r} before output {out.name!r}")
        index, node = by_input[cursor]
        visited.add(index)
        if node.op_type != "Conv":
            raise ValueError(f"expected Conv consuming {cursor!r}, got {node.op_type}")
        if not 2 <= len(node.inputs) <= 3 or len(node.outputs) != 1:
            raise ValueError(f"Conv {node.name!r} must have 2..3 inputs and 1 output")
        allowed = {"dilations", "group", "kernel_shape", "pads", "strides", "auto_pad"}
        unknown = set(node.attrs) - allowed
        if unknown:
            raise ValueError(f"Conv {node.name!r} has unsupported attributes: {sorted(unknown)}")
        auto_pad = node.attrs.get("auto_pad", b"NOTSET")
        if auto_pad not in (b"", b"NOTSET"):
            raise ValueError(f"Conv {node.name!r} auto_pad={auto_pad!r} is unsupported")
        if tuple(node.attrs.get("dilations", (1, 1))) != (1, 1):
            raise ValueError(f"Conv {node.name!r} must use dilations=(1, 1)")
        if node.attrs.get("group", 1) != 1:
            raise ValueError(f"Conv {node.name!r} must use group=1")
        if tuple(node.attrs.get("strides", (1, 1))) != (1, 1):
            raise ValueError(f"Conv {node.name!r} must use strides=(1, 1)")
        if tuple(node.attrs.get("pads", ())) != (1, 1, 1, 1):
            raise ValueError(f"Conv {node.name!r} must use explicit pads=(1, 1, 1, 1)")
        if "kernel_shape" in node.attrs and tuple(node.attrs["kernel_shape"]) != (3, 3):
            raise ValueError(f"Conv {node.name!r} must use kernel_shape=(3, 3)")

        try:
            w_tensor = graph.tensor(node.inputs[1])
        except InvalidModel as error:
            raise ValueError(f"Conv {node.name!r} weights must be constant: {error}") from error
        if w_tensor.dtype != onnx_graph.FLOAT or len(w_tensor.dims) != 4 or w_tensor.dims[2:] != (3, 3):
            raise ValueError(f"Conv {node.name!r} weights must be float32 [Cout, Cin, 3, 3]")
        cout, cin = w_tensor.dims[0], w_tensor.dims[1]
        if cin != expected_cin or not 1 <= cout <= 64:
            raise ValueError(
                f"Conv {node.name!r} channels ({cin} -> {cout}) do not match supported chain ({expected_cin} -> 1..64)"
            )
        weight = w_tensor.array()
        if len(node.inputs) == 3 and node.inputs[2]:
            try:
                b_tensor = graph.tensor(node.inputs[2])
            except InvalidModel as error:
                raise ValueError(f"Conv {node.name!r} bias must be constant: {error}") from error
            if b_tensor.dtype != onnx_graph.FLOAT or b_tensor.dims != (cout,):
                raise ValueError(f"Conv {node.name!r} bias must be float32 [{cout}]")
            bias = b_tensor.array()
        else:
            bias = np.zeros(cout, dtype=np.float32)
        if not np.isfinite(weight).all() or not np.isfinite(bias).all():
            raise ValueError(f"Conv {node.name!r} contains nonfinite parameters")

        cursor = node.outputs[0]
        clip_max = None
        if cursor != out.name and cursor in by_input and by_input[cursor][1].op_type == "Clip":
            clip_index, clip_node = by_input[cursor]
            visited.add(clip_index)
            if not 1 <= len(clip_node.inputs) <= 3 or len(clip_node.outputs) != 1:
                raise ValueError(f"Clip {clip_node.name!r} must have 1..3 inputs and 1 output")
            if set(clip_node.attrs) - {"min", "max"}:
                raise ValueError(f"Clip {clip_node.name!r} has unsupported attributes")
            try:
                cmin = (
                    _scalar_float(graph, clip_node.inputs[1], "Clip min")
                    if len(clip_node.inputs) >= 2 and clip_node.inputs[1]
                    else clip_node.attrs.get("min")
                )
                cmax = (
                    _scalar_float(graph, clip_node.inputs[2], "Clip max")
                    if len(clip_node.inputs) == 3 and clip_node.inputs[2]
                    else clip_node.attrs.get("max")
                )
            except InvalidModel as error:
                raise ValueError(f"Clip {clip_node.name!r} bounds must be constant: {error}") from error
            if cmin != 0.0 or cmax is None or not math.isfinite(cmax) or cmax <= 0.0:
                raise ValueError(
                    f"Clip {clip_node.name!r}: resident HMX kernel requires Clip(0, max) with finite positive max, got ({cmin}, {cmax})"
                )
            clip_max = float(cmax)
            cursor = clip_node.outputs[0]

        layers.append(ConvLayer(node.name or f"conv_{len(layers)}", weight, bias, clip_max))
        expected_cin = cout

    if len(visited) != len(ops):
        raise ValueError("trunk contains unused or out-of-chain operator nodes")
    if expected_cin != 12:
        raise ValueError(f"final Conv must produce 12 channels, got {expected_cin}")
    return graph.sha256, inp.name, out.name, tuple(layers)


def scale_layers(layers):
    scaled = []
    prev_scale = 1.0
    for layer in layers:
        next_scale = 6.0 / layer.clip_max if layer.clip_max is not None else prev_scale
        w_scaled = layer.weight.astype(np.float64) * (next_scale / prev_scale)
        b_scaled = layer.bias.astype(np.float64) * next_scale
        if np.max(np.abs(w_scaled)) > FP16_MAX or np.max(np.abs(b_scaled)) > FP16_MAX:
            raise ValueError(f"layer {layer.name!r} scaled parameters exceed FP16 range")

        cin_pad = layer.cin + (layer.cin & 1)
        cout_pad = layer.cout + (layer.cout & 1)
        cpi, cpo = cin_pad // 2, cout_pad // 2
        nk, no = (9 * cpi + 15) >> 4, (cpo + 15) >> 4

        tap_major = np.zeros((cout_pad, 9, cin_pad), dtype=np.float64)
        tap_major[: layer.cout, :, : layer.cin] = w_scaled.reshape(layer.cout, layer.cin, 9).transpose(0, 2, 1)
        mat16 = tap_major.reshape(cout_pad, 9 * cin_pad).astype(np.float16)
        padded = np.zeros((no * 32, nk * 32), dtype=np.float16)
        padded[:cout_pad, : 9 * cin_pad] = mat16

        bias_pad = np.zeros(cout_pad, dtype=np.float32)
        bias_pad[: layer.cout] = b_scaled.astype(np.float32)
        scaled.append(
            ScaledLayer(
                name=layer.name,
                cpi=cpi,
                cpo=cpo,
                nk=nk,
                no=no,
                clip=int(layer.clip_max is not None),
                tiles_fp16=padded,
                bias_fp32=bias_pad,
            )
        )
        prev_scale = next_scale
    return tuple(scaled), prev_scale


def tile_axis(length, patch, halo):
    if not 1 <= patch <= length:
        raise ValueError(f"tile size {patch} must be in 1..{length}")
    if patch == length:
        return [(0, 0, length, 0, length)]
    if patch <= 2 * halo:
        raise ValueError(
            f"tile size {patch} must exceed 2 * halo ({2 * halo}) when tiling {length} pixels"
        )
    spans = [(0, 0, patch - halo, 0, patch - halo)]
    cursor = patch - halo
    step = patch - 2 * halo
    while cursor + (patch - halo) < length:
        crop = cursor - halo
        spans.append((crop, cursor, cursor + step, halo, patch - halo))
        cursor += step
    crop = length - patch
    spans.append((crop, cursor, length, cursor - crop, patch))
    return spans


def build_tile_boxes(height, width, tile_height, tile_width, halo):
    y_spans = tile_axis(height, tile_height, halo)
    x_spans = tile_axis(width, tile_width, halo)
    boxes = [
        TileBox(cy, cx, oy0, oy1, ox0, ox1, ly0, ly1, lx0, lx1)
        for cy, oy0, oy1, ly0, ly1 in y_spans
        for cx, ox0, ox1, lx0, lx1 in x_spans
    ]
    return len(y_spans), len(x_spans), tuple(boxes)


def _axis_tile_count(length, patch, halo):
    if patch == length:
        return 1
    step = patch - 2 * halo
    return max(2, (length - 2 * halo + step - 1) // step)


def _tile_metrics(height, width, th, tw, max_pairs, max_scratch, halo):
    cdsp.ensure_upstream_paths()
    from framenpu_cdsp import _mercury_common as C

    if not (1 <= th <= height and 1 <= tw <= width):
        return None
    if (th < height and th <= 2 * halo) or (tw < width and tw <= 2 * halo):
        return None
    grid = C.Grid(tw, th)
    if max_pairs + grid.nj > C.XB_N:
        return None
    buf_vecs = max_pairs * grid.nbin
    scr = C._al((16 + 2 * buf_vecs) * 128, 2048) // 128
    vtcm_end = scr + max_scratch
    if vtcm_end > C.SPAN:
        return None
    rows = _axis_tile_count(height, th, halo)
    cols = _axis_tile_count(width, tw, halo)
    return rows * cols, grid.nbin, vtcm_end


def choose_tile_shape(frame, layers, *, tile_height=None, tile_width=None):
    halo = len(layers)
    max_pairs = max([layers[0].cpi] + [layer.cpo for layer in layers])
    max_scratch = max(PW_GROUP * (layer.nk + layer.no) * 16 for layer in layers)

    if (tile_height is None) != (tile_width is None):
        raise ValueError("specify both --tile-width and --tile-height or neither")
    if tile_height is not None:
        metrics = _tile_metrics(
            frame.height, frame.width, tile_height, tile_width, max_pairs, max_scratch, halo
        )
        if metrics is None:
            raise ValueError(
                f"tile {tile_width}x{tile_height} exceeds CDSP VTCM/bias bounds or halo requirements"
            )
        return tile_height, tile_width

    whole = _tile_metrics(
        frame.height, frame.width, frame.height, frame.width, max_pairs, max_scratch, halo
    )
    if whole is not None:
        return frame.height, frame.width

    best = None
    max_h = min(frame.height, 512)
    min_h = 2 * halo + 1 if frame.height > 2 * halo + 1 else frame.height
    min_w = 2 * halo + 1 if frame.width > 2 * halo + 1 else frame.width
    for th in range(min_h, max_h + 1):
        if th * (min_w + 2) > 32 * 512:
            break
        tw_cap = min(frame.width, (32 * 512) // th)
        if tw_cap < min_w:
            continue
        # Scan a full 32-word alignment period from the upper width bound so g0 wrap-around
        # cannot hide a slightly narrower or wider valid Grid, then check exact column steps.
        candidates = set()
        upper_valid = None
        for tw in range(tw_cap, min_w - 1, -1):
            if _tile_metrics(frame.height, frame.width, th, tw, max_pairs, max_scratch, halo) is not None:
                upper_valid = tw
                break
        if upper_valid is None:
            continue
        for tw in range(upper_valid, max(min_w - 1, upper_valid - 32), -1):
            candidates.add(tw)
        cols_min = _axis_tile_count(frame.width, upper_valid, halo)
        if cols_min > 1:
            needed = 2 * halo + math.ceil((frame.width - 2 * halo) / cols_min)
            for tw in range(max(min_w, needed), min(upper_valid, needed + 32) + 1):
                candidates.add(tw)
        for tw in candidates:
            metrics = _tile_metrics(frame.height, frame.width, th, tw, max_pairs, max_scratch, halo)
            if metrics is not None:
                key = (metrics[0], metrics[1], -th, -tw)
                if best is None or key < best[0]:
                    best = (key, (th, tw))
    if best is None:
        raise ValueError(f"cannot fit {frame.width}x{frame.height} trunk into CDSP VTCM bounds")
    return best[1]


def compile_trunk(trunk_path, frame, *, tile_height=None, tile_width=None, batch_tiles=DEFAULT_BATCH_TILES):
    cdsp.ensure_upstream_paths()
    from framenpu_cdsp import _mercury_common as C
    from framenpu_cdsp import mercury_device as D

    if batch_tiles < 1:
        raise ValueError("batch_tiles must be positive")

    trunk_sha256, input_name, output_name, raw_layers = load_trunk(trunk_path, frame)
    layers, output_scale = scale_layers(raw_layers)
    loader, image, features = D.open_image(D.BUNDLED_JOBS)
    if not (features.heads and features.resident and features.cbias):
        raise ValueError("bundled CDSP image lacks resident 3x3 HMX / packed-bias support")

    th, tw = choose_tile_shape(frame, layers, tile_height=tile_height, tile_width=tile_width)
    tile_rows, tile_cols, tiles = build_tile_boxes(frame.height, frame.width, th, tw, len(layers))
    batch = min(batch_tiles, len(tiles), features.max_crops)
    grid = C.Grid(tw, th)

    max_pairs = max([layers[0].cpi] + [layer.cpo for layer in layers])
    buf_vecs = max_pairs * grid.nbin
    buf_a = 16
    buf_b = buf_a + buf_vecs
    rscr = C._al((buf_b + buf_vecs) * 128, 2048) // 128
    max_scratch = max(PW_GROUP * (layer.nk + layer.no) * 16 for layer in layers)
    vtcm_peak = rscr + max_scratch - C.VTCM_FIRST
    if rscr + max_scratch > C.SPAN:
        raise ValueError("VTCM plan exceeds borrowed scratch span")

    res_top = C.RES_SPAN - C.XB_N
    res_cursor = C.RES_LO
    win_cursor = C._al(C.WIN_LO + 4096, 4096)
    fixed = {}
    par_at = []
    vpar_at = []
    npar_at = []
    masks = grid.mask_bytes()[: grid.nj * 128]

    for layer in layers:
        tiles_bytes = b"".join(
            C.pack(layer.tiles_fp16[32 * o : 32 * o + 32, 32 * t : 32 * t + 32]).tobytes()
            for o in range(layer.no)
            for t in range(layer.nk)
        )
        param_image = tiles_bytes + C._packed_pairs(layer.bias_fp32, layer.cpo) + masks
        param_image += bytes(-len(param_image) % 2048)
        npar = len(param_image) // 128

        vpar = C._al(res_cursor * 128, 2048) // 128
        if vpar + npar > res_top:
            raise ValueError("resident parameter images exceed CDSP blob span")
        res_cursor = vpar + npar

        dpar = C._al(win_cursor, 4096)
        fixed[dpar] = param_image
        win_cursor = dpar + len(param_image)

        par_at.append(dpar)
        vpar_at.append(vpar)
        npar_at.append(npar)

    in_slot_bytes = C._al(layers[0].cpi * grid.nbin * 128, 4096)
    out_slot_bytes = C._al(layers[-1].cpo * grid.nbin * 128, 4096)
    io_base = C._al(win_cursor, 4096)
    stride = in_slot_bytes + out_slot_bytes if batch > 1 else 0
    window_end = io_base + batch * (in_slot_bytes + out_slot_bytes)
    if window_end > features.win_hi:
        raise ValueError(f"window plan ends at {window_end:#x} past {features.win_hi:#x}")
    if batch > 1 and stride > (features.win_hi - C.WIN_LO) // 2:
        raise ValueError("crop stride exceeds CDSP replay limit")

    in_offsets = tuple(io_base + k * (in_slot_bytes + out_slot_bytes) for k in range(batch))
    out_offsets = tuple(off + in_slot_bytes for off in in_offsets)

    rows = [
        C._words(
            C.KIND["load"], 0, 0, 0, 0, 0, 0, 0, 0,
            in_offsets[0], layers[0].cpi * grid.nbin, 0, 0, 0, buf_a,
        )
    ]
    vin, vout = buf_a, buf_b
    for index, layer in enumerate(layers):
        rows.append(
            C._words(
                KIND_P3,
                layer.cpi,
                layer.cpo,
                layer.nk,
                layer.clip,
                grid.nbin,
                grid.blk0,
                grid.nj,
                grid.ws,
                par_at[index],
                npar_at[index],
                vin,
                vout,
                0,
                vpar_at[index],
                0, 0, 0, 0, 0, 0,
                rscr,
            )
        )
        vin, vout = vout, vin
    rows.append(
        C._words(
            C.KIND["store"], 0, 0, 0, 0, 0, 0, 0, 0,
            out_offsets[0], layers[-1].cpo * grid.nbin, 0, 0, 0, vin,
        )
    )
    if len(rows) > 160:
        raise ValueError("trunk exceeds 160 CDSP descriptors")

    for crop_idx in range(batch):
        for raw_row in rows:
            unpacked = struct.unpack("<32I", raw_row)
            replayed = C.replay_row(unpacked, crop_idx, stride, features.win_hi)
            ok = C.native_ok(
                replayed,
                s2_direct=0,
                pw_group=PW_GROUP,
                mheads=features.heads,
                resident=True,
                tiles=features.tiles,
                deep8=features.deep8,
                cbias=features.cbias,
                win_hi=features.win_hi,
            )
            if not ok:
                raise ValueError("emitted CDSP descriptor failed native bounds validation")

    table = b"".join(rows)
    job = C.Job("rs", first=0, end=len(rows), ops=[layer.name for layer in layers], stores=[output_name])
    job.vtcm_peak = vtcm_peak
    low_plan = C.Plan(
        mode="merged",
        jobs=[job],
        table=table,
        table_at=C.WIN_LO,
        fixed=fixed,
        where={input_name: in_offsets[0], output_name: out_offsets[0]},
        end=window_end,
        ops=list(layers),
        shape_of={
            input_name: (2 * layers[0].cpi, th, tw),
            output_name: (2 * layers[-1].cpo, th, tw),
        },
        max_crops=batch,
        crop_stride=stride,
    )
    return CompiledTrunk(
        trunk_sha256=trunk_sha256,
        input_name=input_name,
        output_name=output_name,
        frame=frame,
        layers=layers,
        output_scale=output_scale,
        tile_height=th,
        tile_width=tw,
        tile_rows=tile_rows,
        tile_cols=tile_cols,
        tiles=tiles,
        batch_tiles=batch,
        vtcm_peak=vtcm_peak,
        resident_vectors=res_cursor - C.RES_LO,
        window_bytes=window_end - C.WIN_LO,
        in_offsets=in_offsets,
        out_offsets=out_offsets,
        loader=loader,
        image=image,
        features=features,
        plan=SimpleNamespace(plan=low_plan),
    )


class _TileBatchStager:
    def __init__(self, compiled, grid, patches, layout_host=None, grid_idx=None):
        self.compiled = compiled
        self.grid = grid
        self.layout_host = layout_host
        self.grid_idx = grid_idx
        self.nwords = grid.nbin * 32
        self.encoded = []
        cpi_channels = 2 * compiled.layers[0].cpi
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
        cpo_channels = 2 * self.compiled.layers[-1].cpo
        nbytes = self.grid.tensor_bytes(cpo_channels)
        raw_bytes = get(self.compiled.out_offsets[index], nbytes)
        if self.layout_host is not None:
            raw16 = np.frombuffer(raw_bytes, dtype=np.uint16).copy()
            unpacked = np.empty((cpo_channels, self.compiled.tile_height, self.compiled.tile_width), dtype=np.float32)
            stats = np.zeros(2, dtype=np.int32)
            stray, nonfinite = self.layout_host.grid_unpack(
                raw16, cpo_channels, self.grid_idx, self.nwords, unpacked, stats
            )
            if stray or nonfinite:
                return False
            self.outputs[index] = (unpacked[:12].astype(np.float64) / self.compiled.output_scale).astype(
                np.float32
            )
            return True
        decoded, stray = self.grid.from_bytes(raw_bytes, cpo_channels)
        if stray or not np.isfinite(decoded).all():
            return False
        self.outputs[index] = (decoded[:12] / self.compiled.output_scale).astype(np.float32)
        return True


class _PreparedRequest:
    def __init__(self, compiled, grid, patches, layout_host=None, grid_idx=None):
        self.sl = compiled
        self.count = len(patches)
        self.staged = _TileBatchStager(compiled, grid, patches, layout_host, grid_idx)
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


def _unpack_tile_32(raw):
    return np.frombuffer(raw, "<f2").reshape(16, 32, 2).transpose(0, 2, 1).reshape(32, 32).astype(np.float64)


def _simulate_fast(plan, window, *, crops, resident, load, win_hi):
    from framenpu_cdsp import _mercury_common as C

    def vecs(off, count):
        rel = off - C.WIN_LO
        return np.frombuffer(bytes(window[rel : rel + 128 * count]), "<f2").reshape(count, 32, 2)

    def put(off, data):
        rel = off - C.WIN_LO
        window[rel : rel + len(data)] = data

    job = plan.jobs[0]
    tab = np.frombuffer(
        bytes(window[plan.table_at - C.WIN_LO : plan.table_at - C.WIN_LO + len(plan.table)]),
        "<u4",
    ).reshape(-1, 32)
    vt = resident
    vt[: C.SPAN] = np.nan
    xb = C.RES_SPAN - C.XB_N

    for crop_idx in range(crops):
        for raw_row in tab[job.first : job.end]:
            row = C.replay_row(raw_row, crop_idx, plan.crop_stride, win_hi) if crop_idx else raw_row
            if not C.native_ok(
                row,
                s2_direct=0,
                pw_group=PW_GROUP,
                mheads=True,
                resident=True,
                tiles=True,
                deep8=True,
                cbias=True,
                win_hi=win_hi,
            ):
                raise ValueError("invalid resident CDSP descriptor")
            kind, cpi, cpo, k, clip, nb, blk0, nj, ws, dpar, npar, vin, vout, vres, vpar = (
                int(x) for x in row[:15]
            )
            if kind == 3:
                vt[vpar : vpar + npar] = vecs(dpar, npar)
                continue
            if kind == 4:
                put(dpar, vt[vpar : vpar + npar].tobytes())
                continue
            if kind != KIND_P3 or vres != 0:
                raise ValueError(f"unexpected QuickSRNet descriptor kind={kind}")
            if not int(row[21]) or (load and crop_idx == 0):
                vt[vpar : vpar + npar] = vecs(dpar, npar)

            no = (cpo + 15) >> 4
            base = vpar + no * k * 16
            nwv = -(-cpo // 32)
            packed_words = vt[base : base + nwv].view("<u4").reshape(-1)[:cpo]
            masks = vt[base + nwv : base + nwv + nj].copy()
            vt[xb : xb + cpo] = np.repeat(packed_words[:, None], 32, 1).view("<f2").reshape(cpo, 32, 2)
            vt[xb + cpo : xb + cpo + nj] = masks

            vt[vout : vout + cpo * nb] = 0
            raw_weights = vt[vpar : vpar + no * k * 16].tobytes()
            a_mat = np.block(
                [
                    [_unpack_tile_32(raw_weights[2048 * (o * k + t) : 2048 * (o * k + t + 1)]) for t in range(k)]
                    for o in range(no)
                ]
            )
            words = vt.reshape(-1, 2)
            b_blocks = np.zeros((nj, k * 32, 32), dtype=np.float64)
            for t in range(9):
                off = (t // 3 - 1) * ws + t % 3 - 1
                for q in range(cpi):
                    p = t * cpi + q
                    start = 32 * (vin + q * nb + blk0) + off
                    b_blocks[:, 2 * p : 2 * p + 2, :] = (
                        words[start : start + 32 * nj]
                        .reshape(nj, 32, 2)
                        .astype(np.float64)
                        .transpose(0, 2, 1)
                    )
            acc = (
                np.matmul(a_mat, b_blocks)
                .astype(np.float16)[:, : 2 * cpo, :]
                .reshape(nj, cpo, 2, 32)
                .transpose(0, 1, 3, 2)
            )
            bias_vec = vt[xb : xb + cpo].astype(np.float64)[None, :, :, :]
            vals = (acc.astype(np.float64) + bias_vec).astype(np.float16)
            if clip:
                vals = np.clip(vals, 0, 6).astype(np.float16)
            mask_bool = (vt[xb + cpo : xb + cpo + nj].view("<u4").reshape(nj, 32) != 0)[:, None, :, None]
            masked = np.where(mask_bool, vals, np.float16(0))
            dst_plane = vt[vout : vout + cpo * nb].reshape(cpo, nb, 32, 2)
            dst_plane[:, blk0 : blk0 + nj, :, :] = masked.transpose(1, 0, 2, 3)


class _DummyLease:
    def close(self):
        pass


class _DummyPower:
    def abandon(self):
        pass


class _SimDevice:
    claim_timeout = 1.0

    def __init__(self, compiled, *, use_upstream_oracle=False):
        from framenpu_cdsp import _mercury_common as C
        from framenpu_cdsp.profile import PROFILE
        from framenpu_cdsp.resident import SSR

        self.compiled = compiled
        self.use_upstream_oracle = use_upstream_oracle
        self._C = C
        self._PROFILE = PROFILE
        self._SSR = SSR
        mem = bytearray(PROFILE.size)
        struct.pack_into("<I", mem, C.BLOB_FLAG, 1)
        self._transport = SimpleNamespace(
            memory=mem,
            poisoned=False,
            claim=self._claim,
            release_unsubmitted=self._release,
            get=lambda off: struct.unpack_from("<I", mem, off)[0],
            put=lambda off, val: struct.pack_into("<I", mem, off, val),
        )
        self.claimed = False
        self.closed = False
        self.vt = None
        self.tags = {}
        self.copied = []

    def _claim(self, timeout):
        if self.claimed:
            raise RuntimeError("overlapping CDSP gate claim")
        self.claimed = True

    def _release(self):
        self.claimed = False

    def __enter__(self):
        return self

    def close(self):
        self.closed = True

    def _hold_power(self):
        return _DummyPower()

    def _release_power(self, power):
        pass

    def _workers(self):
        rows = []
        for idx in range(3):
            row = [0] * 16
            row[0], row[1], row[7], row[8] = 1, idx, self._SSR[idx], 0x87000000
            rows.append(tuple(row))
        return tuple(rows)

    def _submit(self, job, data, *, opcode, params, output_size, _prepare, _completion_validator, **kwargs):
        from framenpu_cdsp import mercury_device as D
        from framenpu_cdsp.errors import RecoveryRequired

        C = self._C
        self._claim(1.0)
        saved = None
        try:
            _prepare(self._transport)
            if opcode == D.ADMIN_OPCODE:
                after = struct.unpack_from("<I", data, 4)[0] == 7
                code, size = struct.unpack_from("<2I", data, 8)
                struct.pack_into(
                    "<I", self._transport.memory, code + size - 128, D.SEAL if after else 0
                )
                out = struct.pack(
                    "<3I", D.ADMIN_MAGIC, D.SLOT_UNCACHED + 4, D.SEAL if after else 0
                ).ljust(256, b"\0")
                ticks = 2000
            else:
                arena = self._PROFILE.arena
                span = len(data) + output_size
                saved = (arena, bytes(self._transport.memory[arena : arena + span]))
                self._transport.memory[arena : arena + span] = data + bytes(output_size)

                count = struct.unpack_from("<I", data, 12)[0] or 1
                tag = struct.unpack_from("<4I", data, 20)
                raw_mode = struct.unpack_from("<I", data, 36)[0]
                slot, mode = raw_mode >> 1, raw_mode & 1
                if not mode:
                    raise ValueError("packed-bias image requires resident request mode")

                flag = struct.unpack_from("<I", self._transport.memory, C.BLOB_FLAG)[0]
                load = bool(flag) or tag != self.tags.get(slot)
                if load:
                    struct.pack_into("<I", self._transport.memory, C.BLOB_FLAG, 0)
                    if flag:
                        self.tags.clear()
                    self.tags.pop(slot, None)
                if self.vt is None:
                    self.vt = np.full((C.RES_SPAN, 32, 2), np.nan, dtype=np.float16)

                hi = self.compiled.features.win_hi
                window = self._transport.memory[C.WIN_LO : hi]
                plan = self.compiled.plan.plan
                if self.use_upstream_oracle:
                    cdsp_tests = str(REPO_ROOT / "upstream" / "framenpu-cdsp" / "tests")
                    if cdsp_tests not in sys.path:
                        sys.path.insert(0, cdsp_tests)
                    import teacher_resident_layout as oracle

                    oracle.simulate(
                        plan,
                        window,
                        s2_phase=0,
                        s2_direct=True,
                        crops=count,
                        resident=self.vt,
                        load=load,
                        tiles=True,
                        deep8=True,
                        cbias=True,
                        win_hi=hi,
                        s2_order="pairs_rev",
                    )
                else:
                    _simulate_fast(
                        plan,
                        window,
                        crops=count,
                        resident=self.vt,
                        load=load,
                        win_hi=hi,
                    )
                self._transport.memory[C.WIN_LO : hi] = window
                status = 1 | (6 if load else 0)
                if status & 4:
                    self.tags[slot] = tag
                self.copied.append(load)

                ndesc = len(plan.table) // 128
                words = [0] * 256
                words[:3] = [C.RS_MAGIC, D.IMAGE_CACHED + 4, ndesc * count]
                words[12] = status
                if count > 1:
                    words[48 : 48 + count] = [10 * ndesc * (k + 1) for k in range(count)]
                words[96 : 96 + ndesc] = [
                    (count - 1) * 10 * ndesc + 10 * (k + 1) for k in range(ndesc)
                ]
                out = struct.pack("<256I", *words)
                ticks = max(2000, max(words[96 : 96 + ndesc]) + 100)

            result = SimpleNamespace(
                output=out,
                workers=self._workers(),
                kernel_reference_ticks=ticks,
            )
            _completion_validator(result)
            return result
        except RecoveryRequired:
            self._transport.poisoned = True
            raise
        finally:
            if not self._transport.poisoned:
                if saved is not None:
                    at, before = saved
                    self._transport.memory[at : at + len(before)] = before
                self._release()


def execute_trunk(
    compiled,
    input_tensor,
    *,
    on_device=False,
    use_upstream_oracle=False,
    warmup=0,
    repeats=1,
):
    cdsp.ensure_upstream_paths()
    from framenpu_cdsp import _layout_native
    from framenpu_cdsp import _mercury_common as C
    from framenpu_cdsp import mercury_device as D

    if warmup < 0 or repeats < 1:
        raise ValueError("warmup must be >= 0 and repeats must be >= 1")
    qsr.require_tensor(input_tensor, compiled.frame.input_shape, "input")
    grid = C.Grid(compiled.tile_width, compiled.tile_height)
    layout_host = _layout_native.bundled() if sys.platform == "linux" else None
    grid_idx = (
        np.ascontiguousarray(C._grid_index(grid.w, grid.h)[0], dtype=np.int32)
        if layout_host is not None
        else None
    )
    output = np.empty((1, 12, compiled.frame.height, compiled.frame.width), dtype=qsr.FLOAT32)
    sim_holder = {}

    if on_device:
        lease = D.MercuryLease(
            compiled.loader,
            compiled.image,
            compiled.features,
            [compiled],
            resident=True,
        )
    else:
        def make_sim(dispatch, **kwargs):
            dev = _SimDevice(compiled, use_upstream_oracle=use_upstream_oracle)
            sim_holder["dev"] = dev
            return dev

        lease = D.MercuryLease(
            compiled.loader,
            compiled.image,
            compiled.features,
            [compiled],
            resident=True,
            device_factory=make_sim,
            lease_factory=_DummyLease,
        )

    def run_one_pass():
        pass_timings = []
        t0 = time.monotonic()
        for start in range(0, len(compiled.tiles), compiled.batch_tiles):
            chunk = compiled.tiles[start : start + compiled.batch_tiles]
            patches = [
                input_tensor[
                    0,
                    :,
                    box.crop_y : box.crop_y + compiled.tile_height,
                    box.crop_x : box.crop_x + compiled.tile_width,
                ]
                for box in chunk
            ]
            req = _PreparedRequest(compiled, grid, patches, layout_host, grid_idx)
            lease.run_frame([req])
            pass_timings.append(req.timing)
            for box, tile_out in zip(chunk, req.staged.outputs):
                output[0, :, box.out_y0 : box.out_y1, box.out_x0 : box.out_x1] = tile_out[
                    :, box.local_y0 : box.local_y1, box.local_x0 : box.local_x1
                ]
        return pass_timings, (time.monotonic() - t0) * 1000.0

    started = time.monotonic()
    measured_walls = []
    measured_dsp = []
    timings = []
    with contextlib.closing(lease):
        for _ in range(warmup):
            run_one_pass()
        for _ in range(repeats):
            timings, pass_wall = run_one_pass()
            measured_walls.append(pass_wall)
            measured_dsp.append(sum(item["body_ms"] for item in timings))
        lease.idle()
    total_ms = (time.monotonic() - started) * 1000.0

    if not on_device:
        dev = sim_holder["dev"]
        restored = bytearray(dev._transport.memory)
        restored[C.BLOB_FLAG : C.BLOB_FLAG + 4] = bytes(4)
        if any(restored):
            raise RuntimeError("simulated CDSP arena was not restored cleanly on close")

    qsr.require_tensor(output, (1, 12, compiled.frame.height, compiled.frame.width), "CDSP features")
    walls_sorted = sorted(measured_walls)
    dsp_sorted = sorted(measured_dsp)
    median_idx = len(walls_sorted) // 2
    summary = {
        "mode": "device" if on_device else ("simulate-oracle" if use_upstream_oracle else "simulate"),
        "native_layout": layout_host is not None,
        "trunk_sha256": compiled.trunk_sha256,
        "image_sha256": compiled.features.sha256,
        "frame_shape": list(compiled.frame.input_shape),
        "feature_shape": [1, 12, compiled.frame.height, compiled.frame.width],
        "tile_shape": [compiled.tile_height, compiled.tile_width],
        "tile_grid": [compiled.tile_rows, compiled.tile_cols],
        "tiles": len(compiled.tiles),
        "batch_tiles": compiled.batch_tiles,
        "requests": len(timings),
        "warmup": warmup,
        "repeats": repeats,
        "params_copied_requests": sum(1 for item in timings if item.get("params_copied")),
        "dsp_body_ms_total": round(dsp_sorted[median_idx], 3),
        "dsp_body_ms_max_request": round(max(item["body_ms"] for item in timings), 3),
        "frame_wall_ms_median": round(walls_sorted[median_idx], 3),
        "wall_ms": round(total_ms, 3),
    }
    return output, summary


def repack_features(tail_path, features, frame):
    cdsp.ensure_upstream_paths()
    from framenpu import onnx_graph
    from framenpu.errors import InvalidModel

    try:
        graph = onnx_graph.parse(tail_path.read_bytes())
    except InvalidModel as error:
        raise ValueError(f"invalid ONNX tail: {error}") from error

    expected_in = (1, 12, frame.height, frame.width)
    if (
        len(graph.inputs) != 1
        or len(graph.outputs) != 1
        or len(graph.nodes) != 1
        or graph.initializers
    ):
        raise ValueError("tail must contain only a single DepthToSpace node without weights")
    inp, out = graph.inputs[0], graph.outputs[0]
    node = graph.nodes[0]
    if (
        inp.elem_type != onnx_graph.FLOAT
        or inp.shape != expected_in
        or out.elem_type != onnx_graph.FLOAT
        or out.shape != frame.output_shape
        or node.op_type != "DepthToSpace"
        or node.inputs != (inp.name,)
        or node.outputs != (out.name,)
    ):
        raise ValueError("tail contract does not match 2x float32 NCHW DepthToSpace")
    mode_raw = node.attrs.get("mode", b"DCR")
    if node.attrs.get("blocksize") != 2 or mode_raw not in (b"CRD", b"DCR"):
        raise ValueError("tail DepthToSpace must use blocksize=2 and CRD or DCR mode")
    mode = mode_raw.decode("ascii")
    qsr.require_tensor(features, expected_in, "features")
    if mode == "CRD":
        reshaped = features.reshape(1, 3, 2, 2, frame.height, frame.width)
        repacked = reshaped.transpose(0, 1, 4, 2, 5, 3).reshape(frame.output_shape)
    else:
        reshaped = features.reshape(1, 2, 2, 3, frame.height, frame.width)
        repacked = reshaped.transpose(0, 3, 4, 1, 5, 2).reshape(frame.output_shape)
    result = np.ascontiguousarray(repacked, dtype=qsr.FLOAT32)
    qsr.require_tensor(result, frame.output_shape, "repacked output")
    return result


def plan_summary(compiled):
    return {
        "trunk_sha256": compiled.trunk_sha256,
        "image_sha256": compiled.features.sha256,
        "input": {"name": compiled.input_name, "shape": list(compiled.frame.input_shape)},
        "output": {
            "name": compiled.output_name,
            "shape": [1, 12, compiled.frame.height, compiled.frame.width],
        },
        "layers": [
            {
                "name": layer.name,
                "cpi": layer.cpi,
                "cpo": layer.cpo,
                "nk": layer.nk,
                "no": layer.no,
                "clip6": bool(layer.clip),
            }
            for layer in compiled.layers
        ],
        "output_scale": compiled.output_scale,
        "tile_shape": [compiled.tile_height, compiled.tile_width],
        "tile_grid": [compiled.tile_rows, compiled.tile_cols],
        "tiles": len(compiled.tiles),
        "batch_tiles": compiled.batch_tiles,
        "requests": math.ceil(len(compiled.tiles) / compiled.batch_tiles),
        "vtcm_peak_vectors": compiled.vtcm_peak,
        "resident_param_vectors": compiled.resident_vectors,
        "window_bytes": compiled.window_bytes,
    }


def _save_new_npy(path, array):
    with path.open("xb") as stream:
        np.save(stream, array, allow_pickle=False)


def _add_compile_arguments(parser):
    qsr.add_frame_arguments(parser)
    parser.add_argument("--tile-width", type=int, default=None, help="override CDSP tile width")
    parser.add_argument("--tile-height", type=int, default=None, help="override CDSP tile height")
    parser.add_argument(
        "--batch-tiles",
        type=int,
        default=DEFAULT_BATCH_TILES,
        help=f"tiles per CDSP replay request (default: {DEFAULT_BATCH_TILES})",
    )


def _add_exec_arguments(parser):
    parser.add_argument("--trunk", type=Path, required=True)
    parser.add_argument("--input", type=Path, required=True, help="input .npy [1,3,H,W] float32")
    parser.add_argument("--output", type=Path, required=True, help="new features .npy [1,12,H,W]")
    parser.add_argument("--tail", type=Path, default=None, help="optional tail.onnx for host repack")
    parser.add_argument("--upscaled", type=Path, default=None, help="new upscaled .npy [1,3,2H,2W]")
    parser.add_argument("--report", type=Path, default=None, help="optional new JSON execution report")
    parser.add_argument("--warmup", type=int, default=0, help="warm-up passes inside open lease")
    parser.add_argument("--repeats", type=int, default=1, help="measured passes inside open lease")
    _add_compile_arguments(parser)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    plan_cmd = commands.add_parser("plan", help="validate trunk.onnx and print the CDSP tile/VTCM plan")
    plan_cmd.add_argument("--trunk", type=Path, required=True)
    _add_compile_arguments(plan_cmd)

    sim_cmd = commands.add_parser(
        "simulate", help="run the CDSP descriptor plan against the Hexagon lane simulator"
    )
    _add_exec_arguments(sim_cmd)
    sim_cmd.add_argument(
        "--oracle",
        action="store_true",
        help="use upstream per-block Python lane oracle instead of vectorized fast simulator",
    )

    run_cmd = commands.add_parser(
        "run", help="execute trunk.onnx on the Steam Frame CDSP HMX resident image"
    )
    run_cmd.add_argument("--run-on-device", action="store_true", required=True)
    _add_exec_arguments(run_cmd)

    args = parser.parse_args(argv)
    try:
        frame = qsr.Frame(args.width, args.height)
        if args.command == "plan":
            compiled = compile_trunk(
                args.trunk,
                frame,
                tile_height=args.tile_height,
                tile_width=args.tile_width,
                batch_tiles=args.batch_tiles,
            )
            print(json.dumps(plan_summary(compiled), indent=2))
            return 0

        if (args.tail is None) != (args.upscaled is None):
            raise ValueError("specify both --tail and --upscaled or neither")
        for target in (args.output, args.upscaled, args.report):
            if target is not None and target.exists():
                raise ValueError(f"refusing to overwrite existing file: {target}")

        compiled = compile_trunk(
            args.trunk,
            frame,
            tile_height=args.tile_height,
            tile_width=args.tile_width,
            batch_tiles=args.batch_tiles,
        )
        input_tensor = qsr.load_tensor(args.input, frame.input_shape)

        if args.command == "run":
            status = cdsp.probe(require_qcom=True, require_hmx_mem=True)
            if status:
                return status
            from framenpu_cdsp import DeviceBusy, FrameNPUError, RecoveryRequired, UnsupportedFirmware

            try:
                features, report = execute_trunk(
                    compiled,
                    input_tensor,
                    on_device=True,
                    warmup=args.warmup,
                    repeats=args.repeats,
                )
            except UnsupportedFirmware as error:
                print(f"BLOCKED CDSP firmware: {error}", file=sys.stderr)
                return 2
            except DeviceBusy as error:
                print(
                    f"BUSY CDSP: {error}; retry without stopping tracking services.",
                    file=sys.stderr,
                )
                return 1
            except RecoveryRequired as error:
                print(
                    f"FAIL CDSP recovery required: {error}; stop using session and do not force-clear state.",
                    file=sys.stderr,
                )
                return 1
            except FrameNPUError as error:
                print(f"FAIL CDSP execution: {error}", file=sys.stderr)
                return 1
        else:
            features, report = execute_trunk(
                compiled,
                input_tensor,
                on_device=False,
                use_upstream_oracle=args.oracle,
                warmup=args.warmup,
                repeats=args.repeats,
            )

        upscaled = repack_features(args.tail, features, frame) if args.tail is not None else None
        _save_new_npy(args.output, features)
        report["features_sha256"] = hashlib.sha256(features.tobytes()).hexdigest()
        if upscaled is not None:
            _save_new_npy(args.upscaled, upscaled)
            report["upscaled_sha256"] = hashlib.sha256(upscaled.tobytes()).hexdigest()
        if args.report is not None:
            with args.report.open("xt", encoding="utf-8") as stream:
                stream.write(json.dumps(report, indent=2) + "\n")
        print(
            f"CDSP {report['mode']}: {args.output} "
            f"({report['tiles']} tiles in {report['requests']} requests, "
            f"tile {compiled.tile_width}x{compiled.tile_height})"
        )
        return 0
    except (OSError, ValueError) as error:
        print(f"{args.command}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
