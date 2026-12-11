import json
from pathlib import Path
import socket
import struct
import tempfile
import unittest

import numpy as np

from decky_plugin.py_modules import sf_vr_toolkit as tk_mod
from scripts import sf_vr_cdspd as daemon_mod
from scripts import sf_vr_lepton as lepton_mod
from scripts import vr_cdsp_kernel as vk
from scripts import vr_s2d_train as train_mod


def make_fake_hexagon_elf(payload=b"\x00\xc0\x00\x7f" * 8, *, entry=0x88FF0000, machine=164, bss_size=0):
    strtab = b"\x00.shstrtab\x00.payload\x00.bss\x00"
    header = bytearray(52)
    header[:7] = b"\x7fELF\x01\x01\x01"
    struct.pack_into("<H", header, 16, 2)
    struct.pack_into("<H", header, 18, machine)
    struct.pack_into("<I", header, 20, 1)
    pay_off = 52
    str_off = pay_off + len(payload)
    sh_off = (str_off + len(strtab) + 3) & ~3
    pad = bytes(sh_off - (str_off + len(strtab)))
    struct.pack_into("<4I6H", header, 24, entry, 0, sh_off, 0, 52, 0, 0, 40, 4, 1)

    sh_null = struct.pack("<10I", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    sh_str  = struct.pack("<10I", 1, 3, 0, 0, str_off, len(strtab), 0, 0, 1, 0)
    sh_pay  = struct.pack("<10I", 11, 1, 6, entry, pay_off, len(payload), 0, 0, 16, 0)
    sh_bss  = struct.pack("<10I", 20, 8, 3, entry + len(payload), sh_off, bss_size, 0, 0, 4, 0)
    return bytes(header) + payload + strtab + pad + sh_null + sh_str + sh_pay + sh_bss


class VrPipelineTests(unittest.TestCase):
    def test_elf32_payload_extractor_accepts_clean_hexagon_and_rejects_bss_or_wrong_arch(self):
        code = b"\x01\x02\x03\x04" * 16
        self.assertEqual(vk.extract_elf32_section(make_fake_hexagon_elf(code)), code)
        with self.assertRaisesRegex(ValueError, "EM_HEXAGON"):
            vk.extract_elf32_section(make_fake_hexagon_elf(code, machine=183))
        with self.assertRaisesRegex(ValueError, "writable section"):
            vk.extract_elf32_section(make_fake_hexagon_elf(code, bss_size=16))

    def test_default_weights_and_mock_session_preserve_flat_colors_and_match_emulator(self):
        weights = vk.make_default_weights()
        blob = vk.pack_vr_weights(weights)
        self.assertEqual(len(blob), vk.VR_WGT_BYTES)

        # Neutral ITO residual default weights output exact u8=128 (0.0 residual) on flat colors.
        gray = np.full((32, 32, 3), 128, dtype=np.uint8)
        up_res = vk.emulate_vr_s2d_u8(gray, weights)
        self.assertEqual(up_res.shape, (64, 64, 3))
        self.assertEqual(int(np.max(np.abs(up_res.astype(np.int32) - 128))), 0)
        ito_gray = train_mod.upscale_vrs2_ito_rgb8(gray, weights)
        self.assertEqual(int(np.max(np.abs(ito_gray.astype(np.int32) - 128))), 0)

        # Mock session DDR pack -> run_strip -> DDR unpack must equal emulate_vr_s2d_u8 bit-for-bit.
        yy, xx = np.meshgrid(np.arange(32), np.arange(48), indexing="ij")
        rgb = np.stack([(xx * 3 + yy) % 256, (yy * 5 + 30) % 256, (240 - xx * 2) % 256], axis=-1).astype(np.uint8)
        packed_in, mh, mw = vk.pack_rgb8_to_s2d4_u8(rgb)

        sess = daemon_mod._MockVrSession(weights)
        try:
            d_in = sess.io_base
            d_out = d_in + 0x10000
            sess.memory[d_in : d_in + len(packed_in)] = packed_in
            sess.run_strip(mw, mh, 0, mh, d_in, d_out)
            out_bytes = mh * ((mw + 31) // 32) * 6144
            got = vk.unpack_s2d4_u8_to_rgb8(bytes(sess.memory[d_out : d_out + out_bytes]), mh, mw)
            np.testing.assert_array_equal(got, vk.emulate_vr_s2d_u8(rgb, weights))
        finally:
            sess.close()

    def test_daemon_validates_bounds_and_signals_busy_for_fallback(self):
        weights = vk.make_default_weights()
        sess = daemon_mod._MockVrSession(weights)
        try:
            # Overlap and unaligned offsets are rejected.
            self.assertFalse(
                daemon_mod.validate_strip_request(32, 32, 0, 32, sess.io_base + 4, sess.io_base + 0x40000, sess.io_base, sess.win_hi)
            )
            self.assertFalse(
                daemon_mod.validate_strip_request(32, 32, 0, 32, sess.io_base, sess.io_base + 1024, sess.io_base, sess.win_hi)
            )
            self.assertTrue(
                daemon_mod.validate_strip_request(32, 32, 0, 32, sess.io_base, sess.io_base + 0x20000, sess.io_base, sess.win_hi)
            )

            dmn = daemon_mod.VrCdspDaemon(sess, "/tmp/unused.sock", simulate_busy_every=2)
            c_client, c_server = socket.socketpair()
            try:
                req = daemon_mod.REQ_STRUCT.pack(
                    daemon_mod.MAGIC, daemon_mod.OP_RUN_STRIP, 8, 8, 0, 8, sess.io_base, sess.io_base + 0x10000
                )
                # 1st call -> STATUS_OK, 2nd call -> STATUS_BUSY
                self.assertTrue(dmn.handle_request(c_server, req))
                r1 = daemon_mod.RESP_STRUCT.unpack(c_client.recv(32))
                self.assertEqual(r1[1], daemon_mod.STATUS_OK)

                self.assertTrue(dmn.handle_request(c_server, req))
                r2 = daemon_mod.RESP_STRUCT.unpack(c_client.recv(32))
                self.assertEqual(r2[1], daemon_mod.STATUS_BUSY)

                ping = daemon_mod.REQ_STRUCT.pack(daemon_mod.MAGIC, daemon_mod.OP_PING, 0, 0, 0, 0, 0, 0)
                self.assertTrue(dmn.handle_request(c_server, ping))
                rp = daemon_mod.RESP_STRUCT.unpack(c_client.recv(32))
                self.assertEqual((rp[2], rp[3]), (1, 1))
            finally:
                c_client.close()
                c_server.close()
        finally:
            sess.close()

    def test_lepton_installer_stages_bionic_layer_switches_modes_and_cleans_up(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_dir = root / "build"
            (build_dir / "android").mkdir(parents=True)
            (build_dir / "android" / lepton_mod.LAYER_SO_NAME).write_bytes(b"\x7fELF-bionic")

            steam_root = root / "Steam"
            (steam_root / "androidarm64").mkdir(parents=True)

            res = lepton_mod.install_lepton_layer(build_dir, steam_root, roi_size=384)
            self.assertTrue((steam_root / "androidarm64" / lepton_mod.LAYER_SO_NAME).is_file())
            self.assertIn("LEPTON_ENV_ENABLE_SF_VR_UPSCALE=1", res["steam_launch_options"])

            live_file = Path(res["live_config_host"])
            self.assertIn("mode=sgsr1\n", live_file.read_text(encoding="utf-8"))

            lepton_mod.write_live_config(
                live_file, mode="sgsr1_split", compare="fgpu", roi_size=768, hud=1, render_px=1920, sharpness=0.45
            )
            txt = live_file.read_text(encoding="utf-8")
            self.assertIn("mode=sgsr1_split\n", txt)
            self.assertIn("compare=fgpu\n", txt)
            self.assertIn("scale=0.7143\n", txt)
            self.assertIn("render_px=1920\n", txt)
            self.assertIn("sharpness=0.45\n", txt)

            # Subsequent mode switch without --scale or --render-px preserves both.
            lepton_mod.write_live_config(live_file, mode="sgsr1", compare="bilinear", roi_size=768, hud=0)
            txt2 = live_file.read_text(encoding="utf-8")
            self.assertIn("mode=sgsr1\n", txt2)
            self.assertIn("scale=0.7143\n", txt2)
            self.assertIn("render_px=1920\n", txt2)
            self.assertIn("sharpness=0.45\n", txt2)
            self.assertIn("roi=768\n", txt2)
            self.assertIn("hud=0\n", txt2)

            rem = lepton_mod.uninstall_lepton_layer(steam_root)
            self.assertEqual(len(rem["removed"]), 2)
            self.assertFalse((steam_root / "androidarm64" / lepton_mod.LAYER_SO_NAME).exists())

    def test_vrs2_scene_generator_metrics_and_json_roundtrip(self):
        lr_img, hr_img = train_mod.generate_vr_scene_pair(32, 32, seed=7, degradation="box")
        self.assertEqual(lr_img.shape, (32, 32, 3))
        self.assertEqual(hr_img.shape, (64, 64, 3))

        near = train_mod.upscale_nearest_2x_rgb8(lr_img)
        cat = train_mod.upscale_catmull_rom5_rgb8(lr_img)
        m_near = train_mod.compute_metrics(near, hr_img, border=4)
        m_cat = train_mod.compute_metrics(cat, hr_img, border=4)
        self.assertGreater(m_cat["psnr_db"], m_near["psnr_db"])

        w0 = vk.make_default_weights()
        w1 = train_mod.weights_from_dict(train_mod.weights_to_dict(w0))
        self.assertEqual(vk.pack_vr_weights(w0), vk.pack_vr_weights(w1))

    def test_decky_toolkit_discovers_games_and_isolates_per_app_profiles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_dir = root / "build"
            (build_dir / "android").mkdir(parents=True)
            (build_dir / lepton_mod.LAYER_SO_NAME).write_bytes(b"\x7fELF-glibc")
            (build_dir / "android" / lepton_mod.LAYER_SO_NAME).write_bytes(b"\x7fELF-bionic")

            steam_root = root / "Steam"
            (steam_root / "androidarm64").mkdir(parents=True)
            steamapps = steam_root / "steamapps"
            (steamapps / "common" / "SynthRiders").mkdir(parents=True)
            (steamapps / "common" / "SynthRiders" / "SynthRidersFrame.apk").write_bytes(b"PK")
            (steamapps / "common" / "Beat Saber" / "Plugins").mkdir(parents=True)
            (steamapps / "common" / "Beat Saber" / "Plugins" / "UnityOpenXR.dll").write_bytes(b"MZ")
            (steamapps / "common" / "HL2VR" / "bin").mkdir(parents=True)
            (steamapps / "common" / "HL2VR" / "bin" / "openvr_api.dll").write_bytes(b"MZ")

            (steamapps / "appmanifest_885000.acf").write_text('"appid" "885000"\n"name" "Synth Riders"\n"installdir" "SynthRiders"\n')
            (steamapps / "appmanifest_620980.acf").write_text('"appid" "620980"\n"name" "Beat Saber"\n"installdir" "Beat Saber"\n')
            (steamapps / "appmanifest_658920.acf").write_text('"appid" "658920"\n"name" "HL2VR"\n"installdir" "HL2VR"\n')

            tk = tk_mod.SfVrToolkit(
                steam_root=steam_root,
                build_dir=build_dir,
                host_openxr_dir=root / "host_openxr",
                steamvr_settings_path=root / "steamvr.vrsettings",
            )
            staged = tk.ensure_layers_staged()
            self.assertEqual(staged, {"android_bionic": True, "host_glibc": True})

            games = {g["appid"]: g for g in tk.discover_games(query_steam_cef=False)}
            self.assertEqual(games[885000]["runtime"], "lepton_android")
            self.assertEqual(games[620980]["runtime"], "host_proton")
            self.assertEqual(games[658920]["runtime"], "openvr_legacy")
            self.assertFalse(games[658920]["supported"])

            r1 = tk.apply_profile(885000, render_px=1920, mode="sgsr1", apply_steam_cef=False, apply_steamvr=False)
            r2 = tk.apply_profile(620980, render_px=2160, mode="fgpu", apply_steam_cef=False, apply_steamvr=False)
            self.assertEqual(r1["config"]["render_px"], "1920")
            self.assertEqual(r2["config"]["render_px"], "2160")
            self.assertIn("live_885000.ini", tk.build_launch_options_for_app(885000, "lepton_android"))
            self.assertIn("live_620980.ini", tk.build_launch_options_for_app(620980, "host_proton"))


if __name__ == "__main__":
    unittest.main()
