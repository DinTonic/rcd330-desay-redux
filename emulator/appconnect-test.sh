#!/bin/bash
# Docker emulator (emulator/start.sh) only: App-Connect with libwcp-appconnect.so and a stand-in for wcpd, so the
# phone name, the Phones button, its icon and its pop-up can be tried with no dongle or iPhone (docs/how-it-works.md).
# The dra7/QEMU version is vw-rcd330-desay-b-version-qemu/fake-phone.sh; this one is much faster to iterate with.
#
#   appconnect-test.sh on        preload + res from out/payload, two fake paired phones, App-Connect (re)started
#   appconnect-test.sh idle | connecting | connected
#                                the ui-state wcpd would write (the first phone in use for connecting/connected)
#   appconnect-test.sh gone      no ui-state, as when wcpd is not running
#   appconnect-test.sh shot FILE screenshot of the emulator screen (800x480) to FILE on the Mac
#   appconnect-test.sh tap X Y   a tap at screen X,Y (as the radio's touch screen would)
#   appconnect-test.sh log       the preload's log (appconnect.log)
#   appconnect-test.sh off       stock App-Connect again; the fake files removed
#
# Nothing here exists on a radio: on the car wcp-init makes the RAM copy and wrapper (src/boot/wcp-init).
# ui.sock is not served: a tap on a phone row logs `wcpd "select ..." -> no answer`, which shows the tap got through.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot
A=$S/storage/app/sv.g5.mib2.appconnect/bin
D=$S/storage/data/wcp; R=$S/tmp/run/wcp
A1=0C:DB:EA:F0:BE:C3 N1="Test iPhone 15"
A2=4A:11:22:33:44:55 N2="Second iPhone"
x() { docker exec -i "$C" bash -c "$1"; }
x true 2>/dev/null || { echo "start the emulator first: emulator/start.sh"; exit 2; }

restart() {
    # appmgr (app-run) starts it again when it is not running; in the foreground, as docker exec ends its jobs.
    x "pkill -9 -f '[s]v.g5.mib2.appconnect/bin/appconnect'; sleep 2
       timeout 60 $B/scripts/chroot.sh /opt/mib2/app.sh 154 >/dev/null 2>&1"
    sleep "${WAIT:-20}"
}

state() { # state [current address]
    local t
    t="state=$1"$'\n'
    [ -n "${2:-}" ] && t+="addr=$2"$'\n'"name=$N1"$'\n'
    t+="last=$N1"$'\n'"phone=$A1|$([ -n "${2:-}" ] && echo 1 || echo 0)|$N1"$'\n'"phone=$A2|0|$N2"$'\n'
    printf '%s' "$t" | x "mkdir -p $R && cat > $R/ui-state.tmp && mv -f $R/ui-state.tmp $R/ui-state"
}

case ${1:-} in
on)
    P=$ROOT/out/payload/wcp
    [ -f "$P/libwcp-appconnect.so" ] && [ -f "$P/res/wcp-list-N.png" ] || { echo "run ./build.sh first"; exit 2; }
    x "mkdir -p $S/svp/wcp/res $D $R"
    docker cp -q "$P/libwcp-appconnect.so" "$C:$S/svp/wcp/libwcp-appconnect.so"
    for f in "$P"/res/*.png; do docker cp -q "$f" "$C:$S/svp/wcp/res/"; done
    # The wrapper keeps the program in its stock folder, so Kanzi's ../res path resolves (docs/how-it-works.md).
    x "[ -f $A/appconnect.real ] || mv $A/appconnect $A/appconnect.real
       cat > $A/appconnect <<'W'
#!/bin/bash
export LD_PRELOAD=\"/svp/wcp/libwcp-appconnect.so \${LD_PRELOAD:-}\"
exec -a /storage/app/sv.g5.mib2.appconnect/bin/appconnect /storage/app/sv.g5.mib2.appconnect/bin/appconnect.real \"\$@\"
W
       chmod 755 $A/appconnect"
    printf '%s\t2\t-\t%s\n%s\t1\t-\t%s\n' "$A1" "$N1" "$A2" "$N2" | x "cat > $D/phones"
    x ": > $D/appconnect-fake; echo 0 > $D/appconnect-fails; : > $D/appconnect.log"
    state idle
    restart ;;
off)
    x "[ -f $A/appconnect.real ] && mv -f $A/appconnect.real $A/appconnect
       rm -f $D/appconnect-fake $D/phones $R/ui-state"
    restart ;;
idle) state idle ;;
connecting) state connecting "$A1" ;;
connected) state connected "$A1" ;;
gone) x "rm -f $R/ui-state" ;;
shot)
    [ -n "${2:-}" ] || { echo "usage: $0 shot FILE"; exit 2; }
    x "DISPLAY=:1 import -window root /tmp/ac-shot.png" && docker cp -q "$C:/tmp/ac-shot.png" "$2" && echo "$2" ;;
tap)
    [ -n "${3:-}" ] || { echo "usage: $0 tap X Y"; exit 2; }
    # Move there from elsewhere first: a click with no pointer motion is not delivered to the app.
    x "DISPLAY=:1 xdotool mousemove $(( $2 > 400 ? $2 - 37 : $2 + 37 )) $(( $3 > 240 ? $3 - 23 : $3 + 23 )) sleep 0.2 mousemove $2 $3 sleep 0.2 click 1" ;;
log) x "cat $D/appconnect.log" ;;
*) sed -n '2,15p' "$0"; exit 2 ;;
esac
