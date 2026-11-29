#!/bin/bash
. /opt/mib2/mib2-env.sh
cd /storage/update/app-pkg
for p in $(sed 's/#.*//' install.lst | tr -d '\r' | grep '\.pkg'); do echo "== $p"; timeout 90 app-deploy /storage/update/app-pkg/$p 2>&1 | tail -2 | cut -c1-120; echo rc=$?; done
