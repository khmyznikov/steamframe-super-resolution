"""Decky Loader backend + standalone SteamOS/VR Web UI server for Steam Frame OpenXR Toolkit."""

from __future__ import annotations

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sys
from urllib.parse import urlparse

_ROOT = Path(__file__).resolve().parent
if str(_ROOT / "py_modules") not in sys.path:
    sys.path.insert(0, str(_ROOT / "py_modules"))

from sf_vr_toolkit import PRESETS, SfVrToolkit  # noqa: E402


class Plugin:
    """Decky Loader compatible Plugin entry point."""

    def __init__(self):
        self.tk = SfVrToolkit()

    async def _main(self):
        self.tk.ensure_layers_staged()

    async def _unload(self):
        pass

    async def list_games(self):
        return self.tk.discover_games(query_steam_cef=True)

    async def get_telemetry(self):
        return self.tk.read_live_telemetry()

    async def apply_preset(self, appid: int, preset: str):
        if preset == "disable":
            return self.tk.disable_game(int(appid))
        if preset not in PRESETS:
            raise ValueError(f"Unknown preset: {preset}")
        p = PRESETS[preset]
        return self.tk.apply_profile(
            int(appid),
            enable=True,
            mode=p["mode"],
            compare=p["compare"],
            roi_size=p["roi_size"],
            sharpness=p["sharpness"],
            hud=p["hud"],
            render_px=p["render_px"],
            target_px=p["target_px"],
            hz=p["hz"],
        )

    async def apply_profile(self, payload: dict):
        return self.tk.apply_profile(
            int(payload["appid"]),
            enable=bool(payload.get("enable", True)),
            mode=str(payload.get("mode", "sgsr1")),
            compare=str(payload.get("compare", "fgpu")),
            roi_size=int(payload.get("roi_size", 684)),
            sharpness=float(payload.get("sharpness", 0.45)),
            hud=int(payload.get("hud", 0)),
            render_px=int(payload.get("render_px", 1920)),
            target_px=int(payload["target_px"]) if payload.get("target_px") else None,
            hz=int(payload["hz"]) if payload.get("hz") else None,
        )


UI_HTML = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Steam Frame OpenXR Toolkit</title>
<style>
  :root { --bg:#0e141b; --card:#17202c; --card2:#1f2b3a; --acc:#1a9fff; --ok:#2ee59d; --txt:#e8eef5; --sub:#8fa3b8; }
  * { box-sizing:border-box; font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif; }
  body { margin:0; background:var(--bg); color:var(--txt); padding:16px; max-width:920px; margin-inline:auto; }
  h1 { font-size:20px; margin:0 0 12px; display:flex; align-items:center; justify-content:space-between; }
  .badge { font-size:12px; padding:4px 10px; border-radius:99px; background:var(--card2); color:var(--acc); }
  .grid { display:grid; grid-template-columns:repeat(auto-fit,minmax(145px,1fr)); gap:10px; margin-bottom:16px; }
  .stat { background:var(--card); padding:12px; border-radius:10px; border:1px solid #263547; }
  .stat .k { font-size:11px; color:var(--sub); text-transform:uppercase; letter-spacing:.5px; }
  .stat .v { font-size:20px; font-weight:700; margin-top:4px; }
  .panel { background:var(--card); padding:16px; border-radius:12px; border:1px solid #263547; margin-bottom:16px; }
  .row { display:flex; flex-wrap:wrap; gap:10px; align-items:center; margin-bottom:12px; }
  select, input[type=number] { background:var(--card2); color:var(--txt); border:1px solid #32465e; border-radius:8px; padding:8px 10px; font-size:14px; }
  button { background:var(--card2); color:var(--txt); border:1px solid #32465e; border-radius:8px; padding:8px 14px; font-size:13px; font-weight:600; cursor:pointer; }
  button:hover { border-color:var(--acc); }
  button.primary { background:var(--acc); border-color:var(--acc); color:#fff; }
  button.danger { background:#3a1d24; border-color:#7a2e3d; color:#ff9aa8; }
  label { font-size:12px; color:var(--sub); display:flex; flex-direction:column; gap:4px; }
  .toast { font-size:13px; color:var(--ok); min-height:18px; }
</style>
</head>
<body>
  <h1>Steam Frame OpenXR Toolkit <span class="badge" id="apiBadge">Polling...</span></h1>
  <div class="grid">
    <div class="stat"><div class="k">Live FPS</div><div class="v" id="stFps">--</div></div>
    <div class="stat"><div class="k">Eye Upscale</div><div class="v" id="stRes">--</div></div>
    <div class="stat"><div class="k">Total VPH Power</div><div class="v" id="stVph">--</div></div>
    <div class="stat"><div class="k">Adreno GPU</div><div class="v" id="stGpu">--</div></div>
    <div class="stat"><div class="k">Thermals / Fan</div><div class="v" id="stTemp">--</div></div>
  </div>

  <div class="panel">
    <div class="row">
      <label style="flex:1;min-width:220px">Installed VR Title
        <select id="gameSel"></select>
      </label>
      <div id="gameMeta" style="font-size:13px;color:var(--sub);padding-top:16px"></div>
    </div>
    <div class="row" id="presetBar"></div>
    <hr style="border:none;border-top:1px solid #263547;margin:12px 0">
    <div class="row">
      <label>Upscaler Mode
        <select id="fMode">
          <option value="sgsr1">sgsr1 (12-Tap Edge SGSR1)</option>
          <option value="fgpu">fgpu (5-Tap Catmull+RCAS)</option>
          <option value="sgsr1_split">sgsr1_split (Split A/B)</option>
          <option value="fgpu_split">fgpu_split (Split Catmull)</option>
          <option value="gpu">gpu (Full-Eye Catmull)</option>
          <option value="bilinear">bilinear (1-Tap)</option>
          <option value="nearest">nearest (1-Tap Pixel)</option>
          <option value="npu">npu (Hexagon VRS2)</option>
          <option value="split">split (NPU Split)</option>
        </select>
      </label>
      <label>Split Left Baseline
        <select id="fCmp">
          <option value="fgpu">fgpu (Catmull+RCAS)</option>
          <option value="bilinear">bilinear (1-Tap)</option>
          <option value="catmull">catmull (Unsharpened)</option>
          <option value="nearest">nearest</option>
        </select>
      </label>
      <label>Game Render Px
        <input type="number" id="fRen" step="16" min="512" max="2560" value="1920" style="width:96px">
      </label>
      <label>Compositor Target Px
        <select id="fTgt">
          <option value="3024">3024 (Optical 1:1)</option>
          <option value="3408">3408 (Max Clarity)</option>
          <option value="2880">2880</option>
          <option value="2160">2160 (Panel 1:1)</option>
        </select>
      </label>
      <label>Refresh Hz
        <select id="fHz">
          <option value="120">120 Hz</option>
          <option value="90">90 Hz</option>
        </select>
      </label>
      <label>Foveal ROI
        <input type="number" id="fRoi" step="32" min="256" max="1280" value="684" style="width:86px">
      </label>
      <label>Sharpness
        <input type="number" id="fSh" step="0.05" min="0" max="1.4" value="0.45" style="width:82px">
      </label>
      <label>Split HUD
        <select id="fHud"><option value="0">Off</option><option value="1">On</option></select>
      </label>
    </div>
    <div class="row" style="justify-content:space-between;margin-top:8px">
      <div style="display:flex;gap:10px">
        <button class="primary" onclick="applyCustom(true)">Enable / Apply Profile</button>
        <button class="danger" onclick="applyCustom(false)">Disable (Restore Stock)</button>
      </div>
      <div class="toast" id="toast"></div>
    </div>
  </div>

<script>
let GAMES = [], PRESETS = {};
const el = (id) => document.getElementById(id);

function fillForm(g) {
  if (!g) return;
  el('fMode').value = g.mode || 'sgsr1';
  el('fCmp').value = g.compare || 'fgpu';
  el('fRen').value = g.render_px || 1920;
  el('fTgt').value = String(g.target_px || 3024);
  el('fHz').value = String(g.hz || 90);
  el('fRoi').value = g.roi_size || 684;
  el('fSh').value = g.sharpness ?? 0.45;
  el('fHud').value = String(g.hud || 0);
  el('gameMeta').textContent = `${g.runtime} | ${g.enabled ? 'ENABLED' : 'Stock'}`;
}

async function loadGames() {
  const r = await fetch('/api/games');
  GAMES = await r.json();
  const sel = el('gameSel');
  const prev = sel.value;
  sel.innerHTML = '';
  for (const g of GAMES) {
    const o = document.createElement('option');
    o.value = g.appid;
    o.textContent = `${g.enabled ? '[ON] ' : ''}${g.name} (${g.appid})${g.supported ? '' : ' [OpenVR]'}`;
    o.disabled = !g.supported;
    sel.appendChild(o);
  }
  if (prev && GAMES.some(x => String(x.appid) === prev)) sel.value = prev;
  else {
    const first = GAMES.find(x => x.enabled) || GAMES.find(x => x.supported);
    if (first) sel.value = first.appid;
  }
  sel.onchange = () => fillForm(GAMES.find(x => String(x.appid) === sel.value));
  sel.onchange();
}

async function pollTelem() {
  try {
    const r = await fetch('/api/telemetry');
    const d = await r.json();
    if (Object.keys(PRESETS).length === 0 && d.presets) {
      PRESETS = d.presets;
      const bar = el('presetBar');
      bar.innerHTML = '';
      for (const [k, p] of Object.entries(PRESETS)) {
        const b = document.createElement('button');
        b.textContent = p.label;
        b.onclick = () => runPreset(k);
        bar.appendChild(b);
      }
    }
    const ly = d.layer, hw = d.hardware || {};
    if (ly && ly.age_sec < 5) {
      const path = ly.gles_direct ? 'Direct GLES' : (ly.vk_direct ? 'Direct Vulkan' : (ly.npu_connected ? 'Hexagon NPU' : 'Vulkan'));
      el('apiBadge').textContent = `${path} (${ly.mode})`;
      el('stFps').textContent = `${ly.fps.toFixed(1)} FPS`;
      el('stRes').textContent = `${ly.app_eye[0]} -> ${ly.compositor_eye[0]}`;
    } else {
      el('apiBadge').textContent = 'Idle / Standby';
      el('stFps').textContent = '--';
      el('stRes').textContent = '--';
    }
    el('stVph').textContent = hw.total_vph_w ? `${hw.total_vph_w.toFixed(2)} W` : '--';
    el('stGpu').textContent = hw.gpu_w ? `${hw.gpu_w.toFixed(2)} W (${hw.gpu_mhz || '--'} MHz)` : '--';
    el('stTemp').textContent = `${hw.gpu_temp_c ?? '--'} C / ${hw.fan_rpm ?? '--'} RPM`;
  } catch (e) {}
}

async function runPreset(preset) {
  const appid = Number(el('gameSel').value);
  el('toast').textContent = 'Applying preset...';
  await fetch('/api/preset', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify({appid, preset})});
  await loadGames();
  el('toast').textContent = `Applied ${preset} (mode/ROI/sharpness live; relaunch game if resolution changed)`;
}

async function applyCustom(enable) {
  const payload = {
    appid: Number(el('gameSel').value),
    enable,
    mode: el('fMode').value,
    compare: el('fCmp').value,
    render_px: Number(el('fRen').value),
    target_px: Number(el('fTgt').value),
    hz: Number(el('fHz').value),
    roi_size: Number(el('fRoi').value),
    sharpness: Number(el('fSh').value),
    hud: Number(el('fHud').value),
  };
  el('toast').textContent = 'Saving...';
  await fetch('/api/profile', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify(payload)});
  await loadGames();
  el('toast').textContent = enable ? 'Profile applied!' : 'Restored stock Launch Options!';
}

loadGames();
pollTelem();
setInterval(pollTelem, 1200);
</script>
</body>
</html>
"""


def make_handler(tk: SfVrToolkit):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            return

        def _send_json(self, obj, code: int = 200):
            raw = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self):
            path = urlparse(self.path).path
            if path == "/api/games":
                return self._send_json(tk.discover_games(query_steam_cef=True))
            if path == "/api/telemetry":
                return self._send_json(tk.read_live_telemetry())
            raw = UI_HTML.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_POST(self):
            path = urlparse(self.path).path
            n = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(n).decode("utf-8")) if n > 0 else {}
            try:
                if path == "/api/preset":
                    p = PRESETS[body["preset"]]
                    res = tk.apply_profile(
                        int(body["appid"]),
                        enable=True,
                        mode=p["mode"],
                        compare=p["compare"],
                        roi_size=p["roi_size"],
                        sharpness=p["sharpness"],
                        hud=p["hud"],
                        render_px=p["render_px"],
                        target_px=p["target_px"],
                        hz=p["hz"],
                    )
                    return self._send_json(res)
                if path == "/api/profile":
                    res = tk.apply_profile(
                        int(body["appid"]),
                        enable=bool(body.get("enable", True)),
                        mode=str(body.get("mode", "sgsr1")),
                        compare=str(body.get("compare", "fgpu")),
                        roi_size=int(body.get("roi_size", 684)),
                        sharpness=float(body.get("sharpness", 0.45)),
                        hud=int(body.get("hud", 0)),
                        render_px=int(body.get("render_px", 1920)),
                        target_px=int(body["target_px"]) if body.get("target_px") else None,
                        hz=int(body["hz"]) if body.get("hz") else None,
                    )
                    return self._send_json(res)
                return self._send_json({"error": "not found"}, 404)
            except Exception as exc:
                return self._send_json({"error": str(exc)}, 400)

    return Handler


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--steam-root", type=Path, default=Path("/home/steamos/.local/share/Steam"))
    ap.add_argument("--build-dir", type=Path, default=Path("/home/steamos/sf-vr-upscale/build"))
    args = ap.parse_args(argv)

    tk = SfVrToolkit(steam_root=args.steam_root, build_dir=args.build_dir)
    tk.ensure_layers_staged()
    srv = ThreadingHTTPServer((args.host, args.port), make_handler(tk))
    print(f"Steam Frame OpenXR Toolkit UI listening on http://{args.host}:{args.port}", flush=True)
    srv.serve_forever()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
