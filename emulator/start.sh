#!/bin/bash
# Start the RCD 330 emulator (EMU_VOLUME as for prepare.sh), then open http://localhost:6080/vnc.html?autoconnect=1&resize=scale
E=$(cd "$(dirname "$0")" && pwd)
docker rm -f rcd330-emu >/dev/null 2>&1
docker run -d --name rcd330-emu --privileged --platform linux/arm64 -p 127.0.0.1:6080:6080 \
  -v "${EMU_VOLUME:-rcd330-emu}":/home/ubuntu/mib2emu -v "$E":/e:ro rcd330-emu bash /e/run.sh all >/dev/null
echo "Starting. Open http://localhost:6080/vnc.html?autoconnect=1&resize=scale (the radio takes about 3-4 minutes)."
