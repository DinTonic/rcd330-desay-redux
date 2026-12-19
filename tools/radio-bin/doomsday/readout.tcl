# SPDX-License-Identifier: GPL-3.0-or-later
# READ-ONLY backup of the radio MCU. Writes nothing to flash, GPNVM or the user signature.
# Run it twice into two folders and compare the hashes before trusting the dump:
#   mkdir run1 && cd run1 && openocd -f ../probe-pico.cfg -f ../target-rcd330-mcu.cfg -f ../readout.tcl
# Outputs: mcu-flash.bin (1 MB, 0x400000-0x4FFFFF: bootloader, info block, app),
#          mcu-usersig.bin (512 bytes), mcu-regs.txt (chip ID, GPNVM bits, GPBR, RSTC_MR).
# The dump is vendor firmware: keep it private, never commit it. (Per-unit data such as the coding is in an
# external EEPROM, not in this flash.)
init
reset halt
# The watchdog keeps running during OpenOCD's on-target helpers; WDT_MR.WDDIS (writable once per reset).
mww 0x400E1854 0x00008000
set f [open mcu-regs.txt w]
puts $f "CHIPID_CIDR/EXID (rev B V70Q20: 0xa1320c01 0x00000002): [read_memory 0x400E0940 32 2]"
puts $f "RSTC_MR: [read_memory 0x400E1808 32 1]"
puts $f "GPBR0-7 (the bootloader's mailbox is GPBR0-1): [read_memory 0x400E1890 32 8]"
close $f
# GPNVM0 = security bit (if set, the reads below fail: stop, see docs/radio-mcu.md). GPNVM1 = boot from flash.
# GPNVM7/8 = TCM split: record them; a restore must put them back.
atsamv gpnvm show all
flash read_bank 0 mcu-flash.bin
# User signature. Upstream master (2025-08-29 or later) has it as bank 1:
#   flash read_bank 1 mcu-usersig.bin
# Raspberry Pi OS's 0.12.0+rpt does not, so read it through the flash controller (STUI/SPUI, DS60001527 22.4.3.9;
# not yet tried on a unit): while the read mode is on, the user signature appears at 0x400000.
mww 0x400E0C04 0x5A000014
dump_image mcu-usersig.bin 0x00400000 512
mww 0x400E0C04 0x5A000015
echo "readout done: check mcu-regs.txt, and compare hashes with the second run"
shutdown
