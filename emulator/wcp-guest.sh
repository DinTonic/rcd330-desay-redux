#!/bin/bash
# Runs inside the emulator chroot: restarts carplayservice through the candidate wrapper.
. /opt/mib2/mib2-env.sh
grep -vE '^\s*(mount|echo on|\. /home/root|export LD_PRELOAD)' /svp/etc/env_setup.sh > /tmp/env_setup.emu.sh
. /tmp/env_setup.emu.sh
export LD_LIBRARY_PATH=/svp/lib:/svp/lib/hw:/opt/device/libfilt:/svp/lib/gstreamer/libs
export SVP_DEBUG_OUTPUT=console SVP_ENABLE_CGROUP=false SVP_ENABLE_PROCGUARD=false
. /opt/mib2/mib2-env.sh
pkill -9 -f "carplayservice --debug-output" 2>/dev/null
pkill -9 -f "/svp/wcp/bin/wcpd" 2>/dev/null
pkill -9 -f "/svp/wcp/wcp-init" 2>/dev/null
sleep 2
rm -rf /tmp/run/wcp; mkdir -p /tmp/run/wcp /tmp/log
pgrep -f "[.]/mdnsd" >/dev/null || (cd /svp/bin && setsid nohup ./mdnsd > /tmp/log/mdnsd.log 2>&1 < /dev/null &)
sleep 1
[ "$1" = fake-mfi ] && export LD_PRELOAD=/tmp/wcp-test/fake-mfi.so${LD_PRELOAD:+:$LD_PRELOAD}
cd /svp/bin
setsid nohup ./carplayservice --debug-output console > /tmp/log/carplayservice.log 2>&1 < /dev/null &
