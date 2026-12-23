"""Stage/unstage the Steam Frame VR OpenXR layer for Lepton Android VR games and switch modes live."""

import argparse
import base64
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import sys
import time
import urllib.request
from urllib.parse import urlparse

DEFAULT_STEAM_ROOT = Path("/home/steamos/.local/share/Steam")
LAYER_SO_NAME = "libXrApiLayer_SF_vr_upscale.so"
MANIFEST_NAME = "XrApiLayer_SF_vr_upscale.json"

MODES = ("sgsr1", "sgsr1_split", "crisp", "crisp_split", "sgsr2", "sgsr2_split", "fgpu", "fgpu_split", "passthru", "off", "gpu", "bilinear", "nearest", "split", "npu")
COMPARES = ("bilinear", "nearest", "catmull", "fgpu")
KNOWN_EXTRA_KEYS = (
    "alphass",
    "alphagaze",
    "eyetrack",
    "gaze_x",
    "gaze_y",
    "zerocopy",
    "compfuse",
    "compalgo",
    "fxaa",
    "affinity",
    "fdm",
    "engine",
    "msrtss",
    "conserv",
    "jitter_sx",
    "jitter_sy",
    "jitter_ring_off",
)


def paths_for_steam(steam_root: Path, appid: int | None = None):
    shared_host = steam_root / "logs" / "sf-vr-openxr"
    # Lepton (liblepton/mounting.sh) bind-mounts ${STEAMVR_LOGPATH} at its exact host path inside the container
    shared_container = shared_host
    android_lib_dir = steam_root / "androidarm64"
    lepton_implicit_dir = (
        steam_root
        / "steamapps"
        / "common"
        / "Lepton"
        / "images"
        / "rootfs_overlay"
        / "vendor"
        / "etc"
        / "openxr"
        / "1"
        / "api_layers"
        / "implicit.d"
    )
    live_name = f"live_{int(appid)}.ini" if appid else "live.ini"
    telem_name = f"telemetry_{int(appid)}.json" if appid else "telemetry.json"
    return {
        "shared_host": shared_host,
        "shared_container": shared_container,
        "android_so": android_lib_dir / LAYER_SO_NAME,
        "manifest_host": shared_host / MANIFEST_NAME,
        "implicit_manifest_host": lepton_implicit_dir / MANIFEST_NAME,
        "profiles_json": shared_host / "toolkit_profiles.json",
        "sock_host": shared_host / "cdsp.sock",
        "sock_container": shared_container / "cdsp.sock",
        "live_host": shared_host / live_name,
        "live_container": shared_container / live_name,
        "telemetry_host": shared_host / telem_name,
        "telemetry_container": shared_container / telem_name,
        "launch_options_file": shared_host / (f"launch_options_{int(appid)}.txt" if appid else "launch_options.txt"),
    }


def steam_cdp_eval(expression: str, *, cdp_http: str = "http://127.0.0.1:8080/json"):
    """Evaluate a JS expression in Steam's running SharedJSContext via local CEF DevTools."""
    targets = json.loads(urllib.request.urlopen(cdp_http, timeout=3.0).read().decode("utf-8"))
    ws_url = next(
        (t["webSocketDebuggerUrl"] for t in targets if t.get("title") == "SharedJSContext"),
        None,
    )
    if not ws_url:
        raise ValueError("Steam SharedJSContext target not found on local CEF debugger")
    parsed = urlparse(ws_url)
    with socket.create_connection((parsed.hostname, parsed.port), timeout=5.0) as sock:
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        handshake = (
            f"GET {parsed.path} HTTP/1.1\r\n"
            f"Host: {parsed.hostname}:{parsed.port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        ).encode("ascii")
        sock.sendall(handshake)
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(4096)
            if not chunk:
                raise ValueError("EOF during Steam CEF WebSocket handshake")
            buf += chunk

        payload = json.dumps(
            {
                "id": 1,
                "method": "Runtime.evaluate",
                "params": {"expression": expression, "awaitPromise": True, "returnByValue": True},
            }
        ).encode("utf-8")
        mask = os.urandom(4)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        n = len(payload)
        hdr = bytearray([0x81])
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr.append(0x80 | 126)
            hdr += struct.pack(">H", n)
        else:
            hdr.append(0x80 | 127)
            hdr += struct.pack(">Q", n)
        sock.sendall(bytes(hdr) + mask + masked)

        def recv_exact(count: int) -> bytes:
            out = bytearray()
            while len(out) < count:
                part = sock.recv(count - len(out))
                if not part:
                    raise ValueError("EOF reading Steam CEF WebSocket frame")
                out += part
            return bytes(out)

        while True:
            b0, b1 = recv_exact(2)
            ln = b1 & 0x7F
            if ln == 126:
                ln = struct.unpack(">H", recv_exact(2))[0]
            elif ln == 127:
                ln = struct.unpack(">Q", recv_exact(8))[0]
            frame_mask = recv_exact(4) if (b1 & 0x80) else None
            body = recv_exact(ln)
            if frame_mask:
                body = bytes(b ^ frame_mask[i & 3] for i, b in enumerate(body))
            if (b0 & 0x0F) == 1:
                msg = json.loads(body.decode("utf-8"))
                if msg.get("id") == 1:
                    if "error" in msg:
                        raise ValueError(f"Steam CEF error: {msg['error']}")
                    res = msg.get("result", {}).get("result", {})
                    if "exceptionDetails" in msg.get("result", {}):
                        raise ValueError(f"Steam JS exception: {msg['result']['exceptionDetails']}")
                    return res.get("value")


def get_steam_app_launch_options(appid: int, *, cdp_http: str = "http://127.0.0.1:8080/json") -> dict:
    js = f"""
    new Promise((resolve) => {{
      const reg = SteamClient.Apps.RegisterForAppDetails({int(appid)}, (d) => {{
        reg.unregister();
        resolve({{appid: {int(appid)}, name: d.strDisplayName, launchOptions: d.strLaunchOptions || ""}});
      }});
    }})
    """
    return steam_cdp_eval(js, cdp_http=cdp_http)


def set_steam_app_launch_options(
    appid: int, options: str, *, cdp_http: str = "http://127.0.0.1:8080/json"
) -> dict:
    opts_json = json.dumps(options)
    js = f"""
    (async () => {{
      SteamClient.Apps.SetAppLaunchOptions({int(appid)}, {opts_json});
      await new Promise((r) => setTimeout(r, 150));
      return await new Promise((resolve) => {{
        const reg = SteamClient.Apps.RegisterForAppDetails({int(appid)}, (d) => {{
          reg.unregister();
          resolve({{appid: {int(appid)}, name: d.strDisplayName, launchOptions: d.strLaunchOptions || ""}});
        }});
      }});
    }})()
    """
    return steam_cdp_eval(js, cdp_http=cdp_http)


def set_steamvr_app_video(
    appid: int,
    *,
    resolution_override: int | None = None,
    refresh_rate: int | None = None,
    steamvr_root: Path = Path("/opt/steamvr"),
) -> dict:
    """Update live SteamVR IVRSettings (resolutionOverride / preferredRefreshRate) for appid."""
    import ctypes

    for pid in os.listdir("/proc"):
        if pid.isdigit():
            try:
                if Path(f"/proc/{pid}/comm").read_text(encoding="utf-8").strip() == "vrcompositor":
                    for kv in Path(f"/proc/{pid}/environ").read_bytes().split(b"\0"):
                        if b"=" in kv:
                            k, v = kv.split(b"=", 1)
                            ks = k.decode("utf-8", "ignore")
                            if ks in ("VR_OVERRIDE", "OPENVR_CONFIG_PATH", "XDG_RUNTIME_DIR", "STEAM_RUNTIME", "LD_LIBRARY_PATH", "PATH", "HOME"):
                                os.environ[ks] = v.decode("utf-8", "ignore")
                    break
            except OSError:
                pass

    api_json = steamvr_root / "tools" / "hellovr_vulkan_linux" / "src" / "openvr" / "headers" / "openvr_api.json"
    so_path = steamvr_root / "bin" / "linuxarm64" / "libopenvr_api.so"
    api = json.loads(api_json.read_text(encoding="utf-8"))
    iface_ver = next(td["constval"] for td in api["consts"] if td["constname"] == "IVRSettings_Version")
    methods = [m["methodname"] for m in api["methods"] if m["classname"] == "vr::IVRSettings"]

    lib = ctypes.CDLL(str(so_path))
    lib.VR_InitInternal.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_int]
    lib.VR_InitInternal.restype = ctypes.c_uint32
    lib.VR_GetGenericInterface.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
    lib.VR_GetGenericInterface.restype = ctypes.c_void_p
    lib.VR_ShutdownInternal.argtypes = []
    lib.VR_ShutdownInternal.restype = None

    err = ctypes.c_int(0)
    lib.VR_InitInternal(ctypes.byref(err), 3)  # VRApplication_Background
    if err.value != 0:
        raise ValueError(f"VR_InitInternal failed with EVRInitError={err.value}")
    try:
        tbl = lib.VR_GetGenericInterface(f"FnTable:{iface_ver}".encode("ascii"), ctypes.byref(err))
        if not tbl or err.value != 0:
            raise ValueError(f"VR_GetGenericInterface({iface_ver}) failed: {err.value}")
        ptrs = (ctypes.c_void_p * len(methods)).from_address(tbl)
        SetInt32 = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int32, ctypes.POINTER(ctypes.c_int))(
            ptrs[methods.index("SetInt32")]
        )
        GetInt32 = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int))(
            ptrs[methods.index("GetInt32")]
        )
        sec = f"steam.app.{int(appid)}".encode("ascii")
        serr = ctypes.c_int(0)
        if resolution_override is not None:
            SetInt32(sec, b"resolutionOverride", int(resolution_override), ctypes.byref(serr))
        if refresh_rate is not None:
            SetInt32(sec, b"preferredRefreshRate", int(refresh_rate), ctypes.byref(serr))
        return {
            "appid": int(appid),
            "resolutionOverride": int(GetInt32(sec, b"resolutionOverride", ctypes.byref(serr))),
            "preferredRefreshRate": int(GetInt32(sec, b"preferredRefreshRate", ctypes.byref(serr))),
        }
    finally:
        lib.VR_ShutdownInternal()


def _read_existing_kv(live_path: Path) -> dict:
    out = {}
    if live_path.is_file():
        for line in live_path.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if "=" in line:
                k, v = line.split("=", 1)
                out[k.strip()] = v.strip()
    return out


def write_live_config(
    live_path: Path,
    *,
    mode: str = "sgsr1",
    compare: str = "bilinear",
    roi_size: int = 768,
    hud: int = 0,
    scale: float | None = None,
    render_px: int | None = None,
    sharpness: float | None = None,
    eyetrack: int | None = None,
    fxaa: int | None = None,
    fdm: int | None = None,
):
    if mode not in MODES:
        raise ValueError(f"mode must be one of {MODES}")
    if compare not in COMPARES:
        raise ValueError(f"compare must be one of {COMPARES}")
    if roi_size < 128 or roi_size > 1536 or (roi_size % 4) != 0:
        raise ValueError("roi_size must be a multiple of 4 in 128..1536")
    existing = _read_existing_kv(live_path)
    explicit_scale = scale is not None
    if scale is None:
        try:
            scale = float(existing.get("scale", 5.0 / 7.0))
        except ValueError:
            scale = 5.0 / 7.0
    eff_scale = float(scale)
    if not (0.35 <= eff_scale <= 0.90):
        raise ValueError("scale must be in 0.35..0.90 (e.g. 0.50=Perf, 0.67=Quality, 0.7143=Factory2160->3024)")

    if render_px is None:
        if explicit_scale:
            eff_px = 0
        else:
            try:
                eff_px = int(existing.get("render_px", 0))
            except ValueError:
                eff_px = 0
    else:
        eff_px = int(render_px)
    if eff_px != 0 and (eff_px < 256 or eff_px > 2880 or (eff_px % 4) != 0):
        raise ValueError("render_px must be 0 or a multiple of 4 in 256..2880")

    if sharpness is None:
        default_sh = 0.60 if mode in ("crisp", "crisp_split") else (0.45 if mode in ("fgpu", "fgpu_split", "sgsr1", "sgsr1_split") else 0.0)
        try:
            sharpness = float(existing["sharpness"]) if "sharpness" in existing else default_sh
        except ValueError:
            sharpness = default_sh
    eff_sharp = float(sharpness)
    if not (0.0 <= eff_sharp <= 1.5):
        raise ValueError("sharpness must be in 0.0..1.5")

    extras = {}
    for k, v in existing.items():
        if k in KNOWN_EXTRA_KEYS:
            extras[k] = v
    if eyetrack is not None:
        extras["eyetrack"] = str(max(0, min(2, int(eyetrack))))
    if fxaa is not None:
        extras["fxaa"] = "1" if fxaa else "0"
    if fdm is not None:
        extras["fdm"] = "1" if fdm else "0"

    live_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = live_path.with_suffix(".ini.tmp")
    content = (
        f"mode={mode}\n"
        f"compare={compare}\n"
        f"roi={roi_size}\n"
        f"hud={1 if hud else 0}\n"
        f"scale={eff_scale:.4f}\n"
        f"render_px={eff_px}\n"
        f"sharpness={eff_sharp:.2f}\n"
    )
    for k, v in extras.items():
        content += f"{k}={v}\n"
    tmp.write_text(content, encoding="utf-8")
    os.chmod(tmp, 0o644)
    tmp.replace(live_path)


def _is_enabled_launch_options(opts: str) -> bool:
    return any(
        marker in (opts or "")
        for marker in (
            "SF_VR_ENABLE_OPENXR=1",
            "SF_VR_ENABLE_OPENVR=1",
            "LEPTON_ENV_SF_VR_ENABLE_OPENXR=1",
            "ENABLE_SF_VR_UPSCALE=1",
            "XR_APILAYER_SF_vr_upscale",
        )
    )


def _load_profiles_db(path: Path) -> dict:
    if path.is_file():
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                return data
        except (OSError, ValueError):
            pass
    return {}


def _save_profiles_db(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    os.chmod(tmp, 0o644)
    tmp.replace(path)


def build_lepton_launch_options(layout: dict, *, fdm: bool = False) -> str:
    fdm_prefix = (
        "ENABLE_VULKAN_FDM_INJECTION_LAYER=1 "
        "LEPTON_ENV_ENABLE_VULKAN_FDM_INJECTION_LAYER=1 "
        if fdm
        else "ENABLE_VULKAN_FDM_INJECTION_LAYER=0 "
        "LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
        "LEPTON_ENV_FOVE_LEVEL=0 "
    )
    cmd_suffix = "%command%" if fdm else "env -u VK_INSTANCE_LAYERS %command%"
    return (
        f"{fdm_prefix}"
        f"LEPTON_ENV_SF_VR_ENABLE_OPENXR=1 "
        f"LEPTON_ENV_SF_VR_DAEMON_SOCK={layout['sock_container'].as_posix()} "
        f"LEPTON_ENV_SF_VR_LIVE_FILE={layout['live_container'].as_posix()} "
        f"LEPTON_ENV_SF_VR_TELEMETRY_FILE={layout['telemetry_container'].as_posix()} "
        f"{cmd_suffix}"
    )


def install_lepton_layer(
    build_dir: Path,
    steam_root: Path,
    *,
    roi_size: int = 384,
    appid: int | None = None,
    fdm: bool = False,
    eyetrack: int | None = None,
    cdp_http: str = "http://127.0.0.1:8080/json",
):
    android_so_src = build_dir / "android" / LAYER_SO_NAME
    if not android_so_src.is_file():
        raise ValueError(f"missing Android Bionic layer binary: {android_so_src}")
    layout = paths_for_steam(steam_root, appid=appid)
    if not layout["android_so"].parent.is_dir():
        raise ValueError(f"Steam androidarm64 directory not found: {layout['android_so'].parent}")

    layout["shared_host"].mkdir(parents=True, exist_ok=True)
    os.chmod(layout["shared_host"], 0o1777)

    # Copy Bionic .so into Steam/androidarm64 so Lepton mounts it into /system/lib64 + public.libraries.txt
    tmp_so = layout["android_so"].with_suffix(".so.tmp")
    shutil.copy2(android_so_src, tmp_so)
    os.chmod(tmp_so, 0o755)
    tmp_so.replace(layout["android_so"])

    manifest = {
        "file_format_version": "1.0.0",
        "api_layer": {
            "name": "XR_APILAYER_SF_vr_upscale",
            "library_path": f"/system/lib64/{LAYER_SO_NAME}",
            "api_version": "1.1",
            "implementation_version": "1",
            "description": "Steam Frame zero-copy Hexagon v75 CDSP stereo VR super-resolution layer",
            "_enable_environment": "SF_VR_ENABLE_OPENXR",
            "disable_environment": "SF_VR_DISABLE_OPENXR",
        },
    }
    manifest_text = json.dumps(manifest, indent=2) + "\n"
    layout["manifest_host"].write_text(manifest_text, encoding="utf-8")
    os.chmod(layout["manifest_host"], 0o644)

    # Android OpenXR loader scans /vendor/etc/openxr/1/api_layers/implicit.d/ (mapped from Lepton rootfs_overlay).
    # The layer C++ entry point checks SF_VR_ENABLE_OPENXR == "1" so it stays inert for all other games.
    lepton_root = steam_root / "steamapps" / "common" / "Lepton"
    if lepton_root.is_dir():
        layout["implicit_manifest_host"].parent.mkdir(parents=True, exist_ok=True)
        layout["implicit_manifest_host"].write_text(manifest_text, encoding="utf-8")
        os.chmod(layout["implicit_manifest_host"], 0o644)

    if not layout["live_host"].exists():
        write_live_config(
            layout["live_host"],
            mode="sgsr1",
            compare="bilinear",
            roi_size=roi_size,
            hud=0,
            scale=5.0 / 7.0,
            sharpness=0.45,
            eyetrack=eyetrack,
            fdm=1 if fdm else None,
        )
    elif eyetrack is not None or fdm:
        cur_kv = _read_existing_kv(layout["live_host"])
        write_live_config(
            layout["live_host"],
            mode=cur_kv.get("mode", "sgsr1"),
            compare=cur_kv.get("compare", "bilinear"),
            roi_size=int(cur_kv.get("roi", roi_size)),
            hud=int(cur_kv.get("hud", 0)),
            eyetrack=eyetrack,
            fdm=1 if fdm else None,
        )

    launch_options = build_lepton_launch_options(layout, fdm=fdm)
    layout["launch_options_file"].write_text(launch_options + "\n", encoding="utf-8")
    os.chmod(layout["launch_options_file"], 0o644)

    steam_app_applied = None
    if appid is not None:
        key = str(int(appid))
        db = _load_profiles_db(layout["profiles_json"])
        rec = db.get(key) if isinstance(db.get(key), dict) else {}
        cur = get_steam_app_launch_options(appid, cdp_http=cdp_http)
        cur_opts = cur.get("launchOptions", "")
        if not _is_enabled_launch_options(cur_opts) and "orig_launch_options" not in rec:
            rec["orig_launch_options"] = cur_opts
        rec["last_known_launch_options"] = launch_options
        rec["enabled"] = True
        rec["fdm"] = bool(fdm)
        db[key] = rec
        _save_profiles_db(layout["profiles_json"], db)
        steam_app_applied = set_steam_app_launch_options(appid, launch_options, cdp_http=cdp_http)

    daemon_cmd = (
        f"sudo FNPU_HMX_MHZ=499.2 FNPU_AXI_MHZ=748.8 python3 -m scripts.sf_vr_cdspd "
        f"--run-on-device --socket {layout['sock_host'].as_posix()} "
        f"--kernel {(build_dir / 'vr_s2d_u8.bin').as_posix()} "
        f"--weights {(build_dir / 'vr_s2d_u8.weights').as_posix()}"
    )
    result = {
        "installed_android_so": str(layout["android_so"]),
        "manifest": str(layout["manifest_host"]),
        "daemon_socket_host": str(layout["sock_host"]),
        "daemon_start_cmd": daemon_cmd,
        "live_config_host": str(layout["live_host"]),
        "telemetry_host": str(layout["telemetry_host"]),
        "launch_options_file": str(layout["launch_options_file"]),
        "steam_launch_options": launch_options,
    }
    if steam_app_applied is not None:
        result["steam_app_applied"] = steam_app_applied
    return result


def uninstall_lepton_layer(
    steam_root: Path,
    *,
    appid: int | None = None,
    cdp_http: str = "http://127.0.0.1:8080/json",
):
    layout = paths_for_steam(steam_root, appid=appid)
    removed = []
    if appid is not None:
        key = str(int(appid))
        db = _load_profiles_db(layout["profiles_json"])
        rec = db.get(key) if isinstance(db.get(key), dict) else {}
        prev_file = layout["shared_host"] / f"prev_launch_{int(appid)}.txt"
        if "orig_launch_options" in rec:
            prev_opts = str(rec["orig_launch_options"])
        elif prev_file.is_file():
            prev_opts = prev_file.read_text(encoding="utf-8")
        else:
            prev_opts = ""
        restored_app = set_steam_app_launch_options(appid, prev_opts, cdp_http=cdp_http)
        rec["last_known_launch_options"] = prev_opts
        rec["enabled"] = False
        db[key] = rec
        _save_profiles_db(layout["profiles_json"], db)
        if prev_file.is_file():
            prev_file.unlink()
            removed.append(str(prev_file))
        if layout["launch_options_file"].is_file():
            layout["launch_options_file"].unlink()
            removed.append(str(layout["launch_options_file"]))
        return {"removed": removed, "steam_app_restored": restored_app}

    # Global unstage: remove ONLY Lepton Android OpenXR artifacts — NEVER rmtree shared_host
    # (which holds toolkit_profiles.json, OpenVR/Vulkan .so files, and per-app live_<appid>.ini)!
    for key_name in ("implicit_manifest_host", "android_so", "manifest_host", "launch_options_file"):
        p = layout[key_name]
        if p.is_file():
            p.unlink()
            removed.append(str(p))
    return {"removed": removed}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--steam-root", type=Path, default=DEFAULT_STEAM_ROOT)
    sub = parser.add_subparsers(dest="command", required=True)

    inst = sub.add_parser("install", help="stage Android Bionic OpenXR layer and print/apply Steam Launch Options")
    inst.add_argument("--build-dir", type=Path, default=Path("/tmp/sf-vr-build"))
    inst.add_argument("--roi-size", "--roi", dest="roi_size", type=int, default=768)
    inst.add_argument("--scale", type=float, default=None, help="optional render scale (default 0.7143 = 2160->3024)")
    inst.add_argument("--render-px", type=int, default=None, help="exact game render eye width (e.g. 1920 or 2160; 0=use scale)")
    inst.add_argument("--target-px", type=int, default=None, help="optional SteamVR resolutionOverride (e.g. 3024 or 3408; requires --appid)")
    inst.add_argument("--hz", type=int, default=None, help="optional SteamVR preferredRefreshRate (e.g. 90 or 120; requires --appid)")
    inst.add_argument("--appid", type=int, default=None, help="optional Steam AppID (e.g. 1079800 or 885000) to configure live via Steam CEF")
    inst.add_argument("--fdm", type=int, choices=(0, 1), default=0, help="1=keep Valve eye-tracked FDM layer active alongside OpenXR upscaler")
    inst.add_argument("--eyetrack", type=int, choices=(0, 1, 2), default=None, help="1=live eye-tracked foveal ROI, 0=fixed lens center")

    uninst = sub.add_parser("uninstall", help="restore an app's Launch Options (--appid) or unstage Lepton Android OpenXR files")
    uninst.add_argument("--appid", type=int, default=None, help="optional Steam AppID whose Launch Options should be restored (leaves shared state intact)")

    mode_cmd = sub.add_parser("mode", help="switch live VR upscaling mode on the fly (scale/render-px/target-px apply on next game launch)")
    mode_cmd.add_argument("mode", choices=MODES, help="sgsr1 (default), sgsr1_split, fgpu, fgpu_split, passthru, off, gpu, bilinear, nearest, split (NPU), or npu")
    mode_cmd.add_argument("--compare", choices=COMPARES, default="bilinear", help="left-side baseline in split / fgpu_split mode")
    mode_cmd.add_argument("--roi-size", "--roi", dest="roi_size", type=int, default=768, help="foveated low-res diameter/ROI (e.g. 768 for fgpu, 384/512 for npu)")
    mode_cmd.add_argument("--hud", type=int, choices=(0, 1), default=0, help="1=show split/ROI/gaze indicator, 0=hide (default 0)")
    mode_cmd.add_argument("--no-hud", action="store_true", help="hide split divider / ROI indicator ring")
    mode_cmd.add_argument("--scale", type=float, default=None, help="render scale for next launch (e.g. 0.7143 for 2160->3024, 0.67, 0.50)")
    mode_cmd.add_argument("--render-px", type=int, default=None, help="exact game render eye width for next launch (e.g. 1920 or 2160; 0=use scale)")
    mode_cmd.add_argument("--target-px", type=int, default=None, help="optional SteamVR resolutionOverride (e.g. 3024 or 3408; requires --appid)")
    mode_cmd.add_argument("--hz", type=int, default=None, help="optional SteamVR preferredRefreshRate (e.g. 90 or 120; requires --appid)")
    mode_cmd.add_argument("--appid", type=int, default=None, help="Steam AppID for per-app live_<appid>.ini and SteamVR settings")
    mode_cmd.add_argument("--sharpness", type=float, default=None, help="foveal micro-contrast sharpness 0.0..1.5 (default 0.45)")
    mode_cmd.add_argument("--eyetrack", type=int, choices=(0, 1, 2), default=None, help="1=live eye-tracked foveal ROI, 0=fixed lens center")
    mode_cmd.add_argument("--fxaa", type=int, choices=(0, 1), default=None, help="1=enable foveal ridge-aware FXAA, 0=disable")
    mode_cmd.add_argument("--fdm", type=int, choices=(0, 1), default=None, help="record fdm=0|1 preference in live_<appid>.ini")

    stat_cmd = sub.add_parser("status", help="read live telemetry emitted by the OpenXR layer inside the game")
    stat_cmd.add_argument("--appid", type=int, default=None, help="optional Steam AppID to read live_<appid>.ini & telemetry_<appid>.json")
    stat_cmd.add_argument("--watch", nargs="?", const=1.0, type=float, default=0.0, help="poll interval in seconds (default 1.0s when passed)")

    args = parser.parse_args(argv)
    try:
        app_arg = getattr(args, "appid", None)
        layout = paths_for_steam(args.steam_root, appid=app_arg)
        if args.command == "install":
            info = install_lepton_layer(
                args.build_dir,
                args.steam_root,
                roi_size=args.roi_size,
                appid=args.appid,
                fdm=bool(args.fdm),
                eyetrack=args.eyetrack,
            )
            if args.scale is not None or args.render_px is not None:
                write_live_config(
                    layout["live_host"],
                    mode="sgsr1",
                    compare="bilinear",
                    roi_size=args.roi_size,
                    hud=0,
                    scale=args.scale,
                    render_px=args.render_px,
                    eyetrack=args.eyetrack,
                    fdm=args.fdm if args.fdm else None,
                )
            if args.appid is not None and (args.target_px is not None or args.hz is not None):
                info["steamvr_video"] = set_steamvr_app_video(
                    args.appid, resolution_override=args.target_px, refresh_rate=args.hz
                )
            print(json.dumps(info, indent=2))
            return 0
        if args.command == "uninstall":
            print(json.dumps(uninstall_lepton_layer(args.steam_root, appid=args.appid), indent=2))
            return 0
        if args.command == "mode":
            hud_val = 0 if args.no_hud else args.hud
            write_live_config(
                layout["live_host"],
                mode=args.mode,
                compare=args.compare,
                roi_size=args.roi_size,
                hud=hud_val,
                scale=args.scale,
                render_px=args.render_px,
                sharpness=args.sharpness,
                eyetrack=args.eyetrack,
                fxaa=args.fxaa,
                fdm=args.fdm,
            )
            if args.appid is not None and (args.target_px is not None or args.hz is not None):
                vr_vid = set_steamvr_app_video(args.appid, resolution_override=args.target_px, refresh_rate=args.hz)
                print(json.dumps(vr_vid))
            print(layout["live_host"].read_text(encoding="utf-8").strip())
            return 0

        # status
        while True:
            live_txt = (
                layout["live_host"].read_text(encoding="utf-8").strip().splitlines()
                if layout["live_host"].is_file()
                else []
            )
            telem = (
                json.loads(layout["telemetry_host"].read_text(encoding="utf-8"))
                if layout["telemetry_host"].is_file()
                else None
            )
            print(json.dumps({"live_config": live_txt, "telemetry": telem}, indent=2), flush=True)
            if args.watch <= 0:
                return 0
            time.sleep(args.watch)
    except (OSError, ValueError) as error:
        print(f"sf_vr_lepton {args.command}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
