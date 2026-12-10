# Card switches, logs and settings

## Switches

Empty files at the root of an SD card or USB stick. The radio checks a card when it appears; nothing on a card is
ever run.

| File | Effect |
|---|---|
| `wcp-off` | Everything this project adds is off from the next start; stock CarPlay runs. Wins over `wcp-on` |
| `wcp-on` | Back on from the next start, and the crash counter cleared |
| `wcp-radio-off` / `wcp-radio-on` | Station names and logos off / on from the next radio start ([radio-stations.md](radio-stations.md)) |
| `wcp-appconnect-off` / `wcp-appconnect-on` | App-Connect phone name and Phones button off / on |
| `wcp-info-off` / `wcp-info-on` | The 330 Air row in Settings > System information off / on from the next Settings start; `-on` also clears its crash counter |
| `wcp-hotplug-off` | Handling of a dongle plugged in after start-up off at once, and kept off. The dongle then only works if it is in at start-up |
| `wcp-hotplug-on` | Back on from the next start |
| `wcp-ssh-key.pub` | Installs SSH public keys ([ssh.md](ssh.md)) |
| `wcp-ssh-off` / `wcp-ssh-on` | SSH stopped at once and kept off / allowed again |
| `wcp-debug` / `wcp-debug-off` | The radio's own debug log on / off from the next start. While it is on, the radio shows its app version with `-trace` |

Switches are kept on the radio, and a flash keeps them: a feature switched off stays off until its `-on` card.

## Colour theme

The radio tints its whole UI (header lines, highlights, sliders) with one colour, which the car's coding chooses:
amber, red or blue. A file named `wcp-theme` at the root of a card picks another. Its first line is one of:

| In `wcp-theme` | Colour |
|---|---|
| `4BA82E`, `#4ba82e`, any `RRGGBB` | That colour |
| `green`, `amber`, `red`, `blue` | `4BA82E` (Skoda green), `FFBE00`, `E90000`, `1E28FF` |
| `auto` | The coding's colour again, at once |

The colour changes within a few seconds, with the card in. It is kept on the radio (`/storage/data/wcp/theme`), so the
card can come out; a new `wcp-theme` replaces it. Anything else in the file is ignored (`wcp.log` says so). For a
moment at start-up the radio shows the coding's colour, until the CarPlay service puts the chosen one back. `wcp-off`
leaves it to the coding from the next start. The colour lives in the radio's settings (persist items 114-116), which
stock also writes at every start; this project writes them at most 10 times per start.

## Automatic fallbacks

- **Three starts in a row that do not last 90 seconds:** stock CarPlay until a `wcp-on` card.
- **Three radio-app starts in a row whose screen never appears:** stock radio app until `wcp-radio-on`.
- **Three App-Connect starts that never reach the screen:** stock App-Connect.
- **Three System information screens that never finished drawing:** stock Settings until `wcp-info-on`.

None of these protect against a failed update or a kernel crash; see [recovery.md](recovery.md).

## Logs

Make an empty folder named `wcp-logs` at the root of a card. The radio copies its logs there when the card
appears, every 10 seconds while they change, and at least once a minute. Logs from earlier starts survive a
restart, so a card inserted after a failure still gets them.

SW0317 mounts every card and stick read-only. For the copy only, the radio remounts a card that has a `wcp-logs`
folder read-write and then read-only again; nothing else on any card is written. If the remount is refused, that
card gets no logs (`wcp.log` says so) and they stay on `/storage`. `state.txt` is made in memory and reaches the
card one copy later. On a card with several partitions, only the first is looked at (`sdcard0/p1`, `usbstorage1/p1`).

| File | Contents |
|---|---|
| `wcp.log` | Start-up step by step (dongle, drivers, Bluetooth, access point) and `wcpd` (pairing, iAP2, Wi-Fi hand-over) |
| `carplay.log` | The CarPlay service: AirPlay start, session start and end, audio |
| `hostapd.log` | Phones joining and leaving the access point |
| `radio.log`, `appconnect.log`, `info.log`, `ssh.log` | The radio app, App-Connect, Settings and SSH |
| `vp-player.log` | The video player, one block per video: proxy, TLS, relay requests, pipeline, screen, sound, and the details of any crash ([carplay-video.md](carplay-video.md)) |
| `dmesg.txt`, `dmesg.prev.txt` | Kernel messages from this start and the previous one |
| `state.txt` | Modules, network, Wi-Fi, Bluetooth, processes, memory and storage |
| `usb.txt` | Every USB device and its ID |
| `wifi.txt` | The access point's name and password, and the SSH host key |
| `stock/` | The radio's own services' log, while `wcp-debug` is on |
| `*.1`, `*.2`, `*.first`, `*.prev` | Earlier starts, and the parts of a log that grew past its limit |

Each log is limited to 128 KB (`WCP_LOG_CAP_KB`), about 3 MB in total. Below 20 MB free on the radio
(`WCP_LOG_MIN_FREE_KB`), logs are emptied instead of written. A card cannot show the last seconds before a freeze.

`wifi.txt` holds the Wi-Fi password in plain text. Delete it from the card when you no longer need it, or set
`WCP_LOG_WIFI=0`.

## Settings

The defaults are in `src/boot/wcp.conf` and are built into the image. A copy at `/storage/data/wcp/wcp.conf` on
the radio (over SSH) overrides them from the next start.

| Setting | Default | Meaning |
|---|---|---|
| `WCP_NAME` | `RCD330 AIR` | Bluetooth name the iPhone sees |
| `WCP_COUNTRY`, `WCP_CHANNEL` | `GB`, `36` | Wi-Fi country and 5 GHz channel |
| `WCP_FALLBACK_CHANNEL` | `6` | 2.4 GHz channel if no 5 GHz mode starts |
| `WCP_USB_IDS`, `WCP_USB_CDROM_IDS` | RTL8821CU IDs | Dongles to use, and the virtual-CD ID to eject |
| `WCP_DISCOVERABLE_SECS` | `300` | How long the car is visible for pairing |
| `WCP_STANDBY_GRACE` | `120` | Seconds after car-off before the access point and Bluetooth go off |
| `WCP_MAX_FPS` | `60` | Wireless CarPlay's video frame rate offered to the iPhone (1-60). Stock and wired CarPlay use 30; set 30 here if 60 stutters |
| `WCP_SSH`, `WCP_LOG_WIFI` | `1`, `1` | SSH, and writing `wifi.txt` |
| `WCP_VIDEO_PROBE` | empty | Video from the iPhone ([carplay-video.md](carplay-video.md)): empty for none, `play` to play it (**experimental: nothing checks that the car is parked**) |
| `WCP_RADIO`, `WCP_APPCONNECT`, `WCP_HOTPLUG`, `WCP_INFO` | `1` | The radio, App-Connect, plug-in and System information features |
| `WCP_UI_PHONES`, `WCP_UI_ADD_PHONE`, `WCP_UI_FORGET`, `WCP_UI_IDLE` | `Phones`, `+ Add phone`, `Forget this phone?`, `CarPlay` | App-Connect labels |
