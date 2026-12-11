"""Core per-AppID profile, layer staging, and hardware telemetry engine for Steam Frame OpenXR Toolkit."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shutil
import sys
import time

# Allow importing sibling scripts/ package when run from repo or installed plugin dir
_THIS_DIR = Path(__file__).resolve().parent
for _cand in (_THIS_DIR.parent.parent, Path("/home/steamos/sf-vr-upscale")):
    if (_cand / "scripts" / "sf_vr_lepton.py").is_file() and str(_cand) not in sys.path:
        sys.path.insert(0, str(_cand))

from scripts import sf_vr_lepton as lep  # noqa: E402

SKIP_RUNTIME_APPIDS = {228980, 3029110, 4185400, 4628740}

PRESETS = {
    "120hz_optical": {
        "label": "120 Hz Optical 1:1 (1920 -> 3024, SGSR1)",
        "mode": "sgsr1",
        "compare": "fgpu",
        "roi_size": 684,
        "sharpness": 0.45,
        "hud": 0,
        "render_px": 1920,
        "target_px": 3024,
        "hz": 120,
    },
    "90hz_battery": {
        "label": "90 Hz Battery Saver (1920 -> 3024, -2.5W)",
        "mode": "sgsr1",
        "compare": "fgpu",
        "roi_size": 684,
        "sharpness": 0.45,
        "hud": 0,
        "render_px": 1920,
        "target_px": 3024,
        "hz": 90,
    },
    "90hz_heavy_vk": {
        "label": "90 Hz Heavy Vulkan / UE4 (1728 -> 3024, SGSR1)",
        "mode": "sgsr1",
        "compare": "bilinear",
        "roi_size": 616,
        "sharpness": 0.45,
        "hud": 0,
        "render_px": 1728,
        "target_px": 3024,
        "hz": 90,
    },
    "90hz_clarity_3408": {
        "label": "90 Hz Max Clarity 3408 (1920 -> 3408, SGSR1)",
        "mode": "sgsr1",
        "compare": "fgpu",
        "roi_size": 684,
        "sharpness": 0.45,
        "hud": 0,
        "render_px": 1920,
        "target_px": 3408,
        "hz": 90,
    },
    "split_debug": {
        "label": "Live Split A/B (Left=Bilinear, Right=SGSR1)",
        "mode": "sgsr1_split",
        "compare": "bilinear",
        "roi_size": 684,
        "sharpness": 0.45,
        "hud": 1,
        "render_px": 1920,
        "target_px": 3024,
        "hz": 90,
    },
}


class SfVrToolkit:
    def __init__(
        self,
        steam_root: Path = lep.DEFAULT_STEAM_ROOT,
        build_dir: Path = Path("/home/steamos/sf-vr-upscale/build"),
        host_openxr_dir: Path | None = None,
        steamvr_settings_path: Path | None = None,
    ):
        self.steam_root = Path(steam_root)
        self.build_dir = Path(build_dir)
        self.host_openxr_dir = (
            Path(host_openxr_dir)
            if host_openxr_dir is not None
            else Path.home() / ".local" / "share" / "openxr" / "1" / "api_layers" / "implicit.d"
        )
        self.steamvr_settings_path = (
            Path(steamvr_settings_path)
            if steamvr_settings_path is not None
            else Path.home() / ".config" / "openvr" / "config" / "steamvr.vrsettings"
        )

    def layout(self) -> dict:
        base = lep.paths_for_steam(self.steam_root)
        base["host_implicit_manifest"] = self.host_openxr_dir / "XrApiLayer_SF_vr_upscale_host.json"
        base["profiles_json"] = base["shared_host"] / "toolkit_profiles.json"
        return base

    def live_paths_for_app(self, appid: int) -> dict:
        ly = self.layout()
        aid = int(appid)
        return {
            "live_host": ly["shared_host"] / f"live_{aid}.ini",
            "live_container": ly["shared_container"] / f"live_{aid}.ini",
            "telem_host": ly["shared_host"] / f"telemetry_{aid}.json",
            "telem_container": ly["shared_container"] / f"telemetry_{aid}.json",
        }

    def ensure_layers_staged(self) -> dict:
        """Stage both Lepton Android Bionic layer and Host Linux glibc implicit layer."""
        ly = self.layout()
        ly["shared_host"].mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(ly["shared_host"], 0o1777)
        except OSError:
            pass

        staged = {"android_bionic": False, "host_glibc": False}
        android_src = self.build_dir / "android" / lep.LAYER_SO_NAME
        if android_src.is_file() and ly["android_so"].parent.is_dir():
            lep.install_lepton_layer(self.build_dir, self.steam_root)
            staged["android_bionic"] = True

        host_so = self.build_dir / lep.LAYER_SO_NAME
        if host_so.is_file():
            self.host_openxr_dir.mkdir(parents=True, exist_ok=True)
            host_manifest = {
                "file_format_version": "1.0.0",
                "api_layer": {
                    "name": "XR_APILAYER_SF_vr_upscale",
                    "library_path": str(host_so.resolve()),
                    "api_version": "1.1",
                    "implementation_version": "1",
                    "description": "Steam Frame OpenXR Toolkit layer (Host/Proton Vulkan)",
                    "enable_environment": "ENABLE_SF_VR_UPSCALE",
                    "disable_environment": "DISABLE_SF_VR_UPSCALE",
                },
            }
            ly["host_implicit_manifest"].write_text(json.dumps(host_manifest, indent=2) + "\n", encoding="utf-8")
            staged["host_glibc"] = True
        return staged

    def _read_steamvr_disk_settings(self) -> dict:
        if self.steamvr_settings_path.is_file():
            try:
                return json.loads(self.steamvr_settings_path.read_text(encoding="utf-8", errors="ignore"))
            except ValueError:
                return {}
        return {}

    def _load_profiles_db(self) -> dict:
        p = self.layout()["profiles_json"]
        if p.is_file():
            try:
                return json.loads(p.read_text(encoding="utf-8"))
            except ValueError:
                return {}
        return {}

    def _save_profiles_db(self, db: dict) -> None:
        p = self.layout()["profiles_json"]
        p.parent.mkdir(parents=True, exist_ok=True)
        tmp = p.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(db, indent=2) + "\n", encoding="utf-8")
        tmp.replace(p)

    def build_launch_options_for_app(self, appid: int, runtime: str) -> str:
        ly = self.layout()
        ap = self.live_paths_for_app(appid)
        if runtime == "lepton_android":
            return (
                f"VK_INSTANCE_LAYERS=none "
                f"ENABLE_VULKAN_FDM_INJECTION_LAYER=0 "
                f"LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
                f"LEPTON_ENV_FOVE_LEVEL=0 "
                f"LEPTON_ENV_ENABLE_SF_VR_UPSCALE=1 "
                f"LEPTON_ENV_SF_VR_DAEMON_SOCK={ly['sock_container'].as_posix()} "
                f"LEPTON_ENV_SF_VR_LIVE_FILE={ap['live_container'].as_posix()} "
                f"LEPTON_ENV_SF_VR_TELEMETRY_FILE={ap['telem_container'].as_posix()} "
                f"%command%"
            )
        return (
            f"ENABLE_SF_VR_UPSCALE=1 "
            f"DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            f"SF_VR_DAEMON_SOCK={ly['sock_host'].as_posix()} "
            f"SF_VR_LIVE_FILE={ap['live_host'].as_posix()} "
            f"SF_VR_TELEMETRY_FILE={ap['telem_host'].as_posix()} "
            f"%command%"
        )

    def discover_games(self, *, query_steam_cef: bool = True) -> list[dict]:
        steamapps = self.steam_root / "steamapps"
        vr_cfg = self._read_steamvr_disk_settings()
        db = self._load_profiles_db()
        ly = self.layout()
        games = []

        for acf in sorted(steamapps.glob("appmanifest_*.acf")):
            txt = acf.read_text(encoding="utf-8", errors="ignore")
            m_id = re.search(r'"appid"\s+"(\d+)"', txt)
            m_nm = re.search(r'"name"\s+"([^"]+)"', txt)
            m_dir = re.search(r'"installdir"\s+"([^"]+)"', txt)
            if not m_id:
                continue
            appid = int(m_id.group(1))
            if appid in SKIP_RUNTIME_APPIDS:
                continue
            name = m_nm.group(1) if m_nm else f"App {appid}"
            idir = steamapps / "common" / (m_dir.group(1) if m_dir else "")
            if not idir.is_dir():
                continue

            apks = list(idir.glob("*.apk"))
            has_openxr_dll = any(idir.rglob("*OpenXR*.dll")) or any(idir.rglob("openxr_loader.dll"))
            has_openvr_only = (not apks) and (not has_openxr_dll) and any(idir.rglob("openvr_api.dll"))

            if apks:
                runtime = "lepton_android"
            elif has_openvr_only:
                runtime = "openvr_legacy"
            else:
                runtime = "host_proton"

            launch_opts = ""
            if query_steam_cef:
                try:
                    info = lep.get_steam_app_launch_options(appid)
                    launch_opts = info.get("launchOptions", "")
                except Exception:
                    launch_opts = db.get(str(appid), {}).get("last_known_launch_options", "")
            else:
                launch_opts = db.get(str(appid), {}).get("last_known_launch_options", "")

            enabled = "ENABLE_SF_VR_UPSCALE=1" in launch_opts
            ap = self.live_paths_for_app(appid)
            cfg_file = ap["live_host"] if ap["live_host"].is_file() else ly["live_host"]
            kv = lep._read_existing_kv(cfg_file)

            app_vr = vr_cfg.get(f"steam.app.{appid}", {})
            games.append(
                {
                    "appid": appid,
                    "name": name,
                    "runtime": runtime,
                    "supported": runtime != "openvr_legacy",
                    "enabled": enabled,
                    "mode": kv.get("mode", "sgsr1"),
                    "compare": kv.get("compare", "fgpu"),
                    "roi_size": int(kv.get("roi", 684)),
                    "sharpness": float(kv.get("sharpness", 0.45)),
                    "hud": int(kv.get("hud", 0)),
                    "scale": float(kv.get("scale", 0.7143)),
                    "render_px": int(kv.get("render_px", 1920)),
                    "target_px": int(app_vr.get("resolutionOverride", 3024)),
                    "hz": int(round(float(app_vr.get("preferredRefreshRate", 90)))),
                }
            )
        return games

    def apply_profile(
        self,
        appid: int,
        *,
        enable: bool = True,
        mode: str = "sgsr1",
        compare: str = "fgpu",
        roi_size: int = 684,
        sharpness: float = 0.45,
        hud: int = 0,
        scale: float | None = None,
        render_px: int | None = 1920,
        target_px: int | None = None,
        hz: int | None = None,
        apply_steam_cef: bool = True,
        apply_steamvr: bool = True,
    ) -> dict:
        aid = int(appid)
        games = {g["appid"]: g for g in self.discover_games(query_steam_cef=apply_steam_cef)}
        runtime = games.get(aid, {}).get("runtime", "lepton_android")
        if runtime == "openvr_legacy":
            raise ValueError(f"AppID {aid} uses legacy OpenVR (openvr_api.dll), not OpenXR")

        if not enable:
            return self.disable_game(aid, apply_steam_cef=apply_steam_cef)

        self.ensure_layers_staged()
        ly = self.layout()
        ap = self.live_paths_for_app(aid)

        # Write both per-app live_<appid>.ini and fallback live.ini so instant live hot-reload works either way
        for dst in (ap["live_host"], ly["live_host"]):
            lep.write_live_config(
                dst,
                mode=mode,
                compare=compare,
                roi_size=int(roi_size),
                hud=int(hud),
                scale=scale,
                render_px=render_px,
                sharpness=float(sharpness),
            )

        db = self._load_profiles_db()
        rec = db.setdefault(str(aid), {})
        launch_opts = self.build_launch_options_for_app(aid, runtime)

        if apply_steam_cef:
            cur = lep.get_steam_app_launch_options(aid)
            cur_opts = cur.get("launchOptions", "")
            if "ENABLE_SF_VR_UPSCALE=1" not in cur_opts and "orig_launch_options" not in rec:
                rec["orig_launch_options"] = cur_opts
            lep.set_steam_app_launch_options(aid, launch_opts)
        rec["last_known_launch_options"] = launch_opts
        rec["enabled"] = True
        self._save_profiles_db(db)

        vr_res = None
        if apply_steamvr and (target_px is not None or hz is not None):
            vr_res = lep.set_steamvr_app_video(aid, resolution_override=target_px, refresh_rate=hz)

        return {
            "appid": aid,
            "enabled": True,
            "runtime": runtime,
            "live_file": str(ap["live_host"]),
            "steamvr": vr_res,
            "config": lep._read_existing_kv(ap["live_host"]),
        }

    def disable_game(self, appid: int, *, apply_steam_cef: bool = True) -> dict:
        aid = int(appid)
        db = self._load_profiles_db()
        rec = db.get(str(aid), {})
        orig = rec.get("orig_launch_options", "")
        if apply_steam_cef:
            lep.set_steam_app_launch_options(aid, orig)
        rec["last_known_launch_options"] = orig
        rec["enabled"] = False
        db[str(aid)] = rec
        self._save_profiles_db(db)
        return {"appid": aid, "enabled": False, "restored_launch_options": orig}

    def read_live_telemetry(self) -> dict:
        ly = self.layout()
        candidates = list(ly["shared_host"].glob("telemetry*.json")) if ly["shared_host"].is_dir() else []
        layer_telem = None
        if candidates:
            newest = max(candidates, key=lambda p: p.stat().st_mtime)
            age_s = max(0.0, time.time() - newest.stat().st_mtime)
            try:
                layer_telem = json.loads(newest.read_text(encoding="utf-8"))
                layer_telem["age_sec"] = round(age_s, 1)
                layer_telem["source_file"] = newest.name
            except (OSError, ValueError):
                layer_telem = None

        rails = {}
        rail_map = {
            "cpu_w": [
                "/sys/class/hwmon/hwmon51/power1_input",
                "/sys/class/hwmon/hwmon51/power2_input",
                "/sys/class/hwmon/hwmon51/power3_input",
            ],
            "gpu_w": ["/sys/class/hwmon/hwmon52/power1_input"],
            "npu_w": [
                "/sys/class/hwmon/hwmon51/power4_input",
                "/sys/class/hwmon/hwmon52/power2_input",
            ],
            "mem_w": [
                "/sys/class/hwmon/hwmon53/power2_input",
                "/sys/class/hwmon/hwmon53/power3_input",
                "/sys/class/hwmon/hwmon53/power4_input",
            ],
            "total_vph_w": ["/sys/class/hwmon/hwmon53/power1_input"],
        }
        for key, paths in rail_map.items():
            try:
                rails[key] = round(sum(int(Path(p).read_text().strip()) for p in paths) / 1e6, 2)
            except OSError:
                pass
        try:
            rails["gpu_mhz"] = int(Path("/sys/class/devfreq/3d00000.gpu/cur_freq").read_text().strip()) // 1_000_000
        except OSError:
            pass
        try:
            rails["gpu_temp_c"] = round(int(Path("/sys/class/hwmon/hwmon29/temp1_input").read_text().strip()) / 1000.0, 1)
        except OSError:
            pass
        try:
            rails["fan_rpm"] = int(Path("/sys/class/hwmon/hwmon50/fan1_input").read_text().strip())
        except OSError:
            pass

        return {
            "layer": layer_telem,
            "hardware": rails,
            "cdsp_daemon_sock": ly["sock_host"].exists(),
            "presets": PRESETS,
        }
