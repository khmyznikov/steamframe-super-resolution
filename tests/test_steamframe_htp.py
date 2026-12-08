import contextlib
import io
import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from scripts import steamframe_htp as htp


class ProbeTests(unittest.TestCase):
    def test_non_target_does_not_check_device_metadata(self):
        with (
            patch.object(htp.platform, "machine", return_value="x86_64"),
            patch.object(htp, "node_status") as node_status,
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()) as errors,
        ):
            self.assertEqual(htp.main(["probe"]), 2)
        node_status.assert_not_called()
        self.assertIn("requires native aarch64 Linux", errors.getvalue())

    def test_probe_rejects_missing_fastrpc_but_not_secure_node_or_heap(self):
        with (
            patch.object(htp.sys, "platform", "linux"),
            patch.object(htp.platform, "machine", return_value="aarch64"),
            patch.object(htp.platform, "release", return_value="test-kernel"),
            patch.object(htp.platform, "freedesktop_os_release", return_value={"ID": "steamos"}),
            patch.object(htp.os, "getuid", return_value=1000, create=True),
            patch.object(htp.os, "geteuid", return_value=1000, create=True),
            patch.object(htp, "v75_source", return_value="test device tree"),
            patch.object(htp, "node_status") as node_status,
            contextlib.redirect_stdout(io.StringIO()) as stdout,
            contextlib.redirect_stderr(io.StringIO()) as errors,
        ):
            node_status.return_value = ("missing", False)
            self.assertEqual(htp.probe(), 2)
            self.assertIn("the existing user FastRPC contract is unavailable", errors.getvalue())

            node_status.side_effect = [("accessible", True), ("missing", False), ("missing", False)]
            self.assertEqual(htp.probe(), 0)
            self.assertIn("no device opened and no DSP session tested", stdout.getvalue())

            with patch.object(htp.os, "geteuid", return_value=0):
                node_status.side_effect = [("accessible", True), ("missing", False), ("missing", False)]
                self.assertEqual(htp.probe(), 2)
                self.assertIn("never with sudo", errors.getvalue())

    def test_regular_file_and_inaccessible_character_device_are_rejected(self):
        node = Mock(spec=Path)
        node.stat.return_value.st_mode = stat.S_IFREG | 0o666
        self.assertEqual(htp.node_status(node), ("not a character device", False))
        node.stat.return_value.st_mode = stat.S_IFCHR | 0o600
        with patch.object(htp.os, "access", return_value=False):
            status, accessible = htp.node_status(node)
        self.assertFalse(accessible)
        self.assertIn("not readable/writable", status)

    def test_soc_identity_uses_exact_compatible_or_known_soc_id(self):
        with tempfile.TemporaryDirectory() as scratch:
            compatible = Path(scratch) / "compatible"
            soc_id = Path(scratch) / "soc_id"
            with patch.multiple(htp, COMPATIBLE=compatible, SOC_ID=soc_id):
                compatible.write_bytes(b"valve,steamframe\0qcom,sm8650\0")
                self.assertEqual(htp.v75_source(), str(compatible))
                compatible.write_bytes(b"qcom,sm8650-other\0")
                self.assertIsNone(htp.v75_source())
                soc_id.write_text("557\n", encoding="ascii")
                self.assertEqual(htp.v75_source(), f"{soc_id} = 557")

    def test_smoke_requires_explicit_opt_in_and_passed_probe(self):
        args = ["smoke", "--qairt-root", "sdk", "--context", "graph", "--input-list", "inputs"]
        with (
            patch.object(htp, "probe", return_value=2) as probe,
            patch.object(htp, "run_htp") as run_htp,
            contextlib.redirect_stderr(io.StringIO()),
        ):
            with self.assertRaises(SystemExit) as rejected:
                htp.main(args)
            self.assertEqual(rejected.exception.code, 2)
            probe.assert_not_called()
            self.assertEqual(htp.main([*args, "--run-on-device"]), 2)
        run_htp.assert_not_called()


class SmokeTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.sdk = self.scratch / "QAIRT SDK"
        self.host_lib = self.sdk / "lib" / htp.HOST_TARGET
        self.dsp_lib = self.sdk / "lib" / "hexagon-v75" / "unsigned"
        self.runner = self.sdk / "bin" / htp.HOST_TARGET / "qnn-net-run"
        self.context = self.scratch / "context.bin"
        self.input_list = self.scratch / "input_list.txt"
        self.context.write_bytes(b"fixture")
        self.input_list.write_text("#output\ninput.raw\n", encoding="utf-8")
        for path in (
            self.runner,
            *(self.host_lib / name for name in (
                "libQnnHtp.so", "libQnnSystem.so", "libQnnHtpV75Stub.so",
            )),
        ):
            self.elf(path, 2, 183)
        self.runner.chmod(0o700)
        for name in ("libQnnHtpV75Skel.so", "libQnnHtpV75.so"):
            self.elf(self.dsp_lib / name, 1, 164)
        self.runner_call = self.enterContext(patch.object(htp.subprocess, "run"))
        self.stdout = self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.errors = self.enterContext(contextlib.redirect_stderr(io.StringIO()))

    @staticmethod
    def elf(path, elf_class, machine):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"\x7fELF" + bytes((elf_class, 1, 1)) + bytes(11)
                         + machine.to_bytes(2, "little"))

    @staticmethod
    def fake_result(command, code=0, raw=b"test"):
        output = Path(command[command.index("--output_dir") + 1])
        if raw is not None:
            result = output / "Result_0"
            result.mkdir(parents=True)
            (result / "output.raw").write_bytes(raw)
        return subprocess.CompletedProcess(command, code)

    def test_scoped_htp_only_execution_and_fresh_output_hash(self):
        self.runner_call.side_effect = lambda command, **_: self.fake_result(command)
        with patch.dict(os.environ, {
            "LD_PRELOAD": "ambient.so",
            "LD_LIBRARY_PATH": "/ambient/libs",
            "ADSP_LIBRARY_PATH": "/ambient/dsp",
        }):
            self.assertEqual(htp.run_htp(self.sdk, self.context, self.input_list), 0)
            self.assertEqual(os.environ["LD_PRELOAD"], "ambient.so")

        (command,), kwargs = self.runner_call.call_args
        output = Path(command[command.index("--output_dir") + 1])
        self.assertEqual(command, [
            str(self.runner), "--backend", str(self.host_lib / "libQnnHtp.so"),
            "--retrieve_context", str(self.context), "--input_list", str(self.input_list),
            "--output_dir", str(output), "--log_level", "info",
        ])
        self.assertEqual(kwargs["cwd"], self.input_list.parent)
        self.assertEqual(kwargs["timeout"], 60)
        self.assertNotIn("LD_PRELOAD", kwargs["env"])
        self.assertEqual(kwargs["env"]["LD_LIBRARY_PATH"], str(self.host_lib))
        self.assertEqual(kwargs["env"]["ADSP_LIBRARY_PATH"], str(self.dsp_lib))
        self.assertEqual(kwargs["env"]["DSP_LIBRARY_PATH"], str(self.dsp_lib))
        self.assertFalse(output.parent.exists())
        self.assertIn(
            "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08",
            self.stdout.getvalue(),
        )

    def test_unsuccessful_process_cannot_pass_even_with_outputs(self):
        self.runner_call.side_effect = lambda command, **_: self.fake_result(command, code=7)
        self.assertEqual(htp.run_htp(self.sdk, self.context, self.input_list), 1)
        self.runner_call.assert_called_once()
        self.assertIn("runner exited 7", self.errors.getvalue())
        self.assertNotIn("PASS", self.stdout.getvalue())

    def test_zero_exit_requires_nonempty_raw_outputs(self):
        for raw in (None, b""):
            with self.subTest(raw=raw):
                self.runner_call.side_effect = lambda command, **_: self.fake_result(command, raw=raw)
                self.assertEqual(htp.run_htp(self.sdk, self.context, self.input_list), 1)
        self.assertIn("did not produce nonempty raw outputs", self.errors.getvalue())
        self.assertNotIn("PASS", self.stdout.getvalue())

    def test_timeout_reports_failure_without_retrying(self):
        self.runner_call.side_effect = subprocess.TimeoutExpired([str(self.runner)], 60)
        self.assertEqual(htp.run_htp(self.sdk, self.context, self.input_list), 1)
        self.runner_call.assert_called_once()
        self.assertIn("runner timed out", self.errors.getvalue())

    def test_wrong_elf_architecture_and_multiple_sample_rows_are_refused(self):
        self.input_list.write_text("input1.raw\ninput2.raw\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "exactly one sample row"):
            htp.run_htp(self.sdk, self.context, self.input_list)
        self.elf(self.host_lib / "libQnnHtp.so", 2, 62)
        with self.assertRaisesRegex(ValueError, "aarch64 ELF: .*libQnnHtp.so"):
            htp.run_htp(self.sdk, self.context, self.input_list)
        self.runner_call.assert_not_called()


if __name__ == "__main__":
    unittest.main()
