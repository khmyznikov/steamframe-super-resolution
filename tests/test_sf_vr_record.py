import unittest

from scripts import sf_vr_record


class TestSfVrRecord(unittest.TestCase):
    def test_default_1080p60_preset(self):
        parser = sf_vr_record.build_arg_parser()
        args = parser.parse_args(["record", "--local", "--label", "clip_a", "--duration", "8"])
        req = sf_vr_record.resolve_record_params(args)
        self.assertEqual(req["width"], 1920)
        self.assertEqual(req["height"], 1080)
        self.assertEqual(req["fps"], 60)
        self.assertEqual(req["bitrate_mbps"], 30)
        self.assertEqual(req["eye"], "right")
        self.assertEqual(req["crop"], 1)
        self.assertEqual(req["backend"], "egl")
        self.assertEqual(req["codec"], "h264")
        self.assertTrue(req["audio"])

    def test_square_and_max16x9_presets_and_overrides(self):
        parser = sf_vr_record.build_arg_parser()
        sq = sf_vr_record.resolve_record_params(
            parser.parse_args(["record", "--ssh", "steamos@10.86.200.233", "--preset", "square"])
        )
        self.assertEqual((sq["width"], sq["height"], sq["crop"]), (1920, 1920, 0))

        mx = sf_vr_record.resolve_record_params(
            parser.parse_args([
                "record", "--local", "--preset", "max16x9", "--codec", "hevc",
                "--no-crop", "--no-audio", "--eye", "left",
            ])
        )
        self.assertEqual((mx["width"], mx["height"]), (2048, 1152))
        self.assertEqual(mx["codec"], "hevc")
        self.assertEqual(mx["crop"], 0)
        self.assertEqual(mx["eye"], "left")
        self.assertFalse(mx["audio"])

        win = sf_vr_record.resolve_record_params(
            parser.parse_args(["record", "--local", "--preset", "window"])
        )
        self.assertEqual(win["overlay"], "window")
        self.assertEqual((win["width"], win["height"], win["bitrate_mbps"]), (1920, 1080, 45))

    def test_rejects_odd_or_tiny_dimensions(self):
        parser = sf_vr_record.build_arg_parser()
        with self.assertRaises(ValueError):
            sf_vr_record.resolve_record_params(
                parser.parse_args(["record", "--local", "--width", "1921", "--height", "1080"])
            )
        with self.assertRaises(ValueError):
            sf_vr_record.resolve_record_params(
                parser.parse_args(["record", "--local", "--width", "64", "--height", "64"])
            )


if __name__ == "__main__":
    unittest.main()
