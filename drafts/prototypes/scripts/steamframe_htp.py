"""Read-only Steam Frame metadata probe and opt-in QAIRT HTP context test."""

import argparse
import hashlib
import os
import platform
import stat
import subprocess
import sys
import tempfile
from pathlib import Path


HOST_TARGET = "aarch64-oe-linux-gcc11.2"
FASTRPC = Path("/dev/fastrpc-cdsp")
SECURE_FASTRPC = Path("/dev/fastrpc-cdsp-secure")
DMA_HEAP = Path("/dev/dma_heap/system")
SOC_ID = Path("/sys/devices/soc0/soc_id")
COMPATIBLE = Path("/proc/device-tree/compatible")
TIMEOUT_SECONDS = 60


def v75_source():
    try:
        compatibles = COMPATIBLE.read_bytes().split(b"\0")
    except FileNotFoundError:
        compatibles = []
    if any(value in compatibles for value in (b"qcom,sm8650", b"qcom,sm8650p", b"qcom,qcs8650")):
        return str(COMPATIBLE)
    try:
        soc_id = SOC_ID.read_text(encoding="ascii").strip()
    except FileNotFoundError:
        return None
    return f"{SOC_ID} = {soc_id}" if soc_id in {"557", "577", "657", "658"} else None


def node_status(path):
    try:
        mode = path.stat().st_mode
    except FileNotFoundError:
        return "missing", False
    except OSError as error:
        return f"cannot stat ({error})", False
    if not stat.S_ISCHR(mode):
        return "not a character device", False
    if not os.access(path, os.R_OK | os.W_OK):
        return "present, not readable/writable by the current user", False
    return "present, current user has read/write permission", True


def probe():
    machine = platform.machine()
    print(f"Host: {sys.platform} {machine}, kernel {platform.release()}", flush=True)
    if sys.platform != "linux" or machine != "aarch64":
        print("BLOCKED: requires native aarch64 Linux.", file=sys.stderr)
        return 2

    try:
        os_release = platform.freedesktop_os_release()
        print(f"OS: {os_release.get('ID', 'unknown')} {os_release.get('VERSION_ID', 'unknown')}")
    except OSError as error:
        print(f"OS metadata unavailable: {error}")

    try:
        soc = v75_source()
    except (OSError, UnicodeError) as error:
        print(f"SoC metadata unavailable: {error}")
        soc = None
    print("SoC: " + (f"SM8650 family / HTP v75 ({soc})" if soc else "SM8650 family not detected"))
    rpc_status, rpc_access = node_status(FASTRPC)
    print(f"{FASTRPC}: {rpc_status}")
    for path in (SECURE_FASTRPC, DMA_HEAP):
        status, _ = node_status(path)
        print(f"{path}: {status} (informational only)")

    blockers = []
    if os.getuid() == 0 or os.geteuid() == 0:
        blockers.append("run as a regular user, never with sudo")
    if not soc:
        blockers.append("SM8650-family identification is missing")
    if not rpc_access:
        blockers.append(f"the existing user FastRPC contract is unavailable: {FASTRPC} {rpc_status}")
    if blockers:
        sys.stdout.flush()
        print("BLOCKED: " + "; ".join(blockers) + ".", file=sys.stderr)
        return 2
    print("Preflight passed (metadata only; no device opened and no DSP session tested).")
    return 0


def require_file(path):
    info = path.stat()
    if not stat.S_ISREG(info.st_mode) or not info.st_size or not os.access(path, os.R_OK):
        raise ValueError(f"expected a readable, nonempty regular file: {path}")
    return path


def require_elf(path, elf_class, machine, target):
    with require_file(path).open("rb") as stream:
        header = stream.read(20)
    if (
        len(header) != 20
        or header[:7] != b"\x7fELF" + bytes((elf_class, 1, 1))
        or int.from_bytes(header[18:20], "little") != machine
    ):
        raise ValueError(f"expected a little-endian {target} ELF: {path}")
    return path


def run_htp(qairt_root, context, input_list):
    root = qairt_root.resolve()
    host_lib = root / "lib" / HOST_TARGET
    dsp_lib = root / "lib" / "hexagon-v75" / "unsigned"
    if any(char in str(root) for char in f"{os.pathsep};\n"):
        raise ValueError("QAIRT root must not contain library-path delimiters or newlines")
    runner = require_elf(root / "bin" / HOST_TARGET / "qnn-net-run", 2, 183, "aarch64")
    if not os.access(runner, os.X_OK):
        raise ValueError(f"QAIRT runner is not executable: {runner}")
    backend = require_elf(host_lib / "libQnnHtp.so", 2, 183, "aarch64")
    for name in ("libQnnSystem.so", "libQnnHtpV75Stub.so"):
        require_elf(host_lib / name, 2, 183, "aarch64")
    for name in ("libQnnHtpV75Skel.so", "libQnnHtpV75.so"):
        require_elf(dsp_lib / name, 1, 164, "Hexagon")
    context = require_file(context.resolve())
    input_list = require_file(input_list.resolve())
    samples = [
        line
        for line in input_list.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith(("#", "%"))
    ]
    if len(samples) != 1:
        raise ValueError(f"input list must supply exactly one sample row: {input_list}")

    env = os.environ.copy()
    env.pop("LD_PRELOAD", None)
    env.pop("LD_AUDIT", None)
    env.update(
        LD_LIBRARY_PATH=str(host_lib),
        ADSP_LIBRARY_PATH=str(dsp_lib),
        DSP_LIBRARY_PATH=str(dsp_lib),
    )
    print(f"Running {runner.name} against {backend} (no alternate backend), "
          f"timeout {TIMEOUT_SECONDS}s.", flush=True)
    with tempfile.TemporaryDirectory(prefix="steamframe-htp-") as scratch:
        output_dir = Path(scratch) / "output"
        try:
            result = subprocess.run(
                [
                    str(runner), "--backend", str(backend), "--retrieve_context", str(context),
                    "--input_list", str(input_list), "--output_dir", str(output_dir),
                    "--log_level", "info",
                ],
                cwd=input_list.parent,
                env=env,
                timeout=TIMEOUT_SECONDS,
                check=False,
            )
        except subprocess.TimeoutExpired:
            print("FAIL QNN: runner timed out; stop here and inspect the device.", file=sys.stderr)
            return 1
        except OSError as error:
            print(f"FAIL QNN: could not launch runner; check its ELF loader: {error}", file=sys.stderr)
            return 1
        if result.returncode != 0:
            print(f"FAIL QNN: runner exited {result.returncode}; inspect its loader, "
                  "FastRPC and context diagnostics above.", file=sys.stderr)
            return 1
        outputs = sorted(
            path for path in output_dir.rglob("*.raw")
            if path.is_file() and not path.is_symlink()
        )
        if not outputs or any(path.stat().st_size == 0 for path in outputs):
            print("FAIL QNN: runner did not produce nonempty raw outputs.", file=sys.stderr)
            return 1
        for path in outputs:
            with path.open("rb") as stream:
                digest = hashlib.file_digest(stream, "sha256").hexdigest()
            print(f"SHA256 {path.relative_to(output_dir)} {digest}")
    print("PASS: HTP-only runner produced raw outputs; numerical correctness not checked.")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("probe", help="inspect host/OS and device metadata without opening devices")
    smoke = commands.add_parser("smoke", help="run one serialized QNN context on the HTP backend")
    smoke.add_argument("--run-on-device", action="store_true", required=True)
    smoke.add_argument("--qairt-root", type=Path, required=True)
    smoke.add_argument("--context", type=Path, required=True)
    smoke.add_argument("--input-list", type=Path, required=True)
    args = parser.parse_args(argv)

    status = probe()
    if status or args.command == "probe":
        return status
    try:
        return run_htp(args.qairt_root, args.context, args.input_list)
    except (OSError, ValueError) as error:
        print(f"FAIL smoke setup or I/O: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
