#!/usr/bin/env bash
# Install the native SteamVR dashboard flyout (sf_vr_hud) on the Steam Frame as a systemd user service.
#
#   vr/hud/install_hud.sh [BUILD_DIR]   install from BUILD_DIR (default /tmp/sf-vr-build/hud; built if missing)
#   vr/hud/install_hud.sh --uninstall   stop + remove the service, unregister the SteamVR app, delete files
#
# Env: SF_VR_HUD_PREFIX (default ~/.local/share/sf-vr-hud), SF_VR_HUD_ARGS (extra args for the service,
#      e.g. "--layer-build-dir /home/steamos/sf-vr-upscale/build"), SF_VR_HUD_NO_SYSTEMD=1 to skip systemctl,
#      SF_VR_HUD_NO_STEAMVR=1 to skip SteamVR unregistration on --uninstall (sandboxed tests).
set -euo pipefail

HUD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REAL_XDG="/run/user/$(id -u)"
host_systemctl() {
  if [ -S "$REAL_XDG/bus" ]; then
    XDG_RUNTIME_DIR="$REAL_XDG" DBUS_SESSION_BUS_ADDRESS="unix:path=$REAL_XDG/bus" systemctl --user "$@"
  else
    systemctl --user "$@"
  fi
}
PREFIX="${SF_VR_HUD_PREFIX:-$HOME/.local/share/sf-vr-hud}"
UNIT_DIR="${SF_VR_UNIT_DIR:-$HOME/.config/systemd/user}"
APP_DIR="${SF_VR_APP_DIR:-$HOME/.local/share/applications}"
UNIT="$UNIT_DIR/sf-vr-hud.service"
BIN="$PREFIX/bin/sf_vr_hud"
have_systemd() { [ "${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ] && command -v systemctl > /dev/null 2>&1; }

refresh_desktop_menu() {
  if [ "${SF_VR_HUD_NO_SYSTEMD:-0}" = "1" ]; then return 0; fi
  command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$APP_DIR" >/dev/null 2>&1 || true
  command -v kbuildsycoca6 >/dev/null 2>&1 && kbuildsycoca6 --noincremental >/dev/null 2>&1 || true
}

if [ "${1:-}" = "--uninstall" ]; then
  ASSUME_YES="${SRL_ASSUME_YES:-0}"
  shift
  for arg in "$@"; do
    case "$arg" in
      -y|--yes) ASSUME_YES=1 ;;
    esac
  done
  if [ "$ASSUME_YES" != "1" ]; then
    if [ "${SRL_GUI:-0}" = "1" ]; then
      PROMPT_MSG="Are you sure you want to uninstall SteamFrame Super Resolution Layer (SRL)?

• Stops and removes the SRL background daemon & VR Dashboard icon
• Restores all VR and Flat games back to 100% stock Steam / SteamVR settings
• Removes installed SRL layers and saved profiles"
      if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
        if ! kdialog --title "Uninstall SteamFrame Super Resolution?" \
             --warningyesno "$PROMPT_MSG" --yes-label "Uninstall SRL" --no-label "Cancel" 2>/dev/null; then
          echo "Uninstall cancelled."
          exit 0
        fi
      elif [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v zenity >/dev/null 2>&1; then
        if ! zenity --question --title="Uninstall SteamFrame Super Resolution?" \
             --ok-label="Uninstall SRL" --cancel-label="Cancel" --text="$PROMPT_MSG" 2>/dev/null; then
          echo "Uninstall cancelled."
          exit 0
        fi
      else
        echo "Refusing unattended GUI uninstall without confirmation dialog (pass --yes to force)." >&2
        exit 1
      fi
    elif [ "${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ] && [ -t 0 ]; then
      printf "Are you sure you want to uninstall SteamFrame Super Resolution (SRL) and restore all games to stock? [y/N]: "
      read -r reply || reply=""
      case "$reply" in
        [yY]|[yY][eE][sS]) ;;
        *) echo "Uninstall cancelled."; exit 0 ;;
      esac
    fi
  fi

  if have_systemd; then
    host_systemctl disable --now sf-vr-hud.service 2> /dev/null || true
  fi
  rm -f "$UNIT"
  STEAM_ROOT="${SF_VR_STEAM_ROOT:-$HOME/.local/share/Steam}"
  if [ -x "$BIN" ]; then
    if [ "${SF_VR_HUD_NO_STEAMVR:-0}" = "1" ]; then
      "$BIN" --restore-all-stock --no-wait --no-cdp --steam-root "$STEAM_ROOT" 2> /dev/null || true
    else
      "$BIN" --restore-all-stock --steam-root "$STEAM_ROOT" || true
      "$BIN" --unregister --manifest "$PREFIX/sf_vr_hud.vrmanifest" ||
        echo "note: SteamVR not running; the stale auto-launch entry is ignored once the binary is gone" >&2
    fi
  fi
  rm -f \
    "$HOME/.local/share/openxr/1/api_layers/implicit.d/XrApiLayer_SF_vr_upscale.json" \
    "$HOME/.local/share/openxr/1/api_layers/implicit.d/XrApiLayer_SF_vr_upscale_host.json" \
    "$HOME/.config/openxr/1/api_layers/implicit.d/XrApiLayer_SF_vr_upscale.json" \
    "$HOME/.config/openxr/1/api_layers/implicit.d/XrApiLayer_SF_vr_upscale_host.json" \
    "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_SF_vr_msrtss.json" \
    "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_SF_vr_compositor.json" \
    "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_SF_vr_flat_vrs.json" \
    "$HOME/.local/share/vulkan/implicit_layer.d/VkLayer_SF_vr_scene_vrs.json" \
    "$STEAM_ROOT/steamapps/common/Lepton/images/rootfs_overlay/vendor/etc/openxr/1/api_layers/implicit.d/XrApiLayer_SF_vr_upscale.json" \
    "$STEAM_ROOT/androidarm64/libXrApiLayer_SF_vr_upscale.so" \
    "$APP_DIR/start-srl.desktop" \
    "$APP_DIR/uninstall-srl.desktop"
  BS_PEND_FILE="$STEAM_ROOT/logs/sf-vr-openxr/bs_exit_restore_620980.ini"
  BS_PEND_TEXT=""
  if [ -f "$BS_PEND_FILE" ]; then
    BS_PEND_TEXT="$(cat "$BS_PEND_FILE" 2> /dev/null || true)"
  fi
  rm -rf "$STEAM_ROOT/logs/sf-vr-openxr" "$PREFIX"
  if [ -n "$BS_PEND_TEXT" ] && command -v python3 > /dev/null 2>&1; then
    nohup python3 -c '
import os, subprocess, sys, time
steam_root, btxt = sys.argv[1], sys.argv[2]
for _ in range(1800):
    if subprocess.call(["pgrep", "-f", "Beat Saber.exe"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) != 0:
        break
    time.sleep(1.0)
time.sleep(1.0)
ini = os.path.join(steam_root, "steamapps/compatdata/620980/pfx/drive_c/users/steamuser/AppData/LocalLow/Hyperbolic Magnetism/Beat Saber/settings.ini")
if not os.path.isfile(ini): raise SystemExit(0)
orig = {}
for ln in btxt.splitlines():
    if ln.startswith("present.") and "=" in ln:
        k, v = ln[len("present."):].split("=", 1); orig[k] = (True, v)
    elif ln.startswith("absent.") and "=" in ln:
        k, _ = ln[len("absent."):].split("=", 1); orig[k] = (False, "")
raw = open(ini, "rb").read().decode("utf-8", "surrogateescape")
nl = "\r\n" if "\r\n" in raw else "\n"
out, seen = [], set()
for ln in raw.splitlines():
    k = ln.split("=", 1)[0].strip() if "=" in ln else ""
    if k in orig:
        if k not in seen:
            seen.add(k)
            if orig[k][0]: out.append(f"{k}={orig[k][1]}")
    else:
        out.append(ln)
for k, (pres, v) in orig.items():
    if pres and k not in seen: out.append(f"{k}={v}")
tmp = ini + ".srl_restore_tmp"
open(tmp, "wb").write((nl.join(out) + nl).encode("utf-8", "surrogateescape"))
os.replace(tmp, ini)
' "$STEAM_ROOT" "$BS_PEND_TEXT" > /dev/null 2>&1 &
  fi
  if have_systemd; then host_systemctl daemon-reload || true; fi
  refresh_desktop_menu
  echo "Uninstalled sf_vr_hud"
  if [ "${SRL_GUI:-0}" = "1" ] && [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
    kdialog --title "SRL Uninstalled" --msgbox "SteamFrame Super Resolution Layer (SRL) has been uninstalled and all games were restored to stock." 2>/dev/null || true
  fi
  exit 0
fi

BUILD_DIR="${1:-/tmp/sf-vr-build/hud}"
if [ ! -x "$BUILD_DIR/sf_vr_hud" ]; then
  bash "$HUD_DIR/build_hud.sh" "$BUILD_DIR"
fi

mkdir -p "$PREFIX/bin" "$UNIT_DIR"
install -m 0755 "$BUILD_DIR/sf_vr_hud" "$BIN.new"
mv -f "$BIN.new" "$BIN"
if [ -x "$(dirname "$BUILD_DIR")/sf_vr_record" ]; then
  install -m 0755 "$(dirname "$BUILD_DIR")/sf_vr_record" "$PREFIX/bin/sf_vr_record.new"
  mv -f "$PREFIX/bin/sf_vr_record.new" "$PREFIX/bin/sf_vr_record"
elif [ -x "$BUILD_DIR/sf_vr_record" ]; then
  install -m 0755 "$BUILD_DIR/sf_vr_record" "$PREFIX/bin/sf_vr_record.new"
  mv -f "$PREFIX/bin/sf_vr_record.new" "$PREFIX/bin/sf_vr_record"
fi

# Bottom-bar thumbnail (manifest is written right after start.sh so SteamVR launches via systemd start.sh).
if ! "$BIN" --write-icon "$PREFIX/icon.png" --icon-size 256 > /dev/null; then
  echo "warning: icon render failed (no Vulkan device?); the HUD renders it again at runtime" >&2
fi

# Install helper start.sh & uninstall.sh + Application Launcher (.desktop) entries
cat > "$PREFIX/start.sh.tmp" << 'START_EOF'
#!/usr/bin/env bash
set -euo pipefail
PREFIX="${SF_VR_HUD_PREFIX:-$HOME/.local/share/sf-vr-hud}"
REAL_XDG="/run/user/$(id -u)"
host_systemctl() {
  if [ -S "$REAL_XDG/bus" ]; then
    XDG_RUNTIME_DIR="$REAL_XDG" DBUS_SESSION_BUS_ADDRESS="unix:path=$REAL_XDG/bus" systemctl --user "$@"
  else
    systemctl --user "$@"
  fi
}
if command -v systemctl >/dev/null 2>&1 && [ -f "$HOME/.config/systemd/user/sf-vr-hud.service" ]; then
  host_systemctl start sf-vr-hud.service
else
  nohup "$PREFIX/bin/sf_vr_hud" --service --manifest "$PREFIX/sf_vr_hud.vrmanifest" --icon "$PREFIX/icon.png" >/dev/null 2>&1 &
fi
if [ "${SRL_GUI:-0}" = "1" ] && [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
  kdialog --title "SRL Active" --passivepopup "SteamFrame Super Resolution (SRL) is running — open the SteamVR Dashboard in VR and select 'Upscaler'." 5 2>/dev/null || true
fi
START_EOF
chmod 0755 "$PREFIX/start.sh.tmp"
mv -f "$PREFIX/start.sh.tmp" "$PREFIX/start.sh"

"$BIN" --write-manifest "$PREFIX/sf_vr_hud.vrmanifest" --binary "$PREFIX/start.sh" --icon "$PREFIX/icon.png" > /dev/null

install -m 0755 "${BASH_SOURCE[0]}" "$PREFIX/install_hud.sh.tmp"
mv -f "$PREFIX/install_hud.sh.tmp" "$PREFIX/install_hud.sh"
cat > "$PREFIX/uninstall.sh.tmp" << 'UNINST_WRAP'
#!/usr/bin/env bash
exec "$(dirname "${BASH_SOURCE[0]}")/install_hud.sh" --uninstall "$@"
UNINST_WRAP
chmod 0755 "$PREFIX/uninstall.sh.tmp"
mv -f "$PREFIX/uninstall.sh.tmp" "$PREFIX/uninstall.sh"

mkdir -p "$APP_DIR"
cat > "$APP_DIR/start-srl.desktop.tmp" << DESK_START
[Desktop Entry]
Type=Application
Name=SteamFrame Super Resolution (SRL)
GenericName=Start SRL VR Upscaler
Comment=Start the SteamFrame Super Resolution VR Dashboard overlay & daemon
Exec=env SRL_GUI=1 "$PREFIX/start.sh"
Icon=$PREFIX/icon.png
Terminal=false
Categories=Utility;Game;
Keywords=SRL;Upscaler;VR;Super Resolution;SteamVR;
DESK_START
chmod 0755 "$APP_DIR/start-srl.desktop.tmp"
mv -f "$APP_DIR/start-srl.desktop.tmp" "$APP_DIR/start-srl.desktop"

cat > "$APP_DIR/uninstall-srl.desktop.tmp" << DESK_UNINST
[Desktop Entry]
Type=Application
Name=Uninstall SRL
Comment=Restore stock VR settings and remove SteamFrame Super Resolution Layer
Exec=env SRL_GUI=1 "$PREFIX/uninstall.sh"
Icon=$PREFIX/icon.png
Terminal=false
Categories=Utility;
Keywords=SRL;Uninstall;Upscaler;VR;
DESK_UNINST
chmod 0755 "$APP_DIR/uninstall-srl.desktop.tmp"
mv -f "$APP_DIR/uninstall-srl.desktop.tmp" "$APP_DIR/uninstall-srl.desktop"
refresh_desktop_menu

cat > "$UNIT.tmp" << UNIT
[Unit]
Description=Steam Frame OpenXR upscaler - native SteamVR dashboard flyout (sf_vr_hud)

[Service]
Type=simple
ExecStart=$BIN --service --manifest $PREFIX/sf_vr_hud.vrmanifest --icon $PREFIX/icon.png ${SF_VR_HUD_ARGS:-}
Restart=always
RestartPreventExitStatus=42
RestartSec=2
Nice=5

[Install]
WantedBy=default.target
UNIT
mv -f "$UNIT.tmp" "$UNIT"

if have_systemd; then
  host_systemctl daemon-reload
  STEAM_ROOT="${SF_VR_STEAM_ROOT:-$HOME/.local/share/Steam}"
  PROFILES_JSON="$STEAM_ROOT/logs/sf-vr-openxr/toolkit_profiles.json"
  if [ -f "$PROFILES_JSON" ] && grep -q '"auto_start"[[:space:]]*:[[:space:]]*false' "$PROFILES_JSON" 2>/dev/null; then
    host_systemctl disable sf-vr-hud.service 2>/dev/null || true
    echo "sf-vr-hud.service installed (auto-start kept disabled per user setting)"
  else
    host_systemctl enable sf-vr-hud.service
    echo "sf-vr-hud.service enabled (journalctl --user -u sf-vr-hud -f)"
  fi
  host_systemctl stop sf-vr-hud.service 2>/dev/null || true
  for stray_pid in $(pgrep -u "$(id -u)" -x sf_vr_hud 2>/dev/null || true); do
    kill -TERM "$stray_pid" 2>/dev/null || true
  done
  host_systemctl restart sf-vr-hud.service
fi
echo "Installed $BIN"
echo "Open the SteamVR dashboard in the headset and pick the \"Upscaler\" icon in the bottom bar."
