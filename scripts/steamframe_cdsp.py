"""Read-only Steam Frame stock-firmware CDSP probe and opt-in dispatch smoke test."""

import argparse
import array
import ctypes
import hashlib
import json
import math
import mmap
import os
import platform
import socket
import stat
import struct
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from scripts import steamframe_htp as htp

DEV_MEM = Path("/dev/mem")
PROC_NET_UNIX = Path("/proc/net/unix")
MAX_FIRMWARE_BYTES = 64 << 20
HMX_SEQUENCER_VA = 0xF02411F0
HMX_SEQUENCER_BYTES = 304
HMX_SEQUENCER_SHA256 = "b32772aa3effca0ebc32a41dd3b28b47df9fcc2a01dfd9818294d35e2d36187c"


def ensure_upstream_paths():
    framenpu_src = REPO_ROOT / "upstream" / "framenpu" / "src"
    cdsp_src = REPO_ROOT / "upstream" / "framenpu-cdsp" / "src"
    missing = [
        str(path)
        for path, pkg in ((framenpu_src, "framenpu"), (cdsp_src, "framenpu_cdsp"))
        if not (path / pkg / "__init__.py").is_file()
    ]
    if missing:
        raise ValueError(
            "missing pinned upstream submodule sources ("
            + ", ".join(missing)
            + "); run 'git submodule update --init'"
        )
    for path in (cdsp_src, framenpu_src):
        text = str(path)
        if text not in sys.path:
            sys.path.insert(0, text)


def _read_bounded_file(path, limit=MAX_FIRMWARE_BYTES):
    try:
        info = path.stat()
    except FileNotFoundError:
        return None, "missing"
    except OSError as error:
        return None, f"cannot stat ({error})"
    if not stat.S_ISREG(info.st_mode):
        return None, "not a regular file"
    if info.st_size <= 0 or info.st_size > limit:
        return None, f"unexpected size ({info.st_size} bytes)"
    if not os.access(path, os.R_OK):
        return None, "present, not readable by the current user"
    try:
        data = path.read_bytes()
    except OSError as error:
        return None, f"read failed ({error})"
    if len(data) != info.st_size:
        return None, "size changed during read"
    return data, None


def inspect_valve_firmware(path, profile):
    data, error = _read_bounded_file(path)
    if error is not None:
        return error, False
    digest = hashlib.sha256(data).hexdigest()
    start = profile.firmware_load_offset + profile.dispatch_offset
    end = start + profile.dispatch_size
    if len(data) < end:
        return f"SHA-256 {digest}, truncated before dispatch window ({len(data)} bytes)", False
    dispatch_digest = hashlib.sha256(data[start:end]).hexdigest()
    if digest == profile.firmware_sha256 and dispatch_digest == profile.dispatch_sha256:
        return (
            f"matches verified CDSP ABI {profile.abi} profile "
            f"(SHA-256 {digest[:16]}..., dispatch {dispatch_digest[:16]}...)",
            True,
        )
    return (
        f"SHA-256 {digest} (dispatch {dispatch_digest}) differs from verified "
        f"ABI {profile.abi} profile {profile.firmware_sha256}",
        False,
    )


def _has_hmx_sequencer(image):
    if len(image) < 52 or image[:4] != b"\x7fELF":
        return False
    try:
        phoff = struct.unpack_from("<I", image, 28)[0]
        phnum = struct.unpack_from("<H", image, 44)[0]
        for index in range(phnum):
            entry_off = phoff + index * 32
            if entry_off + 32 > len(image):
                return False
            seg_type, offset, vaddr, _, filesz, _, _, _ = struct.unpack_from("<8I", image, entry_off)
            if (
                seg_type == 1
                and vaddr <= HMX_SEQUENCER_VA
                and HMX_SEQUENCER_VA + HMX_SEQUENCER_BYTES <= vaddr + filesz
            ):
                start = offset + (HMX_SEQUENCER_VA - vaddr)
                end = start + HMX_SEQUENCER_BYTES
                if end <= len(image):
                    chunk = image[start:end]
                    if hashlib.sha256(chunk).hexdigest() == HMX_SEQUENCER_SHA256:
                        return True
    except struct.error:
        return False
    return False


def inspect_qcom_firmware(path, profile):
    data, error = _read_bounded_file(path)
    if error is not None:
        return error, False
    digest = hashlib.sha256(data).hexdigest()
    sequencer = _has_hmx_sequencer(data)
    if digest == profile.qcom_sha256 and sequencer:
        return f"matches verified SM8650 HMX profile (SHA-256 {digest[:16]}...)", True
    seq_note = "HMX sequencer present" if sequencer else "HMX sequencer missing"
    return (
        f"SHA-256 {digest} ({seq_note}) differs from verified {profile.qcom_sha256}",
        False,
    )


def dsp_service_status(proc_unix=PROC_NET_UNIX):
    try:
        lines = proc_unix.read_text(encoding="utf-8", errors="replace").splitlines()
    except FileNotFoundError:
        return "missing /proc/net/unix", False
    except OSError as error:
        return f"cannot read {proc_unix} ({error})", False
    for line in lines[1:]:
        fields = line.split()
        if len(fields) >= 8 and fields[7] == "@dsp_service":
            return f"abstract socket listed in {proc_unix}", True
    return f"not listed in {proc_unix}", False


def packaged_payload_status():
    try:
        ensure_upstream_paths()
        from framenpu_cdsp.mercury_device import BUNDLED_JOBS, open_image
        from framenpu_cdsp.provenance import verify_kernel

        kernel = verify_kernel()
        _, _, features = open_image(BUNDLED_JOBS)
    except Exception as error:
        return f"invalid ({error})", False
    return (
        f"verified runtime ({kernel['sha256'][:16]}...) and Mercury image "
        f"({features.sha256[:16]}...)",
        True,
    )


def probe(*, require_qcom=True, require_hmx_mem=False, valve_path=None, qcom_path=None):
    machine = platform.machine()
    print(f"Host: {sys.platform} {machine}, kernel {platform.release()}", flush=True)
    if sys.platform != "linux" or machine != "aarch64":
        print("BLOCKED: requires native aarch64 Linux.", file=sys.stderr)
        return 2

    try:
        ensure_upstream_paths()
        from framenpu_cdsp.profile import PROFILE
    except Exception as error:
        print(f"BLOCKED: {error}.", file=sys.stderr)
        return 2

    try:
        os_release = platform.freedesktop_os_release()
        print(f"OS: {os_release.get('ID', 'unknown')} {os_release.get('VERSION_ID', 'unknown')}")
    except OSError as error:
        print(f"OS metadata unavailable: {error}")

    try:
        soc = htp.v75_source()
    except (OSError, UnicodeError) as error:
        print(f"SoC metadata unavailable: {error}")
        soc = None
    print("SoC: " + (f"SM8650 family / Hexagon v75 ({soc})" if soc else "SM8650 family not detected"))

    valve_target = Path(PROFILE.firmware_path) if valve_path is None else Path(valve_path)
    qcom_target = Path(PROFILE.qcom_path) if qcom_path is None else Path(qcom_path)
    valve_status, valve_ok = inspect_valve_firmware(valve_target, PROFILE)
    qcom_status, qcom_ok = inspect_qcom_firmware(qcom_target, PROFILE)
    service_status, service_ok = dsp_service_status()
    mem_status, mem_access = htp.node_status(DEV_MEM)
    payload_status, payload_ok = packaged_payload_status()

    print(f"{valve_target.as_posix()}: {valve_status}")
    qcom_suffix = "" if require_qcom else " (informational only)"
    print(f"{qcom_target.as_posix()}: {qcom_status}{qcom_suffix}")
    print(f"@dsp_service: {service_status}")
    mem_suffix = (
        " (required for HMX power)"
        if require_hmx_mem
        else " (informational; required only for HMX power)"
    )
    print(f"{DEV_MEM.as_posix()}: {mem_status}{mem_suffix}")
    print(f"framenpu-cdsp payloads: {payload_status}")

    blockers = []
    if not soc:
        blockers.append("SM8650-family identification is missing")
    if not valve_ok:
        blockers.append(f"Valve CDSP firmware profile mismatch: {valve_status}")
    if require_qcom and not qcom_ok:
        blockers.append(f"Qualcomm CDSP firmware profile mismatch: {qcom_status}")
    if not service_ok:
        blockers.append(f"stock DSP service unavailable: {service_status}")
    if require_hmx_mem and not mem_access:
        blockers.append(f"HMX power requires {DEV_MEM.as_posix()}: {mem_status}")
    if not payload_ok:
        blockers.append(f"packaged CDSP payloads failed verification: {payload_status}")
    if blockers:
        sys.stdout.flush()
        print("BLOCKED: " + "; ".join(blockers) + ".", file=sys.stderr)
        return 2
    print(
        "Preflight passed (read-only metadata and firmware hashes; no socket or device opened)."
    )
    return 0


def expected_hmx_tile():
    a = [[float(((r + k) % 5) - 2) for k in range(32)] for r in range(32)]
    b = [[float(((k - c) % 5) - 2) for c in range(32)] for k in range(32)]
    bias = [0.5 * c for c in range(32)]
    expected = []
    for r in range(32):
        row = []
        for c in range(32):
            acc = sum(a[r][k] * b[k][c] for k in range(32)) + bias[c]
            row.append(max(0.0, acc))
        expected.append(row)
    return a, b, bias, expected


def run_info():
    ensure_upstream_paths()
    from framenpu_cdsp import Device, DeviceBusy, FrameNPUError, RecoveryRequired, UnsupportedFirmware
    from framenpu_cdsp.profile import PROFILE

    try:
        with Device() as device:
            status = device.status()
    except UnsupportedFirmware as error:
        print(f"BLOCKED CDSP firmware: {error}", file=sys.stderr)
        return 2
    except DeviceBusy as error:
        print(f"BUSY CDSP: {error}", file=sys.stderr)
        return 1
    except RecoveryRequired as error:
        print(f"FAIL CDSP recovery required: {error}", file=sys.stderr)
        return 1
    except (FrameNPUError, OSError) as error:
        print(f"FAIL CDSP status: {error}", file=sys.stderr)
        return 1

    print(json.dumps(status, indent=2))
    if status.get("abi") != PROFILE.abi or status.get("poisoned"):
        print("FAIL CDSP: unexpected ABI or poisoned transport state.", file=sys.stderr)
        return 1
    return 0


def run_smoke(*, dispatch="benchmark", hmx=False):
    ensure_upstream_paths()
    from framenpu_cdsp import Device, DeviceBusy, FrameNPUError, RecoveryRequired, UnsupportedFirmware

    try:
        with Device(dispatch=dispatch) as device:
            clipped = device.elementwise([[-2.0, 0.5, 9.0]], activation="clip", minimum=0.0, maximum=6.0)
            if clipped != [[0.0, 0.5, 6.0]]:
                print(f"FAIL CDSP: unexpected clip output {clipped!r}", file=sys.stderr)
                return 1
            added = device.add([[1.25, -2.5], [3.0, 4.5]], [[10.0, 20.0]])
            if added != [[11.25, 17.5], [13.0, 24.5]]:
                print(f"FAIL CDSP: unexpected add output {added!r}", file=sys.stderr)
                return 1
            if hmx:
                a, b, bias, expected = expected_hmx_tile()
                product = device.matmul(
                    a,
                    b,
                    bias=bias,
                    activation="relu",
                    tiles_per_job=2 if dispatch == "direct" else 1,
                )
                if product != expected:
                    print("FAIL CDSP: 32x32 HMX matmul output mismatch.", file=sys.stderr)
                    return 1
    except UnsupportedFirmware as error:
        print(f"BLOCKED CDSP firmware: {error}", file=sys.stderr)
        return 2
    except DeviceBusy as error:
        print(
            f"BUSY CDSP: operation gate is held by another client ({error}); "
            "do not stop tracking services—retry when idle.",
            file=sys.stderr,
        )
        return 1
    except RecoveryRequired as error:
        print(
            f"FAIL CDSP recovery required: {error}; stop using this session and do not force-clear state.",
            file=sys.stderr,
        )
        return 1
    except (FrameNPUError, OSError, ValueError) as error:
        print(f"FAIL CDSP smoke: {error}", file=sys.stderr)
        return 1

    mode = f"dispatch={dispatch}, hmx={'on' if hmx else 'off'}"
    print(f"PASS: CDSP known-answer smoke succeeded ({mode}, no CPU fallback).")
    return 0


def _open_readonly_cdsp_view(profile):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(3)
    fds = []
    mem = None
    try:
        sock.connect("\0dsp_service")
        greeting = bytearray()
        while len(greeting) < 4:
            part, controls, flags, _ = sock.recvmsg(4 - len(greeting), socket.CMSG_SPACE(64))
            for level, kind, raw in controls:
                if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                    arr = array.array("i")
                    arr.frombytes(raw[: len(raw) // arr.itemsize * arr.itemsize])
                    fds.extend(arr)
            if (flags & socket.MSG_CTRUNC) or not part:
                raise RuntimeError("unexpected @dsp_service descriptor handshake")
            greeting.extend(part)
        if greeting != b"ADSP" or len(fds) != 2 or os.fstat(fds[1]).st_size != profile.size:
            raise RuntimeError("unexpected @dsp_service greeting or shared arena size")
        sock.sendall(struct.pack("<I", 4))
        mem = mmap.mmap(
            fds[1], profile.size, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ, offset=0x80000000
        )
        if struct.unpack_from("<QQ", mem, 0xA90000) != (profile.magic, profile.abi):
            raise RuntimeError("shared CDSP ABI 9 magic mismatch")
        return sock, fds, mem
    except BaseException:
        if mem is not None:
            mem.close()
        for fd in fds:
            os.close(fd)
        sock.close()
        raise


def run_coexist(*, seconds=5.0, hz=72.0, interleave_hmx=False):
    if not math.isfinite(seconds) or not 0.2 <= seconds <= 300.0:
        raise ValueError("seconds must be between 0.2 and 300")
    if not math.isfinite(hz) or not 1.0 <= hz <= 240.0:
        raise ValueError("hz must be between 1 and 240")
    ensure_upstream_paths()
    from framenpu_cdsp import Device, DeviceBusy, FrameNPUError, RecoveryRequired, UnsupportedFirmware
    from framenpu_cdsp._mercury_common import BLOB_FLAG
    from framenpu_cdsp.profile import PROFILE

    if not interleave_hmx:
        try:
            sock, fds, mem = _open_readonly_cdsp_view(PROFILE)
        except OSError as error:
            print(f"FAIL CDSP coexist handshake: {error}", file=sys.stderr)
            return 1
        except RuntimeError as error:
            print(f"BLOCKED CDSP coexist: {error}", file=sys.stderr)
            return 2

        try:
            samples = 0
            busy_samples = 0
            blob_set_samples = 0
            transitions = 0
            prev_busy = False
            busy_started = None
            max_busy_ms = 0.0
            t0 = time.monotonic()
            deadline = t0 + seconds
            while True:
                now = time.monotonic()
                if now >= deadline:
                    break
                state, cmd, owner = struct.unpack_from("<3I", mem, PROFILE.control)
                (cb,) = struct.unpack_from("<I", mem, PROFILE.callback)
                (blob,) = struct.unpack_from("<I", mem, BLOB_FLAG)
                busy = not (state == 1 and cmd == 0 and owner == 1 and cb == 0)
                samples += 1
                if blob:
                    blob_set_samples += 1
                if busy:
                    busy_samples += 1
                    if not prev_busy:
                        transitions += 1
                        busy_started = now
                elif prev_busy and busy_started is not None:
                    max_busy_ms = max(max_busy_ms, (now - busy_started) * 1000.0)
                    busy_started = None
                prev_busy = busy
                time.sleep(0.0005)
            elapsed = max(1e-6, time.monotonic() - t0)
            if prev_busy and busy_started is not None:
                max_busy_ms = max(max_busy_ms, (time.monotonic() - busy_started) * 1000.0)
        finally:
            mem.close()
            for fd in fds:
                os.close(fd)
            sock.close()

        summary = {
            "mode": "passive-readonly",
            "seconds": round(elapsed, 3),
            "samples": samples,
            "sample_hz": round(samples / elapsed, 1),
            "cdsp_busy_pct": round(100.0 * busy_samples / max(1, samples), 3),
            "cdsp_idle_pct": round(100.0 * (samples - busy_samples) / max(1, samples), 3),
            "busy_episodes": transitions,
            "busy_episodes_per_sec": round(transitions / elapsed, 2),
            "max_busy_burst_ms": round(max_busy_ms, 3),
            "featurenn_blob_flag_pct": round(100.0 * blob_set_samples / max(1, samples), 3),
        }
        print(json.dumps(summary, indent=2))
        return 0

    a, b, bias, expected = expected_hmx_tile()
    period = 1.0 / hz
    attempts = 0
    completed = 0
    busy_yields = 0
    latencies_ms = []
    try:
        with Device(dispatch="direct", claim_timeout=0.0015) as device:
            t0 = time.monotonic()
            deadline = t0 + seconds
            next_tick = t0
            while True:
                now = time.monotonic()
                if now >= deadline:
                    break
                if now < next_tick:
                    time.sleep(min(0.001, next_tick - now))
                    continue
                next_tick += period
                attempts += 1
                call_t0 = time.monotonic()
                try:
                    out = device.matmul(a, b, bias=bias, activation="relu", tiles_per_job=2)
                except DeviceBusy:
                    busy_yields += 1
                    continue
                latencies_ms.append((time.monotonic() - call_t0) * 1000.0)
                if out != expected:
                    print("FAIL CDSP coexist: HMX output mismatch during interleave.", file=sys.stderr)
                    return 1
                completed += 1
    except UnsupportedFirmware as error:
        print(f"BLOCKED CDSP firmware: {error}", file=sys.stderr)
        return 2
    except (RecoveryRequired, FrameNPUError, OSError) as error:
        print(f"FAIL CDSP coexist: {error}", file=sys.stderr)
        return 1

    latencies_ms.sort()
    p50 = latencies_ms[len(latencies_ms) // 2] if latencies_ms else 0.0
    p95 = latencies_ms[min(len(latencies_ms) - 1, int(0.95 * len(latencies_ms)))] if latencies_ms else 0.0
    pmax = latencies_ms[-1] if latencies_ms else 0.0
    summary = {
        "mode": "interleave-hmx",
        "target_hz": hz,
        "seconds": round(seconds, 3),
        "attempts": attempts,
        "completed": completed,
        "busy_yields": busy_yields,
        "busy_yield_pct": round(100.0 * busy_yields / max(1, attempts), 3),
        "latency_ms_p50": round(p50, 3),
        "latency_ms_p95": round(p95, 3),
        "latency_ms_max": round(pmax, 3),
    }
    print(json.dumps(summary, indent=2))
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    probe_cmd = commands.add_parser(
        "probe", help="inspect stock OS, @dsp_service, and CDSP firmware hashes without opening devices"
    )
    probe_cmd.add_argument(
        "--require-hmx-mem",
        action="store_true",
        help="also require read/write access to /dev/mem for HMX power setup",
    )
    info_cmd = commands.add_parser(
        "info", help="connect to @dsp_service and print read-only ABI/gate status"
    )
    info_cmd.add_argument("--run-on-device", action="store_true", required=True)
    smoke_cmd = commands.add_parser(
        "smoke", help="run a bounded known-answer job on the stock CDSP without CPU fallback"
    )
    smoke_cmd.add_argument("--run-on-device", action="store_true", required=True)
    smoke_cmd.add_argument(
        "--dispatch",
        choices=("benchmark", "direct"),
        default="benchmark",
        help="stock benchmark callback (default, no dispatch patch) or reversible direct mode",
    )
    smoke_cmd.add_argument(
        "--hmx",
        action="store_true",
        help="also run a 32x32 HMX matrix check (requires /dev/mem access)",
    )
    coexist_cmd = commands.add_parser(
        "coexist",
        help="measure background CDSP tracking duty cycle (read-only) or non-blocking HMX interleave",
    )
    coexist_cmd.add_argument("--run-on-device", action="store_true", required=True)
    coexist_cmd.add_argument("--seconds", type=float, default=5.0)
    coexist_cmd.add_argument("--hz", type=float, default=72.0)
    coexist_cmd.add_argument(
        "--interleave-hmx",
        action="store_true",
        help="submit non-blocking 1.5 ms claim-timeout HMX jobs at --hz (requires /dev/mem)",
    )
    args = parser.parse_args(argv)

    if args.command == "probe":
        return probe(require_hmx_mem=args.require_hmx_mem)
    if args.command == "info":
        status = probe(require_qcom=False, require_hmx_mem=False)
        return status if status else run_info()
    if args.command == "coexist":
        status = probe(require_qcom=args.interleave_hmx, require_hmx_mem=args.interleave_hmx)
        if status:
            return status
        try:
            return run_coexist(
                seconds=args.seconds, hz=args.hz, interleave_hmx=args.interleave_hmx
            )
        except ValueError as error:
            print(f"FAIL coexist setup: {error}", file=sys.stderr)
            return 2
    status = probe(require_qcom=args.hmx, require_hmx_mem=args.hmx)
    return status if status else run_smoke(dispatch=args.dispatch, hmx=args.hmx)


if __name__ == "__main__":
    sys.exit(main())
