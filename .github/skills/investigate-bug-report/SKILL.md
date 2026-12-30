---
name: investigate-bug-report
description: Collect or analyze privacy-scrubbed SRL diagnostic bug report .zip bundles from Valve Steam Frame's Downloads folder without needing a C++ build toolchain or manual gdb/objdump debugging. Use when helping non-technical users report or diagnose game launch failures, SteamVR crashes, eye-tracking drift, low FPS/reprojection, or when triaging a user-submitted srl-bugreport-*.zip archive.
---

# Collect & Investigate SRL Bug Report Bundles (`srl-bugreport-*.zip`)

SRL includes an opt-in, privacy-scrubbed **Collect bug report data** recorder built directly into `sf_vr_hud` (**App Settings -> Collect bug report data** and `--bugreport` CLI) so both non-technical users and AI-assisted non-developers can capture complete diagnostic evidence without touching compilers, `gdb`, or sensitive personal files.

## 1. Safety & Privacy Guarantees Built Into Every Report

- **Explicitly OFF on startup:** `sf_vr_hud` verifies and forces bug-report collection **OFF** on every startup—it never stays enabled across reboots or restarts.
- **Hard 5-minute (`300 s`) ceiling:** Active recording automatically stops and saves after 5 minutes even if the user never reopens the SteamVR Dashboard.
- **Self-healing crash & OS-reboot recovery:** While recording, `sf_vr_hud` streams `1 Hz` telemetry (`telemetry_timeseries.jsonl`) and per-game `/proc/<pid>` layer/env/thread snapshots into `<sharedHost>/bugreport_active/`. If the game, `vrcompositor` (`SIGXCPU`), `sf_vr_hud`, or SteamOS itself crashes/reboots mid-recording, the next `sf_vr_hud` startup keeps recording **OFF**, automatically harvests post-crash journals (`journalctl`, including `-b -1` across OS reboots), `.previous.txt` SteamVR/OpenXR logs, and `coredumpctl` stack traces, packages `~/Downloads/srl-bugreport-<timestamp>-recovered.zip`, and cleans up staging.
- **Automatic PII redaction:** Dynamically discovers and scrubs `SteamID64` (`7656119...`), `Steam3` (`[U:1:...]`), 32-bit `AccountID` (`/userdata/<id>`), Steam `AccountName` & `PersonaName`, custom `/home/<user>` paths, emails, MACs, non-loopback IPs, HMD serials (`LHR-...`), and auth tokens/cookies. Raw core memory dumps, `loginusers.vdf`, and network/cloud auth logs are never included.

## 2. How Non-Technical Users Collect a Report (Zero CLI / Zero AI Needed)

1. Open the **SteamVR Dashboard** -> **Upscaler** -> gear icon (**App Settings**).
2. Next to **Collect bug report data**, click **Start** (`5:00` countdown begins).
3. Launch or play the game to reproduce the issue (stutter, visual artifact, failed launch, or SteamVR restart).
4. Reopen **App Settings** and click **Stop & Save** *(or wait for the 5-minute auto-save; if SteamVR or the headset crashed, SRL automatically writes `srl-bugreport-*-recovered.zip` on restart)*.
5. Open **Desktop -> Dolphin -> Downloads** and attach `srl-bugreport-YYYYMMDD-HHMMSS.zip` to the GitHub Issue.

## 3. Non-Development Investigation Workflow (For AI-Assisted Users or Maintainers)

### Case A — User Already Has a `.zip` File (Local or Downloaded)

Run `scripts/sf_vr_bugreport.py inspect` to generate a structured triage summary (version, trigger/crash-recovery status, FPS/reprojection/GPU-ms/wattage stats, layer warnings, crash signals & top stack frames, active `live_*.ini` settings, and PII audit):

```sh
python scripts/sf_vr_bugreport.py inspect path/to/srl-bugreport-20261230-120500.zip
```

### Case B — Pull the Latest Headset Report Over SSH or Locally (No Build Needed)

If the user already recorded a report in VR using **Collect bug report data**:

```sh
# Over USB-NCM / Wi-Fi SSH:
python scripts/sf_vr_bugreport.py latest --ssh steamos@10.86.200.233

# Or directly on the Steam Frame:
python3 scripts/sf_vr_bugreport.py latest --local
```

### Case C — Trigger a Bounded Collection Using the Installed `sf_vr_hud` Binary

When connected to a headset with SRL already installed (no C++ compiler or source build required):

```sh
# Instant snapshot of current system + recent logs/crashes into ~/Downloads:
python scripts/sf_vr_bugreport.py collect --ssh steamos@10.86.200.233 --appid <APPID> --duration 0

# Or record 15 seconds of live gameplay telemetry + logs (capped at 300s):
python scripts/sf_vr_bugreport.py collect --ssh steamos@10.86.200.233 --appid <APPID> --duration 15
```

## 4. Key Files Inside `srl-bugreport-*.zip` When Drilling Deeper

- `manifest.json` & `README_REPORT.txt`: SRL version, `reason` (`manual_stop`, `auto_5min_limit`, `crash_recovered`, `cli_snapshot`), `os_boot_id_changed`, observed AppIDs, and redaction counts.
- `system/coredumps_summary.txt` & `system/systemd_journal_*.txt`: Symbolicated crash signals (`SIGSEGV`, `SIGXCPU`, `SIGABRT`) and stack frames (e.g., `libVkLayer_VALVE_rpo.so`, `vrcompositor`, Wine/Proton, or game modules).
- `system/layers_and_binaries.txt`: Installed SRL `.so` / `sf_vr_hud` sizes, timestamps, ELF GNU `BuildID`s, OpenXR/Vulkan manifests, and `vrcompositor` `(deleted)` inode check.
- `game_diagnostics/proc_<appid>_<pid>.txt` & `xrclient_*.txt` / `vrclient_*.txt` / `lepton-steamlaunch-*.log`: Pre-crash and live `/proc/<pid>/maps` (confirming `vulkan_turnip` vs `gles_zink` and active layers), allowlisted VR/graphics env vars, and thread CPU affinities.
- `srl_config_and_state/`: `toolkit_profiles.json`, `live_*.ini`, decoded `leases_and_gaze_broker.json`, `vrvrs_*.json`, `steam_app_launch_options.json`, and `stock_verification.txt`.
- `steamvr_and_steam_logs/`: `steamvr.vrsettings`, `vrcompositor.txt` + `.previous.txt`, `eyetracking.txt` (Usercal solves), `vrserver.txt`, and `console_log.txt`.
- `telemetry/telemetry_summary.json` & `telemetry_timeseries.jsonl`: `1 Hz` FPS, reprojection %, drops, GPU ms, and `MAX34417` power-rail wattage.
