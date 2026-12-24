#!/bin/sh
# DSC-QX10 connection test v5
# Scan on 2026-12-23 showed the camera as an infrastructure AP
# (capability ESS, RSN/CCMP/PSK), SSID "DIRECT-XXXX:DSC-QX10",
# not an IBSS cell. Connect as a normal Wi-Fi station, take DHCP,
# then call the Camera Remote API. Falls back to static IP
# 10.0.1.1/8 with camera at 10.0.0.1 if DHCP gives nothing.
#
# Usage:
#   QX_PASS='password' sudo -E sh qx10_connect_test.sh
#   QX_SSID='DIRECT-XXXX:DSC-QX10' QX_PASS='password' sudo -E sh qx10_connect_test.sh [iface]

set -u
IFACE="${1:-wlan0}"
SSID="${QX_SSID:-DIRECT-XXXX:DSC-QX10}"
PASS="${QX_PASS:-}"
CONF="$(mktemp /tmp/qx10_wpa.XXXXXX.conf)"
LOG="$(mktemp /tmp/qx10_wpa.XXXXXX.log)"

cleanup() {
  [ -n "${WPA_PID:-}" ] && kill "$WPA_PID" 2>/dev/null
  rm -f "$CONF"
  ip addr flush dev "$IFACE" 2>/dev/null
  command -v nmcli >/dev/null 2>&1 && nmcli dev set "$IFACE" managed yes >/dev/null 2>&1
}
trap cleanup EXIT INT TERM

[ -n "$PASS" ] || { echo "Set QX_PASS (inside battery cover)."; exit 2; }
[ "$(id -u)" -eq 0 ] || { echo "Run with sudo."; exit 2; }

echo "== Scan for $SSID =="
command -v nmcli >/dev/null 2>&1 && nmcli dev set "$IFACE" managed no >/dev/null 2>&1
ip link set "$IFACE" up
iw dev "$IFACE" scan ssid "$SSID" 2>/dev/null | \
  awk -v ssid="SSID: $SSID" '
    /^BSS / {bssid=$2}
    /freq:/ {freq=$2}
    /signal:/ {sig=$2}
    /capability:/ {cap=$0}
    index($0, ssid) {print "found:", bssid, freq "MHz", sig "dBm"; print cap}
  '

echo "== Connect as station (WPA2-PSK/CCMP) =="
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
iw dev "$IFACE" link
if ! iw dev "$IFACE" link 2>/dev/null | grep -q '^Connected'; then
  echo "NG: not connected. wpa log tail:"
  tail -n 20 "$LOG"
  exit 1
fi
echo "OK: connected after ${i}s."

api_test() {
  BODY='{"method":"getVersions","params":[],"id":1,"version":"1.0"}'
  curl -s -m 5 -X POST -H 'Content-Type: text/plain' \
    -H 'X-Requested-With: com.sony.playmemories.mobile' \
    --data "$BODY" "http://$1:10000/sony/camera"
}

echo "== DHCP =="
ip addr flush dev "$IFACE"
if command -v dhcpcd >/dev/null 2>&1; then
  timeout 20 dhcpcd -4 -t 15 "$IFACE" || echo "dhcpcd: no lease"
elif command -v dhclient >/dev/null 2>&1; then
  timeout 20 dhclient -v -1 "$IFACE" || echo "dhclient: no lease"
fi
ip -4 addr show dev "$IFACE"
ip route show dev "$IFACE"
GW="$(ip route show dev "$IFACE" | awk '/^default/{print $3; exit}')"
if [ -n "${GW:-}" ]; then
  echo "Gateway: $GW"
  echo "getVersions via gateway -> $(api_test "$GW")"
fi

echo "== Static IP fallback 10.0.1.1/8, camera 10.0.0.1 =="
ip addr flush dev "$IFACE"
ip addr add 10.0.1.1/8 dev "$IFACE"
ping -c 2 -W 2 -I "$IFACE" 10.0.0.1 || echo "ping 10.0.0.1: no reply"
RESP="$(api_test 10.0.0.1)"
echo "getVersions -> ${RESP:-<no response>}"
case "$RESP" in
  *result*) echo "SUCCESS: QX10 API reachable from this device." ;;
  *) echo "NG: connected to Wi-Fi but API silent at 10.0.0.1." ;;
esac
echo "Done. Paste the whole output (password is not included)."
