#!/usr/bin/env python3
"""Inspect or collect privacy-scrubbed SRL diagnostic bug report .zip bundles.

Designed for both:
  1. Non-development triage of user-submitted `srl-bugreport-*.zip` files from
     Steam Frame's `~/Downloads` folder (`inspect`), and
  2. Non-technical / AI-assisted users connected locally or over SSH who want
     to trigger or retrieve a bug report using the installed `sf_vr_hud` binary
     without compiling C++ or running manual debuggers (`collect` / `latest`).
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shlex
import subprocess
import sys
import zipfile
from typing import Any

DEFAULT_HUD_BIN = "/home/steamos/.local/share/sf-vr-hud/bin/sf_vr_hud"
DEFAULT_DOWNLOADS = "/home/steamos/Downloads"

STEAMID64_RE = re.compile(r"\b7656119\d{10}\b")
STEAM3_RE = re.compile(r"\[U:\d+:\d+\]")
HMD_SERIAL_RE = re.compile(r"\b(?:LHR-[0-9A-Fa-f]{6,12}|FPR[A-Z0-9]*\d[A-Z0-9]{6,15})\b")
MACHINE_ID_RE = re.compile(r"(?i)\bMachine ID:\s*[0-9a-f]{32}\b")
CRASH_LINE_RE = re.compile(
    r"(SIGSEGV|SIGABRT|SIGXCPU|SIGBUS|SIGILL|SIGFPE|Process \d+ .* dumped core)",
    re.IGNORECASE,
)
STACK_FRAME_RE = re.compile(r"^\s*#\d+\s+0x[0-9a-fA-F]+.*$")


def _ssh_base(ssh: str, ssh_key: str | None) -> list[str]:
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8"]
    if ssh_key:
        cmd.extend(["-i", str(pathlib.Path(ssh_key).expanduser())])
    cmd.append(ssh)
    return cmd


def _scp_from(ssh: str, ssh_key: str | None, remote_path: str, local_path: pathlib.Path) -> None:
    local_path.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["scp", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8"]
    if ssh_key:
        cmd.extend(["-i", str(pathlib.Path(ssh_key).expanduser())])
    cmd.extend([f"{ssh}:{remote_path}", str(local_path)])
    subprocess.run(cmd, check=True)


def analyze_bugreport_zip(zip_path: pathlib.Path) -> dict[str, Any]:
    if not zip_path.is_file():
        raise FileNotFoundError(f"Bug report zip not found: {zip_path}")

    with zipfile.ZipFile(zip_path, "r") as zf:
        names = sorted(zf.namelist())
        manifest: dict[str, Any] = {}
        if "manifest.json" in names:
            manifest = json.loads(zf.read("manifest.json").decode("utf-8", errors="replace"))

        telem_summary: dict[str, Any] = {}
        if "telemetry/telemetry_summary.json" in names:
            telem_summary = json.loads(
                zf.read("telemetry/telemetry_summary.json").decode("utf-8", errors="replace")
            )

        leases: dict[str, Any] = {}
        if "srl_config_and_state/leases_and_gaze_broker.json" in names:
            leases = json.loads(
                zf.read("srl_config_and_state/leases_and_gaze_broker.json").decode(
                    "utf-8", errors="replace"
                )
            )

        live_configs: dict[str, str] = {}
        for n in names:
            if n.startswith("srl_config_and_state/live") and n.endswith(".ini"):
                live_configs[pathlib.PurePosixPath(n).name] = zf.read(n).decode(
                    "utf-8", errors="replace"
                ).strip()

        crash_highlights: list[str] = []
        if "system/coredumps_summary.txt" in names:
            cd_text = zf.read("system/coredumps_summary.txt").decode("utf-8", errors="replace")
            sections = cd_text.split("=== coredumpctl info PID ")
            header_lines = sections[0].splitlines()
            if len(sections) == 1:
                for line in header_lines:
                    if CRASH_LINE_RE.search(line) or STACK_FRAME_RE.match(line):
                        crash_highlights.append(f"[coredumps_summary.txt] {line.strip()}")
                        if len(crash_highlights) >= 32:
                            break
            else:
                for line in reversed(header_lines):
                    if CRASH_LINE_RE.search(line):
                        crash_highlights.append(f"[coredumps_summary.txt] {line.strip()}")
                        if len(crash_highlights) >= 6:
                            break
                for sec in reversed(sections[1:]):
                    sec_lines = sec.splitlines()
                    pid_hdr = sec_lines[0].strip() if sec_lines else ""
                    crash_highlights.append(f"[coredumps_summary.txt] === PID {pid_hdr}")
                    for line in sec_lines[1:]:
                        if CRASH_LINE_RE.search(line) or STACK_FRAME_RE.match(line):
                            crash_highlights.append(f"[coredumps_summary.txt] {line.strip()}")
                            if len(crash_highlights) >= 32:
                                break
                    if len(crash_highlights) >= 32:
                        break
        for cand in (
            "system/systemd_journal_user.txt",
            "system/systemd_journal_system.txt",
            "system/systemd_journal_prev_boot.txt",
        ):
            if len(crash_highlights) >= 32 or cand not in names:
                continue
            text = zf.read(cand).decode("utf-8", errors="replace")
            for line in text.splitlines():
                if CRASH_LINE_RE.search(line) or STACK_FRAME_RE.match(line):
                    s = f"[{pathlib.PurePosixPath(cand).name}] {line.strip()}"
                    if s not in crash_highlights:
                        crash_highlights.append(s)
                    if len(crash_highlights) >= 32:
                        break

        warnings: list[str] = []
        if "system/layers_and_binaries.txt" in names:
            lb = zf.read("system/layers_and_binaries.txt").decode("utf-8", errors="replace")
            if "(deleted)" in lb:
                warnings.append("vrcompositor maps a stale `(deleted)` Vulkan layer inode (restart SteamVR).")

        for n in names:
            if n.startswith("game_diagnostics/proc_") and n.endswith(".txt"):
                pt = zf.read(n).decode("utf-8", errors="replace")
                if "(deleted)" in pt:
                    warnings.append(f"{pathlib.PurePosixPath(n).name}: mapped `(deleted)` shared library.")
                if "libVkLayer_VALVE_rpo.so" in pt and "libXrApiLayer_SF_vr_upscale.so" in pt:
                    warnings.append(
                        f"{pathlib.PurePosixPath(n).name}: Valve RPO layer loaded alongside SRL OpenXR layer."
                    )

        unredacted_steamids: list[str] = []
        unredacted_hw_ids: list[str] = []
        forbidden_files = [
            n for n in names if pathlib.PurePosixPath(n).name in {"loginusers.vdf", "remote_connections.txt"}
        ]
        for n in names:
            text = zf.read(n).decode("utf-8", errors="replace")
            for m in STEAMID64_RE.findall(text) + STEAM3_RE.findall(text):
                if m not in unredacted_steamids:
                    unredacted_steamids.append(m)
            for m in HMD_SERIAL_RE.findall(text) + MACHINE_ID_RE.findall(text):
                if m not in unredacted_hw_ids:
                    unredacted_hw_ids.append(m)

    return {
        "zip_path": str(zip_path),
        "zip_bytes": zip_path.stat().st_size,
        "entry_count": len(names),
        "entries": names,
        "manifest": manifest,
        "telemetry_summary": telem_summary,
        "leases_and_gaze": leases,
        "live_configs": live_configs,
        "crash_highlights": crash_highlights,
        "warnings": warnings,
        "privacy_audit": {
            "clean": (
                len(unredacted_steamids) == 0
                and len(unredacted_hw_ids) == 0
                and len(forbidden_files) == 0
            ),
            "unredacted_steamid64_count": len(unredacted_steamids),
            "unredacted_hardware_id_count": len(unredacted_hw_ids),
            "forbidden_files": forbidden_files,
        },
    }


def format_markdown_report(summary: dict[str, Any]) -> str:
    m = summary.get("manifest", {})
    ts = summary.get("telemetry_summary", {})
    red = m.get("privacy_redactions", {})
    lines = [
        f"## SRL Bug Report Triage — `{pathlib.Path(summary['zip_path']).name}`",
        "",
        f"- **SRL Version:** `{m.get('srl_version', 'unknown')}`",
        f"- **Trigger:** `{m.get('reason', 'unknown')}` "
        f"(crash-recovered: `{m.get('recovered_after_crash', False)}`, "
        f"OS rebooted: `{m.get('os_boot_id_changed', False)}`)",
        f"- **Window (UTC):** `{m.get('started_utc', '?')}` -> `{m.get('stopped_utc', '?')}` "
        f"(`{m.get('duration_sec', 0)} s`)",
        f"- **Selected / Final Active AppID:** `{m.get('selected_appid', 0)}` / `{m.get('final_active_appid', 0)}` "
        f"(observed: `{m.get('observed_appids', [])}`)",
        f"- **Archive Size:** `{summary['zip_bytes'] / 1024.0:.1f} KiB` across `{summary['entry_count']}` files",
        f"- **Privacy Audit:** `{'PASS' if summary['privacy_audit']['clean'] else 'WARN'}` "
        f"(`{red.get('total_redactions', 0)}` sensitive token(s) scrubbed)",
        "",
    ]

    fps_s = ts.get("fps", {})
    if fps_s.get("samples", 0):
        gpu_s = ts.get("app_gpu_ms", {})
        rep_s = ts.get("reproj_pct", {})
        vph_s = ts.get("vph_w", {})
        lines.extend(
            [
                "### Telemetry Summary",
                f"- **FPS (min / median / p95):** `{fps_s.get('min', 0):.1f}` / "
                f"`{fps_s.get('median', 0):.1f}` / `{fps_s.get('p95', 0):.1f}` "
                f"(`{int(fps_s.get('samples', 0))}` samples)",
                f"- **Reprojection % (median / max):** `{rep_s.get('median', 0):.2f}%` / `{rep_s.get('max', 0):.2f}%`",
                f"- **App GPU ms (median / p95 / max):** `{gpu_s.get('median', 0):.2f}` / "
                f"`{gpu_s.get('p95', 0):.2f}` / `{gpu_s.get('max', 0):.2f} ms`",
                f"- **Total System VPH Power (median / max):** `{vph_s.get('median', 0):.2f}` / "
                f"`{vph_s.get('max', 0):.2f} W`",
                "",
            ]
        )

    if summary.get("warnings"):
        lines.append("### Diagnostics & Warnings")
        for w in summary["warnings"]:
            lines.append(f"- {w}")
        lines.append("")

    if summary.get("crash_highlights"):
        lines.append("### Crash & Stack Highlights")
        lines.append("```text")
        lines.extend(summary["crash_highlights"][:20])
        lines.append("```")
        lines.append("")

    if summary.get("live_configs"):
        lines.append("### Active Live INI Snapshots")
        for k, v in sorted(summary["live_configs"].items()):
            lines.append(f"- **`{k}`**: `{v.replace(chr(10), ', ')}`")
        lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def cmd_inspect(args: argparse.Namespace) -> int:
    summary = analyze_bugreport_zip(pathlib.Path(args.zip_path))
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        md = format_markdown_report(summary)
        print(md, end="")
        if args.markdown:
            out_md = pathlib.Path(args.markdown)
            out_md.parent.mkdir(parents=True, exist_ok=True)
            out_md.write_text(md, encoding="utf-8")
    return 0


def cmd_collect(args: argparse.Namespace) -> int:
    dur = max(0, min(300, int(args.duration)))
    hud_cmd = [args.hud_bin, "--bugreport", "--bugreport-duration", str(dur)]
    if args.appid:
        hud_cmd.extend(["--select", str(args.appid)])

    if args.local:
        proc = subprocess.run(hud_cmd, capture_output=True, text=True, check=True)
        meta = json.loads(proc.stdout)
        local_zip = pathlib.Path(meta["zip_path"])
    else:
        if not args.ssh:
            raise SystemExit("Pass --ssh steamos@<ip> or --local")
        remote_cmd = " ".join(shlex.quote(x) for x in hud_cmd)
        proc = subprocess.run(
            _ssh_base(args.ssh, args.ssh_key) + [remote_cmd],
            capture_output=True,
            text=True,
            check=True,
        )
        meta = json.loads(proc.stdout)
        remote_zip = meta["zip_path"]
        pull_dir = pathlib.Path(args.pull_dir)
        local_zip = pull_dir / pathlib.PurePosixPath(remote_zip).name
        _scp_from(args.ssh, args.ssh_key, remote_zip, local_zip)

    summary = analyze_bugreport_zip(local_zip)
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print(format_markdown_report(summary), end="")
    return 0


def cmd_latest(args: argparse.Namespace) -> int:
    if args.local:
        dl = pathlib.Path(args.downloads_dir).expanduser()
        zips = sorted(dl.glob("srl-bugreport-*.zip"), key=lambda p: p.stat().st_mtime, reverse=True)
        if not zips:
            raise SystemExit(f"No srl-bugreport-*.zip found in {dl}")
        local_zip = zips[0]
    else:
        if not args.ssh:
            raise SystemExit("Pass --ssh steamos@<ip> or --local")
        py_code = (
            "import glob, os, sys; "
            "fs=sorted(glob.glob(os.path.join(sys.argv[1], 'srl-bugreport-*.zip')), "
            "key=os.path.getmtime, reverse=True); "
            "print(fs[0] if fs else '')"
        )
        probe = f"python3 -c {shlex.quote(py_code)} {shlex.quote(args.downloads_dir)}"
        proc = subprocess.run(
            _ssh_base(args.ssh, args.ssh_key) + [probe],
            capture_output=True,
            text=True,
            check=True,
        )
        remote_zip = proc.stdout.strip()
        if not remote_zip:
            raise SystemExit(f"No srl-bugreport-*.zip found on {args.ssh}:{args.downloads_dir}")
        pull_dir = pathlib.Path(args.pull_dir)
        local_zip = pull_dir / pathlib.PurePosixPath(remote_zip).name
        _scp_from(args.ssh, args.ssh_key, remote_zip, local_zip)

    summary = analyze_bugreport_zip(local_zip)
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print(format_markdown_report(summary), end="")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Collect and inspect SRL privacy-scrubbed bug report .zip bundles.")
    sub = p.add_subparsers(dest="subcmd", required=True)

    p_ins = sub.add_parser("inspect", help="Inspect a local srl-bugreport-*.zip bundle")
    p_ins.add_argument("zip_path", help="Path to srl-bugreport-*.zip")
    p_ins.add_argument("--json", action="store_true", help="Emit JSON summary")
    p_ins.add_argument("--markdown", help="Optional path to write Markdown triage summary")
    p_ins.set_defaults(func=cmd_inspect)

    p_col = sub.add_parser("collect", help="Trigger installed sf_vr_hud --bugreport (--local or --ssh)")
    p_col.add_argument("--ssh", help="SSH target, e.g. steamos@10.86.200.233")
    p_col.add_argument("--ssh-key", help="Optional SSH private key path")
    p_col.add_argument("--local", action="store_true", help="Run directly on the Steam Frame")
    p_col.add_argument("--hud-bin", default=DEFAULT_HUD_BIN, help="Path to installed sf_vr_hud binary")
    p_col.add_argument("--appid", type=int, default=0, help="Optional Steam AppID to focus")
    p_col.add_argument("--duration", type=int, default=0, help="Collection window in seconds (0..300)")
    p_col.add_argument("--pull-dir", default="artifacts/bugreports", help="Local directory to pull remote .zip into")
    p_col.add_argument("--json", action="store_true", help="Emit JSON summary")
    p_col.set_defaults(func=cmd_collect)

    p_lat = sub.add_parser("latest", help="Fetch & inspect the newest ~/Downloads/srl-bugreport-*.zip")
    p_lat.add_argument("--ssh", help="SSH target, e.g. steamos@10.86.200.233")
    p_lat.add_argument("--ssh-key", help="Optional SSH private key path")
    p_lat.add_argument("--local", action="store_true", help="Inspect directly on the Steam Frame")
    p_lat.add_argument("--downloads-dir", default=DEFAULT_DOWNLOADS, help="Downloads directory on headset")
    p_lat.add_argument("--pull-dir", default="artifacts/bugreports", help="Local directory to pull remote .zip into")
    p_lat.add_argument("--json", action="store_true", help="Emit JSON summary")
    p_lat.set_defaults(func=cmd_latest)
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
