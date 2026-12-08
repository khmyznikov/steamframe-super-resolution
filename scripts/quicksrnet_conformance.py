"""Generate or compare an offline QuickSRNet-Small 2x tensor reference."""

import argparse
import hashlib
import json
import math
import sys
from dataclasses import dataclass
from pathlib import Path

import numpy as np


FLOAT32 = np.dtype("<f4")
CPU_INTRA_OP_THREADS = 1


@dataclass(frozen=True)
class Frame:
    width: int
    height: int

    def __post_init__(self):
        if self.width <= 0 or self.height <= 0:
            raise ValueError("width and height must be positive")

    @property
    def input_shape(self):
        return (1, 3, self.height, self.width)

    @property
    def output_shape(self):
        return (1, 3, 2 * self.height, 2 * self.width)


def stage_rgb8(rgb, frame):
    if rgb.shape != (frame.height, frame.width, 3) or rgb.dtype != np.uint8:
        raise ValueError("source must be H x W x 3 RGB uint8")
    tensor = np.ascontiguousarray(rgb.transpose(2, 0, 1)[None], dtype=FLOAT32)
    tensor /= np.float32(255)
    return tensor


def synthetic_rgb(frame):
    y, x = np.ogrid[:frame.height, :frame.width]
    channels = (3 * x + 5 * y, 11 * x + 7 * y + 83, 13 * x + 17 * y + 167)
    return (np.stack(channels, axis=-1) % 256).astype(np.uint8)


def require_tensor(tensor, shape, label):
    if tensor.shape != shape or tensor.dtype != FLOAT32 or not tensor.flags.c_contiguous:
        raise ValueError(
            f"{label}: expected C-contiguous little-endian float32 {shape}, "
            f"got {tensor.dtype} {tensor.shape} (C-contiguous: {tensor.flags.c_contiguous})"
        )
    if not np.isfinite(tensor).all():
        raise ValueError(f"{label}: nonfinite values")


def require_endpoint(nodes, shape, label):
    if len(nodes) != 1:
        raise ValueError(f"model must have exactly one {label}, got {len(nodes)}")
    node = nodes[0]
    if node.type != "tensor(float)" or tuple(node.shape or ()) != shape:
        raise ValueError(
            f"model {label} {node.name!r}: expected static tensor(float) {shape}, "
            f"got {node.type} {node.shape}"
        )
    return node.name


def run_cpu_model(model, input_shape, output_shape, tensor):
    try:
        import onnxruntime as ort
        from onnxruntime.capi import onnxruntime_pybind11_state as ort_errors
    except ImportError as error:
        raise ValueError("offline execution requires the CPU onnxruntime package") from error

    errors = (
        ort_errors.Fail,
        ort_errors.InvalidArgument,
        ort_errors.InvalidGraph,
        ort_errors.InvalidProtobuf,
        ort_errors.NotImplemented,
        ort_errors.RuntimeException,
    )
    try:
        options = ort.SessionOptions()
        options.intra_op_num_threads = CPU_INTRA_OP_THREADS
        session = ort.InferenceSession(
            model, sess_options=options, providers=["CPUExecutionProvider"]
        )
        if session.get_providers() != ["CPUExecutionProvider"]:
            raise ValueError("offline execution requires CPUExecutionProvider only")
        input_name = require_endpoint(session.get_inputs(), input_shape, "input")
        output_name = require_endpoint(session.get_outputs(), output_shape, "output")
        (result,) = session.run([output_name], {input_name: tensor})
    except errors as error:
        raise ValueError(f"ONNX Runtime failed: {error}") from error
    require_tensor(result, output_shape, "model output")
    return result, input_name, output_name, ort.__version__


def write_reference(model_path, output_dir, frame):
    model = model_path.read_bytes()
    tensor = stage_rgb8(synthetic_rgb(frame), frame)
    result, input_name, output_name, ort_version = run_cpu_model(
        model, frame.input_shape, frame.output_shape, tensor
    )
    manifest = {
        "model_sha256": hashlib.sha256(model).hexdigest(),
        "onnxruntime": ort_version,
        "provider": "CPUExecutionProvider",
        "intra_op_num_threads": CPU_INTRA_OP_THREADS,
        "layout": "NCHW",
        "dtype": "<f4",
        "source": "synthetic RGB8 v1, divided by 255",
        "input": {"file": "input.npy", "name": input_name, "shape": frame.input_shape},
        "expected": {"file": "expected.npy", "name": output_name, "shape": frame.output_shape},
    }
    output_dir.mkdir()
    np.save(output_dir / "input.npy", tensor, allow_pickle=False)
    np.save(output_dir / "expected.npy", result, allow_pickle=False)
    (output_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"CPU reference: {output_dir} (model SHA-256 {manifest['model_sha256']})")


def load_tensor(path, shape):
    with path.open("rb") as stream:
        try:
            np.lib.format.read_magic(stream)
            stream.seek(0)
            tensor = np.load(stream, allow_pickle=False)
        except (EOFError, ValueError) as error:
            raise ValueError(f"{path}: invalid .npy tensor: {error}") from error
    require_tensor(tensor, shape, str(path))
    return tensor


def compare(expected_path, candidate_path, frame, atol):
    if not math.isfinite(atol) or atol < 0:
        raise ValueError("atol must be finite and nonnegative")
    expected = load_tensor(expected_path, frame.output_shape)
    candidate = load_tensor(candidate_path, frame.output_shape)
    difference = np.abs(np.subtract(candidate, expected, dtype=np.float64))
    mismatches = np.count_nonzero(difference > atol)
    print(
        f"{'FAIL' if mismatches else 'PASS'}: {mismatches}/{difference.size} elements exceed "
        f"atol={atol:g}; max_abs={difference.max():.9g}, mean_abs={difference.mean():.9g}"
    )
    return 1 if mismatches else 0


def add_frame_arguments(parser):
    parser.add_argument("--width", type=int, default=960, help="input width (default: 960)")
    parser.add_argument("--height", type=int, default=540, help="input height (default: 540)")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    reference = commands.add_parser("reference", help="run a self-contained ONNX graph on CPU")
    reference.add_argument("--model", type=Path, required=True)
    reference.add_argument("--output-dir", type=Path, required=True, help="new directory")
    compare_command = commands.add_parser("compare", help="compare files without running a backend")
    compare_command.add_argument("--expected", type=Path, required=True)
    compare_command.add_argument("--candidate", type=Path, required=True)
    compare_command.add_argument("--atol", type=float, default=0.0)
    for command in (reference, compare_command):
        add_frame_arguments(command)
    args = parser.parse_args(argv)

    try:
        frame = Frame(args.width, args.height)
        if args.command == "compare":
            return compare(args.expected, args.candidate, frame, args.atol)
        write_reference(args.model, args.output_dir, frame)
        return 0
    except (OSError, ValueError) as error:
        print(f"{args.command}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
