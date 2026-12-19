#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the radio MCU firmware with the CAN bridge (docs/radio-mcu.md) from the stock radio.bin in the user's SW0317
# update, and runs every gate on it. Runs in the rcd330-mcu image (docker/mcu.Dockerfile); ./build.sh and
# scripts/quick-build.sh call it only with WCP_RADIO_BIN=1. It writes /out/mcu/radio-bin.log, and /out/mcu/radio.bin
# only once every gate has passed; scripts/package.py then puts that file into the update. out/mcu is kept apart from
# the update image in out/, so that nobody copies the MCU image to a card on its own.
# usage: build_radio_bin.sh /fw/6RD_035_187B_TR7247_SW0317_20200303.bin
set -euo pipefail
fw=$1
T=/p/tools/radio-bin
mkdir -p /out/mcu
rm -f /out/mcu/radio.bin
exec > >(tee /out/mcu/radio-bin.log) 2>&1
w=$(mktemp -d)
trap 'rm -rf "$w"' EXIT
step() { echo; echo "== $*"; }

step "the update: the pinned SW0317 image"
want=$(sed -n 's/^FIRMWARE_SHA256=//p' /p/config/pins.env)
have=$(sha256sum "$fw" | cut -d' ' -f1)
[ "$have" = "$want" ] || { echo "$fw is not the SW0317 image this project uses (SHA-256 $have)"; exit 2; }
echo "SHA-256 $have"

step "its radio.bin: radio_bin.py check-update"
python3 -I $T/radio_bin.py check-update "$fw" --platform pq --out "$w/stock.bin"
# Only the stock SW0317 radio.bin: the bridge's addresses and hooks are described for that image alone.
python3 -I - "$w/stock.bin" <<'EOF'
import hashlib, sys
sys.path.insert(0, "/p/tools/radio-bin")
import ext_build, radio_bin
md5 = hashlib.md5(open(sys.argv[1], "rb").read()).hexdigest()
if md5 != ext_build.PQ0317:
    sys.exit("refusing: the update's radio.bin (md5 %s, %s) is not the stock SW0317 one (%s)" % (
        md5, radio_bin.STOCK.get(md5, ("?", "unknown"))[1], ext_build.PQ0317))
print("stock SW0317 radio.bin, md5 %s" % md5)
EOF

step "link the CAN bridge into it: ext_build.py (prebuilt objects; the result must be the LOCK image)"
python3 -I $T/ext_build.py build "$w/stock.bin" "$w/radio.bin"

step "gate 1: radio_bin.py check --against stock"
python3 -I $T/radio_bin.py check "$w/radio.bin" --platform pq --against "$w/stock.bin"

step "gate 2: safe_boot.py verify --against stock"
python3 -I $T/safe_boot.py verify "$w/radio.bin" --against "$w/stock.bin"

step "gate 3: patch_lint.py --emulate (the static rules, then the real bootloader and app in the emulator)"
python3 -I $T/patch_lint.py "$w/radio.bin" --against "$w/stock.bin" --platform pq --emulate

step "gate 4: boot_emu.py (the real bootloader starts the app)"
python3 -I $T/boot_emu.py "$w/radio.bin"

cp "$w/radio.bin" /out/mcu/radio.bin.new
mv /out/mcu/radio.bin.new /out/mcu/radio.bin
step "radio.bin: every gate passed"
echo "out/mcu/radio.bin, md5 $(md5sum /out/mcu/radio.bin | cut -d' ' -f1), $(stat -c %s /out/mcu/radio.bin) bytes"
