import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest

from scripts import sf_vr_capture as cap_mod
from scripts import sf_vr_deploy as dep_mod
from scripts import sf_vr_inspect_game as ins_mod


class ContributorToolsTests(unittest.TestCase):
    def test_deploy_source_tarball_includes_vr_and_excludes_drafts_and_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "vr" / "hud").mkdir(parents=True)
            (root / "vr" / "build_vr.sh").write_text("#!/bin/sh\n", encoding="utf-8")
            (root / "scripts").mkdir()
            (root / "scripts" / "sf_vr_lepton.py").write_text("x = 1\n", encoding="utf-8")
            (root / "drafts" / "prototypes").mkdir(parents=True)
            (root / "drafts" / "prototypes" / "old.py").write_text("y = 2\n", encoding="utf-8")
            (root / "vr" / "build").mkdir()
            (root / "vr" / "build" / "artifact.so").write_bytes(b"123")
            (root / "README.md").write_text("# hi\n", encoding="utf-8")

            raw = dep_mod.build_source_tarball(root)
            with tarfile.open(fileobj=io.BytesIO(raw), mode="r:gz") as tf:
                names = set(tf.getnames())
                sh_info = tf.getmember("vr/build_vr.sh")
                self.assertEqual(sh_info.mode, 0o755)
            self.assertIn("vr/build_vr.sh", names)
            self.assertIn("scripts/sf_vr_lepton.py", names)
            self.assertIn("README.md", names)
            self.assertFalse(any(n.startswith("drafts/") for n in names))
            self.assertFalse(any("artifact.so" in n for n in names))

    def test_deploy_build_script_propagates_release_tag_or_human_local_timestamp(self):
        from datetime import datetime
        from unittest import mock

        ts = dep_mod.format_local_build_timestamp(datetime(2026, 12, 25, 2, 5))
        self.assertEqual(ts, "Dec 25, 2026 02:05")

        with mock.patch.dict("os.environ", {}, clear=True):
            local_script = dep_mod.make_build_and_test_script("/home/steamos/sf-vr-upscale", run_tests=False)
            self.assertIn("SF_VR_LOCAL_TIMESTAMP=", local_script)
            self.assertIn("SF_VR_RELEASE_BUILD=0", local_script)
            self.assertNotIn("SF_VR_VERSION=", local_script)

            tag_script = dep_mod.make_build_and_test_script(
                "/home/steamos/sf-vr-upscale", run_tests=True, build_version="v0.1.0"
            )
            self.assertIn("SF_VR_VERSION=v0.1.0", tag_script)
            self.assertIn("SF_VR_RELEASE_BUILD=1", tag_script)
            self.assertIn("./build/flat_core_test", tag_script)
            self.assertIn("./build/flat_vrs_layer_test ./build", tag_script)

        deploy_script = dep_mod.make_deploy_script("/home/steamos/sf-vr-upscale", restart_steamvr=False)
        self.assertIn("libVkLayer_SF_vr_flat_vrs.so", deploy_script)
        self.assertIn("VkLayer_SF_vr_flat_vrs.json", deploy_script)

    def test_capture_compare_generates_pr_markdown_with_stock_deltas(self):
        stock = {
            "appid": 1079800,
            "label": "stock_90hz",
            "vrsettings": {"resolutionOverride": 2160, "preferredRefreshRate": 90},
            "summary": {
                "fps": 89.9,
                "reproj_pct": 0.0,
                "dropped_frames": 0,
                "app_gpu_ms": 6.79,
                "layer_gpu_ms": None,
                "comp_gpu_ms": 0.70,
                "gpu_w": 4.50,
                "total_vph_w": 18.80,
                "gpu_temp_c": 81.2,
                "fan_rpm": 10800,
            },
        }
        perf = {
            "appid": 1079800,
            "label": "perf_120hz",
            "vrsettings": {"resolutionOverride": 2880, "preferredRefreshRate": 120},
            "layer_telemetry_end": {
                "mode": "passthru",
                "app_eye": [1728, 1728],
                "compositor_eye": [2880, 2880],
            },
            "compositor_status_end": {"compfuse_on": True, "comp_algo": "crisp"},
            "summary": {
                "fps": 119.99,
                "reproj_pct": 0.10,
                "dropped_frames": 0,
                "app_gpu_ms": 5.80,
                "layer_gpu_ms": 0.0,
                "comp_gpu_ms": 0.92,
                "gpu_w": 3.27,
                "total_vph_w": 16.31,
                "gpu_temp_c": 78.3,
                "fan_rpm": 9440,
                "delta_orig_binds": 0,
                "delta_fused_binds": 1926,
            },
        }
        md = cap_mod.generate_comparison_markdown([stock, perf])
        self.assertIn("`stock_90hz` *(base)*", md)
        self.assertIn("1728² (1-Pass crisp) @ 120 Hz", md)
        self.assertIn("FPS `+30.09`", md)
        self.assertIn("GPU Power `-1.23 W`", md)
        self.assertIn("1-Pass Fused Binds `1926`", md)

    def test_capture_compare_includes_kernel_gpu_busy_and_schedstat_table(self):
        a = {
            "appid": 658920,
            "label": "shoreline_base",
            "vrsettings": {"resolutionOverride": 2880, "preferredRefreshRate": 80},
            "layer_telemetry_end": {"mode": "sgsr2", "app_eye": [1600, 1600], "compositor_eye": [2880, 2880]},
            "summary": {
                "fps": 68.3,
                "reproj_pct": 30.4,
                "dropped_frames": 0,
                "app_gpu_ms": 13.15,
                "gpu_busy_ms": 8.40,
                "main_cpu_ms": 11.45,
                "main_rq_wait_ms": 0.12,
                "worker_cpu_ms": 7.60,
                "worker_rq_wait_ms": 1.85,
                "dxvk_cs_cpu_ms": 7.90,
                "dxvk_cs_rq_wait_ms": 1.92,
                "comp_gpu_ms": 1.14,
                "gpu_w": 3.71,
                "cpu_w": 5.35,
                "total_vph_w": 19.77,
                "timed_out_presents": 0,
            },
        }
        b = {
            "appid": 658920,
            "label": "shoreline_fastpool",
            "vrsettings": {"resolutionOverride": 2880, "preferredRefreshRate": 80},
            "layer_telemetry_end": {"mode": "sgsr2", "app_eye": [1600, 1600], "compositor_eye": [2880, 2880]},
            "summary": {
                "fps": 79.9,
                "reproj_pct": 0.4,
                "dropped_frames": 0,
                "app_gpu_ms": 9.85,
                "gpu_busy_ms": 8.35,
                "main_cpu_ms": 10.60,
                "main_rq_wait_ms": 0.05,
                "worker_cpu_ms": 6.55,
                "worker_rq_wait_ms": 0.11,
                "dxvk_cs_cpu_ms": 6.80,
                "dxvk_cs_rq_wait_ms": 0.09,
                "comp_gpu_ms": 1.10,
                "gpu_w": 4.10,
                "cpu_w": 5.10,
                "total_vph_w": 19.20,
                "timed_out_presents": 0,
                "frame_p50_ms": 12.48,
                "frame_p95_ms": 12.61,
                "frame_p99_ms": 12.79,
                "frame_max_ms": 13.10,
                "excess_presents": 1,
                "cpu_reproj_frames": 1,
                "gpu_reproj_frames": 0,
            },
        }
        md = cap_mod.generate_comparison_markdown([a, b], baseline_label="shoreline_base")
        self.assertIn("Kernel GPU Busy (`drm-engine-gpu`)", md)
        self.assertIn("Per-Frame Pacing (`Compositor_FrameTiming`)", md)
        self.assertIn("12.79 ms", md)
        self.assertIn("8.40 ms", md)
        self.assertIn("7.60 ms (1.85 ms)", md)
        self.assertIn("True GPU Busy `-0.05 ms`", md)

    def test_inspect_markdown_renders_pipeline_and_warnings(self):
        rep = {
            "game": {
                "appid": 1079800,
                "name": "Pistol Whip",
                "runtime": "lepton_android",
                "engine": "unity",
                "install_dir": "/home/steamos/.local/share/Steam/steamapps/common/Pistol Whip",
                "apks": ["Pistol Whip.apk"],
                "key_dlls": [],
                "android_playerprefs": ["/data/prefs.xml"],
                "vrsettings": {"resolutionOverride": 2880, "preferredRefreshRate": 120},
            },
            "running_processes": [
                {
                    "pid": 14403,
                    "cmdline": "com.cloudheadgames.pistolwhip",
                    "detected_graphics_stack": "vulkan_turnip",
                    "relevant_env": {"FDM_DEBUG": "enable", "FOVE_LEVEL": "med"},
                    "mapped_xr_and_layers": ["/system/lib64/libXrApiLayer_SF_vr_upscale.so"],
                    "top_threads": [{"tid": 14420, "comm": "UnityGfxDeviceW", "cpu_core": 4, "ticks": 900}],
                }
            ],
            "telemetry": {
                "mode": "passthru",
                "app_eye": [1728, 1728],
                "compositor_eye": [2880, 2880],
                "vk_direct": False,
                "gles_direct": False,
                "eyetrack_hw": True,
            },
            "warnings": ["Example warning"],
        }
        md = ins_mod.format_inspection_markdown(rep)
        self.assertIn("Pipeline Inspection: Pistol Whip (`1079800`)", md)
        self.assertIn("`vulkan_turnip`", md)
        self.assertIn("UnityGfxDeviceW[CPU 4]", md)
        self.assertIn("**WARNING:** Example warning", md)


if __name__ == "__main__":
    unittest.main()
