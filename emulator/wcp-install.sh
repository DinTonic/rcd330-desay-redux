#!/bin/bash
# Installs the built /svp payload in the running emulator and leaves it running, as a radio without a
# dongle would run it. No fake hardware is used. Remove it again with: emulator/wcp-install.sh --remove
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot
x() { docker exec -i $C bash -c "$1"; }
x "true" || { echo "start the emulator first: emulator/start.sh"; exit 2; }

if [ "${1:-}" = --remove ]; then
    x "pkill -9 -f '[/]svp/wcp/'; true"
    x "if [ -f $S/svp/wcp/stock/carplayservice ]; then cp -f $S/svp/wcp/stock/carplayservice $S/svp/bin/carplayservice; fi
       if [ -f $S/etc/asound.conf.wcp-stock ]; then mv -f $S/etc/asound.conf.wcp-stock $S/etc/asound.conf; fi
       rm -rf $S/svp/wcp $S/storage/data/wcp $S/tmp/wcp-test"
    x "$B/scripts/chroot.sh /opt/mib2/svc-restart.sh carplayservice >/dev/null 2>&1"
    echo "Removed; stock carplayservice restarted."
    exit 0
fi

[ -d "$ROOT/out/payload/wcp" ] || { echo "run ./build.sh first"; exit 2; }
COPYFILE_DISABLE=1 tar -C "$ROOT/out/payload" -cf - . | x "tar -C $S/svp --no-same-owner --warning=no-unknown-keyword -xf -"
# Under qemu-user, pidof cannot see carplayservice, so the 90-second health check never clears the crash
# counter here. Clear it on each install so repeated installs do not trip the fallback.
x "mkdir -p $S/tmp/wcp-test $S/storage/data/wcp; chmod 755 $S/svp/bin/carplayservice; echo 0 > $S/storage/data/wcp/failcount"
# The emulator has no radio audio devices; CarPlay aborts if these names are missing.
x "[ -f $S/etc/asound.conf.wcp-stock ] || { cp $S/etc/asound.conf $S/etc/asound.conf.wcp-stock
   printf 'pcm.MIB2BtOptIn { type null }\npcm.MIB2BtOptOut { type null }\n' >> $S/etc/asound.conf; }"
docker cp -q "$ROOT/emulator/wcp-guest.sh" $C:$S/tmp/wcp-test/guest.sh
x "$B/scripts/chroot.sh bash /tmp/wcp-test/guest.sh plain >/dev/null 2>&1"

for _ in $(seq 40); do x "test -S $S/tmp/run/wcp/carplay.sock" && break; sleep 1; done
if x "pgrep -f '[s]tock/carplayservice --debug-output' >/dev/null" && x "test -S $S/tmp/run/wcp/carplay.sock"; then
    echo "Installed and running: wrapper, stock carplayservice and the preload are active."
    echo "No dongle exists here, so wcp-init reports it after WCP_USB_WAIT seconds and stays on stock behaviour."
    echo "Log: docker exec $C cat $S/storage/data/wcp/wcp.log"
else
    echo "Installed, but the service did not come up as expected. Log:"
    x "tail -20 $S/storage/data/wcp/wcp.log 2>/dev/null; tail -20 $S/tmp/log/carplayservice.log"
    exit 1
fi
