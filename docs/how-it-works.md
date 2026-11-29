# How it works

The radio already has everything wireless CarPlay needs except the radio link: a CarPlay receiver
(`carplayservice`, which speaks AirPlay), an Apple authentication chip, Bluetooth and USB in its kernel, and
mDNS. The update adds a USB dongle's drivers and the missing set-up steps, and steers the stock CarPlay service to
Wi-Fi. Everything added lives in `/svp/wcp`; no stock program is changed on disk.

## A CarPlay session

1. **Bluetooth.** `wcpd` makes the dongle visible as **RCD330 AIR**. The iPhone pairs and opens iAP2 over RFCOMM.
2. **Authentication.** `wcpd` answers Apple's authentication with the radio's own MFi chip, then identifies the
   car as a wireless CarPlay accessory.
3. **Wi-Fi hand-over.** `wcpd` sends the access point's name and password (`hostapd`, WPA2, 5 GHz channel 36).
   The iPhone joins and gets an address from `udhcpd`.
4. **CarPlay.** The iPhone asks to start CarPlay. `libwcp-carplay.so`, preloaded into the stock
   `carplayservice`, starts its AirPlay server on the Wi-Fi interface instead of USB, so video, touch and audio
   run over Wi-Fi.

## Parts

| Part | What it does |
|---|---|
| Kernel modules (`cfg80211`, `btusb`, `rfcomm`, `8821cu`) | Drivers for the dongle, rebuilt from the TI 3.14.57 tree so every symbol CRC matches the radio's own kernel |
| `rtk-btfw` | Loads the dongle's Bluetooth firmware |
| `wcp-eject` | Ejects a "driver-free" dongle's virtual CD |
| `wcpd` (Rust) | The Bluetooth accessory: pairing, iAP2, authentication, Wi-Fi hand-over, the list of known phones |
| `hostapd`, `udhcpd` | The access point and its DHCP |
| `libwcp-carplay.so` | In `carplayservice`: Wi-Fi start, the audio formats and microphone packets the iPhone expects, a second session in one drive, standby |
| `libwcp-appconnect.so` | In App-Connect: the phone's name instead of "Realtek", the Phones button, no USB power cut for the dongle |
| `libwcp-radio.so` | In the radio app: station names and preset logos |
| `libwcp-info.so` | In Settings: the `Wireless CarPlay:330 Air <version>` row in System information |
| `dropbear` | SSH |
| `wcp-init` | Starts everything, watches cards, handles the dongle being plugged or unplugged and the car's standby, copies logs |

## Start-up and safety

`/svp/bin/carplayservice` is replaced by a small wrapper; the stock program is kept as
`/svp/wcp/stock/carplayservice`. At each start the wrapper:

1. checks the cards' switches;
2. runs the **stock** service at once if `wcp-off` is set, a file is missing, or three starts in a row have not
   lasted 90 seconds;
3. otherwise starts `wcp-init` and runs the stock service with `libwcp-carplay.so` preloaded.

`wcp-init` waits for the dongle, ejects its CD, loads the drivers and Bluetooth firmware, and starts the access
point, SSH and `wcpd`. If any step fails, stock CarPlay keeps running.

The App-Connect, radio and Settings apps are handled the same way: a copy of the app's folder in RAM, with the
library added, is mounted over the stock folder at start-up. The stock app on disk is untouched, and after three
starts that never reach the screen (for Settings, three System information screens that never finished drawing)
the stock app runs.

## Forgetting a phone

Each phone in App-Connect's Phones list ends in a cross. The first tap changes the row to "Forget this phone?" for
5 seconds; a second tap on the cross sends `forget <address>` to `wcpd` on `/tmp/run/wcp/ui.sock`. `wcpd` then:

- ends the session if that phone is in use (and drops it from the access point);
- removes its link key from `/storage/data/wcp/bt-keys` and from the kernel (mgmt Unpair Device), and its entry
  from `/storage/data/wcp/phones` and `last-phone`;
- lifts any Wi-Fi block a phone switch had put on its address;
- makes the car visible for pairing again if no phone is left.

The phone keeps its own pairing; forget **RCD330 AIR** in its Bluetooth settings too before pairing again.

## System information

Settings > System information gets a sixth row, `Wireless CarPlay:330 Air <version>`, from `/svp/wcp/version`
(the last commit's date and hash, or the build date; set by `scripts/common.sh`). `SysInfoDlg::UpdateInfo`
(SW0317 `bin/setting` at `0x3da94`, SW0318 at `0x3cb9c`, read with REA/Ghidra) fills the rows at `this + 0x44 + 8 * k`: part number,
hardware, software, Bluetooth when `this + 0x24` is set, then Apple CarPlay, leaving one row free. The function is
called directly from `OnToStageFinished` and `UpdateLanguage`, so `libwcp-info.so` wraps it in place (a two-word
jump and a trampoline, after dniHze's Settings hook for SW0317/SW0394) and then sets the free row up the way
`SysInfoDlg::Init` sets up a used one.

The "Update software" button is on this screen, so any doubt leaves it stock: `wcp-init` mounts the copy only for
Settings' exact MD5, the library patches only when six instruction words match SW0317, and `wcp-off`,
`wcp-info-off`, a missing or malformed version file, or three screens that never finished drawing all leave the
screen as it was. Only Settings loads the library; the updater is a separate app.

## Things that needed fixing on this radio

- **USB port mode.** The stock session start switches the radio's only USB port to device mode for a wired
  iPhone, which would cut off the dongle. The preload skips that for wireless sessions.
- **USB power cut.** At the end of a session, App-Connect cuts the port's power to reset a wired iPhone. For the
  dongle that removed Wi-Fi and Bluetooth, so it is skipped while a known dongle is on the port.
- **Audio.** The stock `airplay.conf` offers only PCM; over Wi-Fi the iPhone needs AAC-LC and Opus, and full 20 ms
  microphone packets.
- **Second session.** The stock service starts its AirPlay server once per boot; later wireless sessions now
  restart it the way the wired path does.
- **Plugged in later.** The radio would mount the dongle's driver CD ("Loading USB…"). A udev rule kept in RAM
  hands it to `wcp-hotplug` instead, which ejects it.
