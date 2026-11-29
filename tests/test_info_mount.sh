#!/bin/sh
# Runs "wcp-init info" (src/boot/wcp-init, info_mount) under busybox sh and checks the RAM copy of the Settings app's
# bin folder, the patched program, the bind mount, the start-up fallbacks and the card switches (docs/how-it-works.md). Needs mount --bind, root paths
# and the SW0317 Settings app from your own firmware (it is only copied and hashed, never run):
#
#   docker run --rm --privileged -v "$PWD":/p:ro -v /path/to/extracted/apps/sv.g5.mib2.setting:/setting:ro \
#       rcd330-wcp-tools sh /p/tests/test_info_mount.sh
set -u
P=${1:-/p}; SRC=${2:-/setting}
W=/svp/wcp; D=/storage/data/wcp; R=/tmp/run/wcp
A=/storage/app/sv.g5.mib2.setting/bin; T=$R/setting-bin
fails=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
[ -f "$SRC/bin/setting" ] || { echo "SW0317 Settings app not found in $SRC"; exit 2; }

reset() {
    while grep -q " $A " /proc/mounts; do umount "$A"; done
    rm -rf "$W" "$D" "$R" /storage/app /media/sdcard0; mkdir -p "$W/bin" "$D" "$R" "$A"
    cp "$P/src/boot/wcp-init" "$P/src/boot/wcp.conf" "$W/"
    : > "$W/libwcp-info.so"
    cp "$SRC"/bin/* "$A"/
}
init() { sh "$W/wcp-init" info; }
mounts() { grep -c " $A " /proc/mounts; }
at() { dd if="$A/setting" bs=1 skip=34839 count=23 2>/dev/null; }

reset; init
[ "$(mounts)" = 1 ] && ok "on by default: bin folder mounted from RAM" || bad "mounts: $(mounts)"
[ "$(md5sum "$A/setting" | cut -d' ' -f1)" = 1a6082b8934c26af2bf35bc93264ff09 ] && ok "program patched as expected" || bad "patched md5 $(md5sum "$A/setting")"
[ "$(at)" = /svp/wcp/libwcp-info.so ] && ok "first needed library is ours" || bad "at 34839: $(at)"
head -c 4 "$A/setting" | grep -q ELF && ok "no wrapper: bin/setting is the program itself (appmgr's pidof finds it)" || bad "bin/setting is not an ELF"
[ ! -e "$A/setting.stock" ] && ok "no renamed copy" || bad "setting.stock present"
cmp -s "$A/VW_MP2017.kzb.cfg" "$SRC/bin/VW_MP2017.kzb.cfg" && ok "kzb.cfg still there" || bad "kzb.cfg missing or changed"
init
[ "$(mounts)" = 1 ] && ok "a second run mounts nothing more" || bad "mounts after second run: $(mounts)"
umount "$A"
cmp -s "$A/setting" "$SRC/bin/setting" && ok "nothing written to /storage/app" || bad "stock program changed"

reset; : > "$D/wcp-off"; init
[ "$(mounts)" = 0 ] && ok "wcp-off: not mounted" || bad "mounted despite wcp-off"
reset; : > "$D/info-off"; init
[ "$(mounts)" = 0 ] && ok "info-off: not mounted" || bad "mounted despite info-off"
reset; echo 3 > "$D/info-fails"; init
[ "$(mounts)" = 0 ] && ok "three unfinished System information screens: not mounted" || bad "mounted despite the crash counter"
reset; echo 2 > "$D/info-fails"; init
[ "$(mounts)" = 1 ] && ok "two: still mounted" || bad "not mounted at two"
reset; echo 'WCP_INFO=0' > "$D/wcp.conf"; init
[ "$(mounts)" = 0 ] && ok "WCP_INFO=0: not mounted" || bad "mounted although WCP_INFO=0"
reset; echo 'WCP_INFO=0' > "$D/wcp.conf"; : > "$D/info-on"; init
[ "$(mounts)" = 1 ] && ok "info-on wins over WCP_INFO=0" || bad "info-on did not mount"
reset; rm -f "$W/libwcp-info.so"; init
[ "$(mounts)" = 0 ] && ok "no library: not mounted (the program could not start without it)" || bad "mounted without the library"
reset; echo x >> "$A/setting"; init
[ "$(mounts)" = 0 ] && ok "other Settings build: left alone" || bad "mounted over a different build"
grep -q "not the SW0317 Settings app" "$D/wcp.log" && ok "logged why" || bad "no log line for the other build"

# The card switches, through the card watcher (one pass, then stopped).
watch_once() {
    mkdir -p /media/sdcard0; rm -f /media/sdcard0/wcp-*; for f in "$@"; do : > "/media/sdcard0/$f"; done
    rm -f "$R/cards.pid"; sh "$W/wcp-init" cards & pid=$!; sleep 3; kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
}
reset; watch_once wcp-info-off
[ -e "$D/info-off" ] && ok "wcp-info-off card: info-off set" || bad "wcp-info-off card ignored"
echo 3 > "$D/info-fails"; watch_once wcp-info-on
[ ! -e "$D/info-off" ] && [ "$(cat "$D/info-fails")" = 0 ] && ok "wcp-info-on card: back on, counter cleared" || bad "wcp-info-on card ignored"
watch_once wcp-info-off wcp-info-on
[ -e "$D/info-off" ] && ok "off wins over on on the same card" || bad "on won over off"

reset
while grep -q " $A " /proc/mounts; do umount "$A"; done
rm -rf /media/sdcard0
echo "RESULT $([ $fails = 0 ] && echo PASS || echo "FAIL ($fails)")"
exit $((fails != 0))
