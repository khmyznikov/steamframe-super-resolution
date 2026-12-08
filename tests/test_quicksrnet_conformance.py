import contextlib
import hashlib
import io
import json
import tempfile
import unittest
from pathlib import Path

import numpy as np
from onnx import TensorProto, helper

from scripts import quicksrnet_conformance as qsr


def write_qdq_resize(path, batch=1, rgb_type=TensorProto.FLOAT, scale=2):
    graph = helper.make_graph(
        [
            helper.make_node("QuantizeLinear", ["rgb", "scale", "zero"], ["q"]),
            helper.make_node("DequantizeLinear", ["q", "scale", "zero"], ["float_rgb"]),
            helper.make_node(
                "Resize", ["float_rgb", "", "spatial_scale"], ["sr"], mode="nearest",
                coordinate_transformation_mode="asymmetric", nearest_mode="floor",
            ),
        ],
        "synthetic-qdq-2x",
        [helper.make_tensor_value_info("rgb", rgb_type, [batch, 3, 2, 3])],
        [helper.make_tensor_value_info("sr", TensorProto.FLOAT, [batch, 3, 2 * scale, 3 * scale])],
        [
            helper.make_tensor("scale", TensorProto.FLOAT, [], [1 / 255]),
            helper.make_tensor("zero", TensorProto.UINT8, [], [0]),
            helper.make_tensor("spatial_scale", TensorProto.FLOAT, [4], [1, 1, scale, scale]),
        ],
    )
    if rgb_type != TensorProto.FLOAT:
        graph.node[0].input[0] = "float_input"
        graph.node.insert(0, helper.make_node("Cast", ["rgb"], ["float_input"], to=TensorProto.FLOAT))
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)], ir_version=8)
    path.write_bytes(model.SerializeToString())


class ConformanceTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.model = self.scratch / "fixture.onnx"
        self.bundle = self.scratch / "bundle"
        self.expected = self.bundle / "expected.npy"
        self.candidate = self.scratch / "candidate.npy"
        self.stdout = self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.stderr = self.enterContext(contextlib.redirect_stderr(io.StringIO()))

    def reference(self):
        return qsr.main([
            "reference", "--model", str(self.model), "--output-dir", str(self.bundle),
            "--width", "3", "--height", "2",
        ])

    def compare(self, atol="0"):
        return qsr.main([
            "compare", "--expected", str(self.expected), "--candidate", str(self.candidate),
            "--width", "3", "--height", "2", "--atol", atol,
        ])

    def test_staging_preserves_rgb_channels_axes_and_normalized_values(self):
        rgb = np.array([[[0, 128, 255], [255, 64, 0]]], dtype=np.uint8)
        staged = qsr.stage_rgb8(rgb, qsr.Frame(width=2, height=1))
        self.assertEqual(staged.dtype, np.dtype("<f4"))
        self.assertTrue(staged.flags.c_contiguous)
        expected = np.array([[[[0, 255]], [[128, 64]], [[255, 0]]]], dtype=np.float32) / 255
        np.testing.assert_array_equal(staged, expected)

    def test_real_cpu_runtime_runs_qdq_graph_with_float_boundary(self):
        write_qdq_resize(self.model)
        self.assertEqual(self.reference(), 0)
        staged = np.load(self.bundle / "input.npy", allow_pickle=False)
        expected = np.load(self.expected, allow_pickle=False)
        oracle = staged.repeat(2, axis=2).repeat(2, axis=3)
        np.testing.assert_allclose(expected, oracle, atol=1e-7, rtol=0)
        manifest = json.loads((self.bundle / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["model_sha256"], hashlib.sha256(self.model.read_bytes()).hexdigest())
        self.assertEqual(manifest["provider"], "CPUExecutionProvider")
        self.assertEqual(manifest["input"]["name"], "rgb")
        self.assertEqual(manifest["expected"]["shape"], [1, 3, 4, 6])
        self.assertEqual(self.reference(), 2)
        np.testing.assert_array_equal(np.load(self.expected, allow_pickle=False), expected)

    def test_reference_rejects_dynamic_inputs_integer_boundaries_and_wrong_scale(self):
        for kwargs in ({"batch": "batch"}, {"rgb_type": TensorProto.UINT8}, {"scale": 4}):
            with self.subTest(kwargs=kwargs):
                write_qdq_resize(self.model, **kwargs)
                self.assertEqual(self.reference(), 2)
                self.assertFalse(self.bundle.exists())
        self.assertIn("expected static tensor(float)", self.stderr.getvalue())

    def test_compare_uses_file_outputs_and_absolute_threshold(self):
        self.bundle.mkdir()
        expected = np.zeros((1, 3, 4, 6), dtype=np.float32)
        np.save(self.expected, expected, allow_pickle=False)
        candidate = expected.copy()
        candidate[0, 1, 2, 3] = 0.125
        np.save(self.candidate, candidate, allow_pickle=False)
        self.assertEqual(self.compare(), 1)
        self.assertEqual(self.compare(atol="0.125"), 0)
        self.assertIn("FAIL: 1/72", self.stdout.getvalue())
        self.assertIn("max_abs=0.125", self.stdout.getvalue())

    def test_compare_rejects_wrong_shape_dtype_or_nonfinite_output(self):
        self.bundle.mkdir()
        expected = np.zeros((1, 3, 4, 6), dtype=np.float32)
        np.save(self.expected, expected, allow_pickle=False)
        for candidate in (expected.transpose(0, 2, 3, 1),
                          expected.astype(np.uint8), np.full_like(expected, np.nan)):
            with self.subTest(shape=candidate.shape, dtype=candidate.dtype):
                np.save(self.candidate, candidate, allow_pickle=False)
                self.assertEqual(self.compare(), 2)
        self.assertIn("expected C-contiguous little-endian float32", self.stderr.getvalue())
        self.assertIn("nonfinite values", self.stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
