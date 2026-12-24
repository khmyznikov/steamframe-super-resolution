import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import numpy as np
from onnx import TensorProto, helper, numpy_helper

from scripts import quicksrnet_cdsp as qcdsp
from scripts import quicksrnet_conformance as qsr
from scripts import quicksrnet_split as split


def write_quicksrnet_fixture(
    path,
    *,
    width=6,
    height=4,
    channels=(3, 8, 8, 8, 12),
    clip_bounds=(0.0, 1.0),
    repack_mode="CRD",
    seed=7,
):
    rng = np.random.default_rng(seed)
    nodes = []
    initializers = []
    prev = "image"
    for idx in range(len(channels) - 1):
        cin, cout = channels[idx], channels[idx + 1]
        # Positive-centered small weights keep activations inside the interior of [0, 1] as well as hitting clip edges.
        w = rng.uniform(-0.18, 0.22, size=(cout, cin, 3, 3)).astype(np.float32)
        b = rng.uniform(-0.05, 0.25, size=(cout,)).astype(np.float32)
        w_name, b_name = f"w_{idx}", f"b_{idx}"
        conv_out = f"conv_{idx}_out"
        initializers.append(numpy_helper.from_array(w, name=w_name))
        initializers.append(numpy_helper.from_array(b, name=b_name))
        nodes.append(
            helper.make_node(
                "Conv",
                [prev, w_name, b_name],
                [conv_out],
                name=f"conv_{idx}",
                pads=[1, 1, 1, 1],
                strides=[1, 1],
            )
        )
        if clip_bounds is not None:
            cmin, cmax = clip_bounds
            min_name, max_name = f"clip_min_{idx}", f"clip_max_{idx}"
            clip_out = f"clip_{idx}_out"
            if cmin is not None:
                nodes.append(
                    helper.make_node(
                        "Constant",
                        [],
                        [min_name],
                        value=helper.make_tensor(min_name, TensorProto.FLOAT, [], [cmin]),
                    )
                )
            if cmax is not None:
                nodes.append(
                    helper.make_node(
                        "Constant",
                        [],
                        [max_name],
                        value=helper.make_tensor(max_name, TensorProto.FLOAT, [], [cmax]),
                    )
                )
            clip_inputs = [
                conv_out,
                min_name if cmin is not None else "",
                max_name if cmax is not None else "",
            ]
            nodes.append(helper.make_node("Clip", clip_inputs, [clip_out], name=f"clip_{idx}"))
            prev = clip_out
        else:
            prev = conv_out

    nodes.append(
        helper.make_node("DepthToSpace", [prev], ["upscaled_image"], blocksize=2, mode=repack_mode)
    )
    graph = helper.make_graph(
        nodes,
        "quicksrnet-cdsp-fixture",
        [helper.make_tensor_value_info("image", TensorProto.FLOAT, [1, 3, height, width])],
        [
            helper.make_tensor_value_info(
                "upscaled_image", TensorProto.FLOAT, [1, 3, 2 * height, 2 * width]
            )
        ],
        initializers,
    )
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 17)], ir_version=8)
    path.write_bytes(model.SerializeToString())


class QuickSRNetCdspTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.stdout = self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.stderr = self.enterContext(contextlib.redirect_stderr(io.StringIO()))

    def test_fast_simulator_matches_upstream_hexagon_lane_oracle_bit_for_bit(self):
        model_path = self.scratch / "model.onnx"
        ref_dir = self.scratch / "ref"
        split_dir = self.scratch / "split"
        write_quicksrnet_fixture(model_path, width=7, height=5, repack_mode="CRD")

        self.assertEqual(
            qsr.main(
                [
                    "reference",
                    "--model",
                    str(model_path),
                    "--output-dir",
                    str(ref_dir),
                    "--width",
                    "7",
                    "--height",
                    "5",
                ]
            ),
            0,
        )
        self.assertEqual(
            split.main(
                [
                    "split",
                    "--model",
                    str(model_path),
                    "--output-dir",
                    str(split_dir),
                    "--width",
                    "7",
                    "--height",
                    "5",
                ]
            ),
            0,
        )

        fast_feat = self.scratch / "fast_feat.npy"
        fast_up = self.scratch / "fast_up.npy"
        fast_rep = self.scratch / "fast_report.json"
        oracle_feat = self.scratch / "oracle_feat.npy"
        oracle_up = self.scratch / "oracle_up.npy"

        common = [
            "--trunk",
            str(split_dir / "trunk.onnx"),
            "--input",
            str(ref_dir / "input.npy"),
            "--tail",
            str(split_dir / "tail.onnx"),
            "--width",
            "7",
            "--height",
            "5",
        ]
        self.assertEqual(
            qcdsp.main(
                [
                    "simulate",
                    *common,
                    "--output",
                    str(fast_feat),
                    "--upscaled",
                    str(fast_up),
                    "--report",
                    str(fast_rep),
                ]
            ),
            0,
        )
        self.assertEqual(
            qcdsp.main(
                [
                    "simulate",
                    *common,
                    "--oracle",
                    "--output",
                    str(oracle_feat),
                    "--upscaled",
                    str(oracle_up),
                ]
            ),
            0,
        )

        np.testing.assert_array_equal(
            np.load(fast_feat, allow_pickle=False),
            np.load(oracle_feat, allow_pickle=False),
        )
        np.testing.assert_array_equal(
            np.load(fast_up, allow_pickle=False),
            np.load(oracle_up, allow_pickle=False),
        )

        # Verify standalone repack matches ONNX Runtime DepthToSpace repack bit-for-bit.
        ort_up = self.scratch / "ort_up.npy"
        self.assertEqual(
            split.main(
                [
                    "repack",
                    "--tail",
                    str(split_dir / "tail.onnx"),
                    "--features",
                    str(fast_feat),
                    "--output",
                    str(ort_up),
                    "--width",
                    "7",
                    "--height",
                    "5",
                ]
            ),
            0,
        )
        np.testing.assert_array_equal(
            np.load(fast_up, allow_pickle=False),
            np.load(ort_up, allow_pickle=False),
        )

        # Compare FP16 HMX CDSP output against FP32 CPU ONNX Runtime reference.
        self.assertEqual(
            qsr.main(
                [
                    "compare",
                    "--expected",
                    str(ref_dir / "expected.npy"),
                    "--candidate",
                    str(fast_up),
                    "--width",
                    "7",
                    "--height",
                    "5",
                    "--atol",
                    "0.005",
                ]
            ),
            0,
        )
        report = json.loads(fast_rep.read_text(encoding="utf-8"))
        self.assertEqual(report["params_copied_requests"], 1)

    def test_halo_tiling_and_replay_batching_have_zero_seam_error_against_untiled_cdsp(self):
        model_path = self.scratch / "tiled_model.onnx"
        ref_dir = self.scratch / "tiled_ref"
        split_dir = self.scratch / "tiled_split"
        # 4 layers -> halo = 4; 34x26 splits into 3x4 = 12 tiles at 14x12 (exercising first, middle, and final tiles).
        write_quicksrnet_fixture(
            model_path, width=34, height=26, channels=(3, 16, 16, 16, 12), repack_mode="DCR"
        )
        self.assertEqual(
            qsr.main(
                [
                    "reference",
                    "--model",
                    str(model_path),
                    "--output-dir",
                    str(ref_dir),
                    "--width",
                    "34",
                    "--height",
                    "26",
                ]
            ),
            0,
        )
        self.assertEqual(
            split.main(
                [
                    "split",
                    "--model",
                    str(model_path),
                    "--output-dir",
                    str(split_dir),
                    "--width",
                    "34",
                    "--height",
                    "26",
                ]
            ),
            0,
        )

        untiled_feat = self.scratch / "untiled.npy"
        tiled_feat = self.scratch / "tiled.npy"
        tiled_up = self.scratch / "tiled_up.npy"
        tiled_rep = self.scratch / "tiled_rep.json"

        self.assertEqual(
            qcdsp.main(
                [
                    "simulate",
                    "--trunk",
                    str(split_dir / "trunk.onnx"),
                    "--input",
                    str(ref_dir / "input.npy"),
                    "--output",
                    str(untiled_feat),
                    "--width",
                    "34",
                    "--height",
                    "26",
                ]
            ),
            0,
        )
        self.assertEqual(
            qcdsp.main(
                [
                    "simulate",
                    "--trunk",
                    str(split_dir / "trunk.onnx"),
                    "--input",
                    str(ref_dir / "input.npy"),
                    "--output",
                    str(tiled_feat),
                    "--tail",
                    str(split_dir / "tail.onnx"),
                    "--upscaled",
                    str(tiled_up),
                    "--report",
                    str(tiled_rep),
                    "--width",
                    "34",
                    "--height",
                    "26",
                    "--tile-width",
                    "14",
                    "--tile-height",
                    "12",
                    "--batch-tiles",
                    "3",
                ]
            ),
            0,
        )

        # Every interior, border, and corner value must match unsplit CDSP execution bit-for-bit.
        np.testing.assert_array_equal(
            np.load(tiled_feat, allow_pickle=False),
            np.load(untiled_feat, allow_pickle=False),
        )
        report = json.loads(tiled_rep.read_text(encoding="utf-8"))
        self.assertEqual(report["tile_grid"], [5, 5])
        self.assertEqual(report["tiles"], 25)
        self.assertEqual(report["batch_tiles"], 3)
        self.assertEqual(report["requests"], 9)
        # Resident parameter images copy on the first request and stay tagged across the next 8!
        self.assertEqual(report["params_copied_requests"], 1)

        ort_up = self.scratch / "dcr_ort.npy"
        self.assertEqual(
            split.main(
                [
                    "repack",
                    "--tail",
                    str(split_dir / "tail.onnx"),
                    "--features",
                    str(tiled_feat),
                    "--output",
                    str(ort_up),
                    "--width",
                    "34",
                    "--height",
                    "26",
                ]
            ),
            0,
        )
        np.testing.assert_array_equal(
            np.load(tiled_up, allow_pickle=False),
            np.load(ort_up, allow_pickle=False),
        )

    def test_plan_for_default_540p_quicksrnet_small_fits_vtcm_and_window(self):
        model_path = self.scratch / "qsr_540p.onnx"
        split_dir = self.scratch / "split_540p"
        write_quicksrnet_fixture(
            model_path, width=960, height=540, channels=(3, 32, 32, 32, 12), repack_mode="CRD"
        )
        self.assertEqual(
            split.main(["split", "--model", str(model_path), "--output-dir", str(split_dir)]),
            0,
        )
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(qcdsp.main(["plan", "--trunk", str(split_dir / "trunk.onnx")]), 0)
        summary = json.loads(buf.getvalue())
        self.assertEqual(summary["tiles"], 45)
        self.assertEqual(summary["tile_grid"], [5, 9])
        self.assertEqual(summary["requests"], 23)
        self.assertLessEqual(summary["vtcm_peak_vectors"], 15296)
        self.assertLess(summary["window_bytes"], 0x1FF0000 - 0x1A40000)

    def test_refuses_unsupported_clips_invalid_tiles_and_unverified_device_run(self):
        bad_clip_model = self.scratch / "bad_clip.onnx"
        bad_split = self.scratch / "bad_split"
        # Clip without max (unbounded ReLU) cannot map onto ReLU6 without clamping large activations.
        write_quicksrnet_fixture(
            bad_clip_model, width=6, height=4, channels=(3, 12), clip_bounds=(0.0, None)
        )
        self.assertEqual(
            split.main(
                [
                    "split",
                    "--model",
                    str(bad_clip_model),
                    "--output-dir",
                    str(bad_split),
                    "--width",
                    "6",
                    "--height",
                    "4",
                ]
            ),
            0,
        )
        self.assertEqual(
            qcdsp.main(
                ["plan", "--trunk", str(bad_split / "trunk.onnx"), "--width", "6", "--height", "4"]
            ),
            2,
        )
        self.assertIn("Clip(0, max) with finite positive max", self.stderr.getvalue())

        # Tile smaller than 2 * halo + 1 is refused when tiling a larger frame.
        good_model = self.scratch / "good.onnx"
        good_split = self.scratch / "good_split"
        write_quicksrnet_fixture(good_model, width=20, height=20)
        self.assertEqual(
            split.main(
                [
                    "split",
                    "--model",
                    str(good_model),
                    "--output-dir",
                    str(good_split),
                    "--width",
                    "20",
                    "--height",
                    "20",
                ]
            ),
            0,
        )
        self.assertEqual(
            qcdsp.main(
                [
                    "plan",
                    "--trunk",
                    str(good_split / "trunk.onnx"),
                    "--width",
                    "20",
                    "--height",
                    "20",
                    "--tile-width",
                    "8",
                    "--tile-height",
                    "8",
                ]
            ),
            2,
        )

        # Device run requires --run-on-device and stops at preflight when probe fails.
        inp = self.scratch / "in.npy"
        np.save(inp, np.zeros((1, 3, 20, 20), dtype=np.float32), allow_pickle=False)
        out = self.scratch / "out.npy"
        with patch.object(qcdsp.cdsp, "probe", return_value=2) as probe_mock:
            self.assertEqual(
                qcdsp.main(
                    [
                        "run",
                        "--run-on-device",
                        "--trunk",
                        str(good_split / "trunk.onnx"),
                        "--input",
                        str(inp),
                        "--output",
                        str(out),
                        "--width",
                        "20",
                        "--height",
                        "20",
                    ]
                ),
                2,
            )
        probe_mock.assert_called_once_with(require_qcom=True, require_hmx_mem=True)
        self.assertFalse(out.exists())


if __name__ == "__main__":
    unittest.main()
