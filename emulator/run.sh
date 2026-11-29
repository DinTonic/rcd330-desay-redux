#!/bin/bash
# Starts display, parent compositor and the emulator. noVNC listens on port 6080.
B=/home/ubuntu/mib2emu; R=/mnt/wslg/runtime-dir; MODE=${1:-all}
mountpoint -q /proc/sys/fs/binfmt_misc || mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
mkdir -p $R /tmp/.X11-unix; chmod 700 $R; rm -f $R/wayland-0* /tmp/.X1-lock
Xvfb :1 -screen 0 800x480x24 -nolisten tcp >/tmp/xvfb.log 2>&1 &
sleep 2
DISPLAY=:1 XDG_RUNTIME_DIR=$R weston --backend=x11-backend.so --shell=kiosk-shell.so --use-pixman --width=800 --height=480 --socket=wayland-0 --idle-time=0 >/tmp/parent-weston.log 2>&1 &
sleep 3
x11vnc -display :1 -nopw -forever -shared -rfbport 5900 -quiet >/tmp/x11vnc.log 2>&1 &
websockify --web=/usr/share/novnc 6080 localhost:5900 >/tmp/novnc.log 2>&1 &
exec $B/scripts/run-emu.sh "$MODE"
