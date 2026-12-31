#!/usr/bin/env python3
"""Sync, build, test, and atomically deploy Steam Frame VR layers + sf_vr_hud.

Works either locally on the Steam Frame (--local) or remotely from Windows/macOS/Linux
over SSH (--ssh steamos@10.86.200.233 --ssh-key ~/.ssh/id_ed25519_steamframe).

Note on hostname resolution:
  Over USB-NCM, Steam Frame is typically reachable at 10.86.200.233 (host 10.86.200.234/29).
  Corporate/VPN DNS suffixes can resolve bare 'frame' to an unrelated host; prefer the IP
  or verify with `check` first.
"""

from __future__ import annotations

import argparse
from datetime import datetime
import io
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tarfile

REPO_ROOT = Path(__file__).resolve().parents[1]
_MONTHS_ASCII = ("Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec")


def format_local_build_timestamp(dt: datetime | None = None) -> str:
    now = dt or datetime.now()
    return f"{_MONTHS_ASCII[now.month - 1]} {now.day:02d}, {now.year:04d} {now.hour:02d}:{now.minute:02d}"
DEFAULT_REMOTE_DIR = "/home/steamos/sf-vr-upscale"
SYNC_SUBPATHS = ("vr", "scripts", "tests", "README.md")
EXCLUDE_NAMES = {"__pycache__", ".git", "build", "artifacts", "captures"}


def build_source_tarball(repo_root: Path = REPO_ROOT) -> bytes:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for rel in SYNC_SUBPATHS:
            src = repo_root / rel
            if not src.exists():
                continue
            for p in ([src] if src.is_file() else sorted(src.rglob("*"))):
                rel_parts = p.relative_to(repo_root).parts
                if any(part in EXCLUDE_NAMES or part.endswith(".pyc") for part in rel_parts):
                    continue
                if p.is_dir():
                    continue
                arcname = "/".join(rel_parts)
                data = p.read_bytes()
                if p.suffix in {".sh", ".py", ".c", ".cpp", ".h", ".frag", ".vert", ".comp"}:
                    data = data.replace(b"\r\n", b"\n")
                ti = tarfile.TarInfo(name=arcname)
                ti.size = len(data)
                ti.mode = 0o755 if p.suffix == ".sh" else 0o644
                tf.addfile(ti, io.BytesIO(data))
    return buf.getvalue()


def _ssh_cmd(target: str, ssh_key: str | None, remote_bash: str) -> list[str]:
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if ssh_key:
        cmd += ["-i", os.path.expanduser(ssh_key)]
    cmd += [target, f"bash -lc {shlex.quote(remote_bash)}"]
    return cmd


def run_target_script(
    script: str,
    *,
    ssh: str | None = None,
    ssh_key: str | None = None,
    stdin_bytes: bytes | None = None,
    check: bool = True,
) -> subprocess.CompletedProcess:
    if ssh:
        cmd = _ssh_cmd(ssh, ssh_key, script)
    else:
        cmd = ["bash", "-lc", script]
    proc = subprocess.run(cmd, input=stdin_bytes, capture_output=True, check=False)
    if check and proc.returncode != 0:
        sys.stderr.write(proc.stdout.decode("utf-8", errors="replace"))
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise RuntimeError(f"target command failed with exit code {proc.returncode}")
    return proc


def sync_sources_to_remote(ssh: str, ssh_key: str | None, remote_dir: str, repo_root: Path = REPO_ROOT) -> int:
    tar_bytes = build_source_tarball(repo_root)
    script = (
        f"set -euo pipefail; "
        f"mkdir -p {shlex.quote(remote_dir)}; "
        f"rm -rf {shlex.quote(remote_dir)}/vr {shlex.quote(remote_dir)}/scripts {shlex.quote(remote_dir)}/tests; "
        f"tar -xzf - -C {shlex.quote(remote_dir)}"
    )
    run_target_script(script, ssh=ssh, ssh_key=ssh_key, stdin_bytes=tar_bytes, check=True)
    return len(tar_bytes)


def make_check_script(remote_dir: str) -> str:
    return f"""
python3 - <<'PY'
import json, os, subprocess

def sh(cmd):
    p = subprocess.run(cmd, shell=True, text=True, capture_output=True)
    return p.stdout.strip()

vrc_pid = sh("pidof vrcompositor")
deleted_comp = False
comp_mapped = False
if vrc_pid:
    first_pid = vrc_pid.split()[0]
    try:
        maps = open(f"/proc/{{first_pid}}/maps", encoding="utf-8", errors="ignore").read()
        for line in maps.splitlines():
            if "libVkLayer_SF_vr_compositor.so" in line:
                comp_mapped = True
                if "(deleted)" in line:
                    deleted_comp = True
    except OSError:
        pass

info = {{
    "hostname": sh("hostname"),
    "arch": sh("uname -m"),
    "kernel": sh("uname -r"),
    "gpu_freq_path": os.path.exists("/sys/class/devfreq/3d00000.gpu/cur_freq"),
    "remote_dir_exists": os.path.isdir({remote_dir!r}),
    "vrcompositor_pid": vrc_pid or None,
    "compositor_layer_mapped": comp_mapped,
    "compositor_layer_stale_deleted": deleted_comp,
    "sf_vr_hud_service": sh("systemctl --user is-active sf-vr-hud.service || true"),
}}
print(json.dumps(info, indent=2))
PY
"""


def make_build_and_test_script(remote_dir: str, *, run_tests: bool, build_version: str | None = None) -> str:
    qdir = shlex.quote(remote_dir)
    env_ver = build_version if build_version is not None else os.environ.get("SF_VR_VERSION", "").strip()
    if env_ver:
        rel_flag = shlex.quote(os.environ.get("SF_VR_RELEASE_BUILD", "1"))
        ver_env_prefix = f"SF_VR_VERSION={shlex.quote(env_ver)} SF_VR_RELEASE_BUILD={rel_flag} "
    else:
        local_ts = os.environ.get("SF_VR_LOCAL_TIMESTAMP", "").strip() or format_local_build_timestamp()
        ver_env_prefix = f"SF_VR_LOCAL_TIMESTAMP={shlex.quote(local_ts)} SF_VR_RELEASE_BUILD=0 "
    body = f"""set -euo pipefail
cd {qdir}
rm -rf ./build/spv
{ver_env_prefix}bash vr/build_vr.sh ./build
"""
    if run_tests:
        body += """
LD_LIBRARY_PATH=./build/hud SF_TEST_MOCK_OPENVR_SO=./build/hud/libopenvr_api_mock.so ./build/hud/sf_vr_hud_tests
./build/flat_core_test
./build/flat_vrs_layer_test ./build
VK_IMPLICIT_LAYER_PATH=/nonexistent VK_LAYER_PATH=./build SF_VR_COMPOSITOR_TEST=1 ./build/compositor_layer_test ./build/spv/fsharp_test_vert.spv /opt/steamvr/resources/shaders/vulkan/fsharp_vr_ps.spv | tail -n 5
./build/msrtss_layer_test ./build/libVkLayer_SF_vr_msrtss.so | tail -n 3
printf "mode=sgsr1\\nrender_px=1728\\n" > /tmp/sf_deploy_ovr.ini
LD_PRELOAD=./build/libsf_vr_openvr_upscale.so SF_VR_ENABLE_OPENVR=1 SF_VR_LIVE_FILE=/tmp/sf_deploy_ovr.ini SF_VR_TELEMETRY_FILE=/tmp/sf_deploy_ovr.json ./build/openvr_shim_test ./build/libmock_vrclient.so /tmp/sf_deploy_ovr.json | tail -n 3
rm -f /tmp/sf_deploy_ovr.ini /tmp/sf_deploy_ovr.json /tmp/sf_deploy_xr.ini
SF_VR_ENABLE_OPENXR=1 SF_VR_LIVE_FILE=/tmp/sf_deploy_xr.ini ./build/vr_end_to_end_bench --layer ./build/libXrApiLayer_SF_vr_upscale.so --conformance | tail -n 5
rm -f /tmp/sf_deploy_xr.ini
if [ -e /dev/video-enc0 ]; then
  ./build/sf_vr_record --self-test --duration 0.5 --output /tmp/sf_deploy_enc.ivf
  rm -f /tmp/sf_deploy_enc.ivf
fi
python3 -B -m unittest discover -s tests -v
"""
    return body


def make_deploy_script(remote_dir: str, *, restart_steamvr: bool) -> str:
    qdir = shlex.quote(remote_dir)
    restart_block = (
        "systemctl --user restart steamvr.service sf-vr-hud.service\nsleep 4\n"
        if restart_steamvr
        else "systemctl --user restart sf-vr-hud.service || true\n"
    )
    return f"""set -euo pipefail
cd {qdir}
SHARED="$HOME/.local/share/Steam/logs/sf-vr-openxr"
mkdir -p "$SHARED"
chmod 1777 "$SHARED" 2>/dev/null || true

atomic_install() {{
  local src="$1" dst="$2" mode="${{3:-755}}"
  mkdir -p "$(dirname "$dst")"
  install -m "$mode" "$src" "$dst.tmp"
  mv -f "$dst.tmp" "$dst"
}}

if [ -f ./build/android/libXrApiLayer_SF_vr_upscale.so ] && [ -d "$HOME/.local/share/Steam/androidarm64" ]; then
  atomic_install ./build/android/libXrApiLayer_SF_vr_upscale.so "$HOME/.local/share/Steam/androidarm64/libXrApiLayer_SF_vr_upscale.so" 755
fi
atomic_install ./build/libsf_vr_openvr_upscale.so "$SHARED/libsf_vr_openvr_upscale.so" 755
atomic_install ./build/libVkLayer_SF_vr_msrtss.so "$SHARED/libVkLayer_SF_vr_msrtss.so" 755
atomic_install ./build/libVkLayer_SF_vr_compositor.so "$SHARED/libVkLayer_SF_vr_compositor.so" 755
atomic_install ./build/libVkLayer_SF_vr_flat_vrs.so "$SHARED/libVkLayer_SF_vr_flat_vrs.so" 755

if [ -d "$HOME/.local/share/sf-vr-hud/layers" ]; then
  atomic_install ./build/libXrApiLayer_SF_vr_upscale.so "$HOME/.local/share/sf-vr-hud/layers/libXrApiLayer_SF_vr_upscale.so" 755
  atomic_install ./build/XrApiLayer_SF_vr_upscale.json "$HOME/.local/share/sf-vr-hud/layers/XrApiLayer_SF_vr_upscale.json" 644
  if [ -f ./build/android/libXrApiLayer_SF_vr_upscale.so ]; then
    atomic_install ./build/android/libXrApiLayer_SF_vr_upscale.so "$HOME/.local/share/sf-vr-hud/layers/android/libXrApiLayer_SF_vr_upscale.so" 755
  fi
  atomic_install ./build/libsf_vr_openvr_upscale.so "$HOME/.local/share/sf-vr-hud/layers/libsf_vr_openvr_upscale.so" 755
  atomic_install ./build/libVkLayer_SF_vr_msrtss.so "$HOME/.local/share/sf-vr-hud/layers/libVkLayer_SF_vr_msrtss.so" 755
  atomic_install ./build/VkLayer_SF_vr_msrtss.json "$HOME/.local/share/sf-vr-hud/layers/VkLayer_SF_vr_msrtss.json" 644
  atomic_install ./build/libVkLayer_SF_vr_compositor.so "$HOME/.local/share/sf-vr-hud/layers/libVkLayer_SF_vr_compositor.so" 755
  atomic_install ./build/VkLayer_SF_vr_compositor.json "$HOME/.local/share/sf-vr-hud/layers/VkLayer_SF_vr_compositor.json" 644
  atomic_install ./build/libVkLayer_SF_vr_flat_vrs.so "$HOME/.local/share/sf-vr-hud/layers/libVkLayer_SF_vr_flat_vrs.so" 755
  atomic_install ./build/VkLayer_SF_vr_flat_vrs.json "$HOME/.local/share/sf-vr-hud/layers/VkLayer_SF_vr_flat_vrs.json" 644
  atomic_install ./build/VkLayer_SF_vr_scene_vrs.json "$HOME/.local/share/sf-vr-hud/layers/VkLayer_SF_vr_scene_vrs.json" 644
fi
rm -f "$HOME/.local/share/sf-vr-hud/VERSION"

SF_VR_HUD_ARGS="--layer-build-dir {qdir}/build" bash ./vr/hud/install_hud.sh ./build/hud

{restart_block}
VRC_PID="$(pidof vrcompositor || true)"
if [ -n "$VRC_PID" ] && grep -q "libVkLayer_SF_vr_compositor.so (deleted)" "/proc/${{VRC_PID%% *}}/maps" 2>/dev/null; then
  echo "NOTE: vrcompositor ($VRC_PID) still maps the previous libVkLayer_SF_vr_compositor.so inode."
  echo "      Re-run with --restart-steamvr (when no VR game is running) if compositor shaders changed."
fi
echo "Deploy complete."
"""


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Build, test, and deploy Steam Frame VR layers & HUD.")
    target = p.add_mutually_exclusive_group(required=True)
    target.add_argument("--ssh", help="SSH target, e.g. steamos@10.86.200.233")
    target.add_argument("--local", action="store_true", help="Run directly on the Steam Frame")
    p.add_argument("--ssh-key", default=None, help="Optional SSH private key path")
    p.add_argument("--remote-dir", default=DEFAULT_REMOTE_DIR, help=f"Checkout/build dir on target (default {DEFAULT_REMOTE_DIR})")

    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("check", help="Check headset connectivity, GPU sysfs, vrcompositor, and HUD service")

    b = sub.add_parser("build", help="Sync sources (if --ssh), build VR bundle, and optionally run hardware tests")
    b.add_argument("--no-sync", action="store_true", help="Skip syncing local working tree before remote build")
    b.add_argument("--test", action="store_true", help="Run all C++/Vulkan/OpenXR/OpenVR/HUD/Python conformance suites")

    d = sub.add_parser("deploy", help="Sync, build, test, and atomically install binaries onto the headset")
    d.add_argument("--no-sync", action="store_true", help="Skip syncing local working tree before remote deploy")
    d.add_argument("--skip-build", action="store_true", help="Deploy existing ./build artifacts without rebuilding")
    d.add_argument("--skip-tests", action="store_true", help="Skip running test suites before installing")
    d.add_argument(
        "--restart-steamvr",
        action="store_true",
        help="Restart steamvr.service as well as sf-vr-hud.service (use when fsharp_vr_*.frag changed and no game is active)",
    )
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    ssh = args.ssh if not args.local else None
    work_dir = str(REPO_ROOT) if args.local and args.remote_dir == DEFAULT_REMOTE_DIR else args.remote_dir

    if args.cmd == "check":
        res = run_target_script(make_check_script(work_dir), ssh=ssh, ssh_key=args.ssh_key)
        sys.stdout.write(res.stdout.decode("utf-8", errors="replace"))
        return 0

    if ssh and not getattr(args, "no_sync", False):
        nbytes = sync_sources_to_remote(ssh, args.ssh_key, work_dir)
        print(f"Synced {nbytes / 1024:.1f} KiB to {ssh}:{work_dir}", flush=True)

    if args.cmd == "build":
        res = run_target_script(
            make_build_and_test_script(work_dir, run_tests=args.test),
            ssh=ssh,
            ssh_key=args.ssh_key,
        )
        sys.stdout.write(res.stdout.decode("utf-8", errors="replace"))
        return 0

    if args.cmd == "deploy":
        if not args.skip_build:
            res_b = run_target_script(
                make_build_and_test_script(work_dir, run_tests=not args.skip_tests),
                ssh=ssh,
                ssh_key=args.ssh_key,
            )
            sys.stdout.write(res_b.stdout.decode("utf-8", errors="replace"))
        res_d = run_target_script(
            make_deploy_script(work_dir, restart_steamvr=args.restart_steamvr),
            ssh=ssh,
            ssh_key=args.ssh_key,
        )
        sys.stdout.write(res_d.stdout.decode("utf-8", errors="replace"))
        return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
