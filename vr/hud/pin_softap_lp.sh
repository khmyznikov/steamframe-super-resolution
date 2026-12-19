#!/usr/bin/env bash
# Move Valve's softapmanager daemon onto Snapdragon 8 Gen 3 LP efficiency cores (CPU 0-1, Cortex-A520)
# so its background busy-spin thread never steals a 3.15 GHz Cortex-A720 performance core (CPU 2-4) from VR games.
# Never restarts softapmanager, preserving active USB-C NCM (ssh) and Wi-Fi SoftAP sessions.
#
#   sudo bash vr/hud/pin_softap_lp.sh            # install persistent systemd drop-in + move live threads to CPU 0-1
#   sudo bash vr/hud/pin_softap_lp.sh --revert   # remove drop-in + restore default CPU 1-4 affinity
set -euo pipefail

DROPIN_DIR="/etc/systemd/system/softapmanager.service.d"
DROPIN_FILE="$DROPIN_DIR/lp-cores.conf"

if [ "$(id -u)" -ne 0 ]; then
  echo "pin_softap_lp.sh: must run as root (e.g. sudo bash $0)" >&2
  exit 1
fi

if [ "${1:-}" = "--revert" ]; then
  rm -f "$DROPIN_FILE"
  rmdir "$DROPIN_DIR" 2>/dev/null || true
  systemctl daemon-reload
  if SPID="$(pidof softapmanager 2>/dev/null || true)" && [ -n "$SPID" ]; then
    for t in /proc/$SPID/task/*; do
      taskset -cp 1-4 "${t##*/}" >/dev/null
    done
  fi
  echo "Reverted softapmanager CPU affinity to 1-4"
  exit 0
fi

mkdir -p "$DROPIN_DIR"
cat > "$DROPIN_FILE" << 'EOF'
[Service]
CPUAffinity=0 1
EOF
systemctl daemon-reload

if SPID="$(pidof softapmanager 2>/dev/null || true)" && [ -n "$SPID" ]; then
  for t in /proc/$SPID/task/*; do
    taskset -cp 0-1 "${t##*/}" >/dev/null
  done
  sleep 0.2
  ps -L -o pid,tid,psr,pcpu,comm -p "$SPID"
fi
echo "Pinned softapmanager to LP cores 0-1 (persistent across reboots via $DROPIN_FILE)"
