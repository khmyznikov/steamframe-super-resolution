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

MODES = ("split", "npu", "gpu", "nearest")
COMPARES = ("nearest", "catmull")


def paths_for_steam(steam_root: Path):
    shared_host = steam_root / "logs" / "sf-vr-openxr"
    shared_container = Path("/data/steamvr/logs/sf-vr-openxr")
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
    return {
        "shared_host": shared_host,
        "shared_container": shared_container,
        "android_so": android_lib_dir / LAYER_SO_NAME,
        "manifest_host": shared_host / MANIFEST_NAME,
        "implicit_manifest_host": lepton_implicit_dir / MANIFEST_NAME,
        "sock_host": shared_host / "cdsp.sock",
        "sock_container": shared_container / "cdsp.sock",
        "live_host": shared_host / "live.ini",
        "live_container": shared_container / "live.ini",
        "telemetry_host": shared_host / "telemetry.json",
        "telemetry_container": shared_container / "telemetry.json",
        "launch_options_file": shared_host / "launch_options.txt",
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


def write_live_config(
    live_path: Path,
    *,
    mode: str = "split",
    compare: str = "nearest",
    roi_size: int = 384,
    hud: int = 1,
):
    if mode not in MODES:
        raise ValueError(f"mode must be one of {MODES}")
    if compare not in COMPARES:
        raise ValueError(f"compare must be one of {COMPARES}")
    if roi_size < 128 or roi_size > 1024 or (roi_size % 4) != 0:
        raise ValueError("roi_size must be a multiple of 4 in 128..1024")
    live_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = live_path.with_suffix(".ini.tmp")
    content = (
        f"mode={mode}\n"
        f"compare={compare}\n"
        f"roi={roi_size}\n"
        f"hud={1 if hud else 0}\n"
    )
    tmp.write_text(content, encoding="utf-8")
    os.chmod(tmp, 0o644)
    tmp.replace(live_path)


def install_lepton_layer(
    build_dir: Path,
    steam_root: Path,
    *,
    roi_size: int = 384,
    appid: int | None = None,
    cdp_http: str = "http://127.0.0.1:8080/json",
):
    android_so_src = build_dir / "android" / LAYER_SO_NAME
    if not android_so_src.is_file():
        raise ValueError(f"missing Android Bionic layer binary: {android_so_src}")
    layout = paths_for_steam(steam_root)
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
            "_enable_environment": "ENABLE_SF_VR_UPSCALE",
            "disable_environment": "DISABLE_SF_VR_UPSCALE",
        },
    }
    manifest_text = json.dumps(manifest, indent=2) + "\n"
    layout["manifest_host"].write_text(manifest_text, encoding="utf-8")
    os.chmod(layout["manifest_host"], 0o644)

    # Android OpenXR loader only scans /vendor/etc/openxr/1/api_layers/implicit.d/ (mapped from Lepton rootfs_overlay).
    # The layer C++ entry point checks ENABLE_SF_VR_UPSCALE == "1" so it stays inert for all other games.
    lepton_root = steam_root / "steamapps" / "common" / "Lepton"
    if lepton_root.is_dir():
        layout["implicit_manifest_host"].parent.mkdir(parents=True, exist_ok=True)
        layout["implicit_manifest_host"].write_text(manifest_text, encoding="utf-8")
        os.chmod(layout["implicit_manifest_host"], 0o644)

    if not layout["live_host"].exists():
        write_live_config(layout["live_host"], mode="split", compare="nearest", roi_size=roi_size, hud=1)

    launch_options = (
        f"VK_INSTANCE_LAYERS=none "
        f"ENABLE_VULKAN_FDM_INJECTION_LAYER=0 "
        f"LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
        f"LEPTON_ENV_FOVE_LEVEL=0 "
        f"LEPTON_ENV_ENABLE_SF_VR_UPSCALE=1 "
        f"LEPTON_ENV_SF_VR_DAEMON_SOCK={layout['sock_container'].as_posix()} "
        f"LEPTON_ENV_SF_VR_LIVE_FILE={layout['live_container'].as_posix()} "
        f"LEPTON_ENV_SF_VR_TELEMETRY_FILE={layout['telemetry_container'].as_posix()} "
        f"%command%"
    )
    layout["launch_options_file"].write_text(launch_options + "\n", encoding="utf-8")
    os.chmod(layout["launch_options_file"], 0o644)

    steam_app_applied = None
    if appid is not None:
        prev_file = layout["shared_host"] / f"prev_launch_{int(appid)}.txt"
        cur = get_steam_app_launch_options(appid, cdp_http=cdp_http)
        if not prev_file.exists() and "XR_APILAYER_SF_vr_upscale" not in cur.get("launchOptions", ""):
            prev_file.write_text(cur.get("launchOptions", ""), encoding="utf-8")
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
    layout = paths_for_steam(steam_root)
    restored_app = None
    if appid is not None:
        prev_file = layout["shared_host"] / f"prev_launch_{int(appid)}.txt"
        prev_opts = prev_file.read_text(encoding="utf-8") if prev_file.is_file() else ""
        restored_app = set_steam_app_launch_options(appid, prev_opts, cdp_http=cdp_http)
    removed = []
    if layout["implicit_manifest_host"].exists():
        layout["implicit_manifest_host"].unlink()
        removed.append(str(layout["implicit_manifest_host"]))
    if layout["android_so"].exists():
        layout["android_so"].unlink()
        removed.append(str(layout["android_so"]))
    if layout["shared_host"].exists():
        shutil.rmtree(layout["shared_host"])
        removed.append(str(layout["shared_host"]))
    out = {"removed": removed}
    if restored_app is not None:
        out["steam_app_restored"] = restored_app
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--steam-root", type=Path, default=DEFAULT_STEAM_ROOT)
    sub = parser.add_subparsers(dest="command", required=True)

    inst = sub.add_parser("install", help="stage Android Bionic OpenXR layer and print/apply Steam Launch Options")
    inst.add_argument("--build-dir", type=Path, default=Path("/tmp/sf-vr-build"))
    inst.add_argument("--roi-size", "--roi", dest="roi_size", type=int, default=384)
    inst.add_argument("--appid", type=int, default=None, help="optional Steam AppID (e.g. 885000) to configure live via Steam CEF")

    uninst = sub.add_parser("uninstall", help="remove staged Android Bionic OpenXR layer and shared config")
    uninst.add_argument("--appid", type=int, default=None, help="optional Steam AppID (e.g. 885000) whose Launch Options should be restored")

    mode_cmd = sub.add_parser("mode", help="switch live VR upscaling mode on the fly (no game restart)")
    mode_cmd.add_argument("mode", choices=MODES, help="split (left=baseline, right=NPU), npu, gpu, or nearest")
    mode_cmd.add_argument("--compare", choices=COMPARES, default="nearest", help="left-side baseline in split mode")
    mode_cmd.add_argument("--roi-size", "--roi", dest="roi_size", type=int, default=384, help="foveated low-res ROI size (384=120Hz, 512=90Hz)")
    mode_cmd.add_argument("--hud", type=int, choices=(0, 1), default=1, help="1=show split/ROI indicator, 0=hide")
    mode_cmd.add_argument("--no-hud", action="store_true", help="hide split divider / ROI indicator ring")

    stat_cmd = sub.add_parser("status", help="read live telemetry emitted by the OpenXR layer inside the game")
    stat_cmd.add_argument("--watch", nargs="?", const=1.0, type=float, default=0.0, help="poll interval in seconds (default 1.0s when passed)")

    args = parser.parse_args(argv)
    try:
        layout = paths_for_steam(args.steam_root)
        if args.command == "install":
            info = install_lepton_layer(args.build_dir, args.steam_root, roi_size=args.roi_size, appid=args.appid)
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
            )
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
