#!/bin/sh
# Connect to DSC-QX10 and run the web controller on Raspberry Pi.
# Usage (controller file in same directory):
#   QX_PASS='password' sudo -E sh qx10_pi_run.sh
# Then open http://localhost:8765 in the Pi browser.
# Ctrl+C stops the controller and restores home Wi-Fi management.

set -u
IFACE="${1:-wlan0}"
SSID="${QX_SSID:-DIRECT-XXXX:DSC-QX10}"
PASS="${QX_PASS:-}"
DIR="$(cd "$(dirname "$0")" && pwd)"
CONF="$(mktemp /tmp/qx10_wpa.XXXXXX.conf)"
LOG="$(mktemp /tmp/qx10_wpa.XXXXXX.log)"

cleanup() {
  [ -n "${WPA_PID:-}" ] && kill "$WPA_PID" 2>/dev/null
  rm -f "$CONF"
  ip addr flush dev "$IFACE" 2>/dev/null
  command -v nmcli >/dev/null 2>&1 && nmcli dev set "$IFACE" managed yes >/dev/null 2>&1
  echo "Disconnected. Home Wi-Fi management restored."
}
trap cleanup EXIT INT TERM

[ -n "$PASS" ] || { echo "Set QX_PASS (inside battery cover)."; exit 2; }
[ "$(id -u)" -eq 0 ] || { echo "Run with sudo."; exit 2; }
[ -f "$DIR/qx10_controller.py" ] || { echo "qx10_controller.py not found in $DIR"; exit 2; }

command -v nmcli >/dev/null 2>&1 && nmcli dev set "$IFACE" managed no >/dev/null 2>&1
ip link set "$IFACE" up
cat > "$CONF" <<EOF
ctrl_interface=/run/wpa_supplicant
ap_scan=1
network={
    ssid="$SSID"
    scan_ssid=1
    key_mgmt=WPA-PSK
    proto=RSN
    pairwise=CCMP
    group=CCMP
    psk="$PASS"
}
EOF
chmod 600 "$CONF"
wpa_supplicant -i "$IFACE" -c "$CONF" -D nl80211 -B -f "$LOG" -P /tmp/qx10_wpa.pid
WPA_PID="$(cat /tmp/qx10_wpa.pid 2>/dev/null)"
i=0
while [ "$i" -lt 20 ]; do
  iw dev "$IFACE" link 2>/dev/null | grep -q '^Connected' && break
  sleep 1; i=$((i + 1))
done
iw dev "$IFACE" link | grep -q '^Connected' || { echo "NG: Wi-Fi not connected"; tail -n 20 "$LOG"; exit 1; }
echo "Wi-Fi connected to $SSID"

ip addr flush dev "$IFACE"
if command -v dhcpcd >/dev/null 2>&1; then
  timeout 20 dhcpcd -4 -t 15 "$IFACE" || true
fi
if ! ip -4 addr show dev "$IFACE" | grep -q 'inet '; then
  ip addr add 10.0.1.1/16 dev "$IFACE"
  echo "Using static IP 10.0.1.1/16"
fi
ip -4 addr show dev "$IFACE" | grep 'inet '

echo "Starting controller. Open http://localhost:8765 in the Pi browser."
echo "Ctrl+C to stop."
python3 "$DIR/qx10_controller.py"
