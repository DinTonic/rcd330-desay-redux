#!/bin/sh
# Runs the real src/boot/wcp-init and the carplayservice wrapper under busybox sh with every hardware command replaced
# by a stub, and checks: plug-in, unplug and plug-in again (bring-up each time, everything stopped after the unplug,
# exactly one wcpd afterwards); the car's standby (a short stop and flapping kept up, a long one stopped, an unplug and
# a re-plug during it; a new access point secret after a Forget, and the old one kept, with the main run alive, when no
# new one can be made); wcpd exiting (ui-state removed, the restart count); a
# second start of the service while the first main run lives; modules already loaded; and the order of the settings
# files. Needs root paths (/svp, /storage),
# so it runs in a throwaway container; ./build.sh and scripts/quick-build.sh run it so:
#
#   docker run --rm -v "$PWD":/p:ro rcd330-wcp-tools sh /p/tests/test_wcp_init_replug.sh
set -u
P=${1:-/p}
W=/svp/wcp; D=/storage/data/wcp; R=/tmp/run/wcp
F=/tmp/fake; USB=$F/usb; CLS=$F/class
rm -rf /svp "$D" "$R" "$F" /storage/app
mkdir -p "$W/bin" "$W/stock" "$W/wcp.d" /svp/bin "$D" "$R" "$USB" "$CLS/net" "$CLS/bluetooth"
cp "$P/src/boot/wcp-init" "$P/src/boot/wcp.conf" "$W/"
cp "$P/src/boot/carplayservice" /svp/bin/
: > "$W/libwcp-carplay.so"
fails=0
ok()   { echo "ok   $*"; }
bad()  { echo "FAIL $*"; fails=$((fails + 1)); }

stub() { printf '#!/bin/sh\n%s\n' "$2" > "$W/bin/$1"; chmod +x "$W/bin/$1"; }
for c in modprobe iw crda ip udevadm rtk-btfw; do stub "$c" 'exit 0'; done
# insmod lists what it loads where wcp-init looks for loaded modules (WCP_PROC_MODULES), and notes each call.
stub insmod 'm=${1##*/}; echo "${m%.ko} 16384 0 - Live 0x00000000" >> /tmp/fake/modules; echo "${m%.ko}" >> /tmp/fake/insmod.calls'
stub hciconfig 'echo "	ACL MTU: 1021:8  SCO MTU: 255:12"'
stub hostapd 'while [ $# -gt 0 ]; do case $1 in -f) log=$2; shift ;; -P) pid=$2; shift ;; esac; shift; done
sleep 100000 & echo $! > "$pid"; echo "wlan1: AP-ENABLED " >> "$log"'
stub udhcpd 'pid=$(sed -n "s/^pidfile //p" "$1"); cp "$1" /tmp/fake/udhcpd.conf; sleep 100000 & echo $! > "$pid"'
# wcpd writes ui-state as the real one does, and exits (as after a crash) when /tmp/fake/wcpd-exit appears.
stub wcpd 'echo "[wcpd] started"; echo state=connected > /tmp/run/wcp/ui-state; : > /tmp/run/wcp/ui-state.tmp
while [ ! -e /tmp/fake/wcpd-exit ]; do sleep 1; done; rm -f /tmp/fake/wcpd-exit; echo "[wcpd] crashed"; exit 3'
# md5sum passes through, except while /tmp/fake/md5sum-broken exists: then it prints nothing, so no access point secret
# can be made.
stub md5sum '[ -e /tmp/fake/md5sum-broken ] && { cat > /dev/null; exit 1; }
PATH=/sbin:/usr/sbin:/bin:/usr/bin exec md5sum "$@"'
# The stock service at the end of the wrapper: notes whether it was started with the preload.
printf '#!/bin/sh\necho "preload=${LD_PRELOAD:-} enabled=${WCP_ENABLED:-}" >> /tmp/fake/stock.runs\n' > "$W/stock/carplayservice"
chmod +x "$W/stock/carplayservice"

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
lines()  { n=$(grep -c "${2:-.}" "$1" 2>/dev/null); echo "${n:-0}"; }
env_is() { grep -qx "$1" "$R/ap.env" && ok "ap.env: $1" || bad "ap.env: $(grep "^${1%%=*}=" "$R/ap.env"), not $1"; }
# The wrapper, as the radio's service manager starts it; it ends in the stock stub above.
service() { sh /svp/bin/carplayservice --debug-output kmsg </dev/null >/dev/null 2>&1; }

# Settings: the defaults, then wcp.d/*.conf in name order (only *.conf), then the local copy, which wins.
printf 'WCP_NAME="Overlay name"\nWCP_CLUSTER=7\nWCP_AA_PORT=1111\nWCP_APPC_OWNER=aa\n' > "$W/wcp.d/10-first.conf"
printf 'WCP_CLUSTER=8\nWCP_MAX_BOOT_FAILS=2\n' > "$W/wcp.d/20-second.conf"
printf 'WCP_CLUSTER=9\n' > "$W/wcp.d/README"
printf 'WCP_USB_WAIT=3\nWCP_STANDBY_GRACE=6\nWCP_AA_PORT=2222\n' > "$D/wcp.conf"
# cfg80211 loaded already (as by an earlier run this boot): it must not be loaded again.
echo "cfg80211 16384 0 - Live 0x00000000" > "$F/modules"
export WCP_PROC_MODULES=$F/modules WCP_USB_SYSFS=$USB WCP_SYS_CLASS=$CLS
plug
WCP_DAEMON_STABLE_SECS=4 sh "$W/wcp-init" &
INIT=$!

wait_for "access point up" 1 20 && ok "first bring-up" || bad "first bring-up"
sleep 2
[ "$(nwcpd)" = 1 ] && ok "one wcpd running" || bad "wcpd count $(nwcpd) after first bring-up"
alive "$R/hostapd.pid" && ok "hostapd running" || bad "hostapd not running"
[ "$(cat "$R/init.pid" 2>/dev/null)" = "$INIT" ] && ok "init.pid names the main run" || bad "init.pid $(cat "$R/init.pid" 2>/dev/null), not $INIT"
env_is "WCP_NAME=Overlay name"
env_is "WCP_CLUSTER=8"
env_is "WCP_AA_PORT=2222"
env_is "WCP_PAIR_AT_START=0"
grep -qx "max_leases 11" "$F/udhcpd.conf" && grep -qx "opt lease 3600" "$F/udhcpd.conf" &&
    ok "DHCP: 11 leases of an hour" || bad "DHCP settings: $(grep -E 'max_leases|lease ' "$F/udhcpd.conf" | tr '\n' ' ')"
[ "$(count 'cfg80211 already loaded')" = 1 ] && ! grep -qx cfg80211 "$F/insmod.calls" &&
    ok "a module already loaded is not loaded again" || bad "cfg80211 loaded again"
[ "$(lines "$F/insmod.calls")" = 3 ] && ok "the other three modules loaded" || bad "insmod calls: $(tr '\n' ' ' < "$F/insmod.calls")"
[ -s "$R/ui-state" ] && ok "wcpd wrote ui-state" || bad "no ui-state from wcpd"

# The service started again while this boot's main run lives: logs not rotated, no second main run, init.pid kept.
# The wrapper reads wcp.d too: WCP_MAX_BOOT_FAILS=2 there, so its third start in a row is stock.
service
[ "$(cat "$D/failcount" 2>/dev/null)" = 1 ] && ok "service restart counted" || bad "failcount $(cat "$D/failcount" 2>/dev/null)"
tail -n 1 "$F/stock.runs" | grep -q "preload=$W/libwcp-carplay.so enabled=1" && ok "stock service started with the preload" ||
    bad "stock service started as: $(tail -n 1 "$F/stock.runs")"
[ "$(count 'logs not rotated')" = 1 ] && [ ! -e "$D/wcp.log.1" ] && [ "$(count 'access point up')" = 1 ] &&
    ok "restart: live logs not rotated" || bad "restart: logs rotated"
wait_for "still running; this start leaves it alone" 1 15 && ok "restart: second main run stood down" || bad "restart: no stand-down logged"
sleep 2
[ "$(cat "$R/init.pid" 2>/dev/null)" = "$INIT" ] && ok "restart: init.pid kept" || bad "restart: init.pid now $(cat "$R/init.pid" 2>/dev/null)"
[ "$(count 'dongle 0bda:c820')" = 1 ] && [ "$(count 'access point up')" = 1 ] && [ "$(nwcpd)" = 1 ] &&
    ok "restart: no second bring-up" || bad "restart: second bring-up ($(count 'access point up') access points, $(nwcpd) wcpd)"
[ "$(count 'left to the aa launcher')" -ge 1 ] && ok "App-Connect left to its owner (WCP_APPC_OWNER from wcp.d)" ||
    bad "App-Connect not left to its owner"
service
service
[ "$(cat "$D/failcount" 2>/dev/null)" = 2 ] && tail -n 1 "$F/stock.runs" | grep -q "preload= enabled=$" &&
    ok "wrapper: WCP_MAX_BOOT_FAILS from wcp.d (stock at 2)" || bad "wrapper: failcount $(cat "$D/failcount"), $(tail -n 1 "$F/stock.runs")"
echo "WCP_MAX_BOOT_FAILS=5" >> "$D/wcp.conf"
service
[ "$(cat "$D/failcount" 2>/dev/null)" = 3 ] && tail -n 1 "$F/stock.runs" | grep -q "enabled=1" &&
    ok "wrapper: the local wcp.conf wins over wcp.d" || bad "wrapper: failcount $(cat "$D/failcount"), $(tail -n 1 "$F/stock.runs")"
wait_for "still running; this start leaves it alone" 2 15 && [ ! -e "$D/wcp.log.1" ] && [ "$(nwcpd)" = 1 ] &&
    ok "another restart: still one main run" || bad "another restart: $(nwcpd) wcpd"

# App-Connect, as desay-aa's aa_run.sh calls it: only WCP_CALLER=aa gets past the owner, and WCP_APPC_MD5 replaces the
# SW0317 MD5 (the bind mount itself needs a privileged container: tests/test_appconnect_mount.sh).
A=/storage/app/sv.g5.mib2.appconnect/bin
mkdir -p "$A"; echo "another App-Connect" > "$A/appconnect"; : > "$W/libwcp-appconnect.so"
k=$(count 'left to the aa launcher')
sh "$W/wcp-init" appconnect
[ "$(count 'left to the aa launcher')" = $((k + 1)) ] && ok "appconnect: no WCP_CALLER, left to aa" || bad "appconnect without WCP_CALLER went on"
WCP_CALLER=aa sh "$W/wcp-init" appconnect
[ "$(count 'appconnect: not the SW0317 app')" = 1 ] && ok "appconnect: WCP_CALLER=aa checks the SW0317 MD5" || bad "appconnect: MD5 not checked"
WCP_CALLER=aa WCP_APPC_MD5=$(md5sum "$A/appconnect" | cut -d' ' -f1) sh "$W/wcp-init" appconnect
[ "$(count 'appconnect: not the SW0317 app')" = 1 ] && [ "$(count 'appconnect: mount failed\|appconnect: started')" = 1 ] &&
    ok "appconnect: WCP_APPC_MD5 accepted" || bad "appconnect: WCP_APPC_MD5 not used"
rm -f "$W/libwcp-appconnect.so"

# wcpd exits: ui-state goes with it at once (a stale one is believed by App-Connect and the shim), and wcpd is started
# again. A quick exit counts towards WCP_MAX_DAEMON_RESTARTS; a run of WCP_DAEMON_STABLE_SECS (4 s here) starts the
# count again.
: > "$F/wcpd-exit"
wait_for "wcpd exited (1)" 1 10 && ok "wcpd exit noticed" || bad "wcpd exit not noticed"
[ ! -e "$R/ui-state" ] && [ ! -e "$R/ui-state.tmp" ] && ok "ui-state removed when wcpd exited" || bad "ui-state left after wcpd exited"
wait_for "wcpd] started" 2 10 && ok "wcpd started again" || bad "wcpd not started again"
: > "$F/wcpd-exit"
wait_for "wcpd exited (2)" 1 10 && ok "a quick exit counts" || bad "a quick exit not counted"
wait_for "wcpd] started" 3 10; sleep 5
: > "$F/wcpd-exit"
wait_for "wcpd exited (1)" 2 10 && ok "a long run starts the count again" || bad "count not started again after a long run"
wait_for "wcpd] started" 4 10; sleep 1
[ "$(nwcpd)" = 1 ] && [ -s "$R/ui-state" ] && ok "one wcpd, ui-state back" || bad "after exits: $(nwcpd) wcpd"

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
# Flapping: three stops of 3 s, 9 s in all, each within the grace time: the grace time is per stop, so nothing stops.
k=$(count 'kept up')
for i in 1 2 3; do echo off > "$R/power"; sleep 3; echo on > "$R/power"; sleep 3; done
[ "$(count 'radio standby')" = 0 ] && alive "$R/hostapd.pid" && alive "$R/udhcpd.pid" && [ "$(nwcpd)" = 1 ] &&
    ok "flapping: nothing stopped" || bad "flapping stopped something"
[ "$(count 'kept up')" -ge $((k + 2)) ] && ok "flapping: each stop seen and kept up" || bad "flapping: $(( $(count 'kept up') - k )) stops seen"
echo off > "$R/power"
wait_for "radio standby" 1 15 && ok "standby noticed after the grace time" || bad "standby not noticed"
sleep 2
[ "$(nwcpd)" = 0 ] && ok "standby: wcpd stopped" || bad "standby: wcpd still running ($(nwcpd))"
alive "$R/hostapd.pid" && bad "standby: hostapd still running" || ok "standby: access point off"
alive "$R/udhcpd.pid" && bad "standby: udhcpd still running" || ok "standby: DHCP off"
[ "$(count 'waiting for the dongle')" = 1 ] && ok "standby is not taken for an unplug" || bad "standby treated as unplug"
# A phone was forgotten meanwhile (wcpd writes ap.renew): the bring-up after the standby gives the access point a new
# name and password, and hands them to wcpd.
old_secret=$(cat "$D/ap.secret"); : > "$D/ap.renew"
echo on > "$R/power"
wait_for "radio on again; bringing" 1 10 && ok "wake noticed" || bad "wake not noticed"
wait_for "access point up" 3 20 && ok "access point back after standby" || bad "no bring-up after standby"
sleep 2
. "$D/ap.secret"
[ ! -e "$D/ap.renew" ] && [ "$(cat "$D/ap.secret")" != "$old_secret" ] && [ ${#WCP_PSK} = 32 ] &&
    ok "after a Forget: a new access point name and password" || bad "access point secret not renewed"
grep -qx "WCP_PSK=$WCP_PSK" "$R/ap.env" && grep -qx "ssid=$WCP_SSID" "$R/hostapd.conf" &&
    ok "the new ones in ap.env and hostapd.conf" || bad "the new secret not used"
[ "$(nwcpd)" = 1 ] && ok "exactly one wcpd after standby" || bad "wcpd count $(nwcpd) after standby"
[ "$(count 'loading 8821cu')" = 1 ] && ok "modules not reloaded for standby" || bad "modules reloaded"
kill -0 "$INIT" 2>/dev/null && ok "wcp-init still running after standby" || bad "wcp-init exited after standby"

# Unplugged during standby: taken as an unplug. Plugged in again while still in standby: nothing starts until the
# radio is on.
echo off > "$R/power"
wait_for "radio standby" 2 15 && ok "second standby noticed" || bad "second standby not noticed"
sleep 1
unplug
wait_for "dongle removed" 2 10 && wait_for "waiting for the dongle" 2 5 && ok "unplug during standby noticed" ||
    bad "unplug during standby not noticed"
[ "$(nwcpd)" = 0 ] && ! alive "$R/hostapd.pid" && ! alive "$R/udhcpd.pid" && ok "unplug during standby: all off" ||
    bad "unplug during standby: something running"
plug
wait_for "plugged in during standby" 1 10 && ok "re-plug during standby noticed" || bad "re-plug during standby not noticed"
sleep 3
[ "$(count 'access point up')" = 3 ] && [ "$(nwcpd)" = 0 ] && ok "re-plug during standby: nothing started" ||
    bad "re-plug during standby: brought up ($(count 'access point up'), $(nwcpd) wcpd)"
# A phone forgotten again, and this time no new secret can be made (md5sum broken): the bring-up keeps the old access
# point name and password, hands them to wcpd, and the main run carries on. ap.renew stays for the next bring-up.
old_secret=$(cat "$D/ap.secret"); : > "$D/ap.renew"; : > "$F/md5sum-broken"
echo on > "$R/power"
wait_for "access point up" 4 20 && ok "radio on: brought up" || bad "radio on: no bring-up"
sleep 2
[ "$(nwcpd)" = 1 ] && [ "$(count 'loading 8821cu')" = 1 ] && ok "radio on: one wcpd, modules not reloaded" ||
    bad "radio on: $(nwcpd) wcpd, 8821cu loaded $(count 'loading 8821cu') times"
[ "$(count 'no new access point name and password could be made; the old ones kept')" = 1 ] &&
    ok "a failed renewal is logged" || bad "a failed renewal not logged"
[ "$(cat "$D/ap.secret")" = "$old_secret" ] && [ -e "$D/ap.renew" ] && [ ! -e "$D/ap.secret.new" ] &&
    ok "a failed renewal keeps the old secret, and ap.renew for the next bring-up" ||
    bad "a failed renewal: ap.secret $( [ "$(cat "$D/ap.secret" 2>/dev/null)" = "$old_secret" ] && echo kept || echo changed), ap.renew $( [ -e "$D/ap.renew" ] && echo kept || echo gone)"
( . "$D/ap.secret"; grep -qx "WCP_PSK=$WCP_PSK" "$R/ap.env" && grep -qx "ssid=$WCP_SSID" "$R/hostapd.conf" ) &&
    ok "a failed renewal: the old ones in ap.env and hostapd.conf" || bad "a failed renewal: the old secret not used"
kill -0 "$INIT" 2>/dev/null && [ "$(count 'stopping:')" = 0 ] && ok "a failed renewal: the main run carries on" ||
    bad "a failed renewal ended the main run"
rm -f "$F/md5sum-broken"

# The main run gone (everything it started too), modules still loaded: the next main run claims init.pid and skips
# every module.
kill "$INIT"; kill "$(cat "$R/wcpd-loop.pid")"; sleep 1
for p in $(pidof wcpd); do kill "$p"; done; kill "$(cat "$R/hostapd.pid")" "$(cat "$R/udhcpd.pid")"; sleep 1
sh "$W/wcp-init" &
INIT2=$!
wait_for "access point up" 5 20 && ok "new main run: brought up" || bad "new main run: no bring-up"
sleep 2
[ "$(cat "$R/init.pid" 2>/dev/null)" = "$INIT2" ] && ok "new main run: init.pid claimed" || bad "new main run: init.pid $(cat "$R/init.pid")"
[ "$(count 'already loaded')" = 5 ] && [ "$(lines "$F/insmod.calls")" = 3 ] && ok "new main run: no module loaded again" ||
    bad "new main run: $(count 'already loaded') skipped, $(lines "$F/insmod.calls") insmod calls"
[ "$(nwcpd)" = 1 ] && ok "new main run: one wcpd" || bad "new main run: $(nwcpd) wcpd"
[ ! -e "$D/ap.renew" ] && [ "$(cat "$D/ap.secret")" != "$old_secret" ] &&
    [ "$(count 'a phone was forgotten: new access point name and password')" = 2 ] &&
    ok "the failed renewal is done at the next bring-up" || bad "the failed renewal not tried again"

kill "$INIT2" "$(cat "$R/wcpd-loop.pid")" 2>/dev/null
for p in $(pidof wcpd); do kill "$p" 2>/dev/null; done
sleep 1

# The card watcher (started with the first main run) and a card with a wcp-logs folder. Each copy to a real card
# remounts it, and the card's driver logs each remount: here dmesg prints a new last line at every call. A copy is
# counted by state()'s `iw dev`. The first copy comes at once (a new card); then, with nothing else changing, at most
# the minute's copy in 32 s: a new kernel line alone is no reason to copy (car, 14 December 2026: a copy every 13 s).
stub dmesg 'read -r k < /tmp/fake/kmsg.n 2>/dev/null || k=0; k=$((k + 1)); echo "$k" > /tmp/fake/kmsg.n
echo "[$k.0] tfat error (device mmcblk1p1, pid $k): exfat_fsck_start(): Cannot re-start online fsck"'
stub iw '[ "$*" = dev ] && echo copy >> /tmp/fake/copies; exit 0'
mkdir -p /media/sdcard0/wcp-logs
i=0; while [ "$(lines "$F/copies")" -lt 1 ] && [ "$i" -lt 15 ]; do sleep 1; i=$((i + 1)); done
[ "$(lines "$F/copies")" -ge 1 ] && [ -e /media/sdcard0/wcp-logs/usb.txt ] && ok "cards: a new card gets the logs at once" ||
    bad "cards: no copy to a new card in 15 s"
sleep 3; : > "$F/copies"; sleep 32
[ "$(lines "$F/copies")" -le 1 ] && ok "cards: a new kernel line alone brings no copy ($(lines "$F/copies") in 32 s)" ||
    bad "cards: $(lines "$F/copies") copies in 32 s with only the kernel's log changing"
# From 15 December 2026 (docs/how-it-works.md, "The helpers and the CPU"): logs go to the card when it is put in, when
# the phone stops projecting and at standby, never during a session, and not merely because they changed.
p=$(cat "$R/cards.pid")
read -r _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ nice _ < "/proc/$p/stat" # the 19th field
[ "$nice" = 19 ] && ok "cards: the watcher runs at the lowest priority (nice 19)" || bad "cards: the watcher's nice is $nice, not 19"
: > "$F/copies"; echo "[1.0] [test] a line" >> "$D/wcp.log"; sleep 14
[ "$(lines "$F/copies")" = 0 ] && ok "cards: a changed log alone brings no copy (0 in 14 s)" ||
    bad "cards: $(lines "$F/copies") copies in 14 s with only wcp.log changing"
echo "$$ 1 wireless" > "$R/projecting"; sleep 4; echo "[2.0] [test] during the session" >> "$D/wcp.log"; sleep 6
[ "$(lines "$F/copies")" = 0 ] && ok "cards: none while a phone projects" || bad "cards: $(lines "$F/copies") copies while a phone projects"
echo "$$ 0 wireless" > "$R/projecting"
i=0; while [ "$(lines "$F/copies")" -lt 1 ] && [ "$i" -lt 10 ]; do sleep 1; i=$((i + 1)); done
sleep 2
[ "$(lines "$F/copies")" = 1 ] && grep -q 'during the session' /media/sdcard0/wcp-logs/wcp.log &&
    grep -q 'logs copied to /media/sdcard0 (the phone stopped projecting)' /media/sdcard0/wcp-logs/wcp.log &&
    ok "cards: one copy when the phone stops projecting, with the session's lines" ||
    bad "cards: $(lines "$F/copies") copies after the phone stopped projecting"
echo "999999 1 wireless" > "$R/projecting"; : > "$F/copies"; echo on > "$R/power"; sleep 4; echo off > "$R/power"
i=0; while [ "$(lines "$F/copies")" -lt 1 ] && [ "$i" -lt 10 ]; do sleep 1; i=$((i + 1)); done
echo on > "$R/power"
[ "$(lines "$F/copies")" = 1 ] && grep -q 'logs copied to /media/sdcard0 (standby)' /media/sdcard0/wcp-logs/wcp.log &&
    ok "cards: one copy at standby (a dead writer's 1 counts for nothing)" || bad "cards: $(lines "$F/copies") copies at standby"
rm -f "$R/projecting"
# Settings from a card: only WCP_MAX_FPS, WCP_AUDIO_BUFFER_MS and WCP_PROMPT_BUFFER_MS, as whole numbers, into card.conf.
mkdir -p /media/sdcard1
printf '# for the next drive\r\nWCP_MAX_FPS=30\r\nWCP_SSH=0\nWCP_AUDIO_BUFFER_MS="400"   # more\nWCP_MAX_FPS=abc\nWCP_PROMPT_BUFFER_MS=0\n' > /media/sdcard1/wcp.conf
i=0; while [ ! -s "$D/card.conf" ] && [ "$i" -lt 8 ]; do sleep 1; i=$((i + 1)); done
[ "$(cat "$D/card.conf" 2>/dev/null)" = "$(printf 'WCP_MAX_FPS=30\nWCP_AUDIO_BUFFER_MS=400\nWCP_PROMPT_BUFFER_MS=0')" ] &&
    grep -q 'card settings from /media/sdcard1/wcp.conf: WCP_MAX_FPS=30 WCP_AUDIO_BUFFER_MS=400 WCP_PROMPT_BUFFER_MS=0' "$D/wcp.log" &&
    grep -q 'card settings: /media/sdcard1/wcp.conf: WCP_SSH WCP_MAX_FPS left out' "$D/wcp.log" &&
    ok "cards: a card's wcp.conf gives the allowed settings, the rest noted" || { bad "cards: card.conf is wrong"; cat "$D/card.conf"; }
rm -rf /media/sdcard1; sleep 3; mkdir -p /media/sdcard1; echo "# nothing" > /media/sdcard1/wcp.conf
i=0; while [ -e "$D/card.conf" ] && [ "$i" -lt 8 ]; do sleep 1; i=$((i + 1)); done
[ ! -e "$D/card.conf" ] && ok "cards: a card's wcp.conf without them clears them" || bad "cards: card.conf stays"
rm -rf /media/sdcard0 /media/sdcard1

# wcp-car: one loop per boot (wcp-init car, as the card watcher starts it), every WCP_ setting in its environment
# (the local copy's too), again after an exit, and none with wcp-off.
stub wcp-car 'echo $$ >> /tmp/fake/car.runs; env | grep "^WCP_" > /tmp/fake/car.env
while [ ! -e /tmp/fake/car-exit ]; do sleep 1; done; rm -f /tmp/fake/car-exit; exit 3'
nruns() { lines "$F/car.runs"; }
sh "$W/wcp-init" car </dev/null >/dev/null 2>&1 &
i=0; while [ "$(nruns)" -lt 1 ] && [ "$i" -lt 10 ]; do sleep 1; i=$((i + 1)); done
[ "$(nruns)" = 1 ] && ok "car: wcp-car started" || bad "car: wcp-car started $(nruns) times"
grep -qx 'WCP_AA_PORT=2222' "$F/car.env" && grep -qx 'WCP_CAR=1' "$F/car.env" && grep -q '^WCP_NAME=' "$F/car.env" &&
    ok "car: the WCP_ settings in its environment, the local copy's included" || { bad "car: its environment"; cat "$F/car.env"; }
sh "$W/wcp-init" car </dev/null >/dev/null 2>&1; sleep 2
[ "$(nruns)" = 1 ] && [ "$(pidof wcp-car | wc -w)" -le 1 ] && ok "car: a second start while the loop lives starts nothing" ||
    bad "car: a second start made $(nruns) runs"
: > "$F/car-exit"
i=0; while [ "$(nruns)" -lt 2 ] && [ "$i" -lt 15 ]; do sleep 1; i=$((i + 1)); done
[ "$(nruns)" = 2 ] && grep -q 'wcp-car exited (1) with status 3' "$D/wcp.log" && ok "car: started again after an exit, noted" ||
    bad "car: $(nruns) runs after an exit"
kill "$(cat "$R/car.pid")" 2>/dev/null; for p in $(pidof wcp-car); do kill "$p" 2>/dev/null; done; rm -f "$R/car.pid" "$F/car.runs"
: > "$D/wcp-off"; sh "$W/wcp-init" car </dev/null >/dev/null 2>&1; sleep 1
[ "$(nruns)" = 0 ] && ok "car: none with wcp-off" || bad "car: wcp-car ran with wcp-off"
# The card watcher starts the loop within a minute when none runs (wcp-off gone while the radio runs), and only one.
rm -f "$D/wcp-off"
i=0; while [ "$(nruns)" -lt 1 ] && [ "$i" -lt 70 ]; do sleep 1; i=$((i + 1)); done
sleep 2
[ "$(nruns)" = 1 ] && alive "$R/car.pid" && ok "car: the card watcher started the loop again ($i s)" ||
    bad "car: $(nruns) runs from the card watcher in $i s"
# Raising a priority again needs CAP_SYS_NICE, which root has on the radio but a plain container does not.
if sh -c 'renice 19 -p $$ && renice 0 -p $$' >/dev/null 2>&1; then
    nice=$(cut -d' ' -f19 "/proc/$(cat "$R/car.pid")/stat" 2>/dev/null)
    [ "$nice" = 0 ] && ok "car: the loop runs at normal priority, not the watcher's" || bad "car: the loop's nice is $nice, not 0"
else
    echo "skip car: the loop's priority (this container cannot raise a priority: no CAP_SYS_NICE)"
fi
kill "$(cat "$R/car.pid")" 2>/dev/null; for p in $(pidof wcp-car); do kill "$p" 2>/dev/null; done

kill "$(cat "$R/cards.pid")" 2>/dev/null
for p in $(pidof wcpd) $(pidof sleep); do kill "$p" 2>/dev/null; done
[ "$fails" = 0 ] && { echo "RESULT PASS"; exit 0; }
echo "--- wcp.log"; cat "$D/wcp.log"
echo "RESULT FAIL ($fails)"; exit 1
