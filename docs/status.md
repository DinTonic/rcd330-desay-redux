# Status

Tested on one Volkswagen RCD 330 (Desay `6RD 035 187B`, SW0318) with one W69 RTL8821CU dongle and one iPhone. "In the car" means seen working
on the real radio, not yet proven over months of driving.

| Feature | State |
|---|---|
| Flashing from SD, and flashing again over this project | In the car |
| Wireless CarPlay: pairing, Apple authentication, Wi-Fi hand-over | In the car |
| Video and touch | In the car |
| Music through the car speakers; the car's microphone in calls | In the car |
| Automatic reconnect at start-up | In the car |
| Wired CarPlay with the dongle unplugged | In the car |
| Crash fallback to stock, and the `wcp-off` / `wcp-on` / `wcp-debug` cards | In the car |
| Radio station names and preset logos | In the car |
| Siri and navigation prompts | Same paths as calls and music; not yet confirmed |
| App-Connect phone name and the Phones button | In the car |
| Dongle plugged in, or unplugged and re-plugged, while running | In the car |
| Car off and on again (standby), and a second session in one drive | In the car; car test pending |
| SSH | In the car |
| Parked video from the iPhone (AirPlay to the car) ([carplay-video.md](carplay-video.md)) | In the car from Safari, loaded over SSH; in the image but off (`WCP_VIDEO_PROBE=play`): no parked check |

## SW0317

The states above are from SW0318. SW0317 (`6RD_035_187B_TR7247_SW0317_20200303.bin`) is the newer release
(March 2020: kernel V19, SVP30.6, app 07.54) despite its lower number, so the project now builds from it; the SW0318
version is the git tag `sw0318-last`. Until SW0317 has run in the car, treat every row above as emulator-tested.

What the port changed, all read from the stock SW0317 binaries (symbols, REA/Ghidra) and diffed against SW0318:

| Part | SW0317 |
|---|---|
| Kernel modules | Unchanged: same `module_layout` and vermagic; every import's CRC matches (checked at each build) |
| `libwcp-carplay` | `SVPCarPlay_Server` grew by 0x10 after +0x718: the audio sources' stub is at +0x724 (was +0x714), the session thread flag at +0x904 (was +0x8f4); `m_bIsAttach` (+0x6e4), the AirPlay config slot (+0xc4) and the Opus converter are unchanged |
| `libwcp-appconnect` | New addresses (the functions' code is unchanged); one guard's literal moved |
| `libwcp-info` | `SysInfoDlg::UpdateInfo` is the same code at `0x3da94`; all six guards moved by the same amount |
| `libwcp-radio` | No code change: symbols and offsets are the same |
| `wcp-init` | New app MD5s and patch offsets; cards with several partitions use `sdcard0/p1`, `usbstorage1/p1`; cards are mounted read-only, so `wcp-logs` copies remount the card read-write and back ([switches-and-logs.md](switches-and-logs.md#logs)) |
| Kanzi libraries | `SkButtonBaseRef`'s vtable gained two entries; the button and text slots the hooks use did not move |

## Known limits

- The SW0317 radio is FM/AM only; it has no DAB.
- With the dongle in, App-Connect's page shows Baidu CarLife and MirrorLink but not the Apple CarPlay tile.
  Wireless CarPlay does not need it: it starts by itself.
- Only RTL8821CU dongles are supported, one at a time.
- No recovery without the serial console if the radio stops reaching its screen ([recovery.md](recovery.md)).
