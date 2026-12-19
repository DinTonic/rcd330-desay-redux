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
       rm -rf $S/svp/wcp $S/storage/data/wcp $S/tmp/wcp-test $S/tmp/run/wcp/broker $S/media/sdcard0/wcp-off $S/media/sdcard0/wcp-on $S/media/sdcard0/wcp-logs \
              $S/media/usbstorage0 $S/tmp/run/wcp/projecting"
    x "$B/scripts/chroot.sh /opt/mib2/svc-restart.sh carplayservice >/dev/null 2>&1"
}
[ -n "${WCP_TEST_KEEP:-}" ] || trap restore EXIT

COPYFILE_DISABLE=1 tar -C "$ROOT/out/payload" -cf - . | x "tar -C $S/svp --no-same-owner -xf -"
x "mkdir -p $S/tmp/wcp-test $S/storage/data/wcp; chmod 755 $S/svp/bin/carplayservice; rm -f $S/tmp/run/wcp/broker"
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
# state.txt is made in RAM at each copy, which waits up to 3 s for it (wcp-init copy_logs).
wait_for "grep -q '== processes' $S/media/sdcard0/wcp-logs/state.txt" 10; check "wcp-logs folder receives a state snapshot with the same copy" $?
x "for p in \$(pgrep -f '[w]cp-init cards'); do cut -d' ' -f19 /proc/\$p/stat; done | grep -qx 19"
check "the card watcher runs at the lowest priority (nice 19)" $?
# Logs go to the card when it is put in, when a phone stops projecting and at standby; never during a session.
x "echo '1 1 wireless' > $S/tmp/run/wcp/projecting; sleep 3; echo '[0.0] [test] during the session' >> $S/storage/data/wcp/wcp.log"
sleep 8
x "! grep -q 'during the session' $S/media/sdcard0/wcp-logs/wcp.log"; check "no log copies while a phone projects" $?
x "echo '1 0 wireless' > $S/tmp/run/wcp/projecting"
wait_for "grep -q 'during the session' $S/media/sdcard0/wcp-logs/wcp.log && grep -q 'logs copied to /media/sdcard0 (the phone stopped projecting)' $S/media/sdcard0/wcp-logs/wcp.log" 10
check "logs copied when the phone stops projecting" $?
x "rm -f $S/tmp/run/wcp/projecting"
# Settings from a card (docs/switches-and-logs.md): a stick put in with a wcp.conf; the session below uses them.
x "mkdir -p $S/media/usbstorage0 && printf 'WCP_MAX_FPS=30\r\nWCP_SSH=0\nWCP_PROMPT_BUFFER_MS=150\n' > $S/media/usbstorage0/wcp.conf"
wait_for "grep -qx 'WCP_MAX_FPS=30' $S/storage/data/wcp/card.conf" 10; check "a card's wcp.conf: WCP_MAX_FPS into card.conf" $?
x "grep -qx 'WCP_PROMPT_BUFFER_MS=150' $S/storage/data/wcp/card.conf"; check "a card's wcp.conf: WCP_PROMPT_BUFFER_MS into card.conf" $?
x "! grep -q WCP_SSH $S/storage/data/wcp/card.conf && grep -q 'WCP_SSH left out' $S/storage/data/wcp/wcp.log"; check "other keys left out and noted" $?
x "rm -rf $S/media/sdcard0/wcp-on $S/media/sdcard0/wcp-logs $S/media/usbstorage0"

echo "== simulated phone"
# Paired phones: two iPhones for the forget test below, and the Android phone of the Android Auto tests (wcpd admits
# only phones paired with the car). wcpd's list (shown order) and their link keys (bdaddr_t order, last byte first;
# 25 bytes each: address, type, key, key type, PIN length).
x "printf '0C:DB:EA:F0:BE:C3\t2\t-\tTest iPhone 15\n4A:11:22:33:44:55\t1\t-\tSecond iPhone\n' > $S/storage/data/wcp/phones
   python3 -c \"import sys; sys.stdout.buffer.write(bytes.fromhex('c3bef0eadb0c') + bytes(19) + bytes.fromhex('5544332211 4a'.replace(' ', '')) + bytes(19) + bytes.fromhex('01aa00000002') + bytes(19))\" > $S/storage/data/wcp/bt-keys"
# Wireless Android Auto is off in this project's own image (no receiver on the radio): on for its test sections.
x "printf 'WCP_ANDROID=1\n' > $S/storage/data/wcp/wcp.conf"
x "touch $S/storage/data/wcp/test-mode"; restart fake-mfi
wait_sock 60 fake-rfcomm.sock; check "wcpd test transport appears" $?
docker cp -q "$ROOT/tests/fake_iphone.py" $C:/tmp/fake_iphone.py
timeout 120 docker exec $C python3 -I /tmp/fake_iphone.py $S/tmp/run/wcp/fake-rfcomm.sock; check "simulated iPhone setup" $?
x "tail -20 $S/storage/data/wcp/wcp.log; grep -aE 'carplayserver_start|AirPlayReceiverServerStart' $S/tmp/log/carplayservice.log | tail -5" | cut -c1-140
x "grep -aq 'carplayserver_start AirPlayReceiverServerStart end' $S/tmp/log/carplayservice.log"; check "stock AirPlay server started" $?
x "grep -aq 'TXT extended with pk' $S/tmp/log/carplayservice.log"; check "public key added to Bonjour record" $?
x "grep -aq 'TXT extended with pk' $S/storage/data/wcp/carplay.log"; check "CarPlay hook writes carplay.log" $?
x "grep -aq 'realtime audio over Wi-Fi: 250 ms buffer' $S/storage/data/wcp/carplay.log"; check "CarPlay hook: 250 ms realtime audio buffer for wireless sessions (WCP_AUDIO_BUFFER_MS)" $?
x "grep -aq 'prompt audio, wired and wireless: 100 ms buffer, fed every 2000 us' $S/storage/data/wcp/carplay.log"; check "CarPlay hook: 100 ms prompt buffer, wired and wireless (WCP_PROMPT_BUFFER_MS)" $?
x "grep -aq 'video stream calls (start, stop, frames) bound to .*libcarplayserver' $S/storage/data/wcp/carplay.log"
check "CarPlay hook: the video stream's calls bound to libcarplayserver, as libAirPlay's are" $?
x "grep -aq 'card settings for this session (/storage/data/wcp/card.conf): WCP_MAX_FPS=30, WCP_PROMPT_BUFFER_MS=150' $S/storage/data/wcp/carplay.log"
check "CarPlay hook: the card's WCP_MAX_FPS and WCP_PROMPT_BUFFER_MS taken at the session's start" $?
x "grep -a 'maxFPS' $S/storage/data/wcp/carplay.log | tail -2" | cut -c1-140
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
x "[ \$(stat -c %s $S/storage/data/wcp/bt-keys) = 50 ] && ! grep -q 'Second iPhone' $S/tmp/run/wcp/ui-state"; check "its link key and ui-state entry gone" $?
x "test -e $S/storage/data/wcp/ap.renew"; check "a new access point name and password asked for (wcp-init's next bring-up)" $?
[ "$(ui 'forget 4A:11:22:33:44:55')" = "err unknown phone" ]; check "forgetting it again: unknown phone" $?
running; check "service still running after forget" $?

echo "== wireless Android Auto: the setup a phone runs over RFCOMM (src/wcp/src/android.rs)"
wait_sock 20 fake-aa.sock; check "Android Auto test transport appears" $?
# One phone at a time: the simulated iPhone's last session holds the car until wcpd ends it (about 30 s).
wait_for "grep -q '^state=idle' $S/tmp/run/wcp/ui-state" 60; check "the car is free" $?
docker cp -q "$ROOT/tests/fake_android.py" $C:/tmp/fake_android.py
timeout 60 docker exec $C python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock; check "simulated Android phone setup" $?
for _ in 1 2 3 4 5; do x "grep -aq '02:00:00:00:AA:01: setup link closed' $S/storage/data/wcp/wcp.log" && break; sleep 1; done
x "grep -a '02:00:00:00:AA:01' $S/storage/data/wcp/wcp.log | tail -8" | cut -c1-160
x "grep -aq '02:00:00:00:AA:01: setup link closed' $S/storage/data/wcp/wcp.log"; check "wcpd logs the setup" $?
running; check "service still running after the Android setup" $?

echo "== one phone at a time, both kinds (the broker, src/wcp/src/ui.rs)"
# Without the access point the phone is never seen on it: the first Android session ends by itself (check_android).
wait_for "grep -q '^state=idle' $S/tmp/run/wcp/ui-state" 20; check "the first Android session over: idle" $?
x "grep -q '^phone=0C:DB:EA:F0:BE:C3|0|cp|' $S/tmp/run/wcp/ui-state && grep -q '^phone=02:00:00:00:AA:01|0|aa|' $S/tmp/run/wcp/ui-state"
check "each phone listed with its kind (cp, aa)" $?
docker exec -d $C sh -c "python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock --hold 90 > /tmp/android-hold.log 2>&1"
wait_for "grep -q '^phone=02:00:00:00:AA:01|1|aa|' $S/tmp/run/wcp/ui-state && grep -q '^state=connected' $S/tmp/run/wcp/ui-state" 20
check "the Android phone uses the car" $?
timeout 30 docker exec $C python3 -I /tmp/fake_iphone.py $S/tmp/run/wcp/fake-rfcomm.sock > /dev/null 2>&1; [ $? != 0 ]
check "a second phone (the iPhone) is refused" $?
x "grep -aq '0C:DB:EA:F0:BE:C3 refused: another phone is in use' $S/storage/data/wcp/wcp.log"; check "wcpd says why" $?
[ "$(ui 'select 0C:DB:EA:F0:BE:C3')" = ok ]; check "the iPhone chosen on the screen" $?
wait_for "grep -q 'closed by the car' /tmp/android-hold.log" 15; check "the Android phone's link closed by the car" $?
timeout 120 docker exec $C python3 -I /tmp/fake_iphone.py $S/tmp/run/wcp/fake-rfcomm.sock > /dev/null 2>&1; check "the chosen iPhone connects" $?
x "grep -q '^phone=0C:DB:EA:F0:BE:C3|1|cp|' $S/tmp/run/wcp/ui-state"; check "the iPhone in use" $?
timeout 30 docker exec $C python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock > /dev/null 2>&1; [ $? != 0 ]
check "now the Android phone is refused" $?
running; check "service still running after the switch" $?

echo "== the Phones screen's requests (desay-aa: pairing window, disconnect, a chosen phone that never comes)"
mono() { docker exec $C python3 -I -c "import time; print(int(time.monotonic()))"; }
x "grep -q '^btname=' $S/tmp/run/wcp/ui-state"; check "ui-state names the car as phones see it (btname)" $?
[ "$(ui pair)" = ok ]; check "pair answered ok" $?
wait_for "grep -q '^visible=[0-9]' $S/tmp/run/wcp/ui-state" 5; check "the pairing window in ui-state (visible)" $?
left=$(( $(x "sed -n 's/^visible=//p' $S/tmp/run/wcp/ui-state") - $(mono) ))
[ "$left" -gt 250 ] && [ "$left" -le 301 ]; check "it ends about 5 minutes from now, in CLOCK_MONOTONIC seconds ($left s)" $?
[ "$(ui pair-stop)" = ok ]; check "pair-stop answered ok" $?
wait_for "! grep -q '^visible=' $S/tmp/run/wcp/ui-state" 5; check "the window closed" $?
[ "$(ui disconnect)" = ok ]; check "disconnect answered ok" $?
wait_for "grep -q '^quiet=1' $S/tmp/run/wcp/ui-state && grep -q '^state=idle' $S/tmp/run/wcp/ui-state" 10
check "idle and quiet after disconnect" $?
timeout 30 docker exec $C python3 -I /tmp/fake_iphone.py $S/tmp/run/wcp/fake-rfcomm.sock > /dev/null 2>&1; [ $? != 0 ]
check "while quiet, the iPhone is refused" $?
timeout 30 docker exec $C python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock > /dev/null 2>&1; [ $? != 0 ]
check "and the Android phone too" $?
[ "$(ui 'select 02:00:00:00:AA:01')" = ok ]; check "the Android phone chosen on the screen" $?
x "! grep -q '^quiet=' $S/tmp/run/wcp/ui-state && grep -aq 'quiet ended: a phone was chosen' $S/storage/data/wcp/wcp.log"
check "choosing a phone ends the quiet" $?
wait_for "grep -q '^failed=02:00:00:00:AA:01|noanswer' $S/tmp/run/wcp/ui-state" 60
check "a chosen phone that never comes is reported after 45 s (failed=...|noanswer)" $?
timeout 60 docker exec $C python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock > /dev/null 2>&1; check "the Android phone then connects" $?
wait_for "! grep -q '^failed=' $S/tmp/run/wcp/ui-state" 10; check "its failure is cleared once it is connected" $?
running; check "service still running after the Phones screen's requests" $?

echo "== the shim's Android Auto lease (aa-session, src/wcp/fixtures/README.md)"
docker cp -q "$ROOT/tests/fake_shim.py" $C:/tmp/fake_shim.py
lease() { docker exec $C python3 -I /tmp/fake_shim.py $S/tmp/run/wcp/ui.sock 192.168.43.12 "$@"; }
x "grep -q '^v=1' $S/tmp/run/wcp/ui-state"; check "ui-state is version 1" $?
[ "$(ui disconnect)" = ok ]; wait_for "grep -q '^quiet=1' $S/tmp/run/wcp/ui-state" 10
lease > /tmp/shim-quiet.log 2>&1; grep -q '^err quiet' /tmp/shim-quiet.log; check "after Disconnect, no lease for any phone" $?
[ "$(ui 'select 02:00:00:00:AA:01')" = ok ]
docker exec -d $C sh -c "python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock --hold 90 > /tmp/android-lease.log 2>&1"
wait_for "grep -q '^phone=02:00:00:00:AA:01|1|aa|' $S/tmp/run/wcp/ui-state && grep -q '^state=connected' $S/tmp/run/wcp/ui-state" 20
check "the chosen Android phone uses the car" $?
docker exec -d $C sh -c "python3 -I /tmp/fake_shim.py $S/tmp/run/wcp/ui.sock 192.168.43.12 --hold 60 > /tmp/shim-end.log 2>&1"
wait_for "grep -q '^ok 02:00:00:00:AA:01' /tmp/shim-end.log" 10; check "its session gets the lease" $?
[ "$(ui 'select 0C:DB:EA:F0:BE:C3')" = ok ]
wait_for "grep -q '^end another phone was chosen' /tmp/shim-end.log" 10; check "a switch ends the session through its lease" $?
wait_for "grep -q 'closed by the car' /tmp/android-lease.log" 15; check "and closes the phone's set-up link" $?
[ "$(ui 'select 02:00:00:00:AA:01')" = ok ]
docker exec -d $C sh -c "python3 -I /tmp/fake_android.py $S/tmp/run/wcp/fake-aa.sock --hold 90 > /tmp/android-lease.log 2>&1"
wait_for "grep -q '^state=connected' $S/tmp/run/wcp/ui-state" 20
lease --hold 3 > /tmp/shim-keep.log 2>&1; grep -q '^ok 02:00:00:00:AA:01' /tmp/shim-keep.log; check "a new session, a new lease" $?
# The lease closed without the screen asking: the session ended by itself (the phone's Android Auto stopped).
wait_for "grep -q '^held=02:00:00:00:AA:01' $S/tmp/run/wcp/ui-state && grep -q '^state=idle' $S/tmp/run/wcp/ui-state" 15
check "a session that ends by itself keeps the car for its phone (held=)" $?
x "grep -aq 'session ended by itself: the Android Auto session ended' $S/storage/data/wcp/wcp.log"; check "wcpd says why" $?
running; check "service still running after the leases" $?

echo "== the car's cluster over the AirPlay tunnel (docs/how-it-works.md, docs/cluster-and-rds.md)"
# wcpd alone (still in test mode), against a stand-in for libwcp-carplay's control socket that starts the iAP2
# session inside AirPlay. Three times: wcp-car itself listening (its car.log is read), a stand-in in wcp-car's place
# (the datagrams checked byte for byte), and a stand-in on the Android Auto add-on's socket with wcp-car stopped.
x "pkill -9 -f '[/]svp/wcp/wcp-init$'; pkill -9 -f '[/]svp/wcp/bin/wcpd'; true"
x "mv $S/tmp/run/wcp/carplay.sock $S/tmp/run/wcp/carplay.sock.real"
docker cp -q "$ROOT/tests/fake_iphone_tunnel.py" $C:/tmp/fake_iphone_tunnel.py
tunnel() { # CLUSTER_SOCK
    timeout 180 docker exec -e CLUSTER_SOCK="$1" $C python3 -I /tmp/fake_iphone_tunnel.py $S $S/tmp/wcp-test/wcpd-tunnel.log \
        $B/scripts/chroot.sh /svp/wcp/bin/wcpd /tmp/run/wcp/ap.env
}
wait_for "test -S $S/tmp/run/wcp/cluster.sock && grep -q 'cpnav: listening on' $S/storage/data/wcp/car.log" 30
check "wcp-car runs (started by the card watcher) and listens on cluster.sock" $?
tunnel ""; check "the tunnel's session with wcp-car listening" $?
x "grep -q 'cpnav: link 64: CarPlay identified with route guidance' $S/storage/data/wcp/car.log &&
   grep -q 'cpnav: route guidance on' $S/storage/data/wcp/car.log &&
   grep -q 'cpnav: now playing .*Song' $S/storage/data/wcp/car.log &&
   grep -q 'cpnav: link 64: down' $S/storage/data/wcp/car.log"; check "wcp-car took the route guidance and now playing" $?
x "grep -a 'cpnav' $S/storage/data/wcp/car.log | tail -6" | cut -c1-160
x "pkill -9 -f '[/]svp/wcp/wcp-init car'; pkill -9 -f '[/]svp/wcp/bin/wcp-car'; rm -f $S/tmp/run/wcp/car.pid; true"
tunnel /tmp/run/wcp/cluster.sock; check "route guidance and now playing over the tunnel, to wcp-car's socket" $?
x "rm -f $S/tmp/run/wcp/cluster.sock"
tunnel /tmp/run/aa/cpnav.sock; check "the same to the add-on's socket while wcp-car does not listen" $?
x "grep -aE 'cluster|0x52|0x50' $S/tmp/wcp-test/wcpd-tunnel.log | tail -12" | cut -c1-160
x "grep -aq 'identification with route guidance and now playing for the cluster' $S/tmp/wcp-test/wcpd-tunnel.log"; check "wcpd logs what it declared" $?
x "rm -f $S/tmp/run/wcp/carplay.sock $S/tmp/run/aa/cpnav.sock $S/tmp/run/wcp/cluster.sock; mv $S/tmp/run/wcp/carplay.sock.real $S/tmp/run/wcp/carplay.sock
   rmdir $S/tmp/run/aa 2>/dev/null; true"

echo; [ $fails = 0 ] && echo "RESULT PASS" || echo "RESULT FAIL ($fails)"
exit $((fails > 0))
