import json
import pathlib
import tempfile
import unittest
import zipfile

from scripts import sf_vr_bugreport


class TestSfVrBugReport(unittest.TestCase):
    def _make_sample_zip(self, path: pathlib.Path, *, leak_steamid: bool = False, recovered: bool = False) -> None:
        manifest = {
            "schema": 1,
            "srl_version": "v0.1.0",
            "reason": "crash_recovered" if recovered else "manual_stop",
            "recovered_after_crash": recovered,
            "os_boot_id_changed": recovered,
            "started_utc": "2026-12-30T12:00:00Z",
            "stopped_utc": "2026-12-30T12:01:15Z",
            "duration_sec": 75,
            "selected_appid": 620980,
            "final_active_appid": 620980,
            "observed_appids": [620980],
            "privacy_redactions": {"total_redactions": 14, "steam_ids": 5, "user_names": 3},
        }
        telem_summary = {
            "duration_sec": 75,
            "fps": {"samples": 60, "min": 119.4, "median": 120.1, "p95": 120.5, "max": 120.7, "mean": 120.1},
            "reproj_pct": {"samples": 60, "min": 0.0, "median": 0.0, "p95": 0.0, "max": 0.0, "mean": 0.0},
            "app_gpu_ms": {"samples": 60, "min": 4.8, "median": 5.2, "p95": 5.7, "max": 6.1, "mean": 5.25},
            "vph_w": {"samples": 60, "min": 11.2, "median": 11.8, "p95": 12.4, "max": 12.6, "mean": 11.8},
        }
        coredumps = (
            "Process 14865 (Beat Saber.exe) of user 1000 dumped core.\n"
            "#0  0x0000ed864da5d64c n/a (/run/host/usr/lib/libVkLayer_VALVE_rpo.so + 0x83d64c)\n"
            "#3  0x0000ed864da5f1b8 n/a (/run/host/usr/lib/libVkLayer_VALVE_rpo.so + 0x83f1b8)\n"
            "Process 2406 (vrcompositor) terminated with SIGXCPU.\n"
        )
        if leak_steamid:
            coredumps += "user=76561198012345678\n"

        proc_txt = (
            "=== Process Snapshot: AppID=620980 PID=14865 ===\n"
            "  /home/steamos/sf-vr-upscale/build/libXrApiLayer_SF_vr_upscale.so\n"
            "  /run/host/usr/lib/libVkLayer_VALVE_rpo.so\n"
        )
        layers_txt = "  /home/steamos/.local/share/Steam/logs/sf-vr-openxr/libVkLayer_SF_vr_compositor.so (deleted)\n"

        with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("manifest.json", json.dumps(manifest, indent=2))
            zf.writestr("telemetry/telemetry_summary.json", json.dumps(telem_summary, indent=2))
            zf.writestr("srl_config_and_state/live_620980.ini", "mode=crisp\ncompfuse=0\nscenevrs=2\n")
            zf.writestr("system/coredumps_summary.txt", coredumps)
            zf.writestr("game_diagnostics/proc_620980_14865.txt", proc_txt)
            zf.writestr("system/layers_and_binaries.txt", layers_txt)

    def test_analyze_clean_and_recovered_zip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            zp = pathlib.Path(td) / "srl-bugreport-20261230-120115-recovered.zip"
            self._make_sample_zip(zp, leak_steamid=False, recovered=True)

            summary = sf_vr_bugreport.analyze_bugreport_zip(zp)
            self.assertTrue(summary["privacy_audit"]["clean"])
            self.assertEqual(summary["privacy_audit"]["unredacted_steamid64_count"], 0)
            self.assertTrue(summary["manifest"]["recovered_after_crash"])
            self.assertTrue(any("libVkLayer_VALVE_rpo.so" in c for c in summary["crash_highlights"]))
            self.assertTrue(any("SIGXCPU" in c for c in summary["crash_highlights"]))
            self.assertTrue(any("(deleted)" in w for w in summary["warnings"]))
            self.assertTrue(any("Valve RPO layer" in w for w in summary["warnings"]))

            md = sf_vr_bugreport.format_markdown_report(summary)
            self.assertIn("`PASS`", md)
            self.assertIn("`crash_recovered`", md)
            self.assertIn("`120.1`", md)
            self.assertIn("`live_620980.ini`", md)

    def test_privacy_audit_flags_unredacted_steamid(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            zp = pathlib.Path(td) / "srl-bugreport-leak.zip"
            self._make_sample_zip(zp, leak_steamid=True, recovered=False)

            summary = sf_vr_bugreport.analyze_bugreport_zip(zp)
            self.assertFalse(summary["privacy_audit"]["clean"])
            self.assertEqual(summary["privacy_audit"]["unredacted_steamid64_count"], 1)


if __name__ == "__main__":
    unittest.main()
