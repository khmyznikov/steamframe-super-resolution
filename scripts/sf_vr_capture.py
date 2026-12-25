#!/usr/bin/env python3
"""Capture standardized VR gameplay telemetry, power rails, and log artifacts on Steam Frame,
and generate PR-ready Markdown comparison tables across Stock vs Curated Preset runs.

Examples:
  # Capture 10s (5x2s windows) of Stock baseline in a live level/track:
  python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 --appid 1079800 \\
    --label stock --duration 10 --output-dir artifacts/1079800

  # Capture 10s of a candidate preset in the exact same level/track:
  python scripts/sf_vr_capture.py capture --ssh steamos@10.86.200.233 --appid 1079800 \\
    --label perf_120hz --duration 10 --output-dir artifacts/1079800

  # Build a PR-ready Markdown A/B table comparing Stock vs presets:
  python scripts/sf_vr_capture.py compare artifacts/1079800/stock.json \\
    artifacts/1079800/perf_120hz.json --markdown artifacts/1079800/SUMMARY.md
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys

REMOTE_CAPTURE_PY = r'''
import ctypes, glob, json, math, os, subprocess, sys, time, struct

# Keep the telemetry observer off game/compositor cores (CPU 2-7) on 8-core Steam Frame
try:
    if (os.cpu_count() or 0) >= 8 and hasattr(os, "sched_setaffinity"):
        os.sched_setaffinity(0, {0, 1})
except Exception:
    pass

req = json.loads(sys.stdin.read())
appid = int(req["appid"])
label = req["label"]
duration = float(req["duration"])
win_sec = float(req["window"])
notes = req.get("notes") or ""
no_hwmon = bool(req.get("no_hwmon"))
steam_root = os.path.expanduser(req.get("steam_root") or "~/.local/share/Steam")
shared_dir = os.path.join(steam_root, "logs", "sf-vr-openxr")

def read_json_if(p):
    if not os.path.isfile(p):
        return None
    try:
        return json.load(open(p, encoding="utf-8"))
    except Exception:
        return None

def read_text_if(p):
    return open(p, encoding="utf-8", errors="ignore").read().strip() if os.path.isfile(p) else None

_FAN_PATH, _TEMP_PATH = None, None
if not no_hwmon:
    for hm in sorted(glob.glob("/sys/class/hwmon/hwmon*")):
        nm = (read_text_if(os.path.join(hm, "name")) or "").lower()
        if not _FAN_PATH and ("fan" in nm or "pwm" in nm) and os.path.isfile(os.path.join(hm, "fan1_input")):
            _FAN_PATH = os.path.join(hm, "fan1_input")
        if not _TEMP_PATH and ("gpu" in nm or "gpuss" in nm) and os.path.isfile(os.path.join(hm, "temp1_input")):
            _TEMP_PATH = os.path.join(hm, "temp1_input")

def sample_hw():
    if no_hwmon:
        return {
            "total_vph_w": None, "gpu_w": None, "cpu_w": None, "npu_w": None,
            "gpu_mhz": None, "gpu_temp_c": None, "fan_rpm": None,
        }

    def rnum(p):
        try:
            return float(open(p).read().strip())
        except Exception:
            return None

    def sum_uw(paths):
        vals = [rnum(p) for p in paths]
        return round(sum(vals) * 1e-6, 3) if all(v is not None for v in vals) else None

    gf = rnum("/sys/class/devfreq/3d00000.gpu/cur_freq")
    gt = rnum(_TEMP_PATH or "/sys/class/hwmon/hwmon29/temp1_input")
    fn = rnum(_FAN_PATH or "/sys/class/hwmon/hwmon50/fan1_input")
    return {
        "total_vph_w": sum_uw(["/sys/class/hwmon/hwmon53/power1_input"]),
        "gpu_w": sum_uw(["/sys/class/hwmon/hwmon52/power1_input"]),
        "cpu_w": sum_uw([
            "/sys/class/hwmon/hwmon51/power1_input",
            "/sys/class/hwmon/hwmon51/power2_input",
            "/sys/class/hwmon/hwmon51/power3_input",
        ]),
        "npu_w": sum_uw([
            "/sys/class/hwmon/hwmon51/power4_input",
            "/sys/class/hwmon/hwmon52/power2_input",
        ]),
        "gpu_mhz": int(gf // 1000000) if gf is not None else None,
        "gpu_temp_c": round(gt / 1000.0, 1) if gt is not None else None,
        "fan_rpm": int(fn) if fn is not None else None,
    }

def sample_proc_kernel_stats(pid):
    if not pid or pid <= 0 or not os.path.isdir(f"/proc/{pid}"):
        return None
    drm_clients = {}
    for fd_p in glob.glob(f"/proc/{pid}/fdinfo/*"):
        try:
            txt = open(fd_p, encoding="utf-8", errors="ignore").read()
            if "drm-engine-gpu:" not in txt:
                continue
            cid = fd_p
            eng_ns = None
            for ln in txt.splitlines():
                if ln.startswith("drm-client-id:"):
                    cid = ln.split(":", 1)[1].strip()
                elif ln.startswith("drm-engine-gpu:"):
                    parts = ln.split(":", 1)[1].strip().split()
                    if parts:
                        eng_ns = int(parts[0])
            if eng_ns is not None:
                drm_clients[cid] = max(drm_clients.get(cid, 0), eng_ns)
        except Exception:
            pass
    gpu_busy_ns = sum(drm_clients.values()) if drm_clients else None

    main_comm = read_text_if(f"/proc/{pid}/comm") or ""
    threads = {}
    best_worker_tid = None
    best_worker_run = -1
    for t_entry in os.listdir(f"/proc/{pid}/task"):
        if not t_entry.isdigit():
            continue
        tid = int(t_entry)
        try:
            tc = (read_text_if(f"/proc/{pid}/task/{tid}/comm") or "").strip()
            ss = (read_text_if(f"/proc/{pid}/task/{tid}/schedstat") or "").split()
            if len(ss) < 2:
                continue
            run_ns, wait_ns = int(ss[0]), int(ss[1])
            threads[tid] = (tc, run_ns, wait_ns)
            if tid != pid and tc not in ("dxvk-cs", "dxvk-submit", "dxvk-queue", "vkd3d_queue"):
                if (main_comm and tc == main_comm) or tc.startswith("RenderThread") or tc.startswith("UnityGfx"):
                    if run_ns > best_worker_run:
                        best_worker_run = run_ns
                        best_worker_tid = tid
        except Exception:
            pass

    def sum_role(pred):
        r_sum, w_sum, found = 0, 0, False
        for tid, (tc, r_ns, w_ns) in threads.items():
            if pred(tid, tc):
                r_sum += r_ns
                w_sum += w_ns
                found = True
        return (r_sum, w_sum) if found else None

    return {
        "pid": pid,
        "gpu_busy_ns": gpu_busy_ns,
        "main": sum_role(lambda tid, tc: tid == pid),
        "worker": sum_role(lambda tid, tc: best_worker_tid is not None and tid == best_worker_tid),
        "dxvk_cs": sum_role(lambda tid, tc: tc == "dxvk-cs"),
        "dxvk_submit": sum_role(lambda tid, tc: tc == "dxvk-submit"),
    }

def diff_kernel_stats(k_prev, k_cur, denom_s):
    if not k_prev or not k_cur or k_prev.get("pid") != k_cur.get("pid") or denom_s <= 0:
        return {}
    out = {}
    if k_prev.get("gpu_busy_ns") is not None and k_cur.get("gpu_busy_ns") is not None:
        dg = k_cur["gpu_busy_ns"] - k_prev["gpu_busy_ns"]
        if dg >= 0:
            out["gpu_busy_ms"] = round((dg * 1e-6) / denom_s, 3)
    for role in ("main", "worker", "dxvk_cs", "dxvk_submit"):
        a, b = k_prev.get(role), k_cur.get(role)
        if a is not None and b is not None:
            dr, dw = b[0] - a[0], b[1] - a[1]
            if dr >= 0 and dw >= 0:
                out[f"{role}_cpu_ms"] = round((dr * 1e-6) / denom_s, 3)
                out[f"{role}_rq_wait_ms"] = round((dw * 1e-6) / denom_s, 3)
    return out

cs_start = read_json_if(os.path.join(shared_dir, "compositor_status.json"))
telem_start = read_json_if(os.path.join(shared_dir, f"telemetry_{appid}.json"))
live_ini = read_text_if(os.path.join(shared_dir, f"live_{appid}.ini"))

lib = ctypes.CDLL("/opt/steamvr/bin/linuxarm64/libopenvr_api.so")
VR_InitInternal2 = lib.VR_InitInternal2
VR_InitInternal2.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_int, ctypes.c_char_p]
VR_InitInternal2.restype = ctypes.c_uint32
VR_ShutdownInternal = lib.VR_ShutdownInternal
VR_GetGenericInterface = lib.VR_GetGenericInterface
VR_GetGenericInterface.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
VR_GetGenericInterface.restype = ctypes.c_void_p

err = ctypes.c_int(0)
VR_InitInternal2(ctypes.byref(err), 2, None)
if err.value != 0:
    print(json.dumps({"error": f"VR_InitInternal2 failed with EVRInitError={err.value} (is SteamVR running?)"}))
    sys.exit(1)

windows = []
hw_samples = []
seen_frames = {}
try:
    comp = VR_GetGenericInterface(b"FnTable:IVRCompositor_027", ctypes.byref(err))
    vt_c = ctypes.cast(comp, ctypes.POINTER(ctypes.c_void_p))
    GetFrameTimings = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32)(vt_c[9])
    GetCumulativeStats = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint32)(vt_c[11])

    # Compositor_FrameTiming is #pragma pack(4) on Linux: exact sizeof == 184 (see vr/include/openvr_min.h:224)
    FT_STRIDE = 184
    FT_COUNT = 64
    ft_buf = ctypes.create_string_buffer(FT_STRIDE * FT_COUNT)
    for fi in range(FT_COUNT):
        struct.pack_into("<I", ft_buf, fi * FT_STRIDE, FT_STRIDE)

    start_fidx = 0
    got0 = GetFrameTimings(ft_buf, FT_COUNT)
    if got0 > 0:
        start_fidx = struct.unpack_from("<I", ft_buf.raw, (got0 - 1) * FT_STRIDE + 4)[0]

    def harvest_frame_timings():
        for fi in range(FT_COUNT):
            struct.pack_into("<I", ft_buf, fi * FT_STRIDE, FT_STRIDE)
        got = GetFrameTimings(ft_buf, FT_COUNT)
        # Skip the newest slot (got - 1) when got >= 2 so m_nNumFramePresents has settled
        limit = max(0, got - 1) if got >= 2 else got
        for fi in range(limit):
            hdr = struct.unpack_from("<6Id16f", ft_buf.raw, fi * FT_STRIDE)
            fidx = hdr[1]
            if fidx > start_fidx:
                seen_frames[fidx] = (hdr[2], hdr[3], hdr[5], hdr[13])  # presents, mispresented, rflags, clientIntervalMs

    n_win = max(1, int(round(duration / max(win_sec, 0.25))))
    b0 = ctypes.create_string_buffer(112)
    GetCumulativeStats(b0, 112)
    va0 = struct.unpack("<16I5dI4x", b0.raw)
    k0 = sample_proc_kernel_stats(int(va0[0]))
    t0 = time.monotonic()
    prev_b, prev_t, prev_k = b0, t0, k0

    for idx in range(1, n_win + 1):
        sub_steps = max(1, int(round(win_sec / 0.25)))
        step_dt = win_sec / sub_steps
        win_hw = []
        for _ in range(sub_steps):
            time.sleep(step_dt)
            harvest_frame_timings()
            hw_s = sample_hw()
            hw_samples.append(hw_s)
            win_hw.append(hw_s)
        bn = ctypes.create_string_buffer(112)
        GetCumulativeStats(bn, 112)
        tn = time.monotonic()
        v1 = struct.unpack("<16I5dI4x", prev_b.raw)
        v2 = struct.unpack("<16I5dI4x", bn.raw)
        kn = sample_proc_kernel_stats(int(v2[0]))
        dt = max(tn - prev_t, 1e-6)
        ds = v2[15] - v1[15]
        dp = max(v2[1] - v1[1], 1)
        denom_s = max(ds, 1)
        hw = win_hw[-1]
        w_rec = {
            "window": idx,
            "dt_s": round(dt, 3),
            "submits": int(ds),
            "presents": int(v2[1] - v1[1]),
            "fps": round(ds / dt, 2),
            "app_gpu_ms": round((v2[20] - v1[20]) / denom_s, 3),
            "app_cpu_ms": round((v2[19] - v1[19]) / denom_s, 3),
            "comp_gpu_ms": round((v2[17] - v1[17]) / denom_s, 3),
            "comp_cpu_ms": round((v2[16] - v1[16]) / denom_s, 3),
            "reprojected": int(v2[3] - v1[3]),
            "reproj_pct": round(100.0 * (v2[3] - v1[3]) / dp, 2),
            "drops": int(v2[2] - v1[2]),
            "timed_out_events": int(v2[11] - v1[11]),
            "timed_out_presents": int(v2[12] - v1[12]),
            "timed_out_reprojected": int(v2[14] - v1[14]),
            "gpu_mhz": hw["gpu_mhz"],
        }
        w_rec.update(diff_kernel_stats(prev_k, kn, denom_s))
        windows.append(w_rec)
        prev_b, prev_t, prev_k = bn, tn, kn

    va = struct.unpack("<16I5dI4x", b0.raw)
    vb = struct.unpack("<16I5dI4x", prev_b.raw)
    k_end = prev_k
    total_dt = max(prev_t - t0, 1e-6)
    total_sub = vb[15] - va[15]
    total_pres = max(vb[1] - va[1], 1)
    denom_sub = max(total_sub, 1)
finally:
    VR_ShutdownInternal()

cs_end = read_json_if(os.path.join(shared_dir, "compositor_status.json"))
telem_end = read_json_if(os.path.join(shared_dir, f"telemetry_{appid}.json"))

def avg_key(k):
    vals = [h[k] for h in hw_samples if h.get(k) is not None]
    return round(sum(vals) / len(vals), 2) if vals else None

vrs = {}
for vp in (
    os.path.expanduser("~/.config/openvr/steamvr.vrsettings"),
    os.path.expanduser("~/.config/openvr/config/steamvr.vrsettings"),
    os.path.join(steam_root, "config", "steamvr.vrsettings"),
):
    d = read_json_if(vp)
    if isinstance(d, dict):
        vrs = d.get(f"steam.app.{appid}", {})
        break

delta_orig_binds = None
delta_fused_binds = None
if cs_start and cs_end and cs_start.get("pid") == cs_end.get("pid"):
    delta_orig_binds = int(cs_end.get("orig_binds", 0)) - int(cs_start.get("orig_binds", 0))
    delta_fused_binds = int(cs_end.get("fused_binds", 0)) - int(cs_start.get("fused_binds", 0))

def tail_cmd(cmd):
    p = subprocess.run(cmd, shell=True, text=True, capture_output=True)
    return p.stdout.strip()

logs_bundle = "\n".join([
    "=== sf-vr-hud journal (last 30 lines) ===",
    tail_cmd("journalctl --user -u sf-vr-hud -n 30 --no-pager 2>/dev/null || true"),
    "",
    "=== vrcompositor.txt (last 30 lines) ===",
    tail_cmd(f"tail -n 30 {shlex.quote(os.path.join(steam_root, 'logs', 'vrcompositor.txt'))} 2>/dev/null || true"),
]) if "shlex" in globals() else ""

summary = {
    "scene_pid": int(vb[0]),
    "duration_s": round(total_dt, 2),
    "frames_submitted": int(total_sub),
    "frames_presented": int(vb[1] - va[1]),
    "fps": round(total_sub / total_dt, 2),
    "reprojected_frames": int(vb[3] - va[3]),
    "reproj_pct": round(100.0 * (vb[3] - va[3]) / total_pres, 2),
    "dropped_frames": int(vb[2] - va[2]),
    "timed_out_events": int(vb[11] - va[11]),
    "timed_out_presents": int(vb[12] - va[12]),
    "timed_out_reprojected": int(vb[14] - va[14]),
    "app_gpu_ms": round((vb[20] - va[20]) / denom_sub, 3),
    "app_cpu_ms": round((vb[19] - va[19]) / denom_sub, 3),
    "comp_gpu_ms": round((vb[17] - va[17]) / denom_sub, 3),
    "comp_cpu_ms": round((vb[16] - va[16]) / denom_sub, 3),
    "layer_gpu_ms": telem_end.get("last_gpu_upscale_ms") if isinstance(telem_end, dict) else None,
    "total_vph_w": avg_key("total_vph_w"),
    "gpu_w": avg_key("gpu_w"),
    "cpu_w": avg_key("cpu_w"),
    "npu_w": avg_key("npu_w"),
    "gpu_mhz": int(round(avg_key("gpu_mhz"))) if avg_key("gpu_mhz") is not None else None,
    "gpu_temp_c": avg_key("gpu_temp_c"),
    "fan_rpm": int(round(avg_key("fan_rpm"))) if avg_key("fan_rpm") is not None else None,
    "delta_orig_binds": delta_orig_binds,
    "delta_fused_binds": delta_fused_binds,
}
summary.update(diff_kernel_stats(k0, k_end, denom_sub))
if seen_frames:
    fvals = list(seen_frames.values())
    cli_iv = sorted(v[3] for v in fvals if v[3] > 0.1)
    def _pct(arr, q):
        if not arr:
            return None
        pos = min(len(arr) - 1, max(0, int(math.ceil((q / 100.0) * len(arr)) - 1)))
        return round(arr[pos], 3)
    summary["frame_samples"] = len(fvals)
    summary["frame_p50_ms"] = _pct(cli_iv, 50)
    summary["frame_p95_ms"] = _pct(cli_iv, 95)
    summary["frame_p99_ms"] = _pct(cli_iv, 99)
    summary["frame_max_ms"] = round(cli_iv[-1], 3) if cli_iv else None
    summary["excess_presents"] = int(sum(max(int(v[0]) - 1, 0) for v in fvals))
    summary["cpu_reproj_frames"] = int(sum(1 for v in fvals if (int(v[2]) & 0x1)))
    summary["gpu_reproj_frames"] = int(sum(1 for v in fvals if (int(v[2]) & 0x2)))

j_hud = subprocess.run(["journalctl", "--user", "-u", "sf-vr-hud", "-n", "30", "--no-pager"], text=True, capture_output=True).stdout.strip()
vrc_log = os.path.join(steam_root, "logs", "vrcompositor.txt")
vrc_tail = "\n".join((read_text_if(vrc_log) or "").splitlines()[-30:])

result = {
    "schema_version": 1,
    "appid": appid,
    "label": label,
    "notes": notes,
    "captured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "vrsettings": vrs,
    "live_ini": live_ini,
    "summary": summary,
    "windows": windows,
    "layer_telemetry_start": telem_start,
    "layer_telemetry_end": telem_end,
    "compositor_status_start": cs_start,
    "compositor_status_end": cs_end,
    "logs": {
        "sf_vr_hud_journal": j_hud,
        "vrcompositor_tail": vrc_tail,
    },
}
print(json.dumps(result, indent=2))
'''


def sanitize_label(label: str) -> str:
    clean = re.sub(r"[^A-Za-z0-9._-]+", "_", label.strip())
    if not clean:
        raise ValueError("capture label must not be empty")
    return clean


def _fmt_val(v, suffix: str = "", fmt: str = ".2f") -> str:
    if v is None:
        return "—"
    if isinstance(v, float):
        return f"{v:{fmt}}{suffix}"
    return f"{v}{suffix}"


def format_resolution_tag(rec: dict) -> str:
    telem = rec.get("layer_telemetry_end") or {}
    vrs = rec.get("vrsettings") or {}
    hz = vrs.get("preferredRefreshRate")
    hz_s = f" @ {int(hz)} Hz" if hz else ""
    app_eye = telem.get("app_eye")
    comp_eye = telem.get("compositor_eye")
    mode = telem.get("mode")
    cs = rec.get("compositor_status_end") or {}
    if app_eye and comp_eye:
        if mode == "passthru" and cs.get("compfuse_on"):
            return f"{app_eye[0]}² (1-Pass {cs.get('comp_algo', 'fuse')}){hz_s}"
        return f"{app_eye[0]}² → {comp_eye[0]}² ({mode}){hz_s}"
    res_ov = vrs.get("resolutionOverride")
    return f"{res_ov}² stock{hz_s}" if res_ov else f"stock{hz_s}"


def generate_comparison_markdown(captures: list[dict], *, baseline_label: str | None = None) -> str:
    if not captures:
        raise ValueError("at least one capture JSON is required")

    base = None
    if baseline_label:
        base = next((c for c in captures if c.get("label") == baseline_label), None)
    if base is None:
        base = next((c for c in captures if "stock" in str(c.get("label", "")).lower()), captures[0])

    appid = captures[0].get("appid", "?")
    lines = [
        f"## Hardware Telemetry Comparison (AppID `{appid}`)",
        "",
        "| Run / Preset | Pipeline & Hz | Real FPS | Reproj % | Drops | App GPU | Layer GPU | Comp GPU | GPU W | Total `VPH` | Temp / Fan |",
        "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for c in captures:
        s = c["summary"]
        lbl = f"**`{c['label']}`**" if c is not base else f"`{c['label']}` *(base)*"
        tf = f"{_fmt_val(s.get('gpu_temp_c'), ' °C', '.1f')} / {_fmt_val(s.get('fan_rpm'), ' RPM')}"
        lines.append(
            f"| {lbl} | {format_resolution_tag(c)} "
            f"| {_fmt_val(s.get('fps'))} "
            f"| {_fmt_val(s.get('reproj_pct'), '%')} "
            f"| {_fmt_val(s.get('dropped_frames'))} "
            f"| {_fmt_val(s.get('app_gpu_ms'), ' ms')} "
            f"| {_fmt_val(s.get('layer_gpu_ms'), ' ms')} "
            f"| {_fmt_val(s.get('comp_gpu_ms'), ' ms')} "
            f"| {_fmt_val(s.get('gpu_w'), ' W')} "
            f"| {_fmt_val(s.get('total_vph_w'), ' W')} "
            f"| {tf} |"
        )

    if any(c["summary"].get("gpu_busy_ms") is not None or c["summary"].get("main_cpu_ms") is not None for c in captures):
        lines += [
            "",
            "### Kernel GPU Busy (`drm-engine-gpu`) & CPU Thread Breakdown (`schedstat`)",
            "",
            "| Run / Preset | Span GPU | True GPU Busy | Main CPU (RQ Wait) | RenderWorker (RQ Wait) | `dxvk-cs` (RQ Wait) | CPU W | Timeouts |",
            "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
        for c in captures:
            s = c["summary"]
            lbl = f"**`{c['label']}`**" if c is not base else f"`{c['label']}` *(base)*"
            def _cw(role):
                cm = s.get(f"{role}_cpu_ms")
                wm = s.get(f"{role}_rq_wait_ms")
                if cm is None:
                    return "—"
                return f"{cm:.2f} ms ({wm:.2f} ms)" if wm is not None else f"{cm:.2f} ms"
            lines.append(
                f"| {lbl} "
                f"| {_fmt_val(s.get('app_gpu_ms'), ' ms')} "
                f"| {_fmt_val(s.get('gpu_busy_ms'), ' ms')} "
                f"| {_cw('main')} "
                f"| {_cw('worker')} "
                f"| {_cw('dxvk_cs')} "
                f"| {_fmt_val(s.get('cpu_w'), ' W')} "
                f"| {_fmt_val(s.get('timed_out_presents'))} |"
            )

    if any(c["summary"].get("frame_p99_ms") is not None for c in captures):
        lines += [
            "",
            "### Per-Frame Pacing (`Compositor_FrameTiming`)",
            "",
            "| Run / Preset | Frame P50 | Frame P95 | Frame P99 | Frame Max | Excess Presents | CPU Reproj | GPU Reproj |",
            "| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
        for c in captures:
            s = c["summary"]
            lbl = f"**`{c['label']}`**" if c is not base else f"`{c['label']}` *(base)*"
            lines.append(
                f"| {lbl} "
                f"| {_fmt_val(s.get('frame_p50_ms'), ' ms')} "
                f"| {_fmt_val(s.get('frame_p95_ms'), ' ms')} "
                f"| {_fmt_val(s.get('frame_p99_ms'), ' ms')} "
                f"| {_fmt_val(s.get('frame_max_ms'), ' ms')} "
                f"| {_fmt_val(s.get('excess_presents'))} "
                f"| {_fmt_val(s.get('cpu_reproj_frames'))} "
                f"| {_fmt_val(s.get('gpu_reproj_frames'))} |"
            )

    if len(captures) > 1 and base in captures:
        bs = base["summary"]
        lines += ["", f"### Deltas vs `{base['label']}`"]
        for c in captures:
            if c is base:
                continue
            s = c["summary"]
            parts = []
            if s.get("fps") is not None and bs.get("fps") is not None:
                parts.append(f"FPS `{s['fps'] - bs['fps']:+.2f}`")
            if s.get("reproj_pct") is not None and bs.get("reproj_pct") is not None:
                parts.append(f"Reproj `{s['reproj_pct'] - bs['reproj_pct']:+.2f}%`")
            if s.get("app_gpu_ms") is not None and bs.get("app_gpu_ms") is not None:
                parts.append(f"App GPU `{s['app_gpu_ms'] - bs['app_gpu_ms']:+.2f} ms`")
            if s.get("gpu_busy_ms") is not None and bs.get("gpu_busy_ms") is not None:
                parts.append(f"True GPU Busy `{s['gpu_busy_ms'] - bs['gpu_busy_ms']:+.2f} ms`")
            if s.get("gpu_w") is not None and bs.get("gpu_w") is not None:
                parts.append(f"GPU Power `{s['gpu_w'] - bs['gpu_w']:+.2f} W`")
            if s.get("total_vph_w") is not None and bs.get("total_vph_w") is not None:
                parts.append(f"Total VPH `{s['total_vph_w'] - bs['total_vph_w']:+.2f} W`")
            if s.get("delta_fused_binds"):
                parts.append(f"1-Pass Fused Binds `{s['delta_fused_binds']}` (`orig={s.get('delta_orig_binds', 0)}`)")
            lines.append(f"- **`{c['label']}`:** " + ", ".join(parts))

    lines.append("")
    return "\n".join(lines)


def _run_remote_capture(payload: dict, *, ssh: str | None, ssh_key: str | None) -> dict:
    if ssh:
        cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
        if ssh_key:
            cmd += ["-i", os.path.expanduser(ssh_key)]
        cmd += [ssh, f"python3 -c {shlex.quote(REMOTE_CAPTURE_PY)}"]
        proc = subprocess.run(cmd, input=json.dumps(payload).encode("utf-8"), capture_output=True, check=False)
    else:
        proc = subprocess.run(
            [sys.executable, "-c", REMOTE_CAPTURE_PY],
            input=json.dumps(payload).encode("utf-8"),
            capture_output=True,
            check=False,
        )
    out = proc.stdout.decode("utf-8", errors="replace").strip()
    if proc.returncode != 0 and not out:
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise RuntimeError(f"capture failed (rc={proc.returncode})")
    return json.loads(out)


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Capture Steam Frame VR telemetry/log artifacts and build PR comparison tables.")
    sub = p.add_subparsers(dest="cmd", required=True)

    cap = sub.add_parser("capture", help="Sample passive IVRCompositor + MAX34417 telemetry & logs on Steam Frame")
    target = cap.add_mutually_exclusive_group(required=True)
    target.add_argument("--ssh", help="SSH target, e.g. steamos@10.86.200.233")
    target.add_argument("--local", action="store_true", help="Run directly on the Steam Frame")
    cap.add_argument("--ssh-key", default=None, help="Optional SSH private key path")
    cap.add_argument("--appid", type=int, required=True, help="Steam AppID being profiled")
    cap.add_argument("--label", required=True, help="Artifact label, e.g. stock, perf_120hz, bal_90hz")
    cap.add_argument("--duration", type=float, default=8.0, help="Total capture duration in seconds (default 8.0)")
    cap.add_argument("--window", type=float, default=2.0, help="Per-window interval in seconds (default 2.0)")
    cap.add_argument("--no-hwmon", action="store_true", help="Skip periodic sysfs hwmon rail reads for minimal observer overhead")
    cap.add_argument("--notes", default="", help="Scene/map/track description stored in artifact metadata")
    cap.add_argument("--steam-root", default="~/.local/share/Steam", help="Steam root on target")
    cap.add_argument("--output-dir", type=Path, required=True, help="Local folder to write <label>.json and <label>.logs.txt")

    cmp_p = sub.add_parser("compare", help="Generate a PR-ready Markdown comparison table from capture JSON files")
    cmp_p.add_argument("files", nargs="+", type=Path, help="Capture JSON files (e.g. stock.json perf_120hz.json bal_90hz.json)")
    cmp_p.add_argument("--baseline", default=None, help="Explicit baseline label (defaults to first '*stock*' label or first file)")
    cmp_p.add_argument("--markdown", type=Path, default=None, help="Optional output path to save the Markdown table")
    return p


def main(argv: list[str] | None = None) -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    args = build_arg_parser().parse_args(argv)
    if args.cmd == "capture":
        lbl = sanitize_label(args.label)
        ssh = args.ssh if not args.local else None
        data = _run_remote_capture(
            {
                "appid": args.appid,
                "label": lbl,
                "duration": args.duration,
                "window": args.window,
                "no_hwmon": args.no_hwmon,
                "notes": args.notes,
                "steam_root": args.steam_root,
            },
            ssh=ssh,
            ssh_key=args.ssh_key,
        )
        if "error" in data:
            sys.stderr.write(json.dumps(data, indent=2) + "\n")
            return 1

        args.output_dir.mkdir(parents=True, exist_ok=True)
        logs = data.pop("logs", {})
        json_path = args.output_dir / f"{lbl}.json"
        log_path = args.output_dir / f"{lbl}.logs.txt"
        json_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        log_body = (
            "=== sf-vr-hud journal (last 30 lines) ===\n"
            + (logs.get("sf_vr_hud_journal") or "(empty)")
            + "\n\n=== vrcompositor.txt (last 30 lines) ===\n"
            + (logs.get("vrcompositor_tail") or "(empty)")
            + "\n"
        )
        log_path.write_text(log_body, encoding="utf-8")
        print(generate_comparison_markdown([data]))
        print(f"Saved {json_path} and {log_path}")
        return 0

    if args.cmd == "compare":
        captures = [json.loads(p.read_text(encoding="utf-8")) for p in args.files]
        md = generate_comparison_markdown(captures, baseline_label=args.baseline)
        if args.markdown:
            args.markdown.parent.mkdir(parents=True, exist_ok=True)
            args.markdown.write_text(md, encoding="utf-8")
        sys.stdout.write(md)
        return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
