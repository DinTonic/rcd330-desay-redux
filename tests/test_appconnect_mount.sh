#!/bin/sh
# Runs "wcp-init appconnect" (src/boot/wcp-init, appconnect_mount) under busybox sh and checks the RAM copy of
# App-Connect's bin folder, the bind mount and the wrapper's fallbacks (docs/how-it-works.md). Needs mount --bind, root
# paths and the SW0317 appconnect from your own firmware (it is only copied and hashed, never run):
#
#   docker run --rm --privileged -v "$PWD":/p:ro -v /path/to/extracted/apps/sv.g5.mib2.appconnect-1.0.0:/appc:ro \
#       rcd330-wcp-tools sh /p/tests/test_appconnect_mount.sh
set -u
P=${1:-/p}; SRC=${2:-/appc}
W=/svp/wcp; D=/storage/data/wcp; R=/tmp/run/wcp
A=/storage/app/sv.g5.mib2.appconnect/bin; T=$R/appconnect-bin
fails=0
ok()  { echo "ok   $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
[ -f "$SRC/bin/appconnect" ] || { echo "SW0317 appconnect not found in $SRC"; exit 2; }

reset() {
    while grep -q " $A " /proc/mounts; do umount "$A"; done
    rm -rf "$W" "$D" "$R" /storage/app; mkdir -p "$W/bin" "$D" "$R" "$A"
    cp "$P/src/boot/wcp-init" "$P/src/boot/wcp.conf" "$W/"
    : > "$W/libwcp-appconnect.so"
    : > "$D/appconnect-on"   # turned on as by a wcp-appconnect-on card (off by default)
    cp "$SRC"/bin/* "$A"/
}
init() { sh "$W/wcp-init" appconnect; }
mounts() { grep -c " $A " /proc/mounts; }
# Run the wrapper with a stand-in for the stock program that reports what it was given.
run() {
    printf '#!/bin/sh\necho "exe=$0"\necho "args=$*"\necho "preload=$LD_PRELOAD"\necho "dongle=$WCP_DONGLE_NAMES"\necho "add=$WCP_UI_ADD_PHONE"\necho "idle=$WCP_UI_IDLE"\n' > "$T/appconnect.stock"
    chmod +x "$T/appconnect.stock"
    LD_PRELOAD=/usr/lib/preloadable_libiconv.so "$A/appconnect" "$@"
}

reset; init
[ "$(mounts)" = 1 ] && ok "bin folder mounted from RAM" || bad "mounts: $(mounts)"
head -1 "$A/appconnect" | grep -q '^#!/bin/sh' && ok "appconnect is the wrapper" || bad "appconnect is not the wrapper"
cmp -s "$A/appconnect.stock" "$SRC/bin/appconnect" && ok "stock program kept byte for byte" || bad "stock copy differs"
for f in lrz VW_MP2017.kzb vw_mp2017.kzb.cfg; do
    cmp -s "$A/$f" "$SRC/bin/$f" && ok "$f still there" || bad "$f missing or changed"
done
cmp -s /storage/app/sv.g5.mib2.appconnect/bin/appconnect.stock "$SRC/bin/appconnect" && ok "nothing written to /storage/app" || true
out=$(run --mode x)
echo "$out" | grep -q "^preload=$W/libwcp-appconnect.so:/usr/lib/preloadable_libiconv.so$" &&
    ok "started with the preload first, the radio's own kept" || bad "preload: $out"
echo "$out" | grep -q '^args=--mode x$' && ok "arguments passed on" || bad "args: $out"
# Kanzi finds ../res/VW_MP2017.kzb from the program's folder, so it must be started from the stock folder.
echo "$out" | grep -q "^exe=$A/appconnect.stock$" && ok "started from the stock folder" || bad "started as: $out"
echo "$out" | grep -q '^dongle=Realtek$' && ok "dongle name passed" || bad "dongle: $out"
echo "$out" | grep -q '^add=+ Add phone$' && echo "$out" | grep -q '^idle=CarPlay$' && ok "labels passed" || bad "labels: $out"
[ -z "$(pidof appconnect)" ] && ok "nothing left named appconnect" || bad "processes named appconnect: $(pidof appconnect)"
[ "$(cat "$D/appconnect-fails")" = 1 ] && ok "start counted" || bad "fail count $(cat "$D/appconnect-fails")"

init
[ "$(mounts)" = 1 ] && ok "a second run mounts nothing more" || bad "mounts after second run: $(mounts)"

: > "$D/wcp-off"
run | grep -q '^preload=/usr/lib/preloadable_libiconv.so$' && ok "wcp-off: stock app" || bad "wcp-off still preloads"
rm -f "$D/wcp-off"
: > "$D/appconnect-off"
run | grep -q '^preload=/usr/lib/preloadable_libiconv.so$' && ok "appconnect-off: stock app" || bad "appconnect-off still preloads"
rm -f "$D/appconnect-off"
echo 3 > "$D/appconnect-fails"
run | grep -q '^preload=/usr/lib/preloadable_libiconv.so$' && ok "three short starts: stock app" || bad "crash fallback missing"
echo 0 > "$D/appconnect-fails"
rm -f "$W/libwcp-appconnect.so"
run | grep -q '^preload=/usr/lib/preloadable_libiconv.so$' && ok "library gone: stock app" || bad "missing library still preloaded"

reset; : > "$D/wcp-off"; init
[ "$(mounts)" = 0 ] && ok "wcp-off at start: not mounted" || bad "mounted despite wcp-off"
reset; : > "$D/appconnect-off"; init
[ "$(mounts)" = 0 ] && ok "appconnect-off at start: not mounted" || bad "mounted despite appconnect-off"
# wcp.conf ships WCP_APPCONNECT=1 (on by default); with it 0 and no appconnect-on, nothing is mounted.
reset; rm -f "$D/appconnect-on"; sed -i "s/^WCP_APPCONNECT=1/WCP_APPCONNECT=0/" "$W/wcp.conf"; init
[ "$(mounts)" = 0 ] && ok "WCP_APPCONNECT=0: not mounted" || bad "mounted although turned off"
reset; rm -f "$D/appconnect-on"; echo 'WCP_APPCONNECT=1' > "$D/wcp.conf"; init
[ "$(mounts)" = 1 ] && ok "WCP_APPCONNECT=1: mounted" || bad "WCP_APPCONNECT=1 did not mount"
reset; rm -f "$W/libwcp-appconnect.so"; init
[ "$(mounts)" = 0 ] && ok "no library: not mounted" || bad "mounted without the library"
reset; echo x >> "$A/appconnect"; init
[ "$(mounts)" = 0 ] && ok "other appconnect build: left alone" || bad "mounted over a different build"
grep -q "not the SW0317 app" "$D/wcp.log" && ok "logged why" || bad "no log line for the other build"

reset
while grep -q " $A " /proc/mounts; do umount "$A"; done
echo "RESULT $([ $fails = 0 ] && echo PASS || echo "FAIL ($fails)")"
exit $((fails != 0))
