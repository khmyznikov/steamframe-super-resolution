#!/usr/bin/env python3
"""Record near-zero-overhead gameplay & A/B showcase MP4 footage from Valve Steam Frame.

Why this exists (vs CPU libx264 / Steam Clips):
  - Steam's built-in Game Recording captures PipeWire's 2D flatscreen Wayland node (blank/black in
    standalone VR) and misses vrcompositor overlays (such as SRL's Perf HUD).
  - Recording /dev/video99 with FFmpeg software `libx264` saturates CPU cores (~27 fps on CPU 0-1 or
    steals CPU 2-7 from VR games), while FFmpeg's `h264_v4l2m2m` segfaults on Qualcomm's 1-plane NV12
    `iris_driver` buffer layout.
  - `sf_vr_record` acquires SteamVR's `system.HeadsetView` directly via `IVROverlayView_003` with a
    3-slot async `GL_PIXEL_PACK_BUFFER` (`PBO`) ring (preserving Adreno UBWC compression while
    bypassing `v4l2cam`'s per-frame `/proc` scan and `v4l2loopback` completely), converts `RGBA ->
    BT.709 NV12` with ARMv8 NEON exclusively on Little Cores `CPU 0-1`, and encodes on Snapdragon 8
    Gen 3's dedicated `Qualcomm Iris` hardware ASIC (`/dev/video-enc0`, >800 FPS @ 1080p capacity,
    0% Adreno 3D shader load), muxed `-c copy` with PipeWire headset audio.

Examples:
  # Record 15s of 1080p60 widescreen VR gameplay + audio (including SRL Perf HUD & Split-Screen):
  python scripts/sf_vr_record.py record --ssh steamos@10.86.200.233 --label hl2vr_perf_90hz --duration 15

  # Record max-density 2048x1152 16:9 or uncropped 1280x1280 1:1 full-vertical-FOV footage:
  python scripts/sf_vr_record.py record --ssh steamos@10.86.200.233 --preset max16x9 --label split_ab --duration 12

  # Run headless hardware encoder self-test (works even while HMD is in standby on the desk):
  python scripts/sf_vr_record.py record --ssh steamos@10.86.200.233 --backend self-test --label selftest --duration 2
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys


@dataclass(frozen=True)
class RecordPreset:
    width: int
    height: int
    fps: int
    bitrate_mbps: int
    eye: str
    crop: int
    overlay: str = "system.HeadsetView"


PRESETS: dict[str, RecordPreset] = {
    "1080p60": RecordPreset(width=1920, height=1080, fps=60, bitrate_mbps=30, eye="right", crop=1),
    "max16x9": RecordPreset(width=2048, height=1152, fps=60, bitrate_mbps=40, eye="right", crop=1),
    "square": RecordPreset(width=1920, height=1920, fps=60, bitrate_mbps=45, eye="right", crop=0),
    "sbs": RecordPreset(width=2048, height=1024, fps=60, bitrate_mbps=40, eye="both", crop=0),
    "window": RecordPreset(width=1920, height=1080, fps=60, bitrate_mbps=45, eye="right", crop=0, overlay="window"),
}

REMOTE_STATUS_PY = r'''
import json, os, shutil, subprocess

uid = os.getuid()
os.environ.setdefault("XDG_RUNTIME_DIR", f"/run/user/{uid}")

def sh(cmd):
    p = subprocess.run(cmd, shell=True, text=True, capture_output=True)
    return p.stdout.strip() if p.returncode == 0 else ""

bins = [
    os.path.expanduser("~/.local/share/sf-vr-hud/bin/sf_vr_record"),
    os.path.expanduser("~/sf-vr-upscale/build/sf_vr_record"),
]
found_bin = next((b for b in bins if os.path.isfile(b) and os.access(b, os.X_OK)), None)
sink = sh("pactl get-default-sink")
info = {
    "iris_encoder_dev": "/dev/video-enc0" if os.path.exists("/dev/video-enc0") else None,
    "v4l2_mirror_dev": "/dev/video99" if os.path.exists("/dev/video99") else None,
    "sf_vr_record_bin": found_bin,
    "ffmpeg_bin": shutil.which("ffmpeg"),
    "vrcompositor_pid": sh("pidof vrcompositor") or None,
    "default_audio_monitor": f"{sink}.monitor" if sink else None,
}
print(json.dumps(info, indent=2))
'''

REMOTE_RECORD_PY = r'''
import json, os, shutil, subprocess, sys, time

try:
    if (os.cpu_count() or 0) >= 8 and hasattr(os, "sched_setaffinity"):
        os.sched_setaffinity(0, {0, 1})
except Exception:
    pass

req = json.loads(sys.stdin.read())
uid = os.getuid()
os.environ.setdefault("XDG_RUNTIME_DIR", f"/run/user/{uid}")

candidates = []
if req.get("bin_path"):
    candidates.append(os.path.expanduser(req["bin_path"]))
candidates += [
    os.path.expanduser("~/.local/share/sf-vr-hud/bin/sf_vr_record"),
    os.path.expanduser("~/sf-vr-upscale/build/sf_vr_record"),
]
rec_bin = next((p for p in candidates if os.path.isfile(p) and os.access(p, os.X_OK)), None)
if not rec_bin:
    raise SystemExit("sf_vr_record binary not found on target; run `scripts/sf_vr_deploy.py deploy` first.")

cache_root = os.path.expanduser("~/.cache/sf-vr-record")
run_dir = os.path.join(cache_root, req["run_id"])
os.makedirs(run_dir, exist_ok=True)
ivf_path = os.path.join(run_dir, "video.ivf")
aud_path = os.path.join(run_dir, "audio.m4a")
mp4_path = os.path.join(run_dir, f"{req['label']}.mp4")

aud_proc = None
aud_start_ns = None
if req.get("audio") and req["backend"] != "self-test":
    p_sink = subprocess.run(["pactl", "get-default-sink"], text=True, capture_output=True)
    sink = p_sink.stdout.strip() if p_sink.returncode == 0 else ""
    if sink:
        mon = f"{sink}.monitor"
        aud_cmd = [
            "taskset", "-c", "0-1",
            "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
            "-f", "pulse", "-i", mon,
            "-ac", "2", "-ar", "48000", "-c:a", "aac", "-b:a", "192k",
            aud_path,
        ]
        aud_start_ns = time.monotonic_ns()
        aud_proc = subprocess.Popen(
            aud_cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )

rec_cmd = [
    rec_bin,
    "--output", ivf_path,
    "--backend", req["backend"],
    "--overlay", req.get("overlay", "system.HeadsetView"),
    "--width", str(req["width"]),
    "--height", str(req["height"]),
    "--fps", str(req["fps"]),
    "--bitrate-mbps", str(req["bitrate_mbps"]),
    "--codec", req["codec"],
    "--eye", req["eye"],
    "--crop", str(req["crop"]),
    "--duration", str(req["duration"]),
    "--wait-timeout", str(req["wait_timeout"]),
]

rec_res = subprocess.run(rec_cmd, text=True, capture_output=True)
if rec_res.stderr:
    sys.stderr.write(rec_res.stderr)

if aud_proc is not None:
    try:
        if aud_proc.stdin:
            aud_proc.stdin.write(b"q\n")
            aud_proc.stdin.flush()
        aud_proc.communicate(timeout=5.0)
    except Exception:
        aud_proc.kill()
        aud_proc.wait()

if rec_res.returncode != 0:
    if not req.get("keep_remote"):
        shutil.rmtree(run_dir, ignore_errors=True)
    sys.exit(rec_res.returncode)

meta = {}
for ln in reversed(rec_res.stdout.splitlines()):
    ln = ln.strip()
    if ln.startswith("{") and ln.endswith("}"):
        meta = json.loads(ln)
        break

if not meta.get("ok") or int(meta.get("frames", 0)) == 0:
    if not req.get("keep_remote"):
        shutil.rmtree(run_dir, ignore_errors=True)
    raise SystemExit("sf_vr_record produced 0 frames.")

have_audio = bool(aud_proc is not None and os.path.isfile(aud_path) and os.path.getsize(aud_path) > 512)
mux_cmd = ["taskset", "-c", "0-1", "ffmpeg", "-y", "-hide_banner", "-loglevel", "error", "-f", "ivf", "-i", ivf_path]
audio_trim_s = 0.0
if have_audio and aud_start_ns is not None and meta.get("first_pts_ns"):
    delta_ns = int(meta["first_pts_ns"]) - int(aud_start_ns)
    if delta_ns > 0:
        audio_trim_s = delta_ns / 1e9
    mux_cmd += ["-ss", f"{audio_trim_s:.3f}", "-i", aud_path, "-c:v", "copy", "-c:a", "copy", "-shortest"]
else:
    mux_cmd += ["-c:v", "copy"]
if req["codec"] == "hevc":
    mux_cmd += ["-tag:v", "hvc1"]
mux_cmd += ["-movflags", "+faststart", mp4_path]

mux_res = subprocess.run(mux_cmd, text=True, capture_output=True)
if mux_res.returncode != 0:
    sys.stderr.write(mux_res.stderr)
    if not req.get("keep_remote"):
        shutil.rmtree(run_dir, ignore_errors=True)
    raise SystemExit(f"ffmpeg remux failed (rc={mux_res.returncode})")

try:
    os.remove(ivf_path)
    if os.path.exists(aud_path):
        os.remove(aud_path)
except OSError:
    pass

meta["mp4_path"] = mp4_path
meta["mp4_bytes"] = os.path.getsize(mp4_path)
meta["audio_included"] = have_audio
meta["audio_trim_s"] = round(audio_trim_s, 3)
meta["run_dir"] = run_dir
print(json.dumps(meta))
'''


def _ssh_base(ssh: str, ssh_key: str | None) -> list[str]:
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if ssh_key:
        cmd += ["-i", os.path.expanduser(ssh_key)]
    else:
        default_key = Path.home() / ".ssh" / "id_ed25519_steamframe"
        if default_key.is_file():
            cmd += ["-i", str(default_key)]
    cmd.append(ssh)
    return cmd


def run_python_on_target(
    py_code: str,
    *,
    ssh: str | None,
    ssh_key: str | None,
    payload: dict | None = None,
) -> subprocess.CompletedProcess:
    stdin_bytes = json.dumps(payload).encode("utf-8") if payload is not None else b""
    if ssh:
        remote_cmd = f"python3 -c {shlex.quote(py_code)}"
        cmd = _ssh_base(ssh, ssh_key) + [remote_cmd]
    else:
        cmd = [sys.executable, "-c", py_code]
    return subprocess.run(cmd, input=stdin_bytes, capture_output=True, check=False)


def _scp_cmd(ssh: str, ssh_key: str | None, remote_path: str, local_path: Path) -> list[str]:
    # Limit burst rate (-l 200000 Kbit/s = 25 MB/s) so large 30s+ MP4 transfers never reset Windows USB-NCM
    cmd = ["scp", "-q", "-l", "200000", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if ssh_key:
        cmd += ["-i", os.path.expanduser(ssh_key)]
    else:
        default_key = Path.home() / ".ssh" / "id_ed25519_steamframe"
        if default_key.is_file():
            cmd += ["-i", str(default_key)]
    cmd += [f"{ssh}:{remote_path}", str(local_path)]
    return cmd


def pull_or_move_mp4(
    remote_mp4: str,
    remote_run_dir: str,
    local_mp4: Path,
    *,
    ssh: str | None,
    ssh_key: str | None,
    keep_remote: bool,
) -> None:
    local_mp4.parent.mkdir(parents=True, exist_ok=True)
    if ssh:
        last_err = ""
        for _attempt in range(3):
            proc = subprocess.run(
                _scp_cmd(ssh, ssh_key, remote_mp4, local_mp4),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
            if proc.returncode == 0:
                break
            last_err = proc.stderr.decode("utf-8", errors="replace")
        else:
            raise RuntimeError(f"Failed pulling {remote_mp4}: {last_err}")
        if not keep_remote:
            subprocess.run(
                _ssh_base(ssh, ssh_key) + [f"rm -rf {shlex.quote(remote_run_dir)}"],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
    else:
        shutil.copy2(remote_mp4, local_mp4)
        if not keep_remote:
            shutil.rmtree(remote_run_dir, ignore_errors=True)


def resolve_record_params(args: argparse.Namespace) -> dict:
    preset = PRESETS[args.preset]
    width = args.width if args.width is not None else preset.width
    height = args.height if args.height is not None else preset.height
    fps = args.fps if args.fps is not None else preset.fps
    bitrate_mbps = args.bitrate_mbps if args.bitrate_mbps is not None else preset.bitrate_mbps
    eye = args.eye if args.eye is not None else preset.eye
    if args.crop is True:
        crop = 1
    elif args.crop is False:
        crop = 0
    else:
        crop = preset.crop if (args.width is None and args.height is None and args.eye is None) else (
            1 if (eye != "both" and width != height) else 0
        )

    if width < 96 or height < 96 or (width % 2) != 0 or (height % 2) != 0:
        raise ValueError(f"Invalid even resolution >=96x96: {width}x{height}")

    ts = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    label = args.label or f"srl_{args.preset}_{ts}"
    overlay = args.overlay if args.overlay is not None else preset.overlay
    return {
        "run_id": f"{label}_{ts}_{os.getpid()}",
        "label": label,
        "preset": args.preset,
        "backend": args.backend,
        "overlay": overlay,
        "width": width,
        "height": height,
        "fps": fps,
        "bitrate_mbps": bitrate_mbps,
        "codec": args.codec,
        "eye": eye,
        "crop": crop,
        "duration": args.duration,
        "wait_timeout": args.wait_timeout,
        "audio": not args.no_audio,
        "keep_remote": args.keep_remote,
        "bin_path": args.bin_path,
    }


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Record near-zero-overhead hardware-encoded VR footage from Valve Steam Frame."
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    def add_target_args(sp: argparse.ArgumentParser) -> None:
        tgt = sp.add_mutually_exclusive_group(required=True)
        tgt.add_argument("--ssh", help="SSH target, e.g. steamos@10.86.200.233")
        tgt.add_argument("--local", action="store_true", help="Run directly on the Steam Frame")
        sp.add_argument("--ssh-key", default=None, help="Optional SSH private key path")

    st = sub.add_parser("status", help="Inspect Qualcomm Iris encoder, PipeWire monitor, and sf_vr_record binary")
    add_target_args(st)

    rec = sub.add_parser("record", help="Record hardware-encoded MP4 clip and pull to output directory")
    add_target_args(rec)
    rec.add_argument("--preset", choices=sorted(PRESETS.keys()), default="1080p60",
                     help="Capture preset: 1080p60 (default), max16x9, square, sbs, or window (1:1 flat Theater window)")
    rec.add_argument("--overlay", default=None,
                     help="OpenVR overlay key: system.HeadsetView (default) or 'window' for direct Theater window")
    rec.add_argument("--label", default=None, help="Output filename stem (default: srl_<preset>_<timestamp>)")
    rec.add_argument("--output-dir", default="artifacts/recordings", help="Destination directory for MP4 + JSON")
    rec.add_argument("--duration", type=float, default=12.0, help="Clip duration in seconds (default: 12)")
    rec.add_argument("--wait-timeout", type=float, default=30.0,
                     help="Max seconds to wait for HMD wake from standby before aborting (default: 30)")
    rec.add_argument("--backend", choices=["egl", "vulkan", "v4l2", "self-test"], default="egl",
                     help="Capture backend: egl (default UBWC-safe async PBO), vulkan, v4l2 (/dev/video99), or self-test")
    rec.add_argument("--codec", choices=["h264", "hevc"], default="h264",
                     help="Qualcomm Iris hardware codec: h264 (default High Profile) or hevc (Main)")
    rec.add_argument("--width", type=int, default=None, help="Override capture width (even >=96)")
    rec.add_argument("--height", type=int, default=None, help="Override capture height (even >=96)")
    rec.add_argument("--fps", type=int, default=None, help="Override max capture framerate (default: 60)")
    rec.add_argument("--bitrate-mbps", type=int, default=None, help="Override encoder target bitrate in Mbps")
    rec.add_argument("--eye", choices=["left", "right", "both"], default=None,
                     help="Override HeadsetView eye mode (left, right, or both)")
    crop_grp = rec.add_mutually_exclusive_group()
    crop_grp.add_argument("--crop", dest="crop", action="store_true", default=None,
                          help="Crop single-eye view to fill 16:9 widescreen")
    crop_grp.add_argument("--no-crop", dest="crop", action="store_false",
                          help="Keep full uncropped 1:1 vertical FOV")
    rec.add_argument("--no-audio", action="store_true", help="Disable PipeWire game audio capture")
    rec.add_argument("--keep-remote", action="store_true",
                     help="Keep ~/.cache/sf-vr-record/<run_id> on the headset after pulling")
    rec.add_argument("--bin-path", default=None, help="Explicit remote path to sf_vr_record binary")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    ssh = args.ssh if not args.local else None

    if args.cmd == "status":
        res = run_python_on_target(REMOTE_STATUS_PY, ssh=ssh, ssh_key=args.ssh_key)
        sys.stdout.write(res.stdout.decode("utf-8", errors="replace"))
        if res.returncode != 0:
            sys.stderr.write(res.stderr.decode("utf-8", errors="replace"))
        return res.returncode

    req = resolve_record_params(args)
    res = run_python_on_target(REMOTE_RECORD_PY, ssh=ssh, ssh_key=args.ssh_key, payload=req)
    if res.stderr:
        sys.stderr.write(res.stderr.decode("utf-8", errors="replace"))
    if res.returncode != 0:
        return res.returncode

    stdout_txt = res.stdout.decode("utf-8", errors="replace").strip()
    meta = json.loads(stdout_txt.splitlines()[-1])
    out_dir = Path(args.output_dir)
    local_mp4 = out_dir / f"{req['label']}.mp4"
    local_json = out_dir / f"{req['label']}.json"

    pull_or_move_mp4(
        meta["mp4_path"],
        meta["run_dir"],
        local_mp4,
        ssh=ssh,
        ssh_key=args.ssh_key,
        keep_remote=req["keep_remote"],
    )
    meta["local_mp4"] = str(local_mp4)
    meta["preset"] = req["preset"]
    local_json.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(
        f"Saved {local_mp4} ({meta['mp4_bytes'] / (1024 * 1024):.2f} MiB, "
        f"{meta['width']}x{meta['height']} {meta['codec'].upper()}, "
        f"{meta['frames']} frames @ {meta.get('avg_fps', meta.get('encode_fps', 0)):.1f} fps, "
        f"NEON {meta.get('neon_avg_ms', 0):.2f} ms/frame on CPU 0-1, "
        f"audio={'yes' if meta.get('audio_included') else 'no'})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
