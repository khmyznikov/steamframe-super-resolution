#!/usr/bin/env python3
"""Inspect an installed or running VR game's runtime, engine, XR/graphics stack, and active layers.

Runs locally on the Steam Frame (--local) or remotely over SSH (--ssh steamos@10.86.200.233).
Generates both structured JSON and a PR-ready Markdown pipeline report when --output-dir is set.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

REMOTE_INSPECT_PY = r'''
import glob, json, os, re, subprocess, sys, urllib.request

req = json.loads(sys.stdin.read())
mode = req["mode"]
target_appid = int(req.get("appid") or 0)
steam_root = os.path.expanduser(req.get("steam_root") or "~/.local/share/Steam")

def parse_acf(text):
    appid = re.search(r'"appid"\s+"(\d+)"', text)
    name = re.search(r'"name"\s+"([^"]+)"', text)
    idir = re.search(r'"installdir"\s+"([^"]+)"', text)
    if not (appid and name and idir):
        return None
    return {"appid": int(appid.group(1)), "name": name.group(1), "installdir": idir.group(1)}

def library_roots(root):
    roots = [root]
    vdf = os.path.join(root, "steamapps", "libraryfolders.vdf")
    if os.path.isfile(vdf):
        for m in re.finditer(r'"path"\s+"([^"]+)"', open(vdf, encoding="utf-8", errors="ignore").read()):
            p = m.group(1).replace("\\\\", "/")
            if os.path.isdir(p) and p not in roots:
                roots.append(p)
    return roots

def classify_install(install_path, compat_path):
    apks, dlls, sos = [], [], []
    has_source_cfg = False
    openxr_outside_ue_tp = False
    has_unity_openxr = False
    has_game_exe = False
    for r, dirs, files in os.walk(install_path):
        dirs[:] = [
            d for d in dirs
            if d.lower() not in ("managed", "content", "streamingassets", "movies", "localization", "shadercache")
        ]
        rel = os.path.relpath(r, install_path).replace("\\", "/")
        rel_l = rel.lower()
        if rel.endswith("/cfg") and os.path.basename(os.path.dirname(r)) in ("hlvr", "episodic", "ep2", "hl2"):
            has_source_cfg = True
        for f in files:
            fl = f.lower()
            if fl.endswith(".apk"):
                apks.append(f)
            elif fl.endswith((".exe", ".x86_64", ".arm64")) and fl not in ("unitycrashhandler64.exe", "unitycrashhandler32.exe", "crashreportclient.exe"):
                has_game_exe = True
            elif fl in ("openxr_loader.dll", "openvr_api.dll", "unityopenxr.dll", "dxvk_d3d9.dll", "shaderapivk.dll", "unityplayer.dll", "d3d11.dll", "d3d12.dll"):
                dlls.append(f)
                if fl == "openxr_loader.dll" and "engine/binaries/thirdparty/openxr" not in rel_l:
                    openxr_outside_ue_tp = True
                elif fl == "unityopenxr.dll":
                    has_unity_openxr = True
            elif fl.endswith(".so"):
                sos.append(f)
                if fl.startswith("libopenxr_loader"):
                    openxr_outside_ue_tp = True
    baked_libs = []
    prefs_files = []
    if os.path.isdir(compat_path):
        arm_dir = os.path.join(compat_path, "baked", "app_overlay", "lib", "arm64")
        if os.path.isdir(arm_dir):
            baked_libs = sorted(os.listdir(arm_dir))
        data_ov = os.path.join(compat_path, "baked", "data_overlay", "data")
        if os.path.isdir(data_ov):
            for p in glob.glob(os.path.join(data_ov, "*", "shared_prefs", "*.xml")):
                prefs_files.append(p)

    has_oxr = any(x.lower() == "openxr_loader.dll" for x in dlls) or any(x.lower().startswith("libopenxr_loader") for x in sos)
    has_ovr = any(x.lower() == "openvr_api.dll" for x in dlls) or any(x.lower() == "libopenvr_api.so" for x in sos)
    if apks:
        runtime = "lepton_android"
    elif has_oxr and not has_ovr:
        runtime = "host_openxr"
    elif has_ovr and not has_oxr:
        runtime = "openvr_legacy"
    elif has_oxr and has_ovr:
        runtime = "host_openxr" if (has_unity_openxr or openxr_outside_ue_tp) else "openvr_legacy"
    elif has_game_exe:
        runtime = "flat_theater"
    elif sos:
        runtime = "linux_native"
    else:
        runtime = "unknown"

    all_bins = " ".join(apks + dlls + sos + baked_libs).lower()
    if has_source_cfg or "shaderapivk.dll" in all_bins:
        engine = "source_dxvk9"
    elif "libunity.so" in all_bins or "unityplayer.dll" in all_bins or "libil2cpp.so" in all_bins:
        engine = "unity"
    elif "libunreal.so" in all_bins or "unreal" in all_bins:
        engine = "unreal"
    else:
        engine = "generic"

    return {
        "runtime": runtime,
        "engine": engine,
        "apks": apks,
        "key_dlls": sorted(set(dlls)),
        "baked_arm64_libs": baked_libs,
        "android_playerprefs": prefs_files,
        "has_source_cfg": has_source_cfg,
    }

def load_vrsettings():
    for p in (
        os.path.expanduser("~/.config/openvr/steamvr.vrsettings"),
        os.path.expanduser("~/.config/openvr/config/steamvr.vrsettings"),
        os.path.join(steam_root, "config", "steamvr.vrsettings"),
    ):
        if os.path.isfile(p):
            try:
                return p, json.load(open(p, encoding="utf-8"))
            except Exception:
                pass
    return None, {}

vrs_path, vrs = load_vrsettings()
shared_dir = os.path.join(steam_root, "logs", "sf-vr-openxr")
profiles_db = {}
prof_path = os.path.join(shared_dir, "toolkit_profiles.json")
if os.path.isfile(prof_path):
    try:
        profiles_db = json.load(open(prof_path, encoding="utf-8"))
    except Exception:
        pass

games = []
for lib in library_roots(steam_root):
    sa = os.path.join(lib, "steamapps")
    for acf_file in sorted(glob.glob(os.path.join(sa, "appmanifest_*.acf"))):
        info = parse_acf(open(acf_file, encoding="utf-8", errors="ignore").read())
        if not info:
            continue
        if info["appid"] in (228980, 250820, 3029110, 4185400, 4427310, 4628740):
            continue
        if any(info["name"].startswith(p) for p in ("Proton ", "Steam Linux Runtime", "Steamworks Common", "Lepton")) or info["name"] == "SteamVR":
            continue
        idir = os.path.join(sa, "common", info["installdir"])
        if not os.path.isdir(idir):
            continue
        compat = os.path.join(sa, "compatdata", str(info["appid"]))
        cls = classify_install(idir, compat)
        if cls["runtime"] == "unknown":
            continue
        app_vrs = vrs.get(f"steam.app.{info['appid']}", {})
        rec = profiles_db.get(str(info["appid"]), {})
        games.append({
            "appid": info["appid"],
            "name": info["name"],
            "install_dir": idir,
            "compat_dir": compat if os.path.isdir(compat) else None,
            **cls,
            "vrsettings": app_vrs,
            "layer_enabled_in_db": bool(rec.get("enabled", False)),
        })

if mode == "list":
    print(json.dumps({"vrsettings_path": vrs_path, "games": games}, indent=2))
    sys.exit(0)

game = next((g for g in games if g["appid"] == target_appid), None)
if not game:
    print(json.dumps({"error": f"AppID {target_appid} not found among installed VR/Lepton/Proton titles", "installed": [g["appid"] for g in games]}))
    sys.exit(1)

# Inspect live running processes matching AppID or binary/package
running = []
install_base = os.path.basename(game["install_dir"]).lower()
for p in glob.glob("/proc/[0-9]*/cmdline"):
    pid = int(p.split("/")[2])
    if pid == os.getpid():
        continue
    try:
        raw_cmd = open(p, "rb").read()
        cmd = raw_cmd.replace(b"\x00", b" ").decode("utf-8", errors="ignore").strip()
        if not cmd:
            continue
        env_raw = open(f"/proc/{pid}/environ", "rb").read().decode("utf-8", errors="ignore").split("\x00")
    except Exception:
        continue
    env_map = {}
    for item in env_raw:
        if "=" in item:
            k, v = item.split("=", 1)
            env_map[k] = v
    match_app = (
        env_map.get("SteamAppId") == str(target_appid)
        or f"AppId={target_appid}" in cmd
        or f"lepton-steamlaunch-{target_appid}" in cmd
    )
    if not match_app:
        continue
    if "reaper " in cmd or cmd.startswith("podman ") or "/bin/bash" in cmd or "waitforexitandrun" in cmd:
        continue

    mapped_interesting = []
    gfx_api = "unknown"
    try:
        maps_txt = open(f"/proc/{pid}/maps", encoding="utf-8", errors="ignore").read()
        if "libGLESv2_mesa.so" in maps_txt or "libEGL_mesa.so" in maps_txt:
            gfx_api = "gles_zink"
        if "vulkan.freedreno.so" in maps_txt or "libvulkan_freedreno.so" in maps_txt:
            gfx_api = "vulkan_turnip" if gfx_api == "unknown" else gfx_api + "+vulkan_turnip"
        for line in maps_txt.splitlines():
            if any(tok in line for tok in (
                "SF_vr_", "sf_vr_", "fdm_injection", "vrclient", "openxr_loader",
                "dxvk", "vkd3d", "libunity.so", "libil2cpp.so", "libUnreal.so", "shaderapivk"
            )):
                path_part = line.split()[-1]
                if "(deleted)" in line:
                    path_part += " (deleted)"
                if path_part not in mapped_interesting:
                    mapped_interesting.append(path_part)
    except Exception:
        pass

    # Top threads by CPU ticks
    top_threads = []
    for st_path in glob.glob(f"/proc/{pid}/task/[0-9]*/stat"):
        try:
            st = open(st_path, encoding="utf-8", errors="ignore").read()
            lp, rp = st.find("("), st.rfind(")")
            tcomm = st[lp+1:rp]
            fields = st[rp+2:].split()
            ticks = int(fields[11]) + int(fields[12])
            psr = int(fields[36])
            tid = int(st[:lp].strip())
            top_threads.append({"tid": tid, "comm": tcomm, "cpu_core": psr, "ticks": ticks})
        except Exception:
            pass
    top_threads.sort(key=lambda x: x["ticks"], reverse=True)

    rel_env = {k: v for k, v in env_map.items() if any(
        p in k for p in ("SF_VR", "FDM", "FOVE", "VK_", "XR_", "PROTON", "DXVK")
    )}
    running.append({
        "pid": pid,
        "cmdline": cmd[:240],
        "detected_graphics_stack": gfx_api,
        "relevant_env": rel_env,
        "mapped_xr_and_layers": mapped_interesting,
        "top_threads": top_threads[:8],
    })

def read_text_if(p):
    return open(p, encoding="utf-8", errors="ignore").read().strip() if os.path.isfile(p) else None

def read_json_if(p):
    if not os.path.isfile(p):
        return None
    try:
        return json.load(open(p, encoding="utf-8"))
    except Exception:
        return None

hud_bin = os.path.expanduser("~/.local/share/sf-vr-hud/bin/sf_vr_hud")
verify_stock = None
if os.path.isfile(hud_bin):
    p = subprocess.run([hud_bin, "--verify-stock", str(target_appid)], text=True, capture_output=True)
    verify_stock = {"clean_stock": p.returncode == 0, "output": p.stdout.strip()}

warnings = []
app_vrs = game["vrsettings"]
if game.get("layer_enabled_in_db"):
    live_txt = read_text_if(os.path.join(shared_dir, f"live_{target_appid}.ini")) or ""
    uses_fuse = ("compfuse=1" in live_txt) or ("mode=passthru" in live_txt)
    sh_ov = app_vrs.get("sharpeningOverride")
    if not uses_fuse and sh_ov != 2:
        warnings.append(
            f"steam.app.{target_appid} has sharpeningOverride={sh_ov!r} while 2-pass In-Layer SRL is active; "
            f"set sharpeningOverride=2 (Force OFF) so Valve's built-in SGSR does not double-sharpen."
        )
    elif uses_fuse and sh_ov == 2:
        warnings.append(
            f"steam.app.{target_appid} has sharpeningOverride=2 (Force OFF) while 1-Pass Fuse is active; "
            f"set sharpeningOverride=1 so vrcompositor dispatches DrawSceneFoveated into SRL's fused shader."
        )
for proc in running:
    env = proc["relevant_env"]
    if env.get("ENABLE_VULKAN_FDM_INJECTION_LAYER") == "1" and "enable" not in env.get("FDM_DEBUG", ""):
        warnings.append("ENABLE_VULKAN_FDM_INJECTION_LAYER=1 is set without FDM_DEBUG=enable; Valve's FDM layer leaves .bss enable=0 unless LEPTON_ENV_FDM_DEBUG=enable + LEPTON_ENV_FOVE_LEVEL=med are passed!")
    if any("(deleted)" in m for m in proc["mapped_xr_and_layers"]):
        warnings.append(f"PID {proc['pid']} maps a (deleted) layer binary; restart the game to pick up newly deployed .so files.")

out = {
    "game": game,
    "live_ini": read_text_if(os.path.join(shared_dir, f"live_{target_appid}.ini")),
    "telemetry": read_json_if(os.path.join(shared_dir, f"telemetry_{target_appid}.json")),
    "compositor_status": read_json_if(os.path.join(shared_dir, "compositor_status.json")),
    "verify_stock": verify_stock,
    "running_processes": running,
    "warnings": warnings,
}
print(json.dumps(out, indent=2))
'''


def format_inspection_markdown(report: dict) -> str:
    g = report["game"]
    vrs = g.get("vrsettings") or {}
    lines = [
        f"# Pipeline Inspection: {g['name']} (`{g['appid']}`)",
        "",
        "## 1. Static Runtime & Engine Classification",
        f"- **AppID:** `{g['appid']}`",
        f"- **Runtime:** `{g['runtime']}`",
        f"- **Engine Profile:** `{g['engine']}`",
        f"- **Install Dir:** `{g['install_dir']}`",
        f"- **SteamVR Settings:** `resolutionOverride={vrs.get('resolutionOverride', 'default')}`, "
        f"`preferredRefreshRate={vrs.get('preferredRefreshRate', 'default')}`, "
        f"`sharpeningOverride={vrs.get('sharpeningOverride', 'unset')}`",
    ]
    if g.get("apks"):
        lines.append(f"- **Android APKs:** `{', '.join(g['apks'])}`")
    if g.get("key_dlls"):
        lines.append(f"- **Key DLLs:** `{', '.join(g['key_dlls'])}`")
    if g.get("android_playerprefs"):
        lines.append(f"- **Android PlayerPrefs:** `{', '.join(g['android_playerprefs'])}`")

    lines.append("")
    lines.append("## 2. Active Layer & Running Process Inspection")
    procs = report.get("running_processes") or []
    if not procs:
        lines.append("_Game was not running at inspection time (launch the game and re-run `inspect` to capture live Vulkan/GLES maps and thread CPU affinity)._")
    else:
        for p in procs:
            lines += [
                f"- **PID `{p['pid']}`** (`{p['detected_graphics_stack']}`): `{p['cmdline']}`",
                f"  - **Environment:** `{json.dumps(p['relevant_env'])}`",
                f"  - **Mapped XR & Layers:** `{', '.join(p['mapped_xr_and_layers']) or 'none'}`",
            ]
            if p.get("top_threads"):
                th_str = ", ".join(f"{t['comm']}[CPU {t['cpu_core']}]" for t in p["top_threads"][:5])
                lines.append(f"  - **Hot Threads:** `{th_str}`")

    if report.get("telemetry"):
        t = report["telemetry"]
        lines += [
            "",
            "## 3. Layer & Compositor Telemetry Snapshot",
            f"- **Mode:** `{t.get('mode')}` | **App Eye:** `{t.get('app_eye')}` -> **Compositor Eye:** `{t.get('compositor_eye')}`",
            f"- **Direct Path:** `vk_direct={t.get('vk_direct')}`, `gles_direct={t.get('gles_direct')}`, `eyetrack_hw={t.get('eyetrack_hw')}`",
        ]

    if report.get("warnings"):
        lines.append("")
        lines.append("## 4. Diagnostics & Warnings")
        for w in report["warnings"]:
            lines.append(f"- **WARNING:** {w}")

    lines.append("")
    return "\n".join(lines)


def _exec_inspect(payload: dict, *, ssh: str | None, ssh_key: str | None) -> dict:
    if ssh:
        cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
        if ssh_key:
            cmd += ["-i", os.path.expanduser(ssh_key)]
        cmd += [ssh, "python3 -"]
        # Pass payload as first line via wrapper
        remote_cmd = f"python3 -c {shlex.quote(REMOTE_INSPECT_PY)}"
        cmd[-1] = remote_cmd
        proc = subprocess.run(cmd, input=json.dumps(payload).encode("utf-8"), capture_output=True, check=False)
    else:
        proc = subprocess.run(
            [sys.executable, "-c", REMOTE_INSPECT_PY],
            input=json.dumps(payload).encode("utf-8"),
            capture_output=True,
            check=False,
        )
    out = proc.stdout.decode("utf-8", errors="replace").strip()
    if proc.returncode != 0 and not out:
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise RuntimeError(f"remote inspect failed (rc={proc.returncode})")
    return json.loads(out)


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Inspect installed/running Steam Frame VR game pipeline.")
    target = p.add_mutually_exclusive_group(required=True)
    target.add_argument("--ssh", help="SSH target, e.g. steamos@10.86.200.233")
    target.add_argument("--local", action="store_true", help="Run directly on the Steam Frame")
    p.add_argument("--ssh-key", default=None, help="Optional SSH private key path")
    p.add_argument("--steam-root", default="~/.local/share/Steam", help="Steam root on target")

    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list", help="List all installed VR/Lepton/Proton games on the headset")

    ins = sub.add_parser("inspect", help="Inspect one game's binaries, settings, and live rendering pipeline")
    ins.add_argument("--appid", type=int, required=True, help="Steam AppID to inspect")
    ins.add_argument("--output-dir", type=Path, default=None, help="Directory to save pipeline_<appid>.json & .md")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    ssh = args.ssh if not args.local else None
    payload = {"mode": args.cmd, "appid": getattr(args, "appid", 0), "steam_root": args.steam_root}
    data = _exec_inspect(payload, ssh=ssh, ssh_key=args.ssh_key)
    if "error" in data:
        sys.stderr.write(json.dumps(data, indent=2) + "\n")
        return 1

    if args.cmd == "list":
        print(json.dumps(data, indent=2))
        return 0

    md = format_inspection_markdown(data)
    if args.output_dir:
        args.output_dir.mkdir(parents=True, exist_ok=True)
        json_path = args.output_dir / f"pipeline_{args.appid}.json"
        md_path = args.output_dir / f"pipeline_{args.appid}.md"
        json_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        md_path.write_text(md, encoding="utf-8")
        print(f"Wrote {json_path} and {md_path}")
    print(md)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
