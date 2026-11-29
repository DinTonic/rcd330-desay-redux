#!/bin/bash
# Builds the emulator for SW0317 inside the rcd330-emu container.
set -euo pipefail
B=/home/ubuntu/mib2emu; R=/repo; F=/fw; mkdir -p $B
mountpoint -q /proc/sys/fs/binfmt_misc || mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
grep -q enabled /proc/sys/fs/binfmt_misc/arm
step(){ echo; echo "=== $1 $(date +%T)"; shift; "$@"; }
step sysroot bash $R/setup/build-sysroot.sh
step deploy bash $R/deploy-scripts.sh $R
prep(){ D=/tmp/dump; rm -rf $D; mkdir -p $D/svp $D/storage/update/app-pkg $D/storage/data
 debugfs -R "rdump /etc $D" $F/extracted/os/targetfs.ext4 >/dev/null 2>&1
 for x in lib sbin usr; do debugfs -R "rdump /$x $D" $F/extracted/os/targetfs.ext4 >/dev/null 2>&1; done
 tar -xzf $F/svp.bin -C $D/svp; tar -xzf $F/app-pkg.bin -C $D/storage/update/app-pkg
 ls $D $D/svp | head -24 | tr '\n' ' '; echo; ls $D/storage/update/app-pkg | wc -l; }
step dump-from-0317 prep
step copy-dump $B/scripts/copy-dump.sh /tmp/dump
step rootfs $B/scripts/build-rootfs.sh
# patch-emu.sh's appmgr offsets (0x744f0, 0x73e0c, 0x73f18) are SW0317's own: the community project targets it.
step patch $B/scripts/patch-emu.sh
step shim $B/scripts/build-shim.sh
step glfwd $B/scripts/build-glfwd.sh
step audio $B/scripts/setup-audio.sh
echo SETUP-DONE
