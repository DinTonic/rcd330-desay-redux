#!/bin/bash
# libwcp-cpnav.so (src/libwcp-cpnav) against the radio's own SW0317 libiAP2, with no iPhone and no link: the harness
# (tests/cpnav/harness.c) drives libiAP2 through CarPlay links' identification, acceptance and authentication, route
# guidance and now playing messages, rejections, and an iPod link, in several runs (stock, the library, the library
# switched off, nobody listening, the add-on's socket, now playing off); tests/cpnav/check.py compares them.
#
# The firmware's libraries come from the work volume: svp.bin from a full ./build.sh, and the radio's root file system
# (targetfs.ext4) that emulator/prepare.sh keeps there. They are unpacked into a temporary folder under out/ and
# removed at the end. Never commit them. Needs Docker; about a minute.
# usage: tests/cpnav/run.sh
set -euo pipefail
. "$(dirname "$0")/../../scripts/common.sh"
OUT=$(mktemp -d "$ROOT/out/cpnav-test.XXXXXX")
trap 'rm -rf "$OUT"' EXIT

# 1. The firmware's libraries, read-only from the work volume.
docker run --rm -v "$WORK_VOLUME":/w:ro -v "$OUT":/o rcd330-wcp-tools sh -c '
    set -e; E=/w/emu-fw/extracted/os/targetfs.ext4
    [ -f /w/fw/svp.bin ] || { echo "no svp.bin in the work volume: run ./build.sh first" >&2; exit 3; }
    [ -f $E ] || { echo "no targetfs.ext4 in the work volume: run emulator/prepare.sh first" >&2; exit 3; }
    mkdir -p /o/fw/svp /o/fw/rootfs/usr
    tar -xzf /w/fw/svp.bin -C /o/fw/svp ./lib
    debugfs -R "rdump /lib /o/fw/rootfs" $E 2>/dev/null
    debugfs -R "rdump /usr/lib /o/fw/rootfs/usr" $E 2>/dev/null
    [ -f /o/fw/rootfs/lib/ld-linux-armhf.so.3 ] && [ -f /o/fw/svp/lib/libiAP2.so.1.0.0 ]'

# 2. The library as the image has it, the baseline's capture library, and the harness linked against libiAP2, all with
#    the radio's own compiler.
docker run --rm --platform linux/amd64 -v "$ROOT":/p:ro -v "$OUT":/o -v "$WORK_VOLUME":/w:ro rcd330-wcp-kernel bash -c '
    set -euo pipefail; T=/w/kernel/toolchain/bin/arm-linux-gnueabihf-; FW=/o/fw
    bash /p/scripts/build_cpnav.sh $T /o
    ${T}gcc -std=gnu99 -O2 -fPIC -shared -Wall -Wextra -o /o/libcapture.so /p/tests/cpnav/capture.c -ldl
    ${T}gcc -std=gnu99 -O1 -Wall -Wextra -o /o/harness /p/tests/cpnav/harness.c \
        -L$FW/svp/lib -Wl,--no-as-needed -l:libiAP2.so.1.0.0 -l:libbulklinux.so.1.0.0 -l:libhidlinux.so.1.0.0 \
        -l:libiapi2c.so.1.0.0 -l:libidetector.so.1.0.0 -l:libiAP1.so.1.0.0 \
        -Wl,--allow-shlib-undefined -Wl,-rpath-link,$FW/svp/lib:$FW/rootfs/lib:$FW/rootfs/usr/lib'

# 3. The runs, on ARM (the tools image), with the firmware's own loader and libraries. Each starts with no flags and
#    no log; what each left is copied out for check.py.
docker run --rm -v "$OUT":/o rcd330-wcp-tools sh -c '
    set -u; L=/o/fw/rootfs/lib/ld-linux-armhf.so.3; P=/o/fw/svp/lib:/o/fw/rootfs/lib:/o/fw/rootfs/usr/lib
    D=/storage/data/wcp; mkdir -p $D /tmp/run/wcp /tmp/run/aa
    run() { # name, preload, socket the harness listens on, settings
        rm -f /tmp/$1.cap $D/cluster-nav.rejected $D/cluster-np.rejected $D/cpnav.log
        env WCP_CPNAV_CAPTURE=/tmp/$1.cap LD_PRELOAD=$2 $4 $L --library-path $P /o/harness all $3 > /o/$1.out 2>&1
        echo "$1: exit $?"
        cp /tmp/$1.cap /o/$1.cap
        [ -f $D/cpnav.log ] && cp $D/cpnav.log /o/$1.log
        for f in nav np; do [ -f $D/cluster-$f.rejected ] && cp $D/cluster-$f.rejected /o/$1.$f-rejected; done
        rm -f /tmp/run/wcp/cluster.sock /tmp/run/aa/cpnav.sock
    }
    run base /o/libcapture.so /tmp/run/wcp/cluster.sock ""
    run cpnav /o/libwcp-cpnav.so /tmp/run/wcp/cluster.sock ""
    run off /o/libwcp-cpnav.so /tmp/run/wcp/cluster.sock WCP_CLUSTER=0
    run wiredoff /o/libwcp-cpnav.so /tmp/run/wcp/cluster.sock WCP_CLUSTER_WIRED=0
    run nolisten /o/libwcp-cpnav.so none ""
    run nponly /o/libwcp-cpnav.so /tmp/run/wcp/cluster.sock WCP_CLUSTER_NOWPLAYING=0
    # The add-on'"'"'s socket, with a cluster.sock left by a program that has gone (nobody listens there).
    python3 -c "import socket; socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM).bind(\"/tmp/run/wcp/cluster.sock\")"
    [ -S /tmp/run/wcp/cluster.sock ] && echo "addon: a stale cluster.sock in place"
    rm -f /tmp/addon.cap $D/cluster-nav.rejected $D/cluster-np.rejected $D/cpnav.log
    env WCP_CPNAV_CAPTURE=/tmp/addon.cap LD_PRELOAD=/o/libwcp-cpnav.so $L --library-path $P /o/harness all /tmp/run/aa/cpnav.sock > /o/addon.out 2>&1
    echo "addon: exit $?"; cp /tmp/addon.cap /o/addon.cap; [ -f $D/cpnav.log ] && cp $D/cpnav.log /o/addon.log
    true'
python3 -I "$ROOT/tests/cpnav/check.py" "$OUT"
