#!/bin/bash
# Runs inside the emulator chroot for emulator/prompt-test.sh: the radio's PulseAudio 5.0 with a null sink that plays
# in real time, and the stand-in prompt thread against it.
T=/tmp/prompt-test
export HOME=$T XDG_RUNTIME_DIR=$T LD_LIBRARY_PATH=/opt/device/libfilt:$T/modules
cd $T || exit 1
case $1 in
start)
    ./pulseaudio -n --daemonize=yes --use-pid-file=no --exit-idle-time=-1 --dl-search-path=$T/modules \
        --log-target=file:$T/pa.log --log-level=info -L "module-null-sink sink_name=prompt rate=48000" \
        -L "module-native-protocol-unix socket=$T/pa.sock auth-anonymous=1" ;;
run) # VAR=VALUE... for the feeder (LD_PRELOAD, TEST_WIRELESS, WCP_PROMPT_BUFFER_MS)
    shift
    env PULSE_SERVER=unix:$T/pa.sock "$@" ./feeder 400 400 ;;
esac
