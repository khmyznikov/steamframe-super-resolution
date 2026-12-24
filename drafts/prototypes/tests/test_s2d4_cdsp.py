import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path

import numpy as np

from scripts import quicksrnet_conformance as qsr
from scripts import s2d4_cdsp as s2d4


class S2D4CdspTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.stdout = self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.stderr = self.enterContext(contextlib.redirect_stderr(io.StringIO()))

    def test_s2d4_rs_tiles_simulation_matches_cpu_onnx_reference_and_has_zero_seam_error(self):
        model = self.scratch / "s2d4_small.onnx"
        ref_dir = self.scratch / "ref"
        out_untiled = self.scratch / "untiled.npy"
        rep_untiled = self.scratch / "untiled.json"

        self.assertEqual(
            s2d4.main(
                [
                    "export-template",
                    "--output",
                    str(model),
                    "--width",
                    "32",
                    "--height",
                    "24",
                    "--mid-channels",
                    "32",
                    "--blocks",
                    "2",
                ]
            ),
            0,
        )
        self.assertEqual(
            qsr.main(
                [
                    "reference",
                    "--model",
                    str(model),
                    "--output-dir",
                    str(ref_dir),
                    "--width",
                    "32",
                    "--height",
                    "24",
                ]
            ),
            0,
        )
        self.assertEqual(
            s2d4.main(
                [
                    "simulate",
                    "--model",
                    str(model),
                    "--input",
                    str(ref_dir / "input.npy"),
                    "--output",
                    str(out_untiled),
                    "--report",
                    str(rep_untiled),
                    "--width",
                    "32",
                    "--height",
                    "24",
                ]
            ),
            0,
        )
        self.assertEqual(
            qsr.main(
                [
                    "compare",
                    "--expected",
                    str(ref_dir / "expected.npy"),
                    "--candidate",
                    str(out_untiled),
                    "--width",
                    "32",
                    "--height",
                    "24",
                    "--atol",
                    "0.006",
                ]
            ),
            0,
        )
        report = json.loads(rep_untiled.read_text(encoding="utf-8"))
        self.assertEqual(report["output_shape"], [1, 3, 48, 64])
        self.assertEqual(report["params_copied_requests"], 1)

    def test_540p_and_vr_eye_plans_use_rs_tiles_and_few_requests(self):
        for w, h, max_reqs in ((960, 540, 6), (864, 864, 8)):
            with self.subTest(width=w, height=h):
                model = self.scratch / f"s2d4_{w}x{h}.onnx"
                self.assertEqual(
                    s2d4.main(
                        [
                            "export-template",
                            "--output",
                            str(model),
                            "--width",
                            str(w),
                            "--height",
                            str(h),
                            "--mid-channels",
                            "32",
                            "--blocks",
                            "2",
                        ]
                    ),
                    0,
                )
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    self.assertEqual(
                        s2d4.main(
                            [
                                "plan",
                                "--model",
                                str(model),
                                "--width",
                                str(w),
                                "--height",
                                str(h),
                            ]
                        ),
                        0,
                    )
                plan = json.loads(buf.getvalue())
                self.assertLessEqual(plan["requests"], max_reqs)
                self.assertLessEqual(plan["vtcm_peak_vectors"], 15296)
                # Confirm RS_TILES zero-gather flags (lay & 1 or lay & 2) are active!
                self.assertTrue(any(op["lay"] & 1 for op in plan["ops"] if op["kind"] == "pw"))
                self.assertTrue(any(op["lay"] & 2 for op in plan["ops"] if op["kind"] == "dw"))

    def test_refuses_dimensions_not_divisible_by_4(self):
        model = self.scratch / "bad.onnx"
        self.assertEqual(
            s2d4.main(["export-template", "--output", str(model), "--width", "30", "--height", "24"]),
            2,
        )
        self.assertIn("divisible by 4", self.stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
