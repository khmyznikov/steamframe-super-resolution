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
UNIT_DIR="$HOME/.config/systemd/user"
UNIT="$UNIT_DIR/sf-vr-hud.service"
BIN="$PREFIX/bin/sf_vr_hud"
have_systemd() { [ "${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ] && command -v systemctl > /dev/null 2>&1; }

if [ "${1:-}" = "--uninstall" ]; then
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
  rm -rf "$STEAM_ROOT/logs/sf-vr-openxr" "$PREFIX"
  if have_systemd; then host_systemctl daemon-reload || true; fi
  echo "Uninstalled sf_vr_hud"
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

# Bottom-bar thumbnail + SteamVR application manifest (registered by the binary via
# IVRApplications::AddApplicationManifest + SetApplicationAutoLaunch on its first SteamVR session).
if ! "$BIN" --write-icon "$PREFIX/icon.png" --icon-size 256 > /dev/null; then
  echo "warning: icon render failed (no Vulkan device?); the HUD renders it again at runtime" >&2
fi
"$BIN" --write-manifest "$PREFIX/sf_vr_hud.vrmanifest" --binary "$BIN" --icon "$PREFIX/icon.png" > /dev/null

cat > "$UNIT.tmp" << UNIT
[Unit]
Description=Steam Frame OpenXR upscaler - native SteamVR dashboard flyout (sf_vr_hud)

[Service]
Type=simple
ExecStart=$BIN --service --manifest $PREFIX/sf_vr_hud.vrmanifest --icon $PREFIX/icon.png ${SF_VR_HUD_ARGS:-}
Restart=on-failure
RestartSec=3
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
  host_systemctl restart sf-vr-hud.service
fi
echo "Installed $BIN"
echo "Open the SteamVR dashboard in the headset and pick the \"Upscaler\" icon in the bottom bar."
