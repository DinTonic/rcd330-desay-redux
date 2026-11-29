#!/bin/sh
# Runs "wcp-init radio" (src/boot/wcp-init, radio_mount) under busybox sh and checks the RAM copy of the radio app's
# bin folder, the patched program, the bind mount, the start-up fallbacks and the card switches (docs/radio-stations.md). Needs mount --bind, root paths
# and the SW0317 radio app from your own firmware (it is only copied and hashed, never run):
#
#   docker run --rm --privileged -v "$PWD":/p:ro -v /path/to/extracted/apps/sv.g5.mib2.radio-1.0.0:/radio:ro \
#       rcd330-wcp-tools sh /p/tests/test_radio_mount.sh
set -u
P=${1:-/p}; SRC=${2:-/radio}
W=/svp/wcp; D=/storage/data/wcp; R=/tmp/run/wcp
A=/storage/app/sv.g5.mib2.radio/bin; T=$R/radio-bin
fails=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
[ -f "$SRC/bin/radio" ] || { echo "SW0317 radio app not found in $SRC"; exit 2; }

reset() {
    while grep -q " $A " /proc/mounts; do umount "$A"; done
    rm -rf "$W" "$D" "$R" /storage/app /media/sdcard0; mkdir -p "$W/bin" "$D" "$R" "$A"
    cp "$P/src/boot/wcp-init" "$P/src/boot/wcp.conf" "$W/"
    : > "$W/libwcp-radio.so"
    cp "$SRC"/bin/* "$A"/
}
init() { sh "$W/wcp-init" radio; }
mounts() { grep -c " $A " /proc/mounts; }
at() { dd if="$A/radio" bs=1 skip=21873 count=24 2>/dev/null; }

reset; init
[ "$(mounts)" = 1 ] && ok "on by default: bin folder mounted from RAM" || bad "mounts: $(mounts)"
[ "$(md5sum "$A/radio" | cut -d' ' -f1)" = 85e04894c8eb1cfeb2676c91061a70a7 ] && ok "program patched as expected" || bad "patched md5 $(md5sum "$A/radio")"
[ "$(at)" = /svp/wcp/libwcp-radio.so ] && ok "first needed library is ours" || bad "at 0x5571: $(at)"
head -c 4 "$A/radio" | grep -q ELF && ok "no wrapper: bin/radio is the program itself (appmgr's pidof finds it)" || bad "bin/radio is not an ELF"
[ ! -e "$A/radio.stock" ] && ok "no renamed copy" || bad "radio.stock present"
cmp -s "$A/VW_MP2017.kzb.cfg" "$SRC/bin/VW_MP2017.kzb.cfg" && ok "kzb.cfg still there" || bad "kzb.cfg missing or changed"
init
[ "$(mounts)" = 1 ] && ok "a second run mounts nothing more" || bad "mounts after second run: $(mounts)"
umount "$A"
cmp -s "$A/radio" "$SRC/bin/radio" && ok "nothing written to /storage/app" || bad "stock program changed"

reset; : > "$D/wcp-off"; init
[ "$(mounts)" = 0 ] && ok "wcp-off: not mounted" || bad "mounted despite wcp-off"
reset; : > "$D/radio-off"; init
[ "$(mounts)" = 0 ] && ok "radio-off: not mounted" || bad "mounted despite radio-off"
reset; echo 3 > "$D/radio-fails"; init
[ "$(mounts)" = 0 ] && ok "three starts whose UI never ran: not mounted" || bad "mounted despite the crash counter"
reset; echo 2 > "$D/radio-fails"; init
[ "$(mounts)" = 1 ] && ok "two: still mounted" || bad "not mounted at two"
reset; echo 'WCP_RADIO=0' > "$D/wcp.conf"; init
[ "$(mounts)" = 0 ] && ok "WCP_RADIO=0: not mounted" || bad "mounted although WCP_RADIO=0"
reset; echo 'WCP_RADIO=0' > "$D/wcp.conf"; : > "$D/radio-on"; init
[ "$(mounts)" = 1 ] && ok "radio-on wins over WCP_RADIO=0" || bad "radio-on did not mount"
reset; rm -f "$W/libwcp-radio.so"; init
[ "$(mounts)" = 0 ] && ok "no library: not mounted (the program could not start without it)" || bad "mounted without the library"
reset; echo x >> "$A/radio"; init
[ "$(mounts)" = 0 ] && ok "other radio build: left alone" || bad "mounted over a different build"
grep -q "not the SW0317 app" "$D/wcp.log" && ok "logged why" || bad "no log line for the other build"

# The card switches, through the card watcher (one pass, then stopped).
watch_once() {
    mkdir -p /media/sdcard0; rm -f /media/sdcard0/wcp-*; for f in "$@"; do : > "/media/sdcard0/$f"; done
    rm -f "$R/cards.pid"; sh "$W/wcp-init" cards & pid=$!; sleep 3; kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
}
reset; watch_once wcp-radio-off
[ -e "$D/radio-off" ] && ok "wcp-radio-off card: radio-off set" || bad "wcp-radio-off card ignored"
echo 3 > "$D/radio-fails"; watch_once wcp-radio-on
[ ! -e "$D/radio-off" ] && [ "$(cat "$D/radio-fails")" = 0 ] && ok "wcp-radio-on card: back on, counter cleared" || bad "wcp-radio-on card ignored"
watch_once wcp-radio-off wcp-radio-on
[ -e "$D/radio-off" ] && ok "off wins over on on the same card" || bad "on won over off"

reset
while grep -q " $A " /proc/mounts; do umount "$A"; done
rm -rf /media/sdcard0
echo "RESULT $([ $fails = 0 ] && echo PASS || echo "FAIL ($fails)")"
exit $((fails != 0))
