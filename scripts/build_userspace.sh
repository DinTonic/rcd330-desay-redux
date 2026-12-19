#!/bin/bash
# Runs in the tools image. Builds the static ARM programs and runs the wcpd and wcp-car unit tests on ARM.
set -euo pipefail
U=/w/userspace; S=/w/stage
mkdir -p $U $S/bin $S/firmware
rm -rf $U/carplayd $U/wcp; mkdir -p $U/carplayd
tar -xzf /w/dl/carplayd.tar.gz -C $U/carplayd --strip-components=1
cp -a /p/src/wcp $U/wcp
export CARGO_HOME=/w/cargo CARGO_TARGET_DIR=/w/cargo-target RUSTFLAGS="-C target-feature=+crt-static -C relocation-model=static"
cd $U/wcp
[ -f Cargo.lock ] && L=--locked || L=
T=armv7-alpine-linux-musleabihf
cargo test --release --target $T $L 2>&1 | tail -25
cargo build --release --target $T $L 2>&1 | tail -3
cp /w/cargo-target/$T/release/wcpd $S/bin/wcpd
# wcp-car (docs/cluster-and-rds.md): the car side (MCU bridge, cluster, RDS, car data), with its two path crates.
rm -rf $U/wcp-car $U/rcf-lite $U/iap2-csm
cp -a /p/src/wcp-car /p/src/rcf-lite /p/src/iap2-csm $U/
cd $U/wcp-car
[ -f Cargo.lock ] && L=--locked || L=
cargo test --release --target $T $L 2>&1 | tail -5
cargo build --release --target $T $L 2>&1 | tail -3
cp /w/cargo-target/$T/release/wcp-car $S/bin/wcp-car
gcc -static -Os -Wall -Wextra -s -o $S/bin/rtk-btfw /p/src/rtk-btfw/rtk_btfw.c
gcc -static -Os -Wall -Wextra -s -o $S/bin/wcp-eject /p/src/wcp-eject/wcp_eject.c
rm -rf $U/hostapd; mkdir -p $U/hostapd; tar -xzf /w/dl/hostapd.tar.gz -C $U/hostapd --strip-components=1
cp /p/config/hostapd.build.config $U/hostapd/hostapd/.config
make -C $U/hostapd/hostapd -j"$(nproc)" LDFLAGS=-static hostapd >$U/hostapd.log 2>&1 || { tail -30 $U/hostapd.log; exit 1; }
strip -o $S/bin/hostapd $U/hostapd/hostapd/hostapd
# SSH server and client in one static program: dropbear, dropbearkey, dbclient and dropbearconvert
# (the radio's own dbclient is Dropbear 0.51, too old for a current OpenSSH). config/dropbear-authkeys-dir.patch makes it
# read authorized_keys from /storage/data/wcp/ssh, as root's home is on the radio's read-only system partition.
rm -rf $U/dropbear; mkdir -p $U/dropbear; tar -xjf /w/dl/dropbear.tar.bz2 -C $U/dropbear --strip-components=1
patch -d $U/dropbear -p1 < /p/config/dropbear-authkeys-dir.patch >/dev/null
( cd $U/dropbear && ./configure --enable-static --disable-zlib --disable-pam --disable-lastlog --disable-utmp \
    --disable-utmpx --disable-wtmp --disable-wtmpx --disable-pututline --disable-pututxline \
    CFLAGS="-Os -DWCP_AUTHKEYS_DIR='\"/storage/data/wcp/ssh\"'" >$U/dropbear.log 2>&1 &&
  make -j"$(nproc)" PROGRAMS="dropbear dropbearkey dbclient dropbearconvert" MULTI=1 STATIC=1 >>$U/dropbear.log 2>&1 ) ||
  { tail -30 $U/dropbear.log; exit 1; }
strip -o $S/bin/dropbearmulti $U/dropbear/dropbearmulti
cp /w/dl/rtl8821c_fw.bin /w/dl/rtl8821c_config.bin $S/firmware/
ls -l $S/bin $S/firmware
