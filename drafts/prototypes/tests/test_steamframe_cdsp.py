import contextlib
import hashlib
import io
import json
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import MagicMock, patch

from scripts import steamframe_cdsp as cdsp


def build_fake_valve_firmware(profile):
    size = profile.firmware_load_offset + profile.dispatch_offset + profile.dispatch_size + 64
    buf = bytearray(size)
    cdsp.ensure_upstream_paths()
    dispatch_orig = bytes(range(profile.dispatch_size))
    start = profile.firmware_load_offset + profile.dispatch_offset
    buf[start : start + profile.dispatch_size] = dispatch_orig
    data = bytes(buf)
    fake_profile = MagicMock()
    fake_profile.abi = profile.abi
    fake_profile.firmware_load_offset = profile.firmware_load_offset
    fake_profile.dispatch_offset = profile.dispatch_offset
    fake_profile.dispatch_size = profile.dispatch_size
    fake_profile.firmware_sha256 = hashlib.sha256(data).hexdigest()
    fake_profile.dispatch_sha256 = hashlib.sha256(dispatch_orig).hexdigest()
    return data, fake_profile


def build_fake_qcom_elf(*, include_sequencer=True):
    seq = b"\x5a" * cdsp.HMX_SEQUENCER_BYTES if include_sequencer else b"\x00" * cdsp.HMX_SEQUENCER_BYTES
    header = bytearray(52)
    header[:4] = b"\x7fELF"
    struct.pack_into("<I", header, 28, 52)
    struct.pack_into("<H", header, 44, 1)
    seg_offset = 52 + 32
    phdr = struct.pack(
        "<8I",
        1,
        seg_offset,
        cdsp.HMX_SEQUENCER_VA,
        0,
        cdsp.HMX_SEQUENCER_BYTES,
        cdsp.HMX_SEQUENCER_BYTES,
        4,
        4096,
    )
    image = bytes(header) + phdr + seq
    seq_hash = hashlib.sha256(b"\x5a" * cdsp.HMX_SEQUENCER_BYTES).hexdigest()
    return image, hashlib.sha256(image).hexdigest(), seq_hash


class CdspProbeTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        try:
            cdsp.ensure_upstream_paths()
        except ValueError as exc:
            self.skipTest(str(exc))
        from framenpu_cdsp.profile import PROFILE

        self.real_profile = PROFILE

    def test_non_target_stops_before_reading_firmware_or_proc(self):
        with (
            patch.object(cdsp.platform, "machine", return_value="x86_64"),
            patch.object(cdsp, "inspect_valve_firmware") as valve_check,
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()) as stderr,
        ):
            self.assertEqual(cdsp.main(["probe"]), 2)
        valve_check.assert_not_called()
        self.assertIn("requires native aarch64 Linux", stderr.getvalue())

    def test_packaged_framenpu_cdsp_payloads_verify_in_pinned_submodule(self):
        status, ok = cdsp.packaged_payload_status()
        self.assertTrue(ok, msg=status)
        self.assertIn("verified runtime", status)

    def test_firmware_and_proc_unix_checks_distinguish_match_and_mismatch(self):
        valve_bytes, fake_profile = build_fake_valve_firmware(self.real_profile)
        valve_file = self.scratch / "cdsp_sm8650.mbn"
        valve_file.write_bytes(valve_bytes)

        status, ok = cdsp.inspect_valve_firmware(valve_file, fake_profile)
        self.assertTrue(ok)
        self.assertIn("matches verified CDSP ABI 9", status)

        tampered = bytearray(valve_bytes)
        tampered[-1] ^= 0xFF
        valve_file.write_bytes(bytes(tampered))
        status, ok = cdsp.inspect_valve_firmware(valve_file, fake_profile)
        self.assertFalse(ok)
        self.assertIn("differs from verified ABI 9", status)

        qcom_bytes, qcom_sha, seq_sha = build_fake_qcom_elf(include_sequencer=True)
        qcom_file = self.scratch / "cdsp.mbn"
        qcom_file.write_bytes(qcom_bytes)
        fake_profile.qcom_sha256 = qcom_sha
        with patch.object(cdsp, "HMX_SEQUENCER_SHA256", seq_sha):
            status, ok = cdsp.inspect_qcom_firmware(qcom_file, fake_profile)
            self.assertTrue(ok, msg=status)
            no_seq_bytes, no_seq_sha, _ = build_fake_qcom_elf(include_sequencer=False)
            qcom_file.write_bytes(no_seq_bytes)
            fake_profile.qcom_sha256 = no_seq_sha
            status, ok = cdsp.inspect_qcom_firmware(qcom_file, fake_profile)
            self.assertFalse(ok)
            self.assertIn("HMX sequencer missing", status)

        proc_unix = self.scratch / "unix"
        proc_unix.write_text(
            "Num RefCount Protocol Flags Type St Inode Path\n"
            "0000: 0002 0000 00010000 0001 01 100 @dsp_service_other\n",
            encoding="utf-8",
        )
        _, ok = cdsp.dsp_service_status(proc_unix)
        self.assertFalse(ok)
        proc_unix.write_text(
            "Num RefCount Protocol Flags Type St Inode Path\n"
            "0000: 0002 0000 00010000 0001 01 100 @dsp_service\n",
            encoding="utf-8",
        )
        _, ok = cdsp.dsp_service_status(proc_unix)
        self.assertTrue(ok)

    def test_probe_allows_unprivileged_dev_mem_until_hmx_required(self):
        with (
            patch.object(cdsp.sys, "platform", "linux"),
            patch.object(cdsp.platform, "machine", return_value="aarch64"),
            patch.object(cdsp.platform, "release", return_value="7.2.0-steamos"),
            patch.object(
                cdsp.platform,
                "freedesktop_os_release",
                return_value={"ID": "steamos", "VERSION_ID": "0.5.11"},
            ),
            patch.object(cdsp.htp, "v75_source", return_value="qcom,sm8650"),
            patch.object(cdsp, "inspect_valve_firmware", return_value=("matched", True)),
            patch.object(cdsp, "inspect_qcom_firmware", return_value=("matched", True)),
            patch.object(cdsp, "dsp_service_status", return_value=("listed", True)),
            patch.object(
                cdsp.htp,
                "node_status",
                return_value=("present, not readable/writable by the current user", False),
            ),
            patch.object(cdsp, "packaged_payload_status", return_value=("verified", True)),
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()) as stderr,
        ):
            self.assertEqual(cdsp.probe(require_hmx_mem=False), 0)
            self.assertEqual(cdsp.probe(require_hmx_mem=True), 2)
        self.assertIn("HMX power requires /dev/mem", stderr.getvalue())


class CdspSmokeTests(unittest.TestCase):
    def test_smoke_and_info_require_explicit_device_flag(self):
        with contextlib.redirect_stderr(io.StringIO()):
            for cmd in (["info"], ["smoke"]):
                with self.assertRaises(SystemExit) as exc:
                    cdsp.main(cmd)
                self.assertEqual(exc.exception.code, 2)

    def test_smoke_checks_known_answers_and_reports_busy_without_cpu_fallback(self):
        try:
            cdsp.ensure_upstream_paths()
        except ValueError as exc:
            self.skipTest(str(exc))
        import framenpu_cdsp

        a, b, bias, expected = cdsp.expected_hmx_tile()
        fake_dev = MagicMock()
        fake_dev.__enter__.return_value = fake_dev
        fake_dev.elementwise.return_value = [[0.0, 0.5, 6.0]]
        fake_dev.add.return_value = [[11.25, 17.5], [13.0, 24.5]]
        fake_dev.matmul.return_value = expected

        with (
            patch.object(framenpu_cdsp, "Device", return_value=fake_dev) as dev_cls,
            contextlib.redirect_stdout(io.StringIO()) as stdout,
            contextlib.redirect_stderr(io.StringIO()) as stderr,
        ):
            self.assertEqual(cdsp.run_smoke(dispatch="direct", hmx=True), 0)
            dev_cls.assert_called_once_with(dispatch="direct")
            fake_dev.matmul.assert_called_once_with(
                a, b, bias=bias, activation="relu", tiles_per_job=2
            )
            self.assertIn("PASS: CDSP known-answer smoke succeeded", stdout.getvalue())

            fake_dev.elementwise.side_effect = framenpu_cdsp.DeviceBusy("tracker active")
            self.assertEqual(cdsp.run_smoke(dispatch="benchmark", hmx=False), 1)
            self.assertIn("BUSY CDSP", stderr.getvalue())

    def test_coexist_interleave_yields_on_busy_without_failing(self):
        try:
            cdsp.ensure_upstream_paths()
        except ValueError as exc:
            self.skipTest(str(exc))
        import framenpu_cdsp

        _, _, _, expected = cdsp.expected_hmx_tile()
        fake_dev = MagicMock()
        fake_dev.__enter__.return_value = fake_dev
        fake_dev.matmul.side_effect = [
            framenpu_cdsp.DeviceBusy("tracking"),
            expected,
            expected,
        ] + [expected] * 50

        buf = io.StringIO()
        with (
            patch.object(framenpu_cdsp, "Device", return_value=fake_dev),
            contextlib.redirect_stdout(buf),
        ):
            self.assertEqual(cdsp.run_coexist(seconds=0.25, hz=20.0, interleave_hmx=True), 0)
        summary = json.loads(buf.getvalue())
        self.assertEqual(summary["mode"], "interleave-hmx")
        self.assertGreaterEqual(summary["busy_yields"], 1)
        self.assertGreaterEqual(summary["completed"], 1)


if __name__ == "__main__":
    unittest.main()
