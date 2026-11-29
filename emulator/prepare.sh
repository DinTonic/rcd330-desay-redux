#!/bin/bash
# Builds the Docker emulator from the pinned community project and your SW0317 firmware.
# Set EMU_VOLUME to build into a different Docker volume.
. "$(dirname "$0")/../scripts/common.sh"
[ -f "$FIRMWARE" ] || { echo "Put the SW0317 .bin in firmware/ or set FIRMWARE=/path/to.bin" >&2; exit 2; }
VOL=${EMU_VOLUME:-rcd330-emu}; NAME=rcd330-emu-prepare-$$
docker build -q -t rcd330-wcp-tools -f "$ROOT/docker/tools.Dockerfile" "$ROOT/docker" >/dev/null
docker build -q --platform linux/arm64 -t rcd330-emu -f "$ROOT/docker/emulator.Dockerfile" "$ROOT/docker" >/dev/null
in_tools bash /p/scripts/fetch_sources.sh
in_tools python3 -I /p/scripts/extract_firmware.py "/fw/$(basename "$FIRMWARE")" /w/fw /w/emu-fw
in_tools sh -c 'rm -rf /w/emu-src; mkdir -p /w/emu-src; tar -xzf /w/dl/emulator.tar.gz -C /w/emu-src --strip-components=1'
RUN="docker run --privileged --platform linux/arm64 -v $VOL:/home/ubuntu/mib2emu -v $WORK_VOLUME:/w -v $ROOT/emulator:/e:ro"
B=/home/ubuntu/mib2emu
# Set EMU_APPS_ONLY=1 to repeat only the app installation on an already built volume.
[ -n "${EMU_APPS_ONLY:-}" ] || $RUN --rm rcd330-emu bash -c 'cp -a /w/emu-src /repo; ln -s /w/emu-fw /fw; bash /e/setup.sh'
# appmgr opens its database at startup, so these folders must exist before the services start.
$RUN --rm rcd330-emu bash -c "rm -rf $B/sysroot/storage/app $B/sysroot/storage/appinfo; mkdir -p $B/sysroot/storage/app $B/sysroot/storage/appinfo $B/sysroot/tmp/wcp-prepare; cp /e/deploy-apps.sh $B/sysroot/tmp/wcp-prepare/"
$RUN -d --name "$NAME" rcd330-emu bash /e/run.sh services >/dev/null
trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT
for _ in $(seq 150); do docker exec "$NAME" grep -aq SetSkeleton $B/sysroot/tmp/log/appmgr.log 2>/dev/null && break; sleep 2; done
sleep 30
docker exec "$NAME" bash -c "$B/scripts/chroot.sh bash /tmp/wcp-prepare/deploy-apps.sh" | grep -E '^(== |rc=)' || true
n=$(docker exec -i "$NAME" python3 -I - <<PY
import sqlite3
print(sqlite3.connect("$B/sysroot/storage/appinfo/appinfo.db").execute("select count(*) from PKG_INFO").fetchone()[0])
PY
)
[ "$n" -ge 16 ] || { echo "app installation failed: $n apps registered" >&2; exit 1; }
echo "$n apps registered. Start the emulator with emulator/start.sh"
