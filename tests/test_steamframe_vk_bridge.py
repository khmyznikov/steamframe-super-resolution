import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from scripts import steamframe_vk_bridge as vkb


class VrPipelineProbeTests(unittest.TestCase):
    def test_inspect_vr_pipeline_parses_layers_and_compositor_modes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            steamvr = root / "steamvr"
            logs = root / "logs"
            exp = root / "explicit"
            imp = root / "implicit"
            oxr = root / "openxr"
            for d in (steamvr, logs, exp, imp, oxr / "api_layers"):
                d.mkdir(parents=True)

            (steamvr / "steamxr_linuxarm64.json").write_text("{}", encoding="utf-8")
            (exp / "VkLayer_VALVE_fdm_injection.json").write_text(
                json.dumps({"layer": {"name": "VK_LAYER_VALVE_fdm_injection"}}),
                encoding="utf-8",
            )
            (imp / "VkLayer_FROG_gamescope_wsi.json").write_text(
                json.dumps({"layer": {"name": "VK_LAYER_FROG_gamescope_wsi_aarch64"}}),
                encoding="utf-8",
            )
            (oxr / "api_layers" / "test_layer.json").write_text("{}", encoding="utf-8")
            (logs / "vrcompositor.txt").write_text(
                " - 0: 4320x2160@120.000008Hz\n"
                " - 4: 4320x2160@90.000008Hz\n"
                "HMD driver recommended: 2160x2160 90.0Hz HiddenArea(15.64%)\n"
                "New result of GetRecommendedRenderTargetSize for current app: 1728x1728\n",
                encoding="utf-8",
            )

            info = vkb.inspect_vr_pipeline(
                steamvr_root=steamvr,
                logs_dir=logs,
                explicit_dir=exp,
                implicit_dir=imp,
                openxr_dirs=(oxr,),
            )
            self.assertEqual(info["steamxr_manifests"], ["steamxr_linuxarm64.json"])
            self.assertEqual(info["vulkan_explicit_layers"], ["VK_LAYER_VALVE_fdm_injection"])
            self.assertEqual(
                info["vulkan_implicit_layers"], ["VK_LAYER_FROG_gamescope_wsi_aarch64"]
            )
            self.assertEqual(info["openxr_api_layers"], ["test_layer.json"])
            self.assertEqual(
                info["compositor"]["display_modes"],
                ["4320x2160@120.000008Hz", "4320x2160@90.000008Hz"],
            )
            self.assertEqual(info["compositor"]["recommended_per_eye"], "2160x2160 90.0Hz")
            self.assertEqual(info["compositor"]["app_render_target"], "1728x1728")

    def test_zerocopy_requires_opt_in_and_passed_probe(self):
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as exc:
                vkb.main(["zerocopy"])
            self.assertEqual(exc.exception.code, 2)

        with (
            patch.object(vkb.cdsp, "probe", return_value=2) as probe_mock,
            patch.object(vkb, "run_zerocopy_bridge") as run_mock,
        ):
            self.assertEqual(vkb.main(["zerocopy", "--run-on-device"]), 2)
        probe_mock.assert_called_once_with(require_qcom=True, require_hmx_mem=True)
        run_mock.assert_not_called()


if __name__ == "__main__":
    unittest.main()
