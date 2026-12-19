# Building

## Requirements

- Docker with `linux/amd64` and `linux/arm/v7` emulation (Docker Desktop on a Mac works)
- About 15 GB of free space, and a network connection for the pinned downloads
- Your SW0317 firmware, `6RD_035_187B_TR7247_SW0317_20200303.bin` and its `.bin.md5`, in `firmware/`

## Build

```bash
./build.sh                                  # full build, from firmware/
FIRMWARE=/path/to/file.bin ./build.sh       # or with the firmware elsewhere
scripts/quick-build.sh                      # after a full build: only src/ rebuilt, a few minutes
```

Use `./build.sh` after changing `kernel/`, `config/` or the firmware; `quick-build.sh` for changes in `src/`. Both
reuse what earlier builds left in the Docker volume `rcd330-wcp-work`, so the kernel is not rebuilt each time.

`WCP_RADIO_BIN=1` in front of either also puts the radio MCU firmware with a CAN bridge into the update, built from
your firmware's own `radio.bin` and checked by every gate, and sets `WCP_MCU_BRIDGE=1` in the payload's `wcp.conf`
([radio-mcu.md](radio-mcu.md)). The MCU image and its log are in `out/mcu/`; never copy them to a card. Without the
switch the update keeps the stock `radio.bin`, and `wcp.conf` is unchanged.

| Output | Contents |
|---|---|
| `out/6RD_035_187B_TR7247_SW0317_20200303.bin` and `.md5` | The update image |
| `out/MANIFEST.md` | Every changed file and its hash |
| `out/payload/` | The files added to `/svp` |

`out/` contains your firmware: never publish it. The build never touches a radio or a card.

## What the build does

1. Downloads the pinned sources and checks their hashes (`config/pins.env`, `config/hashes.env`), and refuses
   any firmware whose SHA-256 differs.
2. Extracts the kernel and modules from your firmware and recovers the radio's symbol CRCs (`tools/recover_symvers.py`).
3. Builds the TI 3.14.57 kernel tree with the Linaro GCC 4.7 the radio was built with
   (`kernel/patches`, `kernel/configs`), then `cfg80211`, `btusb`, `rfcomm` and the RTL8821CU driver.
4. Fails unless every module import matches the radio's CRCs and version string (`tools/check-imports.py`).
5. Builds `wcpd`, `hostapd`, `dropbear` (server, client and key tools), `rtk-btfw`, `wcp-eject`, `vp-player` (with
   mbedTLS) and the preload libraries, and runs the `wcpd` unit tests on ARM.
6. Adds the payload to `svp.bin`, rebuilds the update image (`tools/desay_repack.py`) and checks that nothing else
   changed (`tests/test_package.py`). With `WCP_RADIO_BIN=1`, `radio.bin` is replaced too, after its gates
   (`scripts/build_radio_bin.sh`).

## Tests

`tests/` runs without a radio: the image checks, the station-list parser (`test_stations.c`), the host C tests
(`tests/c/run.sh`), shell tests of `wcp-init` (re-plug, radio and App-Connect mounts, the `wcp-car` loop) and of the
`ipodservice` wrapper, and `libwcp-cpnav.so` against the radio's own libiAP2 (`tests/cpnav/run.sh`). The emulator tests
are in [testing.md](testing.md). The radio MCU tools have their own tests: `scripts/test_mcu.sh`
([radio-mcu.md](radio-mcu.md#tests)).
