#!/bin/sh
# Pairing test in the dongle VM (run.sh --pair): the dongle's Bluetooth on Linux 6.1, with the kernel's own
# Realtek firmware loader (btrtl, files from linux-firmware) and the standard BlueZ service with a pairing
# agent (numeric comparison by default, Just Works with run.sh --justworks), discoverable as "330test". Compares against the radio, where our rtk-btfw loads the firmware on
# kernel 3.14 and wcpd's agent pairs. Pair from the iPhone's Settings > Bluetooth while it waits.
# usage: pairtest.sh [SECONDS] [AGENT]   AGENT: DisplayYesNo (default: numeric comparison, like a car radio;
#        every confirmation is answered yes) or NoInputNoOutput (Just Works, as wcpd uses)
SECS=${1:-60}
AGENT=$(sed -n 's/.*wcpagent=\([A-Za-z]*\).*/\1/p' /proc/cmdline); AGENT=${2:-${AGENT:-DisplayYesNo}}
echo "== Bluetooth controller (firmware loaded by Linux 6.1's btrtl)"
for i in 1 2 3 4 5 6 7 8 9 10; do [ -e /sys/class/bluetooth/hci0 ] && break; sleep 1; done
dmesg | grep -iE "bluetooth: hci0|rtl:" | tail -8
hciconfig -a hci0 2>/dev/null | grep -E "BD Address|HCI Version|LMP Version|Manufacturer"

show_steps() {
echo "== pairing steps (btmon)"
btmon -r /tmp/pair.snoop 2>/dev/null | awk '
    /^[<>] HCI/ { show = ($0 ~ /Connect Complete|IO Capability|User Confirmation|User Passkey|Simple Pairing Complete|Link Key|Authentication|Encryption Change|Disconnect Complete|Remote Host Supported Features|Secure Connections/) ; n = 0 }
    show && n < 7 && $0 !~ /^\s*$/ { print; n++ }' | grep -vE "Address:|Num handles|ncmd" | tail -n 70
}

# wcpstack=wcpd (run.sh --wcpd): our wcpd (SDP record, advertising data, pairing agent) as on the radio,
# instead of BlueZ's bluetoothd, on this kernel. Separates our Bluetooth software from the radio's kernel.
if grep -q "wcpstack=wcpd" /proc/cmdline; then
    mkdir -p /storage/data/wcp /tmp/run/wcp
    addr=$(hciconfig hci0 | sed -n 's/.*BD Address: \([0-9A-F:]*\).*/\1/p')
    printf 'WCP_BT_ADDR=%s\nWCP_HCI=hci0\nWCP_NAME=RCD330 AIR' "$addr" > /tmp/run/wcp/ap.env
    printf '\nWCP_HCI=hci0\nWCP_NAME=RCD330 AIR\nWCP_DISCOVERABLE_SECS=600\nWCP_IFACE=wlan0\nWCP_SSID=RCD330-test\nWCP_PSK=testtesttest\n' >> /tmp/run/wcp/ap.env
    # Stand-in for the radio's carplayservice hook: wcpd waits for this socket before Bluetooth. Every
    # request (only sent later, during CarPlay setup) gets an error reply.
    socat UNIX-LISTEN:/tmp/run/wcp/carplay.sock,fork SYSTEM:'while read l; do echo "err dongle-vm"; done' &
    btmon -w /tmp/pair.snoop > /dev/null 2>&1 &
    sleep 1
    echo "== wcpd running as RCD330 AIR for $SECS s: pair from the iPhone (Settings > General > CarPlay, or Bluetooth)"
    PATH=/opt/wcp/bin:$PATH /opt/wcp/bin/wcpd /tmp/run/wcp/ap.env > /tmp/wcpd.log 2>&1 &
    wcpd_pid=$!
    sleep "$SECS"
    kill "$wcpd_pid" 2>/dev/null
    echo "== wcpd log"; grep -v "\[sdp\]" /tmp/wcpd.log | tail -n 25
    echo "== SDP searches"; grep -E "SearchRequest|SearchAttribute" /tmp/wcpd.log | sort | uniq -c | head
    show_steps; echo "== pairtest done"; exit 0
fi

# A system bus that allows everything (the VM has no messagebus user; nothing else runs here).
mkdir -p /run/dbus /var/lib/bluetooth
cat > /tmp/dbus-system.conf <<'X'
<busconfig><type>system</type><listen>unix:path=/run/dbus/system_bus_socket</listen><auth>EXTERNAL</auth>
<policy context="default"><allow user="*"/><allow own="*"/><allow send_destination="*"/>
<allow send_type="method_call"/><allow receive_type="*"/></policy></busconfig>
X
dbus-daemon --config-file=/tmp/dbus-system.conf --fork --nopidfile
/usr/lib/bluetooth/bluetoothd -n > /tmp/bluetoothd.log 2>&1 &
btmon -w /tmp/pair.snoop > /dev/null 2>&1 &
sleep 3

echo "== discoverable as 330test for $SECS s (agent $AGENT): pair from the iPhone's Settings > Bluetooth now"
{
    echo "agent $AGENT"; echo "default-agent"; echo "system-alias 330test"
    echo "power on"; echo "pairable on"; echo "discoverable-timeout 0"; echo "discoverable on"
    # Answer any confirmation question with yes (harmless "invalid command" when none is pending).
    i=0; while [ $i -lt "$SECS" ]; do sleep 2; echo yes; i=$((i + 2)); done
    echo "devices Paired"; echo "quit"
} | bluetoothctl > /tmp/bluetoothctl.log 2>&1
sleep 1

echo "== result"
grep -aE "Confirm passkey|Request confirmation|Pairing successful|Failed to pair|Paired: yes|AuthenticationFailed|AuthenticationCanceled" /tmp/bluetoothctl.log | sort -u | tail -8
show_steps
echo "== pairtest done"
