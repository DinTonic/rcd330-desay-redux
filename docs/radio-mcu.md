# The radio MCU (optional)

Besides its main processor, the radio has a microcontroller: a Microchip ATSAMV70Q20 (Cortex-M7, 1 MB flash). It
runs the car's CAN bus, the tuner, the radio's power and the link to the main processor. Its firmware is
`radio.bin`, one of the components of the update image.

By default the update carries the stock `radio.bin`, unchanged. With `WCP_RADIO_BIN=1` the build adds a CAN
bridge to it, made from your own stock SW0317 `radio.bin`, and turns on `wcp-car`, the program on the main processor
that uses it ([cluster-and-rds.md](cluster-and-rds.md)). The bridge itself does nothing until software on the main
processor sends it a command. This page says what it adds, what can go wrong when the MCU firmware changes, and how
it is checked.

## What the patch adds

The extension code (`src/mcu-bridge`, about 2.5 KB) is placed after the stock app. Six stock calls and eight entries
of a receive table are pointed at it, and two data words move the CAN controller's transmit buffers so that it has
one of its own. The rest of the stock app is unchanged.

| Part | What it does |
|---|---|
| CAN transmit | Sends frames for the main processor, on an allowlist: 0x67D only (BAP navigation, the cluster's navigation display). At most 30 frames a second after a burst of 10 |
| CAN receive | Forwards the frames the stock BAP stack already receives, for the IDs the main processor asks for (at most 8, for example 0x67C from the cluster) |
| Car data | Forwards 8 car frames: 0x621 (fuel), 0x35B (engine speed, coolant), 0x60E (units), 0x527 (outside temperature), 0x629, 0x62B and 0x62D (trip computer) and 0x555. Each one when it changes, and at least once a second |
| RDS | Forwards the tuner's RDS data as it reads it: a status word and 32 data bits per read, in batches of 8. The main processor decodes everything (PS, RadioText, RT+, clock time) |
| Cluster audio source | Stock command 0x72DF, mode 4, shows a player (source 0x10) on the cluster's audio page instead of PHONE. The stock Bluetooth app never sends mode 4, so calls look as before |
| Safe-boot guard | See [below](#the-safe-boot-guard) |

With the bridge idle, the emulator shows the same CAN frames on the bus and the same frames to the main processor as
stock.

## Messages

The main processor sends these through the stock `canservice` (its range 0x72E1–0x72FE), and gets the answers in
its range 0x73E1–0x73FE. IDs are big-endian; counters are little-endian.

| Command | Payload | What it does |
|---|---|---|
| 0x72F0 | `id_hi id_lo dlc data[dlc]` | Send a CAN frame. Allowed IDs only |
| 0x72F1 | `n (id_hi id_lo) × n` | Forward these received IDs (n ≤ 8; 0 clears). Cleared when the MCU's BAP stack restarts |
| 0x72F2 | none | Status: answered with 0x73F2 |
| 0x72F3 | `n (id_hi id_lo) × n` | Forward these car frames (n ≤ 8, from the list above; 0 clears). Cleared when the BAP stack restarts |
| 0x72F4 | `on` | RDS on (1) or off (0). Works before the BAP stack starts, and stays on across its restarts |

| Answer | Payload | Meaning |
|---|---|---|
| 0x73F0 | `id_hi id_lo dlc data[dlc]` | A forwarded frame, with its real length |
| 0x73F1 | `code id_hi id_lo` | A refused command: 1 ID not allowed, 2 queue full, 3 bad length, 4 BAP stack not started, 5 not one of the car frames |
| 0x73F2 | 13 bytes | Version (4), active, subscriptions, frames forwarded (2 bytes), frames sent (2), frames dropped, features, ticks held by the rate limit (2), car-frame subscriptions, RDS on |
| 0x73F3 | `id_hi id_lo flags dlc data[dlc]` | A car frame. Flags bit 1: stale, nothing new for a second |
| 0x73F4 | `8 (status_hi status_lo b0 b1 b2 b3) × 8` | Eight RDS reads; b0 bit 7 comes first. About every 216 ms on a station with RDS |

"Active" means the MCU's BAP stack has started: it starts on the first 0x655 frame from the car, with the
ignition on. Sending, forwarding and car frames need it; RDS does not. The features byte is 0x1F for this image:
bit 0 sending, bit 1 forwarding, bit 2 car frames, bit 3 RDS, bit 4 the cluster audio source.

## How the MCU is updated

- **Every update that contains a `radio.bin` writes it into the MCU.** The radio does not compare versions.
  Every SW0317 update contains one, this project's too.
- **The MCU's bootloader does the update.** It sits in the first 24 KB of flash, and an update never writes it.
  It pulls the image from the main processor region by region. Before it erases anything it checks the
  project name (`GEN2_PQ_MP2017`), and it checks each region's CRC16 before writing it.
- **An interrupted update finishes by itself.** The bootloader erases the `RUN_APPLICATION` marker first and
  writes it last. Without the marker it stays in update mode on every start, powers the main processor and pulls
  the image again.
- **A damaged image, or one for another radio, is refused** during the update. The MCU then waits in its
  bootloader until a good one comes, such as the stock update from a card.
- **At start, the bootloader checks only the marker** and an "update requested" flag in a backup register. It
  never checks the CRCs then. Only the running app can set that flag, when the main processor asks for an update
  (command 0x5413).
- **Nothing in the MCU's flash is unique to your radio.** The coding and other per-unit data are in a separate
  EEPROM. A stock `radio.bin` puts the whole flash back.

So there is one case that software cannot fix: **an image whose CRCs are right but whose app crashes or hangs
before it can take the next update.** The MCU restarts, runs the same app and crashes again. The MCU also
switches the main processor's power, so the screen probably stays dark. Only SWD helps then
([last resort](#last-resort-swd)). Stock images cannot get there; only a changed app can. The guard and the gates
exist for this case.

## The safe-boot guard

Every image the build makes carries a 152-byte guard after the app (`tools/radio-bin/safe_boot.py`):

- The app's reset vector points at the guard. It counts the app's starts in backup register GPBR7, which stock
  firmware never uses.
- Only a start after a crash (a watchdog or software reset) adds to the count. A power-on, a wake from sleep or a
  reset-pin reset starts it again, so the car's sleep and wake cycles do not add up. So does the first start after
  an update.
- The app clears the count once it is healthy: when it handles the main processor's "first connect complete"
  (0x5401 {03}). By then the link and the update handler both work.
- After two crashes in a row before that point, the third start does not run the app. The guard asks the
  bootloader for update mode instead. The bootloader then waits with the main processor powered, and the next
  update that carries a `radio.bin` rewrites the MCU.

Tested in the emulator: a crash at the app's first instruction, a crash after start-up, and a hang that only the
watchdog ends all trip the guard at the third start, and the bootloader then asks for an image. Without the guard
the same crash loops for ever. It has not been tripped on a radio, and whether the screen and the engineering menu
work while the MCU waits like this has not been tried.

**Not covered:** an app that crashes after the healthy point. It still takes 0x5413 between crashes, so an
update can get through, but only if the window is long enough.

## The gates

`scripts/build_radio_bin.sh` builds the image in the `rcd330-mcu` Docker image (`docker/mcu.Dockerfile`) and stops
at the first gate that fails. Its log is `out/mcu/radio-bin.log`.

1. **The input.** The update must be the pinned SW0317 image, and its `radio.bin` the stock SW0317 one (md5
   `2167757e445f9fde6d02f9b841ccb96f`). The bridge's addresses and hooks are described for that image only.
   Every hook site is checked against its stock instruction or data word before it is changed.
2. **The lock.** `tools/radio-bin/ext_build.py` links the prebuilt objects. The result must have md5
   `02348c1acf3faca18a640cd5971fda32`: the image that has run in a car.
3. **`radio_bin.py check --against` stock.** The project, the known bootloader, every CRC as the bootloader
   computes it, the vector table and the size. Nothing below the app may change except the CRC fields. Its WARNs
   are expected: the image is not stock, and the changed ranges are listed.
4. **`safe_boot.py verify`.** The guard is there byte for byte, chains to the stock reset handler, and the healthy
   point is the stock call.
5. **`patch_lint.py --emulate`.** Every changed byte is disassembled. Nothing may touch the flash controller, the
   backup registers, reset, the watchdogs, the bus matrix (it holds the SWD pin setting), the link to the main
   processor or the bootloader's API. The vector table and the code the update path runs must not change. Then the
   real bootloader and app run in an emulated SAM V70 (`mcu_emu.py`): the app must start, answer the main
   processor and take 0x5413, and the bootloader must then wait for an image. The app must also send the main
   processor the same frames as stock. Two kinds of WARN are expected for this image: the CAN controller's address
   (the bridge's own transmit buffer), and the 0xFF padding before the guard, which does not decode as code.
6. **`boot_emu.py`.** The real bootloader starts the app.

`scripts/package.py` then takes `out/mcu/radio.bin` only if its md5 is the lock, and `tests/test_package.py` checks
the update: only `svp.bin` and `radio.bin` differ from stock, and `radio.bin` is the lock image.

## Building it

```bash
WCP_RADIO_BIN=1 ./build.sh                  # or WCP_RADIO_BIN=1 scripts/quick-build.sh
```

| Output | Contents |
|---|---|
| `out/mcu/radio.bin` | The MCU image, already inside the update image. Do not copy it to a card on its own |
| `out/mcu/radio-bin.log` | Every gate's output |
| `out/MANIFEST.md` | Lists `radio.bin` as changed, with its md5 |

The payload's `wcp.conf` then has `WCP_MCU_BRIDGE=1`, so `wcp-car` starts and talks to the bridge
([cluster-and-rds.md](cluster-and-rds.md)). `package.py` changes only that value; `tests/test_package.py` checks
that every other line is the source's. A `WCP_MCU_BRIDGE` line in `/storage/data/wcp/wcp.conf` still wins over it.

It adds about half a minute to the build, and a minute more the first time, to make the `rcd330-mcu` Docker image.
Unset or `0`, the build leaves `radio.bin` stock and `wcp.conf` as it is in `src/boot`, and an `out/mcu/radio.bin`
left over from an earlier build is not used.

## Going back to stock

Build without `WCP_RADIO_BIN` and flash that update, or flash the stock SW0317 image from the recovery card
([install.md](install.md)). Both carry the stock `radio.bin`, and the radio writes it into the MCU during the
update. The first also leaves `WCP_MCU_BRIDGE` at its default in `wcp.conf`.

## Building from source

The objects in `src/mcu-bridge/prebuilt` were compiled once from `bridge.c` and `stub.s`, with Apple clang 21 and
the flags in `ext_build.py`. Their `MANIFEST` records the compiler, the flags, and the hashes of the sources and
the objects. The default build checks all of them, so the update gets exactly the bytes that have run in a car,
without a compiler. A changed source is refused until the objects are made again.

```bash
python3 -I tools/radio-bin/ext_build.py build STOCK_radio.bin OUT.bin --rebuild   # compile with the clang on PATH
python3 -I tools/radio-bin/ext_build.py prebuild STOCK_radio.bin                  # new prebuilt objects (maintainers)
```

- `--rebuild` compiles with whichever clang is on `PATH`. Other versions give other bytes (Debian's clang 14 does),
  and the build then prints a warning: that image has not run in a car. Other options (`--audio-source`,
  `--no-guard`, `--define`) need `--rebuild` too. The update build never uses it.
- `prebuild` writes new objects and their `MANIFEST` only if the result is the lock image. After a change to the
  bridge, `--accept-new-lock` writes them anyway and prints the md5 to put in `LOCK` in `ext_build.py`. Such an
  image needs every gate, a bench test and a car test before it replaces the lock.

## Tests

```bash
scripts/test_mcu.sh --quick       # the static checks, about a minute
scripts/test_mcu.sh               # with the emulator suites, a few minutes
```

They run `tests/radio-bin/run.sh` in the `rcd330-mcu` image, with the `radio.bin` of your SW0317 update: the image
checker against every kind of damage, the lock and the prebuilt objects, the update rehearsal, the guard in crash
loops, the patch checker against dangerous patches, the cluster audio source, and the bridge itself (every
command, the allowlist, the rate limit, car frames, RDS, and a navigation server behind it).

| Tool (`tools/radio-bin`) | What it does |
|---|---|
| `radio_bin.py` | Checks a `radio.bin` as the bootloader does, and more; `check-update` checks the one inside an update; `fix-crc` writes the CRC fields |
| `ext_build.py` | Links the bridge into the stock image, with the hooks, the CRCs and the guard |
| `safe_boot.py` | Adds and verifies the guard |
| `patch_lint.py` | The static rules, and with `--emulate` the emulator checks |
| `mcu_emu.py`, `mcu_periph.py`, `mcu_fpdp.py` | Run the real bootloader and app on an emulated SAM V70 (Unicorn), with the link, CAN, the tuner's RDS and the watchdog modelled |
| `boot_emu.py` | Runs the real bootloader on an image: does it start the app? |
| `audiosd_patch.py`, `audiosd.py`, `bap.py` | The cluster audio source on its own; the 0x72DF payload; BAP over CAN |
| `mcu_proxy.py`, `update_sink.py` | Sit between the emulated main processor and an MCU simulator. `update_sink` plays the bootloader during an update and keeps the image it would have written |
| `bridge_sim.py`, `rds_gen.py` | Play an MCU with the bridge, a cluster and an RDS station, for software on the main processor |

## Last resort: SWD

For an image that crashes early without the guard, or a guard that does not trip. The pinout of the board's SWD pads
has not been published; the community guides in [recovery.md](recovery.md) mention a header marked "MCU Debug" next
to the serial console's. Finding the signals is a bench job. The files are in `tools/radio-bin/doomsday`, for
OpenOCD.

| Signal | Pin (LQFP144) | Ball (TFBGA144) |
|---|---|---|
| SWDIO (PB6) | 79 | J11 |
| SWCLK (PB7) | 89 | F9 |
| NRST | 83 | H12 |
| ERASE (PB12) | 87 | G12 |

| File | What it does |
|---|---|
| `probe-pico.cfg` | A Raspberry Pi Pico running debugprobe: GP2 to SWCLK, GP3 to SWDIO, GP1 to NRST, and GND. Power it from its own USB; never connect its 3V3 to the radio. Recommended: it has a reset line |
| `probe-pi.cfg` | A Raspberry Pi's own GPIO header |
| `target-rcd330-mcu.cfg` | The SAM V70. It attaches under reset, because the radio's app turns the SWD pins into GPIO |
| `readout.tcl` | A read-only backup: the 1 MB flash, the user signature, the chip ID and the GPNVM bits. Run it twice and compare |
| `restore.tcl` | Writes a 1 MB image back, then sets the GPNVM bits you give it |

```bash
openocd -f probe-pico.cfg -f target-rcd330-mcu.cfg -f readout.tcl
openocd -f probe-pico.cfg -f target-rcd330-mcu.cfg -c "set DUMP full.bin; set GPNVM7 0; set GPNVM8 0" -f restore.tcl
```

- Restore your own readout, or the stock `radio.bin` padded with 0xFF to 1 MB (check it with `radio_bin.py`
  first). Use the GPNVM7 and GPNVM8 values the readout recorded. Without a readout, try 0 and 0 (the erased state;
  likely right, not proven).
- SWD skips the bootloader's project check: never write another radio's image this way.
- Never set GPNVM0 (the security bit) or lock the flash. If the security bit is ever set, only the ERASE pin
  helps: held high (through 1 kΩ to 3.3 V) from power-up for at least 15 s, it erases the whole flash and the GPNVM
  bits. Then restore over SWD.

None of this has been needed on a radio so far.
