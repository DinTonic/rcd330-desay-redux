#!/bin/bash
# Docker emulator (emulator/start.sh) only: the radio app with libwcp-radio.so (station names and preset logos,
# docs/radio-stations.md) and libwcp-fake-tuner.so (tests/fake-tuner: the emulator has no tuner or RDS), and a sample SD card.
#
#   radio-test.sh on            the radio program patched to load libwcp-radio.so and the fake tuner (as wcp-init does
#                               on the radio), the sample card (radio/fm, radio/am from ../uk-station-logos), restarted
#   radio-test.sh tune LINE...  what the fake tuner knows; the first line is tuned at once, e.g.
#                               radio-test.sh tune "fm 99.7 BBC R1" "fm 97.0 Heart" "fm 101.0 rotate NOW ON|SCOTT|MILLS"
#   radio-test.sh rds TEXT [ARTIST TITLE]   a fake RDS file (/tmp/run/wcp/rds, as wcp-car writes it): the line under
#                               the station name shows TEXT, or "ARTIST - TITLE", on FM while a PS is shown
#   radio-test.sh rds off       the RDS file removed (no station): the line empties
#   radio-test.sh card in|out   the sample card's radio/ folder present or not
#   radio-test.sh stations FM_FILE [AM_FILE]   use these station lists on the card instead of the sample
#   radio-test.sh restart       the radio app again (app 62)
#   radio-test.sh show          bring the radio to the front
#   radio-test.sh shot FILE     screenshot (800x480) to FILE on the Mac
#   radio-test.sh tap X Y       a tap at screen X,Y
#   radio-test.sh hold X Y      a long press (stores the current station on a preset)
#   radio-test.sh stop          appmgr's stop (appstop.sh) on the radio app: it must end
#   radio-test.sh log           the library's log (radio.log)
#   radio-test.sh off           stock radio again; the card, fake files and logs removed
#
# On the car wcp-init patches a RAM copy and mounts it (src/boot/wcp-init); the fake tuner never goes there.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LOGOS=${LOGOS:-$ROOT/../uk-station-logos}
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot
A=$S/storage/app/sv.g5.mib2.radio/bin
D=$S/storage/data/wcp; R=$S/tmp/run/wcp; CARD=$S/media/sdcard0
LIB=${LIB:-$ROOT/out/radio-dev}   # libwcp-radio.so + libwcp-fake-tuner.so (scripts/build_radio_dev.sh)
x() { docker exec -i "$C" bash -c "$1"; }
x true 2>/dev/null || { echo "start the emulator first: emulator/start.sh"; exit 2; }

restart() {
    x "pkill -9 -f '[s]v.g5.mib2.radio/bin/radio'; sleep 2
       timeout 60 $B/scripts/chroot.sh /opt/mib2/app.sh 62 >/dev/null 2>&1"
    sleep "${WAIT:-25}"
}

FM_SAMPLE='# freq | RDS name | name | tile | logo
99.7  | BBC R1  | BBC Radio 1 | BBC R1  | BBC-Radio-1.png
88.6  | BBC R2  | BBC Radio 2 | BBC R2  | BBC-Radio-2.png
97.0  | HEART   | Heart       | Heart   | Heart.png
97.4  |         | Smooth      | Smooth  | Smooth-UK.png
101.0 |         | Classic FM  | Classic | Classic-FM.png'
AM_SAMPLE='1215 | | Absolute Radio | Absolute | Absolute-Radio.png
909  | | BBC Radio 5 Live | 5 Live | BBC-Radio-5-Live.png'

card_put() { # card_put FM_TEXT AM_TEXT
    local tmp f
    tmp=$(mktemp -d)
    mkdir -p "$tmp/radio/fm/logos" "$tmp/radio/am/logos"
    printf '%s\n' "$1" > "$tmp/radio/fm/stations.txt"
    printf '%s\n' "$2" > "$tmp/radio/am/stations.txt"
    for b in fm am; do
        for f in $(sed -n 's/^[^#].*| *\([^|]*\.png\) *$/\1/p' "$tmp/radio/$b/stations.txt"); do
            [ -f "$LOGOS/$f" ] && cp "$LOGOS/$f" "$tmp/radio/$b/logos/" || echo "note: $f not in $LOGOS"
        done
    done
    x "rm -rf $CARD/radio $CARD/radio.out; mkdir -p $CARD"
    docker cp -q "$tmp/radio" "$C:$CARD/radio"
    rm -rf "$tmp"
}

case ${1:-} in
on)
    [ -f "$LIB/libwcp-radio.so" ] && [ -f "$LIB/libwcp-fake-tuner.so" ] || { echo "run scripts/build_radio_dev.sh first"; exit 2; }
    x "mkdir -p $S/svp/wcp $D $R"
    docker cp -q "$LIB/libwcp-radio.so" "$C:$S/svp/wcp/libwcp-radio.so"
    # The fake tuner is named by the program in place of libtuner.so.1.0.0 (17 bytes): /svp/wcp/fkt.so.1
    docker cp -q "$LIB/libwcp-fake-tuner.so" "$C:$S/svp/wcp/fkt.so.1"
    # As wcp-init does on the radio (no wrapper, docs/radio-stations.md): the program's first needed library becomes ours, and here
    # libtuner the fake tuner too. In place (the emulator's copy), the stock program kept as radio.orig.
    x "set -e
       [ -f $A/radio.real ] && mv -f $A/radio.real $A/radio   # an older wrapper-based run
       [ -f $A/radio.orig ] || cp -p $A/radio $A/radio.orig
       [ \$(md5sum < $A/radio.orig | cut -d' ' -f1) = 15665501b78578a0569665935d24edbe ]
       cp -p $A/radio.orig $A/radio.new
       printf /svp/wcp/libwcp-radio.so | dd of=$A/radio.new bs=1 seek=21873 conv=notrunc 2>/dev/null
       printf /svp/wcp/fkt.so.1 | dd of=$A/radio.new bs=1 seek=30193 conv=notrunc 2>/dev/null
       [ \$(md5sum < $A/radio.new | cut -d' ' -f1) = 43b4095fa895234d8fec67040d64299e ]
       mv -f $A/radio.new $A/radio
       echo 0 > $D/radio-fails; : > $D/radio.log; rm -f $D/radio-off" || { echo "patching the emulator's radio failed"; exit 1; }
    card_put "$FM_SAMPLE" "$AM_SAMPLE"
    printf 'fm 99.7 BBC R1\nfm 88.6 BBC R2\nfm 97.0 HEART\nfm 97.4\nfm 101.0 rotate NOW ON|SCOTT|MILLS\nfm 95.8 CAPITAL\nam 1215\nam 909\n' |
        x "cat > $R/fake-tuner"
    restart ;;
off)
    x "[ -f $A/radio.orig ] && mv -f $A/radio.orig $A/radio
       [ -f $A/radio.real ] && mv -f $A/radio.real $A/radio
       rm -rf $R/fake-tuner $R/rds $S/svp/wcp/fkt.so.1 $CARD/radio $CARD/radio.out $S/svp/wcp/libwcp-radio.so $S/svp/wcp/libwcp-fake-tuner.so"
    restart ;;
rds) # the record format of src/libwcp-radio/rds_line.h, written whole and renamed over the old one, as wcp-car does
    case ${2:-} in
    '') echo "usage: $0 rds TEXT [ARTIST TITLE] | rds off"; exit 2 ;;
    off) x "rm -f $R/rds" ;;
    *) printf 'AARDS1\nseq=%s\npi=C201\npty=10\nps=TESTFM\nrt=%s\nartist=%s\ntitle=%s\n' "$(date +%s)" "$2" "${3:-}" "${4:-}" |
           x "mkdir -p $R && cat > $R/rds.tmp && mv -f $R/rds.tmp $R/rds" ;;
    esac ;;
tune)
    shift
    [ $# -gt 0 ] || { echo "usage: $0 tune LINE..."; exit 2; }
    printf '%s\n' "$@" | x "cat > $R/fake-tuner.tmp && mv -f $R/fake-tuner.tmp $R/fake-tuner" ;;
card)
    case ${2:-} in
    in) x "[ -d $CARD/radio.out ] && mv $CARD/radio.out $CARD/radio; ls $CARD" ;;
    out) x "[ -d $CARD/radio ] && mv $CARD/radio $CARD/radio.out; ls $CARD" ;;
    *) echo "usage: $0 card in|out"; exit 2 ;;
    esac ;;
stations)
    [ -f "${2:-}" ] || { echo "usage: $0 stations FM_FILE [AM_FILE]"; exit 2; }
    card_put "$(cat "$2")" "$( [ -f "${3:-}" ] && cat "$3" || printf '%s' "$AM_SAMPLE")" ;;
stop) # appmgr's own stop (etc/appstop.sh: kill -9 $(pidof <full path>)), as on a screen switch
    x "chroot $S /bin/busybox pidof /storage/app/sv.g5.mib2.radio/bin/radio || echo 'pidof: not found'
       chroot $S /bin/sh /svp/etc/appstop.sh /storage/app/sv.g5.mib2.radio/bin/radio; sleep 1
       pgrep -f '[s]v.g5.mib2.radio/bin/radio' >/dev/null && echo 'still running' || echo 'stopped'" ;;
restart) restart ;;
show) x "timeout 30 $B/scripts/chroot.sh /opt/mib2/app.sh 62 >/dev/null 2>&1" ;;
shot)
    [ -n "${2:-}" ] || { echo "usage: $0 shot FILE"; exit 2; }
    x "DISPLAY=:1 import -window root /tmp/radio-shot.png" && docker cp -q "$C:/tmp/radio-shot.png" "$2" && echo "$2" ;;
tap|hold)
    [ -n "${3:-}" ] || { echo "usage: $0 $1 X Y"; exit 2; }
    # Move there from elsewhere first: a click with no pointer motion is not delivered to the app.
    m="DISPLAY=:1 xdotool mousemove $(( $2 > 400 ? $2 - 37 : $2 + 37 )) $(( $3 > 240 ? $3 - 23 : $3 + 23 )) sleep 0.2 mousemove $2 $3 sleep 0.2"
    if [ "$1" = tap ]; then x "$m click 1"; else x "$m mousedown 1 sleep 3 mouseup 1"; fi ;;
log) x "cat $D/radio.log" ;;
*) sed -n '2,22p' "$0"; exit 2 ;;
esac
