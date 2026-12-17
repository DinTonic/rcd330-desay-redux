# Runs on the radio, over SSH: restarts carplayservice with a test libwcp-carplay.so from /tmp and the CarPlay video
# probe switched on (src/libwcp-carplay/video_probe.c). From the Mac:
#   scp -O -i ~/.ssh/rcd330 out/video-probe/libwcp-carplay.so root@192.168.43.1:/tmp/libwcp-carplay.probe.so
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s log    < scripts/video_probe_radio.sh   (watch only)
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s on     < scripts/video_probe_radio.sh   (offer video, record)
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s play   < scripts/video_probe_radio.sh   (offer video and play it)
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s proxy  < scripts/video_probe_radio.sh   (only the iPhone's proxy details;
#                                                     no captures, video refused)
# play also needs /tmp/vp-player (out/video-player/vp-player) and, to check web certificates, /tmp/vp-ca.pem.
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s status < scripts/video_probe_radio.sh
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s off    < scripts/video_probe_radio.sh   (back to the installed library)
#   ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s clean  < scripts/video_probe_radio.sh   (delete old captures only)
#
# log and on delete the earlier captures (/storage/data/wcp/video-probe/run-*) before starting: copy them off first.
# A radio restart undoes everything: nothing under /svp is changed, and the crash counter is not touched.
#
# Why not just kill carplayservice: stock init runs it under procguard, which restarts it in 50 ms through the RCD330
# Air wrapper, and the wrapper runs wcp-init again. wcp-init has no guard against a second copy (a second hostapd,
# udhcpd and wcpd), which would drop the access point and this SSH session. So the guard goes first, and the stock
# binary is started here, unsupervised, with the environment and arguments the wrapper gave it.
# wcpd exits when carplayservice's control socket closes and wcp-init restarts it 5 s later, which reconnects the
# iPhone. wcp-init allows WCP_MAX_DAEMON_RESTARTS (5) wcpd restarts per start of the radio, and each switch here
# uses one: after about four, restart the radio.
STOCK=/svp/wcp/stock/carplayservice
LIB=/tmp/libwcp-carplay.probe.so
SAVED=/tmp/vp-saved      # the supervised service's environment and arguments, kept from the first switch
OUT=/tmp/vp-carplayservice.log
PROBE=/storage/data/wcp/video-probe

running() { # pid of the stock carplayservice binary, if any
    for p in /proc/[0-9]*; do [ "$(readlink $p/exe 2>/dev/null)" = $STOCK ] && { echo ${p#/proc/}; return; }; done
}
env_of() { tr '\0' '\n' < /proc/$1/environ 2>/dev/null; }
status() {
    P=$(running)
    if [ -z "$P" ]; then echo "carplayservice: NOT running"
    else
        M=$(env_of $P | grep '^WCP_VIDEO_PROBE=' | cut -d= -f2)
        L=$(env_of $P | grep '^LD_PRELOAD=' | cut -d= -f2)
        G=$(grep PPid /proc/$P/status | tr -dc 0-9); GE=$(readlink /proc/$G/exe 2>/dev/null)
        echo "carplayservice: pid $P, preload ${L:-none}, probe ${M:-off}, parent $GE"
    fi
    R=$(ls -d $PROBE/run-* 2>/dev/null | tail -1)
    [ -n "$R" ] && { echo "== latest probe folder: $R ($(ls $R | wc -l) files)"; tail -15 $R/probe.log 2>/dev/null | cut -c1-200; }
    echo "== carplay.log"; grep -iE 'video (probe|receiver)' /storage/data/wcp/carplay.log 2>/dev/null | tail -15
    for l in /storage/data/wcp/vp-player.log /tmp/vp-player.log; do
        [ -s $l ] && { echo "== $l"; tail -25 $l | cut -c1-200; }
    done
    [ -s /tmp/run/wcp/video-proxy ] && echo "== proxy file present: /tmp/run/wcp/video-proxy (from $(date -r /tmp/run/wcp/video-proxy 2>/dev/null))"
}
size_of() { du -sk "$@" 2>/dev/null | awk '{s+=$1} END {print s+0}'; }
clean() { # $1: "keep" leaves the folder the running service writes to
    keep=
    if [ "$1" = keep ] && P=$(running) && [ -n "$P" ]; then
        keep=$(ls -d $PROBE/run-* 2>/dev/null | tail -1)
    fi
    n=0; k=0
    for d in $PROBE/run-*; do
        [ -d "$d" ] || continue
        [ "$d" = "$keep" ] && continue
        k=$((k + $(size_of "$d"))); rm -rf "$d"; n=$((n+1))
    done
    echo "old captures deleted: $n folder(s), ${k} KB${keep:+ (kept $keep, in use)}"
    df -k /storage 2>/dev/null | awk 'NR==2 {print "free on /storage: " $4 " KB"}'
}
stop_service() { # stop its guard first, so nothing restarts the service through the wrapper
    P=$(running); [ -z "$P" ] && return 0
    G=$(grep PPid /proc/$P/status | tr -dc 0-9)
    case "$(readlink /proc/$G/exe 2>/dev/null)" in (*procguard) kill -9 $G && echo "procguard $G stopped";; esac
    kill $P; n=0
    while [ -d /proc/$P ] && [ $n -lt 10 ]; do sleep 1; n=$((n+1)); done
    [ -d /proc/$P ] && kill -9 $P && sleep 1
    [ -d /proc/$P ] && { echo "STOP: carplayservice $P will not exit"; exit 1; }
    echo "carplayservice $P stopped"
}
start_service() { # $1: preload, $2: probe mode or empty
    cat > /tmp/vp-run.sh <<EOF
while IFS= read -r l; do case "\$l" in (LD_PRELOAD=*|WCP_VIDEO_PROBE=*|'') ;; (*) export "\$l";; esac; done < $SAVED/env
set --; first=1
while IFS= read -r a; do [ \$first = 1 ] && { first=0; continue; }; set -- "\$@" "\$a"; done < $SAVED/args
export LD_PRELOAD=$1
[ -n "$2" ] && export WCP_VIDEO_PROBE=$2 WCP_VIDEO_RECORD=1
cd /svp/bin
C=; [ -x /usr/bin/cgexec ] && C="/usr/bin/cgexec -g cpu:link"
exec \$C $STOCK "\$@"
EOF
    [ -s $OUT ] && mv -f $OUT $OUT.prev   # the previous run's AirPlay log, kept once (RAM)
    : > $OUT
    N=; command -v nohup >/dev/null 2>&1 && N=nohup
    $N sh /tmp/vp-run.sh >> $OUT 2>&1 < /dev/null &
    sleep 4
    [ -n "$(running)" ] || { echo "STOP: carplayservice did not stay up; its output:"; tail -20 $OUT; echo "Restart the radio."; exit 1; }
}
case "$1" in
(on|log|play|proxy)
    [ -s $LIB ] || { echo "STOP: copy the test library to $LIB first"; exit 1; }
    [ "$1" = play ] && { [ -x /tmp/vp-player ] || { echo "STOP: copy vp-player to /tmp/vp-player (and chmod +x) first"; exit 1; }; }
    [ "$1" = play ] && [ ! -s /tmp/vp-ca.pem ] && echo "note: no /tmp/vp-ca.pem; web certificates will not be checked"
    P=$(running)
    [ -z "$P" ] && { echo "STOP: carplayservice is not running; restart the radio"; exit 1; }
    if [ ! -s $SAVED/env ]; then
        case "$(readlink /proc/$(grep PPid /proc/$P/status | tr -dc 0-9)/exe 2>/dev/null)" in
        (*procguard) ;;
        (*) echo "STOP: carplayservice is not the one started at boot and nothing is saved; restart the radio"; exit 1;;
        esac
        env_of $P | grep -q '^WCP_ENABLED=1' || { echo "STOP: wireless CarPlay is off (stock carplayservice); nothing done"; exit 1; }
        mkdir -p $SAVED && env_of $P > $SAVED/env && tr '\0' '\n' < /proc/$P/cmdline > $SAVED/args || { echo "STOP: could not save"; exit 1; }
    fi
    stop_service
    clean
    start_service $LIB $1
    echo "carplayservice started with the probe ($1). The iPhone reconnects in about 20 s."
    status ;;
(off)
    [ -s $SAVED/env ] || { echo "nothing was switched; nothing done"; status; exit 0; }
    L=$(grep '^LD_PRELOAD=' $SAVED/env | cut -d= -f2)
    stop_service
    start_service "$L" ""
    echo "carplayservice started with the installed library, unsupervised. Restart the radio for the normal state."
    status ;;
(status) status ;;
(clean) clean keep ;;
(*) echo "log, on, play, proxy, status, off or clean" ;;
esac
