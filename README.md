<div align="center">

<img src="assets/icon.png" alt="vw-rcd330-desay-b-version-air" width="128">

# vw-rcd330-desay-b-version-air

**Wireless CarPlay for the Volkswagen RCD 330 (Desay), from one USB Wi-Fi and Bluetooth dongle, on the radio's own firmware.**

[![Radio](https://img.shields.io/badge/radio-6RD%20035%20187B-lightgrey.svg)](#supported-radios)
[![Firmware](https://img.shields.io/badge/firmware-SW0317-red.svg)](#supported-radios)
[![Dongle](https://img.shields.io/badge/dongle-RTL8821CU-orange.svg)](#the-dongle)
[![License](https://img.shields.io/badge/license-GPL--3.0-blue.svg)](LICENSE)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-donate-yellow.svg?logo=buymeacoffee)](https://buymeacoffee.com/mofman)

</div>

The Volkswagen RCD 330 (Desay `6RD 035 187B`, firmware SW0317) only does CarPlay over a cable. This project adds
wireless CarPlay: plug an RTL8821CU Wi-Fi and Bluetooth dongle into the radio's USB port, and the iPhone pairs
over Bluetooth, joins the dongle's 5 GHz access point and runs CarPlay over Wi-Fi, through the radio's own
CarPlay software and Apple authentication chip. It also gives the radio UK station names and preset logos,
shows the phone's name on App-Connect, and adds SSH for debugging.

You build an update image from **your own** SW0317 firmware. Nothing from Volkswagen, Desay or Apple is in
this repository.

<table>
  <tr>
    <td width="50%"><img src="assets/radio-stations.png" alt="The radio screen showing BBC Radio 1 as the station name, with station logos on the preset tiles"></td>
    <td width="50%"><img src="assets/appconnect-phones.png" alt="App-Connect with the Phones pop-up listing Test iPhone 15, Second iPhone and Add phone"></td>
  </tr>
  <tr>
    <td align="center"><em>Station names and preset logos from an SD card</em></td>
    <td align="center"><em>App-Connect: several phones, switched with the Phones button</em></td>
  </tr>
</table>

> [!CAUTION]
> **This rewrites your radio's firmware.** The stock updater rewrites boot components and formats `/svp` and
> `/storage`. A failed update can leave the radio without a screen, and the only proven way back is the serial
> (UART) console inside the unit. It has run in one car, with one iPhone and one dongle; it is not a finished
> product. Read [docs/install.md](docs/install.md) before flashing, keep a stock
> SW0317 image on a separate card, and use it entirely at your own risk.

## What it adds

| Feature | State |
|---|---|
| **Wireless CarPlay**: video, touch, music through the car speakers, the car's microphone in calls | ✅ |
| **Automatic reconnect** to the last phone at start-up, no action on the phone | ✅ |
| **Wired CarPlay** with the dongle unplugged | ✅ |
| **Radio station names and preset logos** from a `radio/` folder on an SD card or USB stick | ✅ |
| **App-Connect**: the phone's name instead of "Realtek", and a **Phones** button to switch between up to eight phones, or forget one (✕) | ✅ |
| **Settings > System information**: a `Wireless CarPlay:330 Air <version>` row | ✅ |
| **Colour theme**: any UI colour (or green, amber, red, blue) from a `wcp-theme` file on a card ([docs](docs/switches-and-logs.md#colour-theme)) | ✅ |
| **Dongle plugged in after start-up**, unplugged and plugged in again | ✅ |
| **Car off and back** (standby): access point and Bluetooth off to save battery, back on at power-on | ✅ |
| **SSH** into the radio from a laptop on the dongle's access point, keys only | ✅ |
| **Safety**: an off switch on a card, and fallback to stock CarPlay after three failed starts | ✅ |

Siri and navigation prompts use the same audio paths as calls and music but have not been confirmed in the car.
Longer drives and short stops (standby) are still being tested. [docs/status.md](docs/status.md) has the detail
and the known limits.

## How it works

The radio already has everything CarPlay needs except a radio link: a CarPlay receiver (`carplayservice`), an
Apple authentication chip, and a kernel with Bluetooth and USB. The update adds only files to `/svp`; the stock
programs are not modified on disk.

- **Kernel modules** for the dongle (`cfg80211`, `btusb`, `rfcomm`, `8821cu`), rebuilt from the TI 3.14.57 tree so
  that every symbol CRC matches the radio's own kernel.
- **`wcpd`** (Rust): the Bluetooth accessory. It pairs the iPhone as **RCD330 AIR**, runs iAP2 over Bluetooth,
  authenticates with the radio's own Apple chip, and sends the access point's details so the phone joins Wi-Fi.
- **`hostapd`** and **`udhcpd`**: a WPA2 access point on 5 GHz (channel 36) for the CarPlay session.
- **`libwcp-carplay.so`**: a preload for the stock `carplayservice` that starts its AirPlay session over Wi-Fi
  instead of the USB cable, and fixes the audio formats and microphone packets the iPhone expects.
- **`libwcp-appconnect.so`**, **`libwcp-radio.so`** and **`libwcp-info.so`**: preloads for the App-Connect, radio
  and Settings apps (phone names, station names and logos and the RDS text line, the System information row).
- **`libwcp-cpnav.so`**: a preload for the stock `ipodservice`, so a cabled iPhone's CarPlay also sends route
  guidance and now playing for the car's cluster, while a program on the radio takes them.
- **`wcp-init`**: starts it all, watches the card switches, ejects the dongle's virtual CD, handles hot-plug and
  standby, copies logs to the card, and falls back to stock after repeated failures.

[docs/how-it-works.md](docs/how-it-works.md) explains a session step by step, start-up and safety, and what
needed fixing on this radio.

## Supported radios

| Radio | Part number | Platform | Firmware | State |
|---|---|---|---|---|
| Volkswagen RCD 330 (Desay, "B version") | `6RD 035 187B` | PQ | SW0317 (`6RD_035_187B_TR7247_SW0317_20200303.bin`, March 2020) | Runs in the car |
| Other parts or firmware versions | | | | Not supported: the build refuses any image whose SHA-256 differs from `config/pins.env` |

SW0317 is the newer release despite its lower number (2020, kernel V19, SVP30.6), against SW0318's 2017 (V10, SVP30.3).

### The dongle

An RTL8821CU USB Wi-Fi and Bluetooth dongle (`0bda:c820` and the IDs in `src/boot/wcp.conf`). Tested with the
W69 ("JAPOO", board `YH-3`).

> [!IMPORTANT]
> Many of these dongles first appear as a driver CD (`0bda:1a2b`). The radio can eject it at every start, but that
> is a workaround, not the recommended set-up: **flash the dongle once with
> [rtl-nocd](https://github.com/mofman/rtl-nocd)** so it starts straight as Wi-Fi and connects seamlessly.

[docs/dongles.md](docs/dongles.md) lists what to buy and what to avoid.

## Requirements

- Docker with `linux/amd64` and `linux/arm/v7` emulation (Docker Desktop on a Mac works)
- About 15 GB of free space, and a network connection for the pinned downloads
- Your SW0317 firmware: `6RD_035_187B_TR7247_SW0317_20200303.bin` and its `.bin.md5`
- An RTL8821CU dongle, and a FAT32 SD card for the update

## Build

```bash
git clone https://github.com/mofman/vw-rcd330-desay-b-version-air
cd vw-rcd330-desay-b-version-air
cp /path/to/6RD_035_187B_TR7247_SW0317_20200303.bin* firmware/
./build.sh
```

Or point at the file with `FIRMWARE=/path/to/file.bin ./build.sh`. After a full build, `scripts/quick-build.sh`
rebuilds only this project's code (`src/`) and repackages the image in a few minutes.

| Output | Contents |
|---|---|
| `out/6RD_035_187B_TR7247_SW0317_20200303.bin` and `.md5` | The update image |
| `out/MANIFEST.md` | Every changed file and its hash |
| `out/payload/` | The files added to `/svp` |

The build never touches a radio or an SD card. `out/` contains your firmware: never publish it.

What the build does, step by step, and the tests: [docs/building.md](docs/building.md).

## Install

Work through [docs/install.md](docs/install.md) first. In short:

1. Copy only the new `.bin` and `.md5` from `out/` to the root of a FAT32 SD card (on a Mac, with
   `COPYFILE_DISABLE=1 cp`, so no `._` files are added), and check the MD5 on the card.
2. **Leave the dongle unplugged** for the first boot.
3. On the radio, hold **SETUP** for about 10 seconds to open the engineering menu, then **Software system >
   SWDL**. Choose the release it lists (`07.54_200303__C`), then **Continue**. (Settings > Update software only updates the Bluetooth module.)
4. When the radio has restarted and works as normal, plug in the dongle.

## Use

**Connect an iPhone.** Within 5 minutes of the radio starting, open **Settings > General > CarPlay** on the iPhone
and choose **RCD330 AIR** under Other Cars. You never type a Wi-Fi password: the radio sends it over Bluetooth.
After that, the radio reconnects by itself at each start. Up to eight phones are remembered; App-Connect's
**Phones** button switches between them. See [docs/carplay.md](docs/carplay.md).

**Station names and logos.** Put a `radio/` folder on an SD card or USB stick: `radio/fm/stations.txt` with
`radio/fm/logos/`, and the same for `am`. `tools/radio_stations.py build` makes the folder from a station list and a
folder of logos; UK lists are in `tools/radio-lists/`. See
[docs/radio-stations.md](docs/radio-stations.md).

**SSH.** Put your public key on a card as `wcp-ssh-key.pub`, join a laptop to the radio's access point (its name
and password are in `wcp-logs/wifi.txt`), and run `ssh root@192.168.43.1`. Keys only, no passwords. It is for
debugging, not a recovery path. See [docs/ssh.md](docs/ssh.md).

**Card switches.** Empty files at the root of an SD card or USB stick:

| File | Effect |
|---|---|
| `wcp-off` / `wcp-on` | Stock CarPlay from the next start / back on, and the failure counter cleared |
| `wcp-logs/` (a folder) | Receives the logs, kernel messages, a state snapshot, the USB device list and `wifi.txt` |
| `wcp-debug` / `wcp-debug-off` | The radio's own debug log on or off from the next start (copied to `wcp-logs/stock/`) |
| `wcp-radio-off` / `wcp-radio-on` | Station names and logos off or on from the next radio start |
| `wcp-appconnect-off` / `wcp-appconnect-on` | The App-Connect phone name and Phones button off or on |
| `wcp-hotplug-off` / `wcp-hotplug-on` | Handling of a dongle plugged in after start-up off at once / on from the next start |
| `wcp-ssh-key.pub` / `wcp-ssh-off` | Install an SSH key / stop SSH at once |

The full list, the log files and the settings (Bluetooth name, Wi-Fi channel and country, in `src/boot/wcp.conf`)
are in [docs/switches-and-logs.md](docs/switches-and-logs.md).

## Undo it

- **Turn it off:** a `wcp-off` card, then restart the radio. It runs stock CarPlay until a `wcp-on` card.
- **It turns itself off** after three starts that do not survive 90 seconds, and runs stock CarPlay until a
  `wcp-on` card.
- **Remove it:** flash the stock SW0317 image the same way. Stock replaces `/svp`, which removes everything this
  project added.

None of this protects against a failed update or a kernel crash; that needs the serial console
([docs/recovery.md](docs/recovery.md)).

## When something is wrong

Put a card with an empty `wcp-logs` folder in the radio and restart it. The radio copies its logs there: this
project's logs, the kernel messages (including the previous boot's), a state snapshot and the USB device list. A
`wcp-debug` card also turns on the stock services' logs. Logs are capped at about 3 MB in total on the radio.
[docs/carplay.md](docs/carplay.md#if-something-goes-wrong) has a troubleshooting table, and the
[issues](https://github.com/mofman/vw-rcd330-desay-b-version-air/issues) are open for anything else (attach the
`wcp-logs` folder, but remove `wifi.txt`).

## Testing without a car

| Tool | What it runs | Where |
|---|---|---|
| Docker emulator | The radio's apps and UI under `qemu-user`, in a browser; payload tests with fake hardware | `emulator/` |
| [vw-rcd330-desay-b-version-qemu](https://github.com/mofman/vw-rcd330-desay-b-version-qemu) | The radio's own kernel and userland in QEMU, with the real dongle passed through, the UI in a faceplate, SSH and plug-in tests | Separate repo |
| Dongle VM | A small ARM Linux VM for trying a dongle and reading its eFuse | `tools/dongle-vm/` |

<p align="center">
  <img src="assets/emulator-screenshot.png" alt="The QEMU emulator's faceplate page: the radio's own FM screen inside a picture of the radio, its live console, and the USB devices attached to it" width="900">
  <br>
  <em>The radio's own kernel and UI (here SW0317) in <a href="https://github.com/mofman/vw-rcd330-desay-b-version-qemu">vw-rcd330-desay-b-version-qemu</a>, with the dongle passed through.</em>
</p>

```bash
emulator/prepare.sh       # first time only: builds the emulator from your firmware
emulator/start.sh         # then open http://localhost:6080/vnc.html (the radio takes 3-4 minutes)
emulator/wcp-test.sh      # installs the payload with fake hardware, checks it, restores stock
```

All three are described in [docs/testing.md](docs/testing.md).

## Layout

| Path | Purpose |
|---|---|
| `src/wcp` | `wcpd`, the iAP2 and Bluetooth accessory daemon |
| `src/libwcp-carplay` | Preload that connects `wcpd` to the stock CarPlay service |
| `src/libwcp-appconnect` | Preload for App-Connect: the phone's name and the Phones button |
| `src/libwcp-radio` | Preload for the radio app: station names and preset logos |
| `src/wcp-car` | `wcp-car`: the cluster's route guidance and track, RDS, the car's data, through the patched radio MCU |
| `src/rcf-lite`, `src/iap2-csm` | `wcp-car`'s RCF client for the radio's services, and its iAP2 message decoder |
| `src/libwcp-info` | Preload for Settings: the Wireless CarPlay row in System information |
| `src/rtk-btfw` | Realtek Bluetooth firmware loader |
| `src/wcp-eject` | Switches driver-free dongles out of their virtual CD mode |
| `src/boot` | Service wrapper, start-up script and default settings |
| `kernel/` | Radio ABI patch and kernel configuration |
| `config/` | Pinned sources and hashes, and build configuration |
| `scripts/` | The build steps |
| `tools/` | Symbol recovery, import check, image repacking, the radio list tools and the ABI research scripts |
| `tests/` | Image checks and simulated hardware |
| `emulator/` | Docker emulator and payload tests |
| `firmware/` | Where your SW0317 image goes (its contents are never committed) |
| `docs/` | The guides below |

## Documentation

| Guide | Contents |
|---|---|
| [Installing](docs/install.md) | Before flashing, the cards, flashing through the engineering menu, what a flash keeps, going back to stock |
| [Using wireless CarPlay](docs/carplay.md) | Pairing an iPhone, everyday use, several phones, troubleshooting |
| [Radio station names and logos](docs/radio-stations.md) | The `radio/` card: format, building it, switches |
| [SSH](docs/ssh.md) | A shell on the radio from a laptop, and its security |
| [Switches, logs and settings](docs/switches-and-logs.md) | Every card switch, the automatic fallbacks, the log files, `wcp.conf` |
| [Dongles](docs/dongles.md) | Which dongle to buy, checking it, its virtual CD |
| [Recovery](docs/recovery.md) | The serial console and boot menu, if the radio stops reaching its screen |
| [Status](docs/status.md) | What has been tested in the car, known limits, ideas |
| [How it works](docs/how-it-works.md) | A session step by step, the parts, start-up and safety |
| [Building](docs/building.md) | Building the image, quick builds, what the build does, tests |
| [Testing without a car](docs/testing.md) | The Docker emulator, the QEMU machine and the dongle VM |

## Disclaimers

No firmware, file system images or other software from Volkswagen, Desay SV or Apple are included in or
distributed through this repository, and none will be provided on request. Use only firmware for a radio you own.

This project is not affiliated with or endorsed by Volkswagen AG, Desay SV, Apple Inc. or Realtek. CarPlay and
iPhone are trademarks of Apple Inc. Product names are used only to identify hardware.

Changing your radio's firmware may affect its warranty, and is at your own risk. The software is provided
without any warranty. Do not use the radio's screen in a way that distracts you while driving.

## Third-party code

Downloaded at build time at the versions pinned in `config/pins.env` and `config/hashes.env`, not stored here:

| Source | Used for | Licence |
|---|---|---|
| [`lvalen91/carplayd`](https://github.com/lvalen91/carplayd) | iAP2 core crate used by `wcpd` | Unlicense |
| TI Linux 3.14 through [`kontron/ti-linux-kernel`](https://github.com/kontron/ti-linux-kernel) | Kernel tree for `cfg80211`, `btusb` and `rfcomm` | GPL-2.0 |
| [`axiomware/RTL8821CU_driver_v5.8.1`](https://github.com/axiomware/RTL8821CU_driver_v5.8.1) | Wi-Fi driver, including the Wi-Fi firmware compiled into it | GPL-2.0 |
| [hostapd](https://w1.fi/hostapd/) 2.10 | Wi-Fi access point | BSD |
| [Dropbear](https://matt.ucc.asn.au/dropbear/dropbear.html) 2024.86, with `config/dropbear-authkeys-dir.patch` | SSH server | MIT-style (its `LICENSE`) |
| `rtl_bt/rtl8821c_fw.bin` and `rtl8821c_config.bin` from [`linux-firmware`](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git) | Dongle Bluetooth firmware | Realtek's redistribution terms |
| [Linaro GCC 4.7 2013.03](https://launchpad.net/linaro-toolchain-binaries) | Compiler matching the radio's kernel (build tool only) | GPL |
| [`Alonia123/RCD330-Plus-Desay-Emulator`](https://github.com/Alonia123/RCD330-Plus-Desay-Emulator) | Emulator only, not in the image | MIT |

Installed into the Docker build images from their package managers (`docker/*.Dockerfile`): Alpine 3.20 packages,
including `libnl3` (LGPL-2.1) and musl (MIT), which are linked statically into `hostapd`. These are not pinned
by hash. Rust crates come from crates.io (`libc`, MIT or Apache-2.0), with versions and checksums fixed by
`src/wcp/Cargo.lock` and `src/wcp-car/Cargo.lock`.

Stored here, from [`dniHze/desay-rcd330-android-auto`](https://github.com/dniHze/desay-rcd330-android-auto)
(GPL-3.0-or-later; the same licence applies to them):

- `src/rcf-lite`, its RCF client for the radio's services;
- `wcp-car`'s modules, from its CarLife shim;
- `src/iap2-csm`, the iAP2 message decoder, which is from
  [LIVI](https://github.com/f-io/LIVI) by Lasse Heitgres. It is GPL-3.0-or-later with an additional term under
  section 7(b), in `src/iap2-csm/NOTICE`: any work that contains it must keep the attribution "Based on LIVI by
  Lasse Heitgres (https://github.com/f-io/LIVI)" in its legal notices and documentation.

Also stored here: `tools/svp_inject.py` is copied from
[`dniHze/desay-rcd330-android-auto`](https://github.com/dniHze/desay-rcd330-android-auto) (GPL-3.0-or-later), and
the same licence applies to it. The packaging method follows that project's: change only `svp.bin` (and, with
`WCP_RADIO_BIN=1`, `radio.bin`: [docs/radio-mcu.md](docs/radio-mcu.md)), keep the stock rollback and version lines,
and keep the stock service as a fallback.

## License

[GPL-3.0](LICENSE). The kernel patch and configuration in `kernel/` are GPL-2.0, like the Linux kernel they apply
to.

## Credits

- [dniHze/desay-rcd330-android-auto](https://github.com/dniHze/desay-rcd330-android-auto), for the packaging
  method, the Settings row technique, and how the UI colour is stored and announced (its Appearance theme; the
  green theme is from its contributors).
- [Alonia123/RCD330-Plus-Desay-Emulator](https://github.com/Alonia123/RCD330-Plus-Desay-Emulator), for the radio
  emulator that made testing without a car possible.
- [lvalen91/carplayd](https://github.com/lvalen91/carplayd), for the iAP2 core.
- `src/iap2-csm`: Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI).
- The authors of hostapd, Dropbear, the RTL8821CU driver and the Linux kernel.
