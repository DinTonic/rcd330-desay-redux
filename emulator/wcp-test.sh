#!/bin/bash
# Tests the generated /svp payload in the running emulator with fake hardware. The radio is not involved.
# Run ./build.sh and emulator/start.sh first. The emulator is restored to stock afterwards.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
C=${EMU_CONTAINER:-rcd330-emu}; B=/home/ubuntu/mib2emu; S=$B/sysroot
x() { docker exec -i $C bash -c "$1"; }
fails=0
check() { if [ "$2" = 0 ]; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
restart() { x "$B/scripts/chroot.sh bash /tmp/wcp-test/guest.sh $1 >/dev/null 2>&1"; }
running() { x "pgrep -f '[s]tock/carplayservice --debug-output' >/dev/null"; }
wait_sock() { for _ in $(seq "$1"); do x "test -S $S/tmp/run/wcp/$2" && return 0; sleep 1; done; return 1; }
[ -d "$ROOT/out/payload/wcp" ] || { echo "run ./build.sh first"; exit 2; }
x "true" || { echo "start the emulator first: emulator/start.sh"; exit 2; }

restore() {
    x "pkill -9 -f '[/]svp/wcp/'; true"
    # wcp-init mounts RAM copies over app bin folders (radio, docs/radio-stations.md; Settings and App-Connect when on,
    # docs/how-it-works.md); their source in tmp/run/wcp goes below, which would leave the folders empty. The radio and
    # Settings apps started from the patched copies are ended; appmgr starts the stock ones again.
    x "for a in $S/storage/app/sv.g5.mib2.radio/bin $S/storage/app/sv.g5.mib2.appconnect/bin $S/storage/app/sv.g5.mib2.setting/bin; do
           while grep -q \" \$a \" /proc/mounts; do umount \"\$a\" || break; done
       done
       pkill -9 -f '[s]v.g5.mib2.radio/bin/radio'; pkill -9 -f '[s]v.g5.mib2.setting/bin/setting'; true"
    x "if [ -f $S/svp/wcp/stock/carplayservice ]; then cp -f $S/svp/wcp/stock/carplayservice $S/svp/bin/carplayservice; fi
       if [ -f $S/tmp/wcp-test/asound.conf ]; then cp -f $S/tmp/wcp-test/asound.conf $S/etc/asound.conf; fi
       rm -rf $S/svp/wcp $S/storage/data/wcp $S/tmp/wcp-test $S/media/sdcard0/wcp-off $S/media/sdcard0/wcp-on $S/media/sdcard0/wcp-logs"
    x "$B/scripts/chroot.sh /opt/mib2/svc-restart.sh carplayservice >/dev/null 2>&1"
}
[ -n "${WCP_TEST_KEEP:-}" ] || trap restore EXIT

COPYFILE_DISABLE=1 tar -C "$ROOT/out/payload" -cf - . | x "tar -C $S/svp --no-same-owner -xf -"
x "mkdir -p $S/tmp/wcp-test $S/storage/data/wcp; chmod 755 $S/svp/bin/carplayservice"
# The emulator has no radio audio devices; CarPlay aborts if these names are missing.
x "cp $S/etc/asound.conf $S/tmp/wcp-test/asound.conf
   printf 'pcm.MIB2BtOptIn { type null }\npcm.MIB2BtOptOut { type null }\n' >> $S/etc/asound.conf"
docker cp -q "$ROOT/emulator/wcp-guest.sh" $C:$S/tmp/wcp-test/guest.sh
docker cp -q "$ROOT/out/test/fake-mfi.so" $C:$S/tmp/wcp-test/fake-mfi.so

x "pgrep -f '[.]/connectionservice --debug-output' >/dev/null" || x "$B/scripts/chroot.sh /opt/mib2/svc-restart.sh connectionservice >/dev/null 2>&1"

echo "== switched off"
x "touch $S/storage/data/wcp/wcp-off"; restart plain; sleep 20
running; check "stock service runs with wcp-off" $?
x "! test -e $S/tmp/run/wcp/carplay.sock"; check "preload not active with wcp-off" $?
x "rm -f $S/storage/data/wcp/wcp-off"

echo "== repeated failures"
x "echo 3 > $S/storage/data/wcp/failcount"; restart plain; sleep 20
running; check "stock service runs after repeated failures" $?
x "! test -e $S/tmp/run/wcp/carplay.sock"; check "preload not active after repeated failures" $?
x "rm -f $S/storage/data/wcp/failcount"

echo "== no dongle"
x "echo 'WCP_USB_WAIT=2' > $S/storage/data/wcp/wcp.conf"; restart plain
wait_sock 40 carplay.sock; check "preload control socket appears" $?
sleep 10
running; check "service survives without a dongle" $?
x "grep -q 'no supported dongle' $S/storage/data/wcp/wcp.log"; check "missing dongle is reported" $?
x "rm -f $S/storage/data/wcp/wcp.conf"

echo "== driver-free dongle (virtual CD)"
# Fake sysfs: 1-1 is a dongle in virtual CD mode, 1-2 an unrelated USB stick. The fake eject records what
# it was given and switches 1-1 to its Wi-Fi ID, as a real dongle does after the SCSI eject.
x "F=$S/tmp/wcp-test; mkdir -p \$F/usb/1-1 \$F/usb/1-2
   echo 0bda > \$F/usb/1-1/idVendor; echo 1a2b > \$F/usb/1-1/idProduct
   echo 0781 > \$F/usb/1-2/idVendor; echo 5567 > \$F/usb/1-2/idProduct
   printf '#!/bin/sh\necho \"\$1\" >> /tmp/wcp-test/ejected\necho c820 > \"\$1/idProduct\"\n' > \$F/fake-eject.sh; chmod 755 \$F/fake-eject.sh
   printf 'WCP_USB_WAIT=20\nWCP_USB_SYSFS=/tmp/wcp-test/usb\nWCP_EJECT=/tmp/wcp-test/fake-eject.sh\n' > $S/storage/data/wcp/wcp.conf"
restart plain
wait_log() { for _ in $(seq 40); do x "grep -q '$1' $S/storage/data/wcp/wcp.log" && return 0; sleep 1; done; return 1; }
wait_log "virtual CD 0bda:1a2b at 1-1 ejected"; check "virtual CD is ejected" $?
wait_log "dongle 0bda:c820 at 1-1"; check "dongle found after the eject" $?
x "[ \"\$(cat $S/tmp/wcp-test/ejected)\" = /tmp/wcp-test/usb/1-1 ]"; check "only the virtual CD was ejected, once" $?
x "rm -rf $S/storage/data/wcp/wcp.conf $S/tmp/wcp-test/usb $S/tmp/wcp-test/ejected $S/tmp/wcp-test/fake-eject.sh $S/storage/data/wcp/failcount"
x "pkill -9 -f '[/]svp/wcp/wcp-init$'; true"

echo "== card switches"
wait_for() { for _ in $(seq "${2:-15}"); do x "$1" && return 0; sleep 1; done; return 1; }
x "mkdir -p $S/media/sdcard0/wcp-logs; touch $S/media/sdcard0/wcp-off"
wait_for "test -e $S/storage/data/wcp/wcp-off"; check "wcp-off card turns the feature off" $?
x "rm -f $S/media/sdcard0/wcp-off; touch $S/media/sdcard0/wcp-on"
wait_for "test ! -e $S/storage/data/wcp/wcp-off"; check "wcp-on card turns it back on" $?
wait_for "test -s $S/media/sdcard0/wcp-logs/wcp.log"; check "wcp-logs folder receives logs" $?
x "! test -e $S/media/sdcard0/wcp-logs/ap.secret"; check "Wi-Fi secret is not copied to the card" $?
# state.txt is made in RAM and reaches the card with the next copy (wcp-init copy_logs), about 10 s later.
wait_for "grep -q '== processes' $S/media/sdcard0/wcp-logs/state.txt" 40; check "wcp-logs folder receives a state snapshot" $?
x "rm -rf $S/media/sdcard0/wcp-on $S/media/sdcard0/wcp-logs"

echo "== simulated phone"
# Two paired phones for the forget test below: wcpd's list (shown order) and their link keys (bdaddr_t order, last
# byte first; 25 bytes each: address, type, key, key type, PIN length).
x "printf '0C:DB:EA:F0:BE:C3\t2\t-\tTest iPhone 15\n4A:11:22:33:44:55\t1\t-\tSecond iPhone\n' > $S/storage/data/wcp/phones
   python3 -c \"import sys; sys.stdout.buffer.write(bytes.fromhex('c3bef0eadb0c') + bytes(19) + bytes.fromhex('5544332211 4a'.replace(' ', '')) + bytes(19))\" > $S/storage/data/wcp/bt-keys"
x "touch $S/storage/data/wcp/test-mode"; restart fake-mfi
wait_sock 60 fake-rfcomm.sock; check "wcpd test transport appears" $?
docker cp -q "$ROOT/tests/fake_iphone.py" $C:/tmp/fake_iphone.py
timeout 120 docker exec $C python3 -I /tmp/fake_iphone.py $S/tmp/run/wcp/fake-rfcomm.sock; check "simulated iPhone setup" $?
x "tail -20 $S/storage/data/wcp/wcp.log; grep -aE 'carplayserver_start|AirPlayReceiverServerStart' $S/tmp/log/carplayservice.log | tail -5" | cut -c1-140
x "grep -aq 'carplayserver_start AirPlayReceiverServerStart end' $S/tmp/log/carplayservice.log"; check "stock AirPlay server started" $?
x "grep -aq 'TXT extended with pk' $S/tmp/log/carplayservice.log"; check "public key added to Bonjour record" $?
x "grep -aq 'TXT extended with pk' $S/storage/data/wcp/carplay.log"; check "CarPlay hook writes carplay.log" $?
running; check "service still running after the session" $?

echo "== second session (phone back after the first one ended, e.g. car off and on again)"
# The simulated phone never joins the access point, so wcpd ends the session about 30 s later (stop).
wait_stop() { for _ in $(seq 60); do x "grep -aq 'session stopped' $S/storage/data/wcp/carplay.log" && return 0; sleep 1; done; return 1; }
wait_stop; check "first session ended" $?
timeout 120 docker exec $C python3 -I /tmp/fake_iphone.py $S/tmp/run/wcp/fake-rfcomm.sock >/dev/null; check "simulated iPhone setup again" $?
sleep 5
x "grep -aE 'AirPlay server started again|carplayserver_restart|AirPlayReceiverServerStart end|Registered _airplay' $S/tmp/log/carplayservice.log | tail -6" | cut -c1-140
x "grep -aq 'AirPlay server started again for this session (server_running 1)' $S/tmp/log/carplayservice.log"; check "stock AirPlay server started again" $?
x "[ \$(grep -ac 'Registered Bonjour CarPlay._airplay._tcp' $S/tmp/log/carplayservice.log) -ge 2 ]"; check "AirPlay advertised again over Bonjour" $?
x "grep -aq 'AirPlay config (advertising): airplay.conf audio formats' $S/storage/data/wcp/carplay.log"; check "wireless audio config applied again" $?
running; check "service still running after the second session" $?
x "pgrep -f '[.]/connectionservice --debug-output' >/dev/null"; check "connection service survived" $?

echo "== forget a phone (App-Connect's cross, docs/how-it-works.md)"
ui() { docker exec -i $C python3 -I -c "import socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect('$S/tmp/run/wcp/ui.sock')
s.sendall(sys.argv[1].encode() + b'\n'); print(s.recv(4096).decode().splitlines()[0])" "$1"; }
x "grep -q 'Second iPhone' $S/tmp/run/wcp/ui-state"; check "both phones listed before" $?
[ "$(ui 'forget 4A:11:22:33:44:55')" = ok ]; check "forget answered ok" $?
x "! grep -q 4A:11:22:33:44:55 $S/storage/data/wcp/phones && grep -q 0C:DB:EA:F0:BE:C3 $S/storage/data/wcp/phones"; check "forgotten phone gone from the list, the other kept" $?
x "[ \$(stat -c %s $S/storage/data/wcp/bt-keys) = 25 ] && ! grep -q 'Second iPhone' $S/tmp/run/wcp/ui-state"; check "its link key and ui-state entry gone" $?
[ "$(ui 'forget 4A:11:22:33:44:55')" = "err unknown phone" ]; check "forgetting it again: unknown phone" $?
running; check "service still running after forget" $?

echo; [ $fails = 0 ] && echo "RESULT PASS" || echo "RESULT FAIL ($fails)"
exit $((fails > 0))
