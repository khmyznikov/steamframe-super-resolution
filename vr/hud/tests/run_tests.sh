#!/usr/bin/env bash
# Headset-free verification of sf_vr_hud: unit tests, headless Vulkan render, icon/manifest generation,
# a full VR session against the mock libopenvr_api.so (scripted laser click on a preset), idle-cost
# checks while the flyout is hidden, and byte-parity with the Python toolkit's file formats.
#
#   vr/hud/tests/run_tests.sh [OUT_DIR]     (OUT_DIR = build_hud.sh output, default /tmp/sf-vr-build/hud)
set -euo pipefail

OUT_DIR="${1:-${OUT_DIR:-/tmp/sf-vr-build/hud}}"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
HUD="$OUT_DIR/sf_vr_hud"
MOCK="$OUT_DIR/libopenvr_api_mock.so"
WORK="$(mktemp -d /tmp/sf_vr_hud_it.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT
export XDG_RUNTIME_DIR="$WORK"

pass() { echo "ok    $*"; }
fail() { echo "FAIL  $*" >&2; exit 1; }
need() { grep -qE "$1" "$2" || { echo "--- $2" >&2; cat "$2" >&2; fail "missing /$1/ in $(basename "$2")"; }; }

echo "== unit tests"
SF_TEST_MOCK_OPENVR_SO="$MOCK" "$OUT_DIR/sf_vr_hud_tests"

# ---- Fake Steam library, sysfs rails and live layer telemetry
STEAM="$WORK/Steam"
SA="$STEAM/steamapps"
SYS="$WORK/sysfs"
SHARED="$STEAM/logs/sf-vr-openxr"
mkacf() {
  mkdir -p "$SA/common/$3"
  printf '"AppState"\n{\n\t"appid"\t\t"%s"\n\t"name"\t\t"%s"\n\t"installdir"\t\t"%s"\n}\n' "$1" "$2" "$3" > "$SA/appmanifest_$1.acf"
}
mkacf 885000 "Moss Book II" MossBookII && touch "$SA/common/MossBookII/moss_book_ii.apk"
mkacf 1079800 "Pistol Whip" "Pistol Whip" && touch "$SA/common/Pistol Whip/pistol_whip.apk"
mkacf 620980 "Beat Saber" "Beat Saber" && mkdir -p "$SA/common/Beat Saber/Plugins/x86_64" && touch "$SA/common/Beat Saber/Plugins/x86_64/openxr_loader.dll"
mkacf 1533390 "Gorilla Tag" "Gorilla Tag" && touch "$SA/common/Gorilla Tag/gorillatag.apk"
mkacf 450390 "The Lab" "The Lab" && mkdir -p "$SA/common/The Lab/bin" && touch "$SA/common/The Lab/bin/openvr_api.dll"
mkacf 228980 "Steamworks Common Redistributables" "Steamworks Shared"
mkdir -p "$SHARED"
cat > "$SHARED/telemetry_885000.json" <<'JSON'
{
  "mode": "sgsr1",
  "compare": "fgpu",
  "roi_low_px": 684,
  "sharpness": 0.45,
  "hud": false,
  "npu_connected": false,
  "gles_direct": true,
  "vk_direct": false,
  "render_scale": 0.6349,
  "app_eye": [1920, 1920],
  "compositor_eye": [3024, 3024],
  "array_size": 1,
  "fps": 119.97,
  "frames": 86400,
  "npu_eyes": 0,
  "fallback_eyes": 172800,
  "last_pack_ms": 0.000,
  "last_cdsp_ms": 0.000,
  "last_unpack_ms": 0.000,
  "last_endframe_ms": 1.184
}
JSON
rail() { mkdir -p "$(dirname "$SYS/$1")"; echo "$2" > "$SYS/$1"; }
rail sys/class/hwmon/hwmon53/power1_input 7840000
rail sys/class/hwmon/hwmon52/power1_input 2310000
rail sys/class/hwmon/hwmon52/power2_input 40000
rail sys/class/hwmon/hwmon51/power1_input 610000
rail sys/class/hwmon/hwmon51/power2_input 420000
rail sys/class/hwmon/hwmon51/power3_input 380000
rail sys/class/hwmon/hwmon51/power4_input 30000
rail sys/class/devfreq/3d00000.gpu/cur_freq 680000000
rail sys/class/hwmon/hwmon29/temp1_input 58200
rail sys/class/hwmon/hwmon50/fan1_input 3480
COMMON=(--steam-root "$STEAM" --sysfs-root "$SYS" --layer-build-dir "$WORK/no-build" --openxr-implicit-dir "$WORK/implicit.d")

echo "== headless Vulkan render"
"$HUD" --headless-png "$WORK/flyout.png" "${COMMON[@]}" --select 885000 --script "move:900,320" > "$WORK/headless.json"
cat "$WORK/headless.json"
need '"instances": [0-9]{3,}' "$WORK/headless.json"
need '"selected": 885000' "$WORK/headless.json"
[ "$(stat -c %s "$WORK/flyout.png")" -gt $((1280 * 800 * 4)) ] || fail "flyout.png too small"
cp "$WORK/flyout.png" "$OUT_DIR/flyout_headless.png"
pass "headless flyout render -> $OUT_DIR/flyout_headless.png"

"$HUD" --write-icon "$WORK/icon.png" --icon-size 256 "${COMMON[@]}" > /dev/null
[ "$(stat -c %s "$WORK/icon.png")" -gt $((256 * 256 * 4)) ] || fail "icon.png too small"
cp "$WORK/icon.png" "$OUT_DIR/icon_headless.png"
"$HUD" --write-manifest "$WORK/sf_vr_hud.vrmanifest" --binary "$HUD" --icon "$WORK/icon.png" > /dev/null
need '"is_dashboard_overlay": true' "$WORK/sf_vr_hud.vrmanifest"
need '"app_key": "steamframe.sf_vr_hud"' "$WORK/sf_vr_hud.vrmanifest"
pass "icon + .vrmanifest"

"$HUD" --status "${COMMON[@]}" > "$WORK/status.json"
need '"backend": "Direct GLES 3.2"' "$WORK/status.json"
need '"total_vph_w": 7.84' "$WORK/status.json"
need '"runtime": "OpenVR · Proton"' "$WORK/status.json"
pass "--status discovery + telemetry"

"$HUD" --perf-png "$WORK/perf.png" "${COMMON[@]}" --select 1079800 > /dev/null
[ "$(stat -c %s "$WORK/perf.png")" -gt $((816 * 154 * 4)) ] || fail "perf.png too small"

echo "== mock OpenVR runtime session (scripted laser click on curated preset 1)"
cat > "$SHARED/toolkit_profiles.json" <<'JSON'
{
  "1079800": {
    "orig_launch_options": "%command%",
    "last_known_launch_options": "LEPTON_ENV_SF_VR_ENABLE_OPENXR=1 %command%",
    "enabled": true
  }
}
JSON
"$HUD" --dump-layout "${COMMON[@]}" --select 1079800 > "$WORK/layout.txt"
read -r PX PY < <(awk '$1 == "preset.1" { printf "%d %d\n", $2 + $4 / 2, $3 + $5 / 2 }' "$WORK/layout.txt")
read -r SX SY < <(awk '$1 == "live.sharpness" { printf "%d %d\n", $2 + $4 * 0.9, $3 + $5 / 2 }' "$WORK/layout.txt")
[ -n "${PX:-}" ] || fail "preset.1 not found in --dump-layout"
export SF_MOCK_LOG="$WORK/mock.log" SF_MOCK_SCENE_APPID=1079800
export SF_MOCK_SCRIPT="wait:300;show;wait:700;click:$PX,$PY;wait:400;click:$SX,$SY;wait:400;scroll:-3;wait:300;hide;wait:1500;quit"
timeout 60 "$HUD" --no-wait --openvr-lib "$MOCK" "${COMMON[@]}" --manifest "$WORK/sf_vr_hud.vrmanifest" \
  --icon "$WORK/icon.png" --no-cdp --hidden-poll-ms 50 2> "$WORK/hud.stderr" || { cat "$WORK/hud.stderr"; fail "VR session exit code"; }
L="$WORK/mock.log"
need '^init type=2$' "$L"
need '^manifest .*sf_vr_hud\.vrmanifest temporary=0$' "$L"
need '^autolaunch steamframe\.sf_vr_hud 1$' "$L"
need '^identify pid=[0-9]+ key=steamframe\.sf_vr_hud$' "$L"
need '^overlay steamframe\.sf_vr_hud\.flyout name=Upscaler$' "$L"
need '^thumbnail overlay=1002 path=.*icon\.png exists=1$' "$L"
need '^inputmethod 1$' "$L"
need '^mousescale 1280 800$' "$L"
need '^flag 131072 1$' "$L"
need '^outputdevice type=2 instance=1$' "$L"
need 'texture overlay=1001 visible=1 type=2 w=1280 h=800 fmt=37 samples=1 image=1 device=1 queue=1' "$L"
need '^setint32 steam\.app\.1079800 resolutionOverride 3024$' "$L"
need '^setint32 steam\.app\.1079800 preferredRefreshRate 90$' "$L"
need '^quit-ack$' "$L"
! grep -q '^ERROR' "$L" || fail "mock reported ABI errors: $(grep '^ERROR' "$L")"
LIVE="$SHARED/live_1079800.ini"
grep -qx 'mode=crisp' "$LIVE" && grep -qx 'roi=512' "$LIVE" && grep -qx 'render_px=1728' "$LIVE" && grep -qx 'hud=0' "$LIVE" \
  || { cat "$LIVE"; fail "preset not written to live_1079800.ini"; }
SH="$(sed -n 's/^sharpness=//p' "$LIVE")"
awk -v s="$SH" 'BEGIN { exit !(s >= 1.2 && s <= 1.5) }' || fail "sharpness click not applied ($SH)"
[ ! -f "$SHARED/live.ini" ] || ! cmp -s "$LIVE" "$SHARED/live.ini" || fail "per-app edit unexpectedly clobbered global live.ini"
SUMMARY="$(grep '^summary' "$L")"
echo "      $SUMMARY"
HIDDEN_AFTER="$(sed -E 's/.*textures_hidden_after_show=([0-9]+).*/\1/' <<< "$SUMMARY")"
HIDDEN_POLLS="$(sed -E 's/.*hidden_polls=([0-9]+).*/\1/' <<< "$SUMMARY")"
[ "$HIDDEN_AFTER" = "0" ] || fail "rendered while hidden"
[ "$HIDDEN_POLLS" -le 185 ] || fail "busy-polling while hidden ($HIDDEN_POLLS polls in 1.5 s)"
pass "mock VR session: overlay + manifest + Vulkan texture + preset click -> live ini + IVRSettings"

echo "== idle cost while the flyout stays hidden"
export SF_MOCK_LOG="$WORK/idle.log"
export SF_MOCK_SCRIPT="wait:6000;quit"
"$HUD" --no-wait --openvr-lib "$MOCK" "${COMMON[@]}" --manifest "$WORK/sf_vr_hud.vrmanifest" --icon "$WORK/icon.png" --no-cdp \
  2> /dev/null &
HPID=$!
sleep 2.5
read -r U1 S1 < <(awk '{ print $14, $15 }' "/proc/$HPID/stat")
sleep 3
read -r U2 S2 < <(awk '{ print $14, $15 }' "/proc/$HPID/stat")
wait "$HPID"
TICKS=$(( (U2 + S2) - (U1 + S1) ))
CLK=$(getconf CLK_TCK)
awk -v t="$TICKS" -v c="$CLK" 'BEGIN { printf "      idle CPU over 3.0 s hidden: %d ticks = %.2f%%\n", t, 100.0 * t / c / 3.0 }'
[ "$TICKS" -le 1 ] || fail "idle CPU too high ($TICKS ticks in 3 s)"
grep -q 'textures_visible=0 textures_hidden=1 ' "$WORK/idle.log" || { cat "$WORK/idle.log"; fail "unexpected renders while hidden"; }
pass "hidden flyout: no rendering, ~0.0% CPU"

echo "== unregister (uninstall path)"
SF_MOCK_LOG="$WORK/unreg.log" SF_MOCK_SCRIPT="" "$HUD" --unregister --openvr-lib "$MOCK" --manifest "$WORK/sf_vr_hud.vrmanifest" > /dev/null
need '^init type=3$' "$WORK/unreg.log"
need '^autolaunch steamframe\.sf_vr_hud 0$' "$WORK/unreg.log"
need '^remove-manifest .*sf_vr_hud\.vrmanifest$' "$WORK/unreg.log"
pass "--unregister: VRApplication_Background + auto-launch off + RemoveApplicationManifest"

echo "== install / uninstall (sandboxed HOME, no systemctl)"
FAKEHOME="$WORK/home"
mkdir -p "$FAKEHOME"
HOME="$FAKEHOME" SF_VR_HUD_NO_SYSTEMD=1 SF_VR_HUD_ARGS="--layer-build-dir /home/steamos/sf-vr-upscale/build" \
  bash "$REPO_ROOT/vr/hud/install_hud.sh" "$OUT_DIR" > "$WORK/install.log"
UNIT="$FAKEHOME/.config/systemd/user/sf-vr-hud.service"
need "^ExecStart=$FAKEHOME/.local/share/sf-vr-hud/bin/sf_vr_hud --service --manifest .*sf_vr_hud.vrmanifest --icon .*icon.png --layer-build-dir /home/steamos/sf-vr-upscale/build$" "$UNIT"
need '^Restart=on-failure$' "$UNIT"
[ -x "$FAKEHOME/.local/share/sf-vr-hud/bin/sf_vr_hud" ] || fail "binary not installed"
[ -x "$FAKEHOME/.local/share/sf-vr-hud/start.sh" ] || fail "start.sh not installed"
[ -x "$FAKEHOME/.local/share/sf-vr-hud/uninstall.sh" ] || fail "uninstall.sh not installed"
[ -f "$FAKEHOME/.local/share/applications/start-srl.desktop" ] || fail "start-srl.desktop not installed"
[ -f "$FAKEHOME/.local/share/applications/uninstall-srl.desktop" ] || fail "uninstall-srl.desktop not installed"
# Refuses unattended GUI uninstall when no confirmation dialog can be displayed (without --yes)
if HOME="$FAKEHOME" SRL_GUI=1 DISPLAY="" WAYLAND_DISPLAY="" SF_VR_HUD_NO_SYSTEMD=1 SF_VR_HUD_NO_STEAMVR=1 \
     bash "$FAKEHOME/.local/share/sf-vr-hud/uninstall.sh" >/dev/null 2>&1; then
  fail "GUI uninstall unexpectedly proceeded without confirmation dialog"
fi
[ -e "$UNIT" ] || fail "aborted GUI uninstall still removed unit"
need "\"binary_path_linux\": \"$FAKEHOME/.local/share/sf-vr-hud/bin/sf_vr_hud\"" "$FAKEHOME/.local/share/sf-vr-hud/sf_vr_hud.vrmanifest"
need "\"binary_path_linux_arm\": \"$FAKEHOME/.local/share/sf-vr-hud/bin/sf_vr_hud\"" "$FAKEHOME/.local/share/sf-vr-hud/sf_vr_hud.vrmanifest"
[ -s "$FAKEHOME/.local/share/sf-vr-hud/icon.png" ] || fail "icon not installed"
HOME="$FAKEHOME" SF_VR_HUD_NO_SYSTEMD=1 SF_VR_HUD_NO_STEAMVR=1 bash "$REPO_ROOT/vr/hud/install_hud.sh" --uninstall --yes > /dev/null 2>&1
[ ! -e "$UNIT" ] && [ ! -e "$FAKEHOME/.local/share/sf-vr-hud" ] && [ ! -e "$FAKEHOME/.local/share/applications/start-srl.desktop" ] \
  || fail "uninstall left files behind"
pass "install_hud.sh writes binary, icon, .vrmanifest and systemd user unit; --uninstall cleans up"

echo "== Python live-config format parity (scripts/sf_vr_lepton.py)"
if command -v python3 > /dev/null 2>&1; then
  (cd "$REPO_ROOT" && PYTHONPATH="$REPO_ROOT" python3 -B - "$WORK/py" <<'PY'
import sys
from pathlib import Path
from scripts import sf_vr_lepton as lep
out = Path(sys.argv[1]) / "live_885000.ini"
lep.write_live_config(out, mode="fgpu_split", compare="catmull", roi_size=616, hud=1, scale=0.6667, render_px=1728, sharpness=0.3)
PY
)
  "$HUD" --shared-dir "$WORK/cpp" --set-live 885000 mode=fgpu_split,compare=catmull,roi=616,hud=1,scale=0.6667,render_px=1728,sharpness=0.3 > /dev/null
  cmp "$WORK/py/live_885000.ini" "$WORK/cpp/live_885000.ini" || fail "live ini differs from Python write_live_config"
  pass "live ini byte-identical to sf_vr_lepton.py write_live_config"
else
  echo "skip  python3 not available"
fi

echo "All sf_vr_hud checks passed."
