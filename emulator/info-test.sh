#!/bin/bash
# Docker emulator (emulator/start.sh) only: the Settings app with libwcp-info.so, the "Wireless CarPlay: 330 Air
# <version>" row in Settings > System information (docs/how-it-works.md).
#
#   info-test.sh on             the Settings program patched to load libwcp-info.so (as wcp-init does on the radio),
#                               a version file, Settings restarted
#   info-test.sh version TEXT   the version file's text (an empty TEXT removes the file)
#   info-test.sh restart        the Settings app again (app 41)
#   info-test.sh show           bring Settings to the front
#   info-test.sh shot FILE      screenshot (800x480) to FILE on the Mac
#   info-test.sh tap X Y        a tap at screen X,Y
#   info-test.sh stop           appmgr's stop (appstop.sh) on Settings. Under qemu-user /proc/PID/exe is qemu-arm, so
#                               busybox pidof finds no app here, stock or not; tests/test_info_mount.sh checks the path
#   info-test.sh log            the library's log (info.log) and info-fails
#   info-test.sh off            stock Settings again; the library, version file and logs removed
#
# On the car wcp-init patches a RAM copy and mounts it (src/boot/wcp-init, info_mount).
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot
A=$S/storage/app/sv.g5.mib2.setting/bin
D=$S/storage/data/wcp
LIB=${LIB:-$ROOT/out/payload/wcp/libwcp-info.so} # from scripts/quick-build.sh or ./build.sh
x() { docker exec -i "$C" bash -c "$1"; }
x true 2>/dev/null || { echo "start the emulator first: emulator/start.sh"; exit 2; }

restart() {
    x "pkill -9 -f '[s]v.g5.mib2.setting/bin/setting'; sleep 2
       timeout 60 $B/scripts/chroot.sh /opt/mib2/app.sh 41 >/dev/null 2>&1"
    sleep "${WAIT:-20}"
}

case ${1:-} in
on)
    [ -f "$LIB" ] || LIB=$(find "$ROOT/out" -name libwcp-info.so -print -quit 2>/dev/null)
    [ -f "$LIB" ] || { echo "build first: scripts/quick-build.sh"; exit 2; }
    x "mkdir -p $S/svp/wcp $D"
    docker cp -q "$LIB" "$C:$S/svp/wcp/libwcp-info.so"
    x "printf '%s\n' '${WCP_VERSION:-$(date -u +%Y.%m.%d)}-emu' > $S/svp/wcp/version"
    # As wcp-init does (src/boot/wcp-init, info_mount): the first needed library becomes ours. In place here (the
    # emulator's copy), the stock program kept as setting.orig.
    x "set -e
       [ -f $A/setting.orig ] || cp -p $A/setting $A/setting.orig
       [ \$(md5sum < $A/setting.orig | cut -d' ' -f1) = ef39e20f6e43133fbbd3a2f04044be4b ]
       cp -p $A/setting.orig $A/setting.new
       printf '/svp/wcp/libwcp-info.so\000' | dd of=$A/setting.new bs=1 seek=34839 conv=notrunc 2>/dev/null
       [ \$(md5sum < $A/setting.new | cut -d' ' -f1) = 1a6082b8934c26af2bf35bc93264ff09 ]
       mv -f $A/setting.new $A/setting
       echo 0 > $D/info-fails; : > $D/info.log; rm -f $D/info-off" || { echo "patching the emulator's Settings failed"; exit 1; }
    restart ;;
off)
    x "[ -f $A/setting.orig ] && mv -f $A/setting.orig $A/setting
       rm -f $S/svp/wcp/libwcp-info.so $S/svp/wcp/version $D/info.log $D/info-fails"
    restart ;;
version)
    if [ -n "${2:-}" ]; then printf '%s\n' "$2" | x "cat > $S/svp/wcp/version"; else x "rm -f $S/svp/wcp/version"; fi ;;
stop)
    x "chroot $S /bin/busybox pidof /storage/app/sv.g5.mib2.setting/bin/setting || echo 'pidof: not found'
       chroot $S /bin/sh /svp/etc/appstop.sh /storage/app/sv.g5.mib2.setting/bin/setting; sleep 1
       pgrep -f '[s]v.g5.mib2.setting/bin/setting' >/dev/null && echo 'still running' || echo 'stopped'" ;;
restart) restart ;;
show) x "timeout 30 $B/scripts/chroot.sh /opt/mib2/app.sh 41 >/dev/null 2>&1" ;;
shot)
    [ -n "${2:-}" ] || { echo "usage: $0 shot FILE"; exit 2; }
    x "DISPLAY=:1 import -window root /tmp/info-shot.png" && docker cp -q "$C:/tmp/info-shot.png" "$2" && echo "$2" ;;
tap)
    [ -n "${3:-}" ] || { echo "usage: $0 tap X Y"; exit 2; }
    # Move there from elsewhere first: a click with no pointer motion is not delivered to the app.
    x "DISPLAY=:1 xdotool mousemove $(( $2 > 400 ? $2 - 37 : $2 + 37 )) $(( $3 > 240 ? $3 - 23 : $3 + 23 )) sleep 0.2 mousemove $2 $3 sleep 0.2 click 1" ;;
log) x "cat $D/info.log; echo \"info-fails: \$(cat $D/info-fails 2>/dev/null)\"" ;;
*) sed -n '2,16p' "$0"; exit 2 ;;
esac
