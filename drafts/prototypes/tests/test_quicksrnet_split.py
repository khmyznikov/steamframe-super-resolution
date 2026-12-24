import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path

import numpy as np
import onnx
import onnxruntime as ort
from onnx import TensorProto, helper, numpy_helper

from scripts import quicksrnet_split as split


def write_cnn(path, mode, clip_after=False, external=False):
    weights = np.eye(3, dtype=np.float32)[np.arange(12) % 3, :, None, None]
    attrs = {} if mode is None else {"mode": mode}
    nodes = [
        helper.make_node("Conv", ["rgb", "weights", "bias"], ["packed"]),
        helper.make_node("DepthToSpace", ["packed"], ["pixels" if clip_after else "sr"],
                         blocksize=2, **attrs),
        # The graph output's producer is not necessarily the last listed node.
        helper.make_node("Conv", ["rgb", "weights"], ["unused"]),
    ]
    if clip_after:
        nodes.append(helper.make_node("Clip", ["pixels"], ["sr"]))
    graph = helper.make_graph(
        nodes, "split-fixture",
        [helper.make_tensor_value_info("rgb", TensorProto.FLOAT, [1, 3, 2, 3])],
        [helper.make_tensor_value_info("sr", TensorProto.FLOAT, [1, 3, 4, 6])],
        [
            numpy_helper.from_array(weights, name="weights"),
            numpy_helper.from_array(np.arange(12, dtype=np.float32) * 20, name="bias"),
        ],
    )
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 17)], ir_version=8)
    if external:
        onnx.save_model(model, path, save_as_external_data=True, location="weights.bin", size_threshold=0)
    else:
        path.write_bytes(model.SerializeToString())


def run_graph(path, tensor):
    session = ort.InferenceSession(path.read_bytes(), providers=["CPUExecutionProvider"])
    (result,) = session.run(None, {session.get_inputs()[0].name: tensor})
    return result


class SplitTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.model = self.scratch / "full.onnx"
        self.errors = self.enterContext(contextlib.redirect_stderr(io.StringIO()))
        self.enterContext(contextlib.redirect_stdout(io.StringIO()))

    def split_model(self, dest):
        return split.main([
            "split", "--model", str(self.model), "--output-dir", str(dest),
            "--width", "3", "--height", "2",
        ])

    def repack(self, tail, features, output):
        return split.main([
            "repack", "--tail", str(tail), "--features", str(features), "--output", str(output),
            "--width", "3", "--height", "2",
        ])

    def test_both_orders_match_full_model_and_independent_pixel_mapping(self):
        for mode in ("CRD", "DCR", None):
            with self.subTest(mode=mode):
                write_cnn(self.model, mode)
                dest = self.scratch / str(mode)
                self.assertEqual(self.split_model(dest), 0)

                trunk = dest / "trunk.onnx"
                tail = dest / "tail.onnx"
                trunk_graph = onnx.load(trunk).graph
                tail_graph = onnx.load(tail).graph
                self.assertEqual([n.op_type for n in trunk_graph.node], ["Conv"])
                self.assertEqual([n.op_type for n in tail_graph.node], ["DepthToSpace"])
                self.assertEqual(len(tail_graph.initializer), 0)
                self.assertEqual(trunk_graph.input[0].name, "rgb")
                self.assertEqual(trunk_graph.output[0].name, "packed")
                self.assertEqual(tail_graph.input[0].name, "packed")
                self.assertEqual(tail_graph.output[0].name, "sr")
                manifest = json.loads((dest / "manifest.json").read_text(encoding="utf-8"))
                self.assertEqual(manifest["repack"]["mode"], mode or "DCR")

                reduced = np.arange(18, dtype=np.float32).reshape(1, 3, 2, 3)
                feature_path = dest / "features.npy"
                features = run_graph(trunk, reduced)
                np.save(feature_path, features, allow_pickle=False)
                candidate = dest / "repacked.npy"
                self.assertEqual(self.repack(tail, feature_path, candidate), 0)
                actual = np.load(candidate, allow_pickle=False)
                np.testing.assert_array_equal(actual, run_graph(self.model, reduced))
                expected = np.empty_like(actual)
                for c in range(3):
                    for y in range(2):
                        for x in range(2):
                            slot = 2 * y + x
                            packed = 4 * c + slot if mode == "CRD" else 3 * slot + c
                            expected[:, c, y::2, x::2] = features[:, packed]
                np.testing.assert_array_equal(actual, expected)

    def test_split_refuses_nonterminal_repack_and_external_weights(self):
        dest = self.scratch / "invalid"
        write_cnn(self.model, "CRD", clip_after=True)
        self.assertEqual(self.split_model(dest), 2)
        self.assertIn("output must come directly from DepthToSpace", self.errors.getvalue())
        write_cnn(self.model, "CRD", external=True)
        self.assertEqual(self.split_model(dest), 2)
        self.assertIn("external tensor data is unsupported", self.errors.getvalue())
        self.assertFalse(dest.exists())

    def test_repack_refuses_nhwc_features(self):
        write_cnn(self.model, "CRD")
        dest = self.scratch / "split"
        self.assertEqual(self.split_model(dest), 0)
        features = dest / "features.npy"
        np.save(features, np.zeros((1, 2, 3, 12), dtype=np.float32), allow_pickle=False)
        output = dest / "repacked.npy"
        self.assertEqual(self.repack(dest / "tail.onnx", features, output), 2)
        self.assertIn("expected C-contiguous little-endian float32 (1, 12, 2, 3)",
                      self.errors.getvalue())
        self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
