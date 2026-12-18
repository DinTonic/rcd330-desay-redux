#!/bin/bash
# Docker emulator (emulator/start.sh) only: App-Connect with libwcp-appconnect.so and a stand-in for wcpd, so the
# phone name, the Phones button, its icon and its pop-up can be tried with no dongle or iPhone (docs/how-it-works.md).
# The dra7/QEMU version is vw-rcd330-desay-b-version-qemu/fake-phone.sh; this one is much faster to iterate with.
#
#   appconnect-test.sh on        preload + res from out/payload, two fake paired phones, App-Connect (re)started
#   appconnect-test.sh idle | connecting | connected
#                                the ui-state wcpd would write (the first phone in use for connecting/connected)
#   appconnect-test.sh gone      no ui-state, as when wcpd is not running
#   appconnect-test.sh starting [STEP]
#                                no ui-state, and init.pid naming a live process: wcp-init bringing the dongle up, at
#                                STEP (adapter, drivers, bluetooth, wifi, phones; none: the driver disk's moment)
#   appconnect-test.sh ui FILE   FILE as the ui-state (for the Phones screen's pairing, failure and quiet lines)
#   appconnect-test.sh mono      the emulator's CLOCK_MONOTONIC seconds (for visible=)
#   appconnect-test.sh shot FILE screenshot of the emulator screen (800x480) to FILE on the Mac
#   appconnect-test.sh tap X Y   a tap at screen X,Y (as the radio's touch screen would)
#   appconnect-test.sh press X Y FILE
#                                a touch held at X,Y, a screenshot of its pressed look to FILE, then let go (held
#                                that long, a button may take it as a long press, not a tap)
#   appconnect-test.sh log       the preload's log (appconnect.log)
#   appconnect-test.sh toptip tips | boot
#                                toptip started again without GL forwarding, so that it draws the Phones screen's
#                                dialogs as tips (tips; GL-forwarded, it loses its Wayland connection on its first tip),
#                                or with the environment appmgr gave it at boot (boot); its surface parked as appmgr
#                                parks it, and App-Connect started again, as its tip client subscribes to toptip's
#                                events once. Other apps' tip clients keep their subscription to the toptip before:
#                                a full emulator restart (emulator/stop.sh && emulator/start.sh) is the clean way back
#   appconnect-test.sh kill      App-Connect killed (kill -9) and not started again (appmgr does not, here)
#   appconnect-test.sh start     App-Connect started, as when it is opened
#   appconnect-test.sh app ID    app ID to the front, as appmgr brings it: App-Connect left without closing its screen
#                                (151: Media, as its hard key does; 41 Settings; 62 Radio). Hard keys themselves do not
#                                reach the apps here: devicemgr writes them to uinput, which the emulator's shim drops
#   appconnect-test.sh off       stock App-Connect again; the fake files removed (toptip is left as it is)
#
# Nothing here exists on a radio: on the car wcp-init makes the RAM copy and wrapper (src/boot/wcp-init).
# ui.sock is not served: a tap on a phone row logs `wcpd "select ..." -> no answer`, which shows the tap got through.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot
A=$S/storage/app/sv.g5.mib2.appconnect/bin
D=$S/storage/data/wcp; R=$S/tmp/run/wcp
A1=0C:DB:EA:F0:BE:C3 N1="Test iPhone 15"
A2=4A:11:22:33:44:55 N2="Pixel 8"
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
    [ -n "${2:-}" ] && t+="addr=$2"$'\n'"kind=cp"$'\n'"name=$N1"$'\n'
    # each phone's kind (wcpd's ui.rs): the first used for CarPlay, the second for Android Auto
    t+="last=$N1"$'\n'"phone=$A1|$([ -n "${2:-}" ] && echo 1 || echo 0)|cp|$N1"$'\n'"phone=$A2|0|aa|$N2"$'\n'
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
    printf '%s\t2\t-\t%s\tcp\n%s\t1\t-\t%s\taa\n' "$A1" "$N1" "$A2" "$N2" | x "cat > $D/phones"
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
gone) x "rm -f $R/ui-state $R/init.pid" ;;
starting) # the Phones screen's "Starting…": the stored phones until wcpd writes ui-state (src/boot/wcp-init)
    x "rm -f $R/ui-state $R/stage; mkdir -p $R; setsid sleep 900 >/dev/null 2>&1 < /dev/null & echo \$! > $R/init.pid"
    [ -n "${2:-}" ] && x "echo '$2' > $R/stage" ;;
ui) # ui FILE: that file as wcpd's ui-state (the Phones screen's other lines: visible=, pairing=, failed=, quiet=)
    [ -f "${2:-}" ] || { echo "usage: $0 ui FILE"; exit 2; }
    docker cp -q "$2" "$C:/tmp/ac-ui-state" && x "mkdir -p $R && cp /tmp/ac-ui-state $R/ui-state.tmp && mv -f $R/ui-state.tmp $R/ui-state" ;;
mono) x "python3 -I -c 'import time; print(int(time.monotonic()))'" ;;
shot)
    [ -n "${2:-}" ] || { echo "usage: $0 shot FILE"; exit 2; }
    x "DISPLAY=:1 import -window root /tmp/ac-shot.png" && docker cp -q "$C:/tmp/ac-shot.png" "$2" && echo "$2" ;;
tap)
    [ -n "${3:-}" ] || { echo "usage: $0 tap X Y"; exit 2; }
    # Move there from elsewhere first: a click with no pointer motion is not delivered to the app.
    x "DISPLAY=:1 xdotool mousemove $(( $2 > 400 ? $2 - 37 : $2 + 37 )) $(( $3 > 240 ? $3 - 23 : $3 + 23 )) sleep 0.2 mousemove $2 $3 sleep 0.2 click 1" ;;
press)
    [ -n "${4:-}" ] || { echo "usage: $0 press X Y FILE"; exit 2; }
    # As tap, with the button held while the screen is taken (the prefab's Press state), then released.
    x "DISPLAY=:1 xdotool mousemove $(( $2 > 400 ? $2 - 37 : $2 + 37 )) $(( $3 > 240 ? $3 - 23 : $3 + 23 )) sleep 0.2 mousemove $2 $3 sleep 0.2 mousedown 1 sleep 0.8
       DISPLAY=:1 import -window root /tmp/ac-shot.png; DISPLAY=:1 xdotool mouseup 1" && docker cp -q "$C:/tmp/ac-shot.png" "$4" && echo "$4" ;;
log) x "cat $D/appconnect.log" ;;
toptip)
    case ${2:-} in tips|boot) ;; *) echo "usage: $0 toptip tips|boot"; exit 2 ;; esac
    # appmgr's environment for it, kept from the toptip that runs the first time (the one from boot), for both ways
    x "[ -s $S/tmp/ac-toptip.env ] || cp /proc/\$(pgrep -f '[s]v.g5.mib2.toptip/bin/toptip' | head -1)/environ $S/tmp/ac-toptip.env"
    x "$B/scripts/chroot.sh bash -s $2" <<'T'
pkill -9 -f '[s]v.g5.mib2.toptip/bin/toptip'; sleep 1
mapfile -d '' -t envs < /tmp/ac-toptip.env
args=()
for v in "${envs[@]}"; do
    case $v in _=*) ;; MIB2_GLFWD=*|LD_PRELOAD=*|MIB2_GLFWD_SOCK=*) [ "$1" = boot ] && args+=("$v") ;; *) args+=("$v") ;; esac
done
[ "$1" = tips ] && args+=(MIB2_GLFWD=0 LD_PRELOAD=/opt/mib2/libmib2emu.so)
cd /svp/bin
setsid env -i "${args[@]}" /storage/app/sv.g5.mib2.toptip/bin/toptip -mode StartInShell -name toptip -surface 5003 \
    -option --debug-output console >> /tmp/log/appmgr.log 2>&1 < /dev/null &
for _ in $(seq 60); do sleep 1; LayerManagerControl get surfaces 2>/dev/null | grep -qw 5003 && break; done
sleep 3
# as appmgr leaves every app's surface, and toptip its own after a tip: one row at the bottom, transparent
LayerManagerControl set surface 5003 destination region 0 479 800 480
LayerManagerControl set surface 5003 opacity 0
LayerManagerControl set surface 5003 visibility 1
T
    [ "$2" = boot ] && x "rm -f $S/tmp/ac-toptip.env"
    restart ;;
kill) x "pkill -9 -f '[s]v.g5.mib2.appconnect/bin/appconnect'; true" ;;
start) x "timeout 60 $B/scripts/chroot.sh /opt/mib2/app.sh 154 >/dev/null 2>&1"; sleep "${WAIT:-20}" ;;
app)
    [ -n "${2:-}" ] || { echo "usage: $0 app ID"; exit 2; }
    x "timeout 60 $B/scripts/chroot.sh /opt/mib2/app.sh $2 >/dev/null 2>&1" ;;
*) sed -n '2,33p' "$0"; exit 2 ;;
esac
