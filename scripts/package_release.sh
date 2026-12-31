#!/usr/bin/env bash
# Package a self-contained prebuilt linux-arm64 release bundle for Valve Steam Frame.
#
# Usage:
#   scripts/package_release.sh <BUILD_DIR> <DIST_DIR> <VERSION> [REPO_SLUG]
#
# Produces in <DIST_DIR>:
#   - steamframe-super-resolution-<VERSION>-linux-arm64.tar.gz
#   - install.sh               (standalone / offline-capable user-space installer; zero sudo/dev-mode)
#   - Install-SRL.desktop      (1-click graphical KDE Plasma / VR Nested Desktop installer)
#   - SHA256SUMS               (SHA-256 digests of the release assets)
#   - release-metadata.json    (build provenance for the manual draft-release workflow)

set -euo pipefail

if [ "$#" -lt 3 ]; then
  echo "Usage: $0 <BUILD_DIR> <DIST_DIR> <VERSION> [REPO_SLUG]" >&2
  exit 2
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(cd "$1" && pwd)"
DIST_DIR="$2"
RAW_VER="$3"
REPO_SLUG="${4:-${GITHUB_REPOSITORY:-khmyznikov/steamframe-super-resolution}}"

# Normalize tag/version (keep leading 'v' for tag, strip for directory stem if desired)
if [[ "$RAW_VER" == v* ]]; then
  TAG_VER="$RAW_VER"
else
  TAG_VER="v$RAW_VER"
fi

# Validate required built artifacts exist and are aarch64 ELF binaries
REQ_FILES=(
  "$BUILD_DIR/hud/sf_vr_hud"
  "$BUILD_DIR/sf_vr_record"
  "$BUILD_DIR/libXrApiLayer_SF_vr_upscale.so"
  "$BUILD_DIR/XrApiLayer_SF_vr_upscale.json"
  "$BUILD_DIR/android/libXrApiLayer_SF_vr_upscale.so"
  "$BUILD_DIR/libsf_vr_openvr_upscale.so"
  "$BUILD_DIR/libVkLayer_SF_vr_msrtss.so"
  "$BUILD_DIR/VkLayer_SF_vr_msrtss.json"
  "$BUILD_DIR/libVkLayer_SF_vr_compositor.so"
  "$BUILD_DIR/VkLayer_SF_vr_compositor.json"
  "$BUILD_DIR/libVkLayer_SF_vr_flat_vrs.so"
  "$BUILD_DIR/VkLayer_SF_vr_flat_vrs.json"
  "$BUILD_DIR/VkLayer_SF_vr_scene_vrs.json"
)
for f in "${REQ_FILES[@]}"; do
  if [ ! -f "$f" ]; then
    echo "package_release: missing required artifact: $f" >&2
    exit 1
  fi
done

if command -v readelf >/dev/null 2>&1; then
  for elf in \
    "$BUILD_DIR/hud/sf_vr_hud" \
    "$BUILD_DIR/sf_vr_record" \
    "$BUILD_DIR/libXrApiLayer_SF_vr_upscale.so" \
    "$BUILD_DIR/android/libXrApiLayer_SF_vr_upscale.so" \
    "$BUILD_DIR/libsf_vr_openvr_upscale.so" \
    "$BUILD_DIR/libVkLayer_SF_vr_msrtss.so" \
    "$BUILD_DIR/libVkLayer_SF_vr_compositor.so" \
    "$BUILD_DIR/libVkLayer_SF_vr_flat_vrs.so"; do
    if ! readelf -h "$elf" | grep -q "AArch64"; then
      echo "package_release: $elf is not an AArch64 ELF binary!" >&2
      exit 1
    fi
  done
  for freestand in \
    "$BUILD_DIR/android/libXrApiLayer_SF_vr_upscale.so" \
    "$BUILD_DIR/libsf_vr_openvr_upscale.so" \
    "$BUILD_DIR/libVkLayer_SF_vr_msrtss.so" \
    "$BUILD_DIR/libVkLayer_SF_vr_compositor.so" \
    "$BUILD_DIR/libVkLayer_SF_vr_flat_vrs.so"; do
    if readelf -d "$freestand" | grep -q "libstdc++"; then
      echo "package_release: freestanding ABI violation: $freestand links libstdc++!" >&2
      exit 1
    fi
  done
fi

rm -rf "$DIST_DIR"
mkdir -p "$DIST_DIR"
DIST_DIR="$(cd "$DIST_DIR" && pwd)"

PKG_NAME="steamframe-super-resolution-${TAG_VER}-linux-arm64"
STAGE_ROOT="$(mktemp -d)"
trap 'rm -rf "$STAGE_ROOT"' EXIT
PKG_DIR="$STAGE_ROOT/$PKG_NAME"
mkdir -p "$PKG_DIR/bin" "$PKG_DIR/layers/android"

COMMIT_SHA="$(git -C "$REPO_ROOT" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"
FULL_COMMIT_SHA="$(git -C "$REPO_ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
printf '%s (%s)\n' "$TAG_VER" "$COMMIT_SHA" > "$PKG_DIR/VERSION"
cp "$REPO_ROOT/README.md" "$PKG_DIR/README.md"
if [ -f "$REPO_ROOT/LICENSE" ]; then
  cp "$REPO_ROOT/LICENSE" "$PKG_DIR/LICENSE"
fi
if [ -f "$REPO_ROOT/NOTICE" ]; then
  cp "$REPO_ROOT/NOTICE" "$PKG_DIR/NOTICE"
fi

install -m 0755 "$BUILD_DIR/hud/sf_vr_hud" "$PKG_DIR/bin/sf_vr_hud"
install -m 0755 "$BUILD_DIR/sf_vr_record" "$PKG_DIR/bin/sf_vr_record"
install -m 0755 "$BUILD_DIR/libXrApiLayer_SF_vr_upscale.so" "$PKG_DIR/layers/libXrApiLayer_SF_vr_upscale.so"
install -m 0644 "$BUILD_DIR/XrApiLayer_SF_vr_upscale.json" "$PKG_DIR/layers/XrApiLayer_SF_vr_upscale.json"
install -m 0755 "$BUILD_DIR/android/libXrApiLayer_SF_vr_upscale.so" "$PKG_DIR/layers/android/libXrApiLayer_SF_vr_upscale.so"
install -m 0755 "$BUILD_DIR/libsf_vr_openvr_upscale.so" "$PKG_DIR/layers/libsf_vr_openvr_upscale.so"
install -m 0755 "$BUILD_DIR/libVkLayer_SF_vr_msrtss.so" "$PKG_DIR/layers/libVkLayer_SF_vr_msrtss.so"
install -m 0644 "$BUILD_DIR/VkLayer_SF_vr_msrtss.json" "$PKG_DIR/layers/VkLayer_SF_vr_msrtss.json"
install -m 0755 "$BUILD_DIR/libVkLayer_SF_vr_compositor.so" "$PKG_DIR/layers/libVkLayer_SF_vr_compositor.so"
install -m 0644 "$BUILD_DIR/VkLayer_SF_vr_compositor.json" "$PKG_DIR/layers/VkLayer_SF_vr_compositor.json"
install -m 0755 "$BUILD_DIR/libVkLayer_SF_vr_flat_vrs.so" "$PKG_DIR/layers/libVkLayer_SF_vr_flat_vrs.so"
install -m 0644 "$BUILD_DIR/VkLayer_SF_vr_flat_vrs.json" "$PKG_DIR/layers/VkLayer_SF_vr_flat_vrs.json"
install -m 0644 "$BUILD_DIR/VkLayer_SF_vr_scene_vrs.json" "$PKG_DIR/layers/VkLayer_SF_vr_scene_vrs.json"

# Strip debug symbol tables if llvm-strip / aarch64 strip is available (keeps dynamic .dynsym intact)
STRIP_TOOL=""
for cand in aarch64-linux-gnu-strip llvm-strip strip; do
  if command -v "$cand" >/dev/null 2>&1; then
    if [ "$cand" != "strip" ] || [ "$(uname -m)" = "aarch64" ]; then
      STRIP_TOOL="$cand"
      break
    fi
  fi
done
if [ -n "$STRIP_TOOL" ]; then
  "$STRIP_TOOL" --strip-unneeded \
    "$PKG_DIR/bin/sf_vr_hud" \
    "$PKG_DIR/bin/sf_vr_record" \
    "$PKG_DIR/layers/libXrApiLayer_SF_vr_upscale.so" \
    "$PKG_DIR/layers/android/libXrApiLayer_SF_vr_upscale.so" \
    "$PKG_DIR/layers/libsf_vr_openvr_upscale.so" \
    "$PKG_DIR/layers/libVkLayer_SF_vr_msrtss.so" \
    "$PKG_DIR/layers/libVkLayer_SF_vr_compositor.so" \
    "$PKG_DIR/layers/libVkLayer_SF_vr_flat_vrs.so" || true
fi

# ---- Write clean user-space uninstaller (with mandatory GUI / TTY confirmation unless --yes) ----
cat > "$PKG_DIR/uninstall.sh" <<'UNINSTALL_EOF'
#!/usr/bin/env bash
# Uninstall SteamFrame Super Resolution Layer (SRL) from user space (zero sudo required).
set -euo pipefail

ASSUME_YES="${SRL_ASSUME_YES:-0}"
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

REAL_XDG="/run/user/$(id -u)"
host_systemctl() {
  if [ -S "$REAL_XDG/bus" ]; then
    XDG_RUNTIME_DIR="$REAL_XDG" DBUS_SESSION_BUS_ADDRESS="unix:path=$REAL_XDG/bus" systemctl --user "$@"
  else
    systemctl --user "$@"
  fi
}

PREFIX="${SF_VR_HUD_PREFIX:-$HOME/.local/share/sf-vr-hud}"
STEAM_ROOT="${SF_VR_STEAM_ROOT:-$HOME/.local/share/Steam}"
UNIT_DIR="${SF_VR_UNIT_DIR:-$HOME/.config/systemd/user}"
APP_DIR="${SF_VR_APP_DIR:-$HOME/.local/share/applications}"
UNIT="$UNIT_DIR/sf-vr-hud.service"
BIN="$PREFIX/bin/sf_vr_hud"

if [ "${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ] && command -v systemctl >/dev/null 2>&1; then
  host_systemctl disable --now sf-vr-hud.service 2>/dev/null || true
fi
rm -f "$UNIT"

if [ -x "$BIN" ]; then
  "$BIN" --restore-all-stock --steam-root "$STEAM_ROOT" 2>/dev/null || true
  if [ "${SF_VR_HUD_NO_STEAMVR:-0}" != "1" ]; then
    "$BIN" --unregister --manifest "$PREFIX/sf_vr_hud.vrmanifest" 2>/dev/null || true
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
  BS_PEND_TEXT="$(cat "$BS_PEND_FILE" 2>/dev/null || true)"
fi

rm -rf "$STEAM_ROOT/logs/sf-vr-openxr" "$PREFIX"

if [ -n "$BS_PEND_TEXT" ] && command -v python3 >/dev/null 2>&1; then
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
' "$STEAM_ROOT" "$BS_PEND_TEXT" >/dev/null 2>&1 &
fi
if [ "${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ] && command -v systemctl >/dev/null 2>&1; then
  host_systemctl daemon-reload 2>/dev/null || true
  command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$APP_DIR" >/dev/null 2>&1 || true
  command -v kbuildsycoca6 >/dev/null 2>&1 && kbuildsycoca6 --noincremental >/dev/null 2>&1 || true
fi

msg="SteamFrame Super Resolution Layer (SRL) has been uninstalled and all games were restored to stock."
echo "$msg"
if [ "${SRL_GUI:-0}" = "1" ] && [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
  kdialog --title "SRL Uninstalled" --msgbox "$msg" 2>/dev/null || true
fi
UNINSTALL_EOF
chmod 0755 "$PKG_DIR/uninstall.sh"

# ---- Write self-contained user-space installer (works offline OR via curl | bash) ----
cat > "$PKG_DIR/install.sh" <<INSTALL_EOF
#!/usr/bin/env bash
# Install SteamFrame Super Resolution Layer (SRL) on Valve Steam Frame without Developer Mode or sudo.
#
# Supports:
#   1. Offline extracted archive:   ./install.sh
#   2. Unextracted archive nearby:  places steamframe-super-resolution-*-linux-arm64.tar.gz in ~/Downloads
#   3. Online 1-liner:              curl -fsSL https://github.com/${REPO_SLUG}/releases/latest/download/install.sh | bash
set -euo pipefail

SRL_REPO="\${SRL_REPO:-${REPO_SLUG}}"
SRL_VERSION="\${SRL_VERSION:-${TAG_VER}}"

notify_err() {
  echo "SRL install error: \$1" >&2
  if [ "\${SRL_GUI:-0}" = "1" ] && [ -n "\${DISPLAY:-}\${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
    kdialog --title "SRL Installation Failed" --error "\$1" 2>/dev/null || true
  fi
}

if [ "\$(uname -m)" != "aarch64" ] && [ "\${SRL_ALLOW_NON_ARM64:-0}" != "1" ]; then
  notify_err "This prebuilt bundle targets Valve Steam Frame (Linux arm64 / aarch64), detected: \$(uname -m)."
  exit 1
fi

# Route systemctl --user to the real host bus while preserving nested_plasma's Wayland display for kdialog
REAL_XDG="/run/user/\$(id -u)"
host_systemctl() {
  if [ -S "\$REAL_XDG/bus" ]; then
    XDG_RUNTIME_DIR="\$REAL_XDG" DBUS_SESSION_BUS_ADDRESS="unix:path=\$REAL_XDG/bus" systemctl --user "\$@"
  else
    systemctl --user "\$@"
  fi
}

PREFIX="\${SF_VR_HUD_PREFIX:-\$HOME/.local/share/sf-vr-hud}"
STEAM_ROOT="\${SF_VR_STEAM_ROOT:-\$HOME/.local/share/Steam}"
SHARED_DIR="\$STEAM_ROOT/logs/sf-vr-openxr"
UNIT_DIR="\${SF_VR_UNIT_DIR:-\$HOME/.config/systemd/user}"
APP_DIR="\${SF_VR_APP_DIR:-\$HOME/.local/share/applications}"
UNIT="\$UNIT_DIR/sf-vr-hud.service"

SCRIPT_DIR=""
if [ -n "\${BASH_SOURCE[0]:-}" ] && [ -f "\${BASH_SOURCE[0]}" ]; then
  SCRIPT_DIR="\$(cd "\$(dirname "\${BASH_SOURCE[0]}")" && pwd)"
fi

TMP_EXTRACT=""
cleanup() {
  if [ -n "\$TMP_EXTRACT" ] && [ -d "\$TMP_EXTRACT" ]; then
    rm -rf "\$TMP_EXTRACT"
  fi
}
trap cleanup EXIT

SRC_ROOT=""
if [ -n "\$SCRIPT_DIR" ] && [ -x "\$SCRIPT_DIR/bin/sf_vr_hud" ] && [ -d "\$SCRIPT_DIR/layers" ]; then
  SRC_ROOT="\$SCRIPT_DIR"
else
  # Check if the user downloaded the release .tar.gz into the same folder or ~/Downloads
  LOCAL_TAR=""
  for dir in "\${SCRIPT_DIR:-}" "\$PWD" "\$HOME/Downloads"; do
    [ -n "\$dir" ] && [ -d "\$dir" ] || continue
    cand="\$(ls -t "\$dir"/steamframe-super-resolution-*-linux-arm64.tar.gz 2>/dev/null | head -n 1 || true)"
    if [ -n "\$cand" ] && [ -f "\$cand" ]; then
      LOCAL_TAR="\$cand"
      break
    fi
  done

  TMP_EXTRACT="\$(mktemp -d "\${HOME}/.cache/srl-install.XXXXXX" 2>/dev/null || mktemp -d)"
  if [ -n "\$LOCAL_TAR" ]; then
    echo "Installing SRL from local archive: \$LOCAL_TAR"
    tar -xzf "\$LOCAL_TAR" -C "\$TMP_EXTRACT"
  else
    TARBALL="steamframe-super-resolution-\${SRL_VERSION}-linux-arm64.tar.gz"
    BASE_URL="\${SRL_DOWNLOAD_BASE:-https://github.com/\${SRL_REPO}/releases/latest/download}"
    echo "Downloading SRL bundle from \${BASE_URL}..."
    if ! curl -fL --retry 3 -o "\$TMP_EXTRACT/bundle.tar.gz" "\${BASE_URL}/\${TARBALL}"; then
      # Fallback to versioned release tag URL
      TAG_URL="https://github.com/\${SRL_REPO}/releases/download/\${SRL_VERSION}"
      if ! curl -fL --retry 3 -o "\$TMP_EXTRACT/bundle.tar.gz" "\${TAG_URL}/\${TARBALL}"; then
        notify_err "Could not download \${TARBALL}. Download the .tar.gz from GitHub Releases into ~/Downloads and re-run."
        exit 1
      fi
      BASE_URL="\$TAG_URL"
    fi
    if curl -fsSL "\${BASE_URL}/SHA256SUMS" -o "\$TMP_EXTRACT/SHA256SUMS" 2>/dev/null; then
      expected="\$(awk -v f="\$TARBALL" '\$2 == f || \$2 == "*"f {print \$1; exit}' "\$TMP_EXTRACT/SHA256SUMS")"
      if [ -n "\$expected" ]; then
        actual="\$(sha256sum "\$TMP_EXTRACT/bundle.tar.gz" | awk '{print \$1}')"
        if [ "\$expected" != "\$actual" ]; then
          notify_err "SHA-256 checksum mismatch for \${TARBALL}!"
          exit 1
        fi
      fi
    fi
    tar -xzf "\$TMP_EXTRACT/bundle.tar.gz" -C "\$TMP_EXTRACT"
  fi
  SRC_ROOT="\$(find "\$TMP_EXTRACT" -mindepth 1 -maxdepth 1 -type d -name 'steamframe-super-resolution-*' | head -n 1)"
  if [ -z "\$SRC_ROOT" ] || [ ! -x "\$SRC_ROOT/bin/sf_vr_hud" ]; then
    notify_err "Archive did not contain expected SRL binaries."
    exit 1
  fi
fi

atomic_install() {
  local src="\$1" dst="\$2" mode="\${3:-0755}"
  mkdir -p "\$(dirname "\$dst")"
  install -m "\$mode" "\$src" "\$dst.tmp"
  mv -f "\$dst.tmp" "\$dst"
}

mkdir -p "\$PREFIX/bin" "\$PREFIX/layers/android" "\$UNIT_DIR" "\$SHARED_DIR"
chmod 1777 "\$SHARED_DIR" 2>/dev/null || true

atomic_install "\$SRC_ROOT/bin/sf_vr_hud" "\$PREFIX/bin/sf_vr_hud" 0755
if [ -x "\$SRC_ROOT/bin/sf_vr_record" ]; then
  atomic_install "\$SRC_ROOT/bin/sf_vr_record" "\$PREFIX/bin/sf_vr_record" 0755
fi
if [ -f "\$SRC_ROOT/VERSION" ]; then
  atomic_install "\$SRC_ROOT/VERSION" "\$PREFIX/VERSION" 0644
fi
if [ -f "\$SRC_ROOT/LICENSE" ]; then
  atomic_install "\$SRC_ROOT/LICENSE" "\$PREFIX/LICENSE" 0644
fi
if [ -f "\$SRC_ROOT/NOTICE" ]; then
  atomic_install "\$SRC_ROOT/NOTICE" "\$PREFIX/NOTICE" 0644
fi
if [ -f "\$SRC_ROOT/uninstall.sh" ]; then
  atomic_install "\$SRC_ROOT/uninstall.sh" "\$PREFIX/uninstall.sh" 0755
fi

# Stage canonical layer bundle inside PREFIX/layers (used by sf_vr_hud --layer-build-dir)
atomic_install "\$SRC_ROOT/layers/libXrApiLayer_SF_vr_upscale.so" "\$PREFIX/layers/libXrApiLayer_SF_vr_upscale.so" 0755
atomic_install "\$SRC_ROOT/layers/XrApiLayer_SF_vr_upscale.json" "\$PREFIX/layers/XrApiLayer_SF_vr_upscale.json" 0644
atomic_install "\$SRC_ROOT/layers/android/libXrApiLayer_SF_vr_upscale.so" "\$PREFIX/layers/android/libXrApiLayer_SF_vr_upscale.so" 0755
atomic_install "\$SRC_ROOT/layers/libsf_vr_openvr_upscale.so" "\$PREFIX/layers/libsf_vr_openvr_upscale.so" 0755
atomic_install "\$SRC_ROOT/layers/libVkLayer_SF_vr_msrtss.so" "\$PREFIX/layers/libVkLayer_SF_vr_msrtss.so" 0755
atomic_install "\$SRC_ROOT/layers/VkLayer_SF_vr_msrtss.json" "\$PREFIX/layers/VkLayer_SF_vr_msrtss.json" 0644
atomic_install "\$SRC_ROOT/layers/libVkLayer_SF_vr_compositor.so" "\$PREFIX/layers/libVkLayer_SF_vr_compositor.so" 0755
atomic_install "\$SRC_ROOT/layers/VkLayer_SF_vr_compositor.json" "\$PREFIX/layers/VkLayer_SF_vr_compositor.json" 0644
atomic_install "\$SRC_ROOT/layers/libVkLayer_SF_vr_flat_vrs.so" "\$PREFIX/layers/libVkLayer_SF_vr_flat_vrs.so" 0755
atomic_install "\$SRC_ROOT/layers/VkLayer_SF_vr_flat_vrs.json" "\$PREFIX/layers/VkLayer_SF_vr_flat_vrs.json" 0644
atomic_install "\$SRC_ROOT/layers/VkLayer_SF_vr_scene_vrs.json" "\$PREFIX/layers/VkLayer_SF_vr_scene_vrs.json" 0644

# Pre-stage shared runtime copies immediately
atomic_install "\$PREFIX/layers/libsf_vr_openvr_upscale.so" "\$SHARED_DIR/libsf_vr_openvr_upscale.so" 0755
atomic_install "\$PREFIX/layers/libVkLayer_SF_vr_msrtss.so" "\$SHARED_DIR/libVkLayer_SF_vr_msrtss.so" 0755
atomic_install "\$PREFIX/layers/libVkLayer_SF_vr_compositor.so" "\$SHARED_DIR/libVkLayer_SF_vr_compositor.so" 0755
atomic_install "\$PREFIX/layers/libVkLayer_SF_vr_flat_vrs.so" "\$SHARED_DIR/libVkLayer_SF_vr_flat_vrs.so" 0755
if [ -d "\$STEAM_ROOT/androidarm64" ]; then
  atomic_install "\$PREFIX/layers/android/libXrApiLayer_SF_vr_upscale.so" "\$STEAM_ROOT/androidarm64/libXrApiLayer_SF_vr_upscale.so" 0755
fi

# Generate dashboard icon (manifest is written right after start.sh so SteamVR launches via systemd start.sh)
"\$PREFIX/bin/sf_vr_hud" --write-icon "\$PREFIX/icon.png" --icon-size 256 >/dev/null 2>&1 || true

# Add Desktop Mode Application Launcher entries for 1-click Start & Confirmed Uninstall
cat > "\$PREFIX/start.sh.tmp" <<'START_EOF'
#!/usr/bin/env bash
set -euo pipefail
PREFIX="\${SF_VR_HUD_PREFIX:-\$HOME/.local/share/sf-vr-hud}"
REAL_XDG="/run/user/\$(id -u)"
host_systemctl() {
  if [ -S "\$REAL_XDG/bus" ]; then
    XDG_RUNTIME_DIR="\$REAL_XDG" DBUS_SESSION_BUS_ADDRESS="unix:path=\$REAL_XDG/bus" systemctl --user "\$@"
  else
    systemctl --user "\$@"
  fi
}
if command -v systemctl >/dev/null 2>&1 && [ -f "\$HOME/.config/systemd/user/sf-vr-hud.service" ]; then
  host_systemctl start sf-vr-hud.service
else
  nohup "\$PREFIX/bin/sf_vr_hud" --service --manifest "\$PREFIX/sf_vr_hud.vrmanifest" --icon "\$PREFIX/icon.png" --layer-build-dir "\$PREFIX/layers" >/dev/null 2>&1 &
fi
if [ "\${SRL_GUI:-0}" = "1" ] && [ -n "\${DISPLAY:-}\${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
  kdialog --title "SRL Active" --passivepopup "SteamFrame Super Resolution (SRL) is running — open the SteamVR Dashboard in VR and select 'Upscaler'." 5 2>/dev/null || true
fi
START_EOF
chmod 0755 "\$PREFIX/start.sh.tmp"
mv -f "\$PREFIX/start.sh.tmp" "\$PREFIX/start.sh"

"\$PREFIX/bin/sf_vr_hud" --write-manifest "\$PREFIX/sf_vr_hud.vrmanifest" \
  --binary "\$PREFIX/start.sh" --icon "\$PREFIX/icon.png" >/dev/null

mkdir -p "\$APP_DIR"
cat > "\$APP_DIR/start-srl.desktop.tmp" <<DESK_START
[Desktop Entry]
Type=Application
Name=SteamFrame Super Resolution (SRL)
GenericName=Start SRL VR Upscaler
Comment=Start the SteamFrame Super Resolution VR Dashboard overlay & daemon
Exec=env SRL_GUI=1 "\$PREFIX/start.sh"
Icon=\$PREFIX/icon.png
Terminal=false
Categories=Utility;Game;
Keywords=SRL;Upscaler;VR;Super Resolution;SteamVR;
DESK_START
chmod 0755 "\$APP_DIR/start-srl.desktop.tmp"
mv -f "\$APP_DIR/start-srl.desktop.tmp" "\$APP_DIR/start-srl.desktop"

cat > "\$APP_DIR/uninstall-srl.desktop.tmp" <<DESK
[Desktop Entry]
Type=Application
Name=Uninstall SRL
Comment=Restore stock VR settings and remove SteamFrame Super Resolution Layer
Exec=env SRL_GUI=1 "\$PREFIX/uninstall.sh"
Icon=\$PREFIX/icon.png
Terminal=false
Categories=Utility;
Keywords=SRL;Uninstall;Upscaler;VR;
DESK
chmod 0755 "\$APP_DIR/uninstall-srl.desktop.tmp"
mv -f "\$APP_DIR/uninstall-srl.desktop.tmp" "\$APP_DIR/uninstall-srl.desktop"
if [ "\${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ]; then
  command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "\$APP_DIR" >/dev/null 2>&1 || true
  command -v kbuildsycoca6 >/dev/null 2>&1 && kbuildsycoca6 --noincremental >/dev/null 2>&1 || true
fi

cat > "\$UNIT.tmp" <<UNIT_EOF
[Unit]
Description=SteamFrame Super Resolution Layer - SteamVR Dashboard Overlay (sf_vr_hud)

[Service]
Type=simple
ExecStart=\$PREFIX/bin/sf_vr_hud --service --manifest \$PREFIX/sf_vr_hud.vrmanifest --icon \$PREFIX/icon.png --layer-build-dir \$PREFIX/layers \${SF_VR_HUD_ARGS:-}
Restart=always
RestartPreventExitStatus=42
RestartSec=2
Nice=5

[Install]
WantedBy=default.target
UNIT_EOF
mv -f "\$UNIT.tmp" "\$UNIT"

if [ "\${SF_VR_HUD_NO_SYSTEMD:-0}" != "1" ] && command -v systemctl >/dev/null 2>&1; then
  host_systemctl daemon-reload
  PROFILES_JSON="\$SHARED_DIR/toolkit_profiles.json"
  if [ -f "\$PROFILES_JSON" ] && grep -q '"auto_start"[[:space:]]*:[[:space:]]*false' "\$PROFILES_JSON" 2>/dev/null; then
    host_systemctl disable sf-vr-hud.service 2>/dev/null || true
  else
    host_systemctl enable sf-vr-hud.service
  fi
  host_systemctl stop sf-vr-hud.service 2>/dev/null || true
  for stray_pid in \$(pgrep -u "\$(id -u)" -x sf_vr_hud 2>/dev/null || true); do
    kill -TERM "\$stray_pid" 2>/dev/null || true
  done
  host_systemctl restart sf-vr-hud.service
fi

VER_TXT="\$(cat "\$PREFIX/VERSION" 2>/dev/null || echo "${TAG_VER}")"
MSG="SteamFrame Super Resolution Layer (\${VER_TXT}) is installed and active!

Open the SteamVR Dashboard inside your headset and select the 'Upscaler' icon on the bottom bar."
echo ""
echo "\$MSG"
if [ "\${SRL_GUI:-0}" = "1" ] && [ -n "\${DISPLAY:-}\${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null 2>&1; then
  kdialog --title "SRL Installed" --msgbox "\$MSG" 2>/dev/null || true
fi
INSTALL_EOF
chmod 0755 "$PKG_DIR/install.sh"

# ---- Write double-clickable KDE .desktop launchers inside the archive & standalone ----
cat > "$PKG_DIR/Install-SRL.desktop" <<DESKTOP_INSTALL_EOF
[Desktop Entry]
Type=Application
Name=Install SteamFrame Super Resolution (SRL)
Comment=Install or update SteamFrame Super Resolution Layer without Developer Mode
Exec=bash -c 'set -e; export SRL_GUI=1; for cand in "\$PWD/install.sh" "\$HOME/Downloads"/steamframe-super-resolution-*/install.sh "\$HOME/Desktop"/steamframe-super-resolution-*/install.sh "\$HOME/Downloads/install.sh" "\$HOME/Desktop/install.sh"; do if [ -x "\$cand" ]; then exec "\$cand"; fi; done; TAR="\$(ls -t "\$PWD"/steamframe-super-resolution-*-linux-arm64.tar.gz "\$HOME/Downloads"/steamframe-super-resolution-*-linux-arm64.tar.gz "\$HOME/Desktop"/steamframe-super-resolution-*-linux-arm64.tar.gz 2>/dev/null | head -n 1 || true)"; if [ -n "\$TAR" ] && [ -f "\$TAR" ]; then TMP="\$(mktemp -d)"; trap "rm -rf \\"\$TMP\\"" EXIT; tar -xzf "\$TAR" -C "\$TMP"; INST="\$(find "\$TMP" -maxdepth 2 -name install.sh | head -n 1)"; chmod +x "\$INST"; "\$INST"; exit 0; fi; TMP="\$(mktemp)"; trap "rm -f \\"\$TMP\\"" EXIT; curl -fL "https://github.com/${REPO_SLUG}/releases/latest/download/install.sh" -o "\$TMP" && bash "\$TMP"'
Icon=utilities-terminal
Terminal=true
Categories=Utility;
StartupNotify=true
DESKTOP_INSTALL_EOF
chmod 0755 "$PKG_DIR/Install-SRL.desktop"

cat > "$PKG_DIR/Uninstall-SRL.desktop" <<'DESKTOP_UNINSTALL_EOF'
[Desktop Entry]
Type=Application
Name=Uninstall SteamFrame Super Resolution (SRL)
Comment=Remove SteamFrame Super Resolution Layer
Exec=bash -c 'export SRL_GUI=1; for cand in "$HOME/.local/share/sf-vr-hud/uninstall.sh" "$PWD/uninstall.sh" "$HOME/Downloads"/steamframe-super-resolution-*/uninstall.sh; do if [ -x "$cand" ]; then exec "$cand"; fi; done'
Icon=user-trash
Terminal=false
Categories=Utility;
DESKTOP_UNINSTALL_EOF
chmod 0755 "$PKG_DIR/Uninstall-SRL.desktop"

# ---- Create reproducible release assets + SHA256SUMS + metadata ----
TARBALL_NAME="${PKG_NAME}.tar.gz"
tar -C "$STAGE_ROOT" -czf "$DIST_DIR/$TARBALL_NAME" "$PKG_NAME"
install -m 0755 "$PKG_DIR/install.sh" "$DIST_DIR/install.sh"
install -m 0755 "$PKG_DIR/Install-SRL.desktop" "$DIST_DIR/Install-SRL.desktop"

(
  cd "$DIST_DIR"
  sha256sum "$TARBALL_NAME" install.sh Install-SRL.desktop > SHA256SUMS
)

BUILT_AT="$(date -u +"%Y-%m-%dT%H:%M:%SZ")"
cat > "$DIST_DIR/release-metadata.json" <<META_EOF
{
  "version": "${TAG_VER}",
  "commit_sha": "${COMMIT_SHA}",
  "full_commit_sha": "${FULL_COMMIT_SHA}",
  "build_run_id": "${GITHUB_RUN_ID:-local}",
  "repository": "${REPO_SLUG}",
  "tarball": "${TARBALL_NAME}",
  "built_at_utc": "${BUILT_AT}"
}
META_EOF

echo "Packaged release in $DIST_DIR:"
ls -lh "$DIST_DIR"
cat "$DIST_DIR/SHA256SUMS"
