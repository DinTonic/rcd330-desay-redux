#!/bin/sh
# Runs the real src/boot/wcp-init under busybox sh with every hardware command replaced by a stub, and
# checks plug-in, unplug and plug-in again: bring-up each time, everything stopped after the unplug, and
# exactly one wcpd afterwards. Needs root paths (/svp, /storage), so run it in a throwaway container:
#
#   docker run --rm -v "$PWD":/p:ro rcd330-wcp-tools sh /p/tests/test_wcp_init_replug.sh
set -u
P=${1:-/p}
W=/svp/wcp; D=/storage/data/wcp; R=/tmp/run/wcp
F=/tmp/fake; USB=$F/usb; CLS=$F/class
rm -rf "$W" "$D" "$R" "$F"; mkdir -p "$W/bin" "$D" "$R" "$USB" "$CLS/net" "$CLS/bluetooth"
cp "$P/src/boot/wcp-init" "$P/src/boot/wcp.conf" "$W/"
fails=0
ok()   { echo "ok   $*"; }
bad()  { echo "FAIL $*"; fails=$((fails + 1)); }

stub() { printf '#!/bin/sh\n%s\n' "$2" > "$W/bin/$1"; chmod +x "$W/bin/$1"; }
for c in modprobe insmod iw crda ip udevadm rtk-btfw; do stub "$c" 'exit 0'; done
stub hciconfig 'echo "	ACL MTU: 1021:8  SCO MTU: 255:12"'
stub hostapd 'while [ $# -gt 0 ]; do case $1 in -f) log=$2; shift ;; -P) pid=$2; shift ;; esac; shift; done
sleep 100000 & echo $! > "$pid"; echo "wlan1: AP-ENABLED " >> "$log"'
stub udhcpd 'pid=$(sed -n "s/^pidfile //p" "$1"); sleep 100000 & echo $! > "$pid"'
stub wcpd 'echo "[wcpd] started"; while :; do sleep 1; done'

plug()   { mkdir -p "$USB/1-1"; echo 0bda > "$USB/1-1/idVendor"; echo c820 > "$USB/1-1/idProduct"
           mkdir -p "$CLS/net/wlan1" "$CLS/bluetooth/hci0"; }
unplug() { rm -rf "$USB/1-1" "$CLS/net/wlan1" "$CLS/bluetooth/hci0"; }
count()  { n=$(grep -c "$1" "$D/wcp.log" 2>/dev/null); echo "${n:-0}"; }
wait_for() { # text count seconds
    i=0; while [ "$(count "$1")" -lt "$2" ] && [ "$i" -lt "$3" ]; do sleep 1; i=$((i + 1)); done
    [ "$(count "$1")" -ge "$2" ]
}
alive()  { [ -f "$1" ] && kill -0 "$(cat "$1")" 2>/dev/null; }
nwcpd()  { pidof wcpd | wc -w; }

printf 'WCP_USB_WAIT=3\nWCP_STANDBY_GRACE=6\n' > "$D/wcp.conf"
plug
WCP_USB_SYSFS=$USB WCP_SYS_CLASS=$CLS sh "$W/wcp-init" &
INIT=$!

wait_for "access point up" 1 20 && ok "first bring-up" || bad "first bring-up"
sleep 2
[ "$(nwcpd)" = 1 ] && ok "one wcpd running" || bad "wcpd count $(nwcpd) after first bring-up"
alive "$R/hostapd.pid" && ok "hostapd running" || bad "hostapd not running"

unplug
wait_for "dongle removed" 1 10 && ok "unplug noticed" || bad "unplug not noticed"
sleep 2
[ "$(nwcpd)" = 0 ] && ok "wcpd stopped" || bad "wcpd still running after unplug ($(nwcpd))"
alive "$R/hostapd.pid" && bad "hostapd still running" || ok "hostapd stopped"
alive "$R/udhcpd.pid" && bad "udhcpd still running" || ok "udhcpd stopped"
wait_for "waiting for the dongle" 1 5 && ok "waiting for re-plug" || bad "not waiting for re-plug"

plug
wait_for "access point up" 2 20 && ok "second bring-up" || bad "no second bring-up"
wait_for "sending Bluetooth firmware" 2 1 && ok "Bluetooth firmware sent again" || bad "firmware not sent again"
sleep 2
[ "$(nwcpd)" = 1 ] && ok "exactly one wcpd after re-plug" || bad "wcpd count $(nwcpd) after re-plug"
[ "$(count 'loading 8821cu')" = 1 ] && ok "modules loaded once" || bad "modules loaded $(count 'loading 8821cu') times"
kill -0 "$INIT" 2>/dev/null && ok "wcp-init still running" || bad "wcp-init exited"

# Car off: the radio stays in standby (libwcp-carplay writes "off" to $R/power); access point, DHCP, wcpd and
# Bluetooth stop, the dongle stays. Car on again: all back, with no new plug-in and no module reload.
# A short stop: on again within WCP_STANDBY_GRACE (6 s here) leaves everything up.
echo off > "$R/power"; sleep 3; echo on > "$R/power"
wait_for "kept up" 1 10 && ok "short stop: access point and Bluetooth kept up" || bad "short stop not kept up"
[ "$(count 'radio standby')" = 0 ] && alive "$R/hostapd.pid" && [ "$(nwcpd)" = 1 ] &&
    ok "short stop: nothing stopped" || bad "short stop stopped something"
echo off > "$R/power"
wait_for "radio standby" 1 15 && ok "standby noticed after the grace time" || bad "standby not noticed"
sleep 2
[ "$(nwcpd)" = 0 ] && ok "standby: wcpd stopped" || bad "standby: wcpd still running ($(nwcpd))"
alive "$R/hostapd.pid" && bad "standby: hostapd still running" || ok "standby: access point off"
alive "$R/udhcpd.pid" && bad "standby: udhcpd still running" || ok "standby: DHCP off"
[ "$(count 'waiting for the dongle')" = 1 ] && ok "standby is not taken for an unplug" || bad "standby treated as unplug"
echo on > "$R/power"
wait_for "radio on again" 1 10 && ok "wake noticed" || bad "wake not noticed"
wait_for "access point up" 3 20 && ok "access point back after standby" || bad "no bring-up after standby"
sleep 2
[ "$(nwcpd)" = 1 ] && ok "exactly one wcpd after standby" || bad "wcpd count $(nwcpd) after standby"
[ "$(count 'loading 8821cu')" = 1 ] && ok "modules not reloaded for standby" || bad "modules reloaded"
kill -0 "$INIT" 2>/dev/null && ok "wcp-init still running after standby" || bad "wcp-init exited after standby"

echo "--- wcp.log"; cat "$D/wcp.log"
kill "$INIT" 2>/dev/null; for p in $(pidof wcpd) $(pidof sleep); do kill "$p" 2>/dev/null; done
[ "$fails" = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL ($fails)"; exit 1; }
