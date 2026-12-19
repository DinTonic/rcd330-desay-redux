# SPDX-License-Identifier: GPL-3.0-or-later
# WRITES the radio MCU's flash from a full dump made by readout.tcl. Last resort only (docs/radio-mcu.md).
# Refuses to run unless the dump is named on the command line and is exactly 1 MB:
#   openocd -f probe-pico.cfg -f target-rcd330-mcu.cfg -c "set DUMP /path/mcu-flash.bin; set GPNVM7 0; set GPNVM8 0" -f restore.tcl
# GPNVM7/8: the values readout.tcl recorded for THIS unit (atsamv gpnvm show all). Do not guess them.
if {![info exists DUMP] || ![info exists GPNVM7] || ![info exists GPNVM8]} {
    echo "set DUMP, GPNVM7 and GPNVM8 first (see the header)"; shutdown error
}
if {[file size $DUMP] != 1048576} { echo "$DUMP is not a 1 MB full-flash dump"; shutdown error }
init
reset halt
mww 0x400E1854 0x00008000
# Lock bits survive normal resets (an ERASE clears them); unlock the whole bank before writing.
flash protect 0 0 last off
flash write_image erase $DUMP 0x400000 bin
verify_image $DUMP 0x400000 bin
atsamv gpnvm set 1
if {$GPNVM7} { atsamv gpnvm set 7 } else { atsamv gpnvm clr 7 }
if {$GPNVM8} { atsamv gpnvm set 8 } else { atsamv gpnvm clr 8 }
atsamv gpnvm show all
echo "restore done; power-cycle the radio (GPNVM changes take effect at the next reset)"
shutdown
