from pathlib import Path
import tempfile
import unittest

from scripts import sf_vr_lepton as lepton_mod


class VrPipelineTests(unittest.TestCase):
    def test_lepton_installer_stages_bionic_layer_switches_modes_and_cleans_up(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_dir = root / "build"
            (build_dir / "android").mkdir(parents=True)
            (build_dir / "android" / lepton_mod.LAYER_SO_NAME).write_bytes(b"\x7fELF-bionic")

            steam_root = root / "Steam"
            (steam_root / "androidarm64").mkdir(parents=True)

            # Seed OpenVR shim + HL2VR profile in shared_host; uninstall MUST NEVER delete them!
            shared_host = steam_root / "logs" / "sf-vr-openxr"
            shared_host.mkdir(parents=True)
            (shared_host / "libsf_vr_openvr_upscale.so").write_bytes(b"openvr")
            (shared_host / "live_658920.ini").write_text("mode=sgsr2\n", encoding="utf-8")
            (shared_host / "toolkit_profiles.json").write_text('{"658920":{"enabled":true}}\n', encoding="utf-8")

            res = lepton_mod.install_lepton_layer(build_dir, steam_root, roi_size=384, fdm=True, eyetrack=1)
            self.assertTrue((steam_root / "androidarm64" / lepton_mod.LAYER_SO_NAME).is_file())
            self.assertIn("LEPTON_ENV_SF_VR_ENABLE_OPENXR=1", res["steam_launch_options"])
            self.assertIn("ENABLE_VULKAN_FDM_INJECTION_LAYER=1", res["steam_launch_options"])
            self.assertIn("LEPTON_ENV_FDM_DEBUG=enable", res["steam_launch_options"])
            self.assertIn("LEPTON_ENV_FOVE_LEVEL=med", res["steam_launch_options"])

            live_file = Path(res["live_config_host"])
            self.assertIn("mode=sgsr1\n", live_file.read_text(encoding="utf-8"))
            self.assertIn("eyetrack=1\n", live_file.read_text(encoding="utf-8"))
            self.assertIn("fdm=1\n", live_file.read_text(encoding="utf-8"))

            lepton_mod.write_live_config(
                live_file, mode="sgsr1_split", compare="fgpu", roi_size=768, hud=1, render_px=1920, sharpness=0.45, fxaa=1
            )
            txt = live_file.read_text(encoding="utf-8")
            self.assertIn("mode=sgsr1_split\n", txt)
            self.assertIn("compare=fgpu\n", txt)
            self.assertIn("scale=0.7143\n", txt)
            self.assertIn("render_px=1920\n", txt)
            self.assertIn("sharpness=0.45\n", txt)
            self.assertIn("eyetrack=1\n", txt)
            self.assertIn("fxaa=1\n", txt)

            # Subsequent mode switch without --scale or --render-px or --eyetrack preserves all of them!
            lepton_mod.write_live_config(live_file, mode="sgsr1", compare="bilinear", roi_size=768, hud=0)
            txt2 = live_file.read_text(encoding="utf-8")
            self.assertIn("mode=sgsr1\n", txt2)
            self.assertIn("scale=0.7143\n", txt2)
            self.assertIn("render_px=1920\n", txt2)
            self.assertIn("sharpness=0.45\n", txt2)
            self.assertIn("roi=768\n", txt2)
            self.assertIn("hud=0\n", txt2)
            self.assertIn("eyetrack=1\n", txt2)
            self.assertIn("fxaa=1\n", txt2)

            lepton_mod.uninstall_lepton_layer(steam_root)
            self.assertFalse((steam_root / "androidarm64" / lepton_mod.LAYER_SO_NAME).exists())
            # Shared state directory and sibling OpenVR / HL2VR files MUST survive uninstall!
            self.assertTrue((shared_host / "libsf_vr_openvr_upscale.so").is_file())
            self.assertTrue((shared_host / "live_658920.ini").is_file())
            self.assertTrue((shared_host / "toolkit_profiles.json").is_file())


if __name__ == "__main__":
    unittest.main()
