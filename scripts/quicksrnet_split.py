"""Split a static QuickSRNet-style FP32 CNN at its final ONNX DepthToSpace."""

import argparse
import hashlib
import json
import sys
from pathlib import Path

import numpy as np
import onnx
from google.protobuf.message import DecodeError
from onnx import AttributeProto, TensorProto, checker, helper, shape_inference
from onnx.external_data_helper import uses_external_data
from onnx.utils import Extractor

from . import quicksrnet_conformance as qsr


TRUNK_OPS = {"Conv", "Clip", "Constant"}
SUPPORTED_OPS = TRUNK_OPS | {"DepthToSpace"}


def feature_shape(frame):
    return (1, 12, frame.height, frame.width)


def load_graph(payload):
    model = onnx.load_model_from_string(payload)
    graph = model.graph
    if (
        model.functions or model.training_info
        or graph.sparse_initializer or graph.quantization_annotation
    ):
        raise ValueError("expected a plain self-contained FP32 graph")
    tensors = list(graph.initializer)
    for node in graph.node:
        if node.domain or node.op_type not in SUPPORTED_OPS:
            raise ValueError(f"unsupported ONNX operator: {node.domain or 'ai.onnx'}::{node.op_type}")
        for attr in node.attribute:
            if attr.type == AttributeProto.TENSOR:
                tensors.append(attr.t)
            elif attr.type not in {
                AttributeProto.INT, AttributeProto.INTS, AttributeProto.STRING,
                AttributeProto.FLOAT, AttributeProto.FLOATS,
            }:
                raise ValueError(f"unsupported attribute {attr.name!r} on {node.op_type}")
    if any(uses_external_data(tensor) for tensor in tensors):
        raise ValueError("external tensor data is unsupported")
    checker.check_model(model)
    return model


def require_value(value, shape, label):
    tensor = value.type.tensor_type
    actual = tuple(dim.dim_value if dim.HasField("dim_value") else None for dim in tensor.shape.dim)
    if tensor.elem_type != TensorProto.FLOAT or actual != shape:
        dtype = TensorProto.DataType.Name(tensor.elem_type)
        raise ValueError(
            f"{label} {value.name!r}: expected static float32 NCHW {shape}, got {dtype} {actual}"
        )


def endpoints(graph, input_shape, output_shape):
    if len(graph.input) != 1 or len(graph.output) != 1:
        raise ValueError("expected exactly one input and one output")
    source, output = graph.input[0], graph.output[0]
    require_value(source, input_shape, "input")
    require_value(output, output_shape, "output")
    return source.name, output.name


def final_repack(graph, output_name):
    producer = next((node for node in graph.node if output_name in node.output), None)
    if producer is None or producer.op_type != "DepthToSpace":
        raise ValueError("graph output must come directly from DepthToSpace")
    attrs = {attr.name: helper.get_attribute_value(attr) for attr in producer.attribute}
    # DCR is the ONNX default when the node omits the mode attribute.
    mode = attrs.get("mode", b"DCR")
    if attrs.get("blocksize") != 2 or mode not in {b"CRD", b"DCR"}:
        raise ValueError("expected blocksize=2 and CRD or DCR mode")
    return producer.input[0], mode.decode("ascii")


def split(model_path, output_dir, frame):
    payload = model_path.read_bytes()
    model = load_graph(payload)
    input_name, output_name = endpoints(model.graph, frame.input_shape, frame.output_shape)
    boundary_name, mode = final_repack(model.graph, output_name)

    inferred = shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
    boundary = next((value for value in inferred.graph.value_info if value.name == boundary_name), None)
    if boundary is None:
        raise ValueError(f"cannot infer data type and dimensions for {boundary_name!r}")
    shape = feature_shape(frame)
    require_value(boundary, shape, "split boundary")

    extract = Extractor(inferred)
    trunk = extract.extract_model([input_name], [boundary_name])
    if (
        not any(node.op_type == "Conv" for node in trunk.graph.node)
        or any(node.op_type not in TRUNK_OPS for node in trunk.graph.node)
    ):
        raise ValueError("expected a Conv/Clip CNN trunk without an earlier repack")
    tail = extract.extract_model([boundary_name], [output_name])

    pieces = {}
    for name, piece in (("trunk", trunk), ("tail", tail)):
        checker.check_model(piece)
        pieces[name] = piece.SerializeToString()
    manifest = {
        "model_sha256": hashlib.sha256(payload).hexdigest(),
        "layout": "NCHW",
        "dtype": "<f4",
        "input": {"name": input_name, "shape": frame.input_shape},
        "boundary": {"name": boundary_name, "shape": shape},
        "output": {"name": output_name, "shape": frame.output_shape},
        "repack": {"op": "DepthToSpace", "blocksize": 2, "mode": mode},
        **{
            name: {"file": f"{name}.onnx", "sha256": hashlib.sha256(data).hexdigest()}
            for name, data in pieces.items()
        },
    }
    output_dir.mkdir()
    for name, data in pieces.items():
        (output_dir / f"{name}.onnx").write_bytes(data)
    (output_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Split: {boundary_name} {shape} float32 NCHW -> DepthToSpace(2, {mode})")


def repack(tail_path, features_path, output_path, frame):
    payload = tail_path.read_bytes()
    model = load_graph(payload)
    shape = feature_shape(frame)
    input_name, output_name = endpoints(model.graph, shape, frame.output_shape)
    boundary_name, _ = final_repack(model.graph, output_name)
    if len(model.graph.node) != 1 or model.graph.initializer or boundary_name != input_name:
        raise ValueError("tail must contain only DepthToSpace on the supplied tensor")
    features = qsr.load_tensor(features_path, shape)
    output, _, _, _ = qsr.run_cpu_model(payload, shape, frame.output_shape, features)
    with output_path.open("xb") as stream:
        np.save(stream, output, allow_pickle=False)
    print(f"Host repack: {output_path}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    split_command = commands.add_parser("split", help="write standalone trunk.onnx and tail.onnx")
    split_command.add_argument("--model", type=Path, required=True)
    split_command.add_argument("--output-dir", type=Path, required=True, help="new directory")
    repack_command = commands.add_parser("repack", help="run only the ONNX spatial repack on CPU")
    repack_command.add_argument("--tail", type=Path, required=True)
    repack_command.add_argument("--features", type=Path, required=True)
    repack_command.add_argument("--output", type=Path, required=True, help="new .npy file")
    for command in (split_command, repack_command):
        qsr.add_frame_arguments(command)
    args = parser.parse_args(argv)
    try:
        frame = qsr.Frame(args.width, args.height)
        if args.command == "split":
            split(args.model, args.output_dir, frame)
        else:
            repack(args.tail, args.features, args.output, frame)
        return 0
    except (OSError, ValueError, DecodeError, checker.ValidationError, shape_inference.InferenceError) as error:
        print(f"{args.command}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
