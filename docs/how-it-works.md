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
| `wcpd` (Rust) | The Bluetooth accessory: pairing, iAP2, authentication, Wi-Fi hand-over, the list of known phones; route guidance and now playing for the car's cluster |
| `hostapd`, `udhcpd` | The access point and its DHCP |
| `libwcp-carplay.so` | In `carplayservice`: Wi-Fi start, the audio formats and microphone packets the iPhone expects, a second session in one drive, standby |
| `libwcp-appconnect.so` | In App-Connect: the phone's name instead of "Realtek", the Phones button, no USB power cut for the dongle |
| `libwcp-radio.so` | In the radio app: station names and preset logos, and the RDS text line ([radio-stations.md](radio-stations.md)) |
| `libwcp-cpnav.so` | In `ipodservice`: route guidance and now playing for the car's cluster from a cabled iPhone ([below](#wired-carplay)) |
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

- **Settings** come from `wcp.conf`, then an add-on's `wcp.d/*.conf`, then the radio's own copy
  ([switches-and-logs.md](switches-and-logs.md#settings)).
- **Once per boot.** If the radio restarts the CarPlay service, the wrapper runs again, but `wcp-init` leaves the
  logs and the bring-up alone while this boot's first run (`/tmp/run/wcp/init.pid`) is alive, and drivers already
  loaded are not loaded again.
- **`wcpd` exits** are followed by a restart after 5 seconds; `/tmp/run/wcp/ui-state` is removed at each exit, so
  App-Connect and the desay-aa add-on never act on a dead `wcpd`'s state.
- **The session follows `wcpd`.** If `wcpd` goes during a wireless session (it crashed, or the dongle was pulled),
  or AirPlay ends while no `wcpd` is connected, `libwcp-carplay.so` ends the session itself, so wired CarPlay works
  again at once. A `wcpd` that connects while AirPlay is up is told so straight away.
- **Standby.** A dongle plugged in while the radio is in standby is brought up when the radio is on again.

`/svp/bin/ipodservice`, which runs iAP2 for an iPod or a cabled iPhone, is replaced the same way, its stock program kept
as `/svp/wcp/stock/ipodservice` ([below](#wired-carplay)).

The App-Connect, radio and Settings apps are handled the same way: a copy of the app's folder in RAM, with the
library added, is mounted over the stock folder at start-up. The stock app on disk is untouched, and after three
starts that never reach the screen (for Settings, three System information screens that never finished drawing)
the stock app runs.

## The helpers and the CPU

The radio has one 1.18 GHz core, and SW0317 starts the CarPlay service, with everything this project starts from it,
in a CPU control group with a third of the others' share. A wireless session at 60 fps needs most of it: the USB
Wi-Fi driver, AirPlay's decryption and the compositor. Apple's audio and video threads run at realtime priority, so
no ordinary process can preempt them, but the rest competes. So the helpers around the services stay small
(car logs, 14 December 2026: about 15 new processes a second, nearly all from these shell loops, now about 1):

- **The card watcher** (`wcp-init cards`) runs at the lowest priority (nice 19). Each 2-second turn uses shell
  built-ins only. Once a minute it caps the logs with one `ls`. The kernel log goes to `/storage` every 30 seconds for
  the first 10 minutes, then at most every 2 minutes. Theme, SSH keys and card settings are read when a card is put
  in.
- **The dongle and standby checks** of the main run, every 1-2 seconds, read sysfs and `/tmp/run/wcp/power` with
  built-ins, not `cat`.
- **Logs go to a card** only when it is put in, when a phone stops projecting and at standby
  ([switches-and-logs.md](switches-and-logs.md#logs)). A copy remounts the card, writes up to a few MB and syncs.
- **A phone projecting:** the CarPlay hook wraps `ScreenStreamStart`, `ScreenStreamStop` and
  `ScreenStreamProcessData` (`src/libwcp-carplay/screen_stream.c`). libAirPlay calls them through its PLT, once per
  H.264 frame for the last. Their prototypes are not published for this plug-in, so each wrapper is a few ARM
  instructions that count the call and jump on with every register and the stack untouched (tested as ARM and as
  Thumb code under QEMU: `tests/c/run-arm.sh`). Once a second a thread reads the counts. While the video runs,
  `/tmp/run/wcp/projecting` holds `<pid> 1 wired|wireless`.
- **What it costs, measured in the car:** once a minute while the video runs, `carplay.log` gets one `load` line:

  ```
  load (wireless, 60 s): video 59.8 fps, slowest second 41; CPU 72% busy (irq 2.0%, softirq 9.0%); carplayservice 38%,
  weston 8.0%, pulseaudio 3.0%, wcpd 0.3%, hostapd 0.1%, scripts 0.4%; others: appconnect.stoc 5.0%, statusbar 2.0%, ...
  ```

  - The shares are of the CPU's time over the minute.
  - `scripts` are all shells, with what they ran.
  - The three busiest other processes follow, kernel threads among them (`ksoftirqd/0`, the Wi-Fi driver's
    `RTW_CMD_THREAD`).
  - Lower `WCP_MAX_FPS` only when these lines show the core saturated, or the frames falling short of it.

## Prompt audio

CarPlay's navigation prompts and alerts (the alt audio stream, and alert sounds) do not take music's path. The stock
CarPlay service's audio layer (libcarplayserver, SW0317) plays them through the radio's PulseAudio: a stream named
`sv-as-carplay-prompt` (`-ring` for the ring) on its one sink, `hw:MIB2AuxSound`, the radio's navigation channel. It
asks for 20 ms of buffer. One thread per stream pulls 5 ms from libAirPlay, writes it, and sleeps 4.8 ms, so each round
has 0.2 ms to spare. On the radio's one core, a wireless session's load (Wi-Fi over USB, 60 fps video, the Opus decoder
at the same priority) makes rounds slower than that, and the 20 ms run dry: crackle, and gaps while PulseAudio waits
for its buffer to fill again. Car, 14-15 December 2026, on two cars' iPhones; it stayed after the realtime buffer
(`WCP_AUDIO_BUFFER_MS`) was raised. Music is buffered AAC on another path and played cleanly throughout.

In every CarPlay session, wired or wireless, the CarPlay hook (`prompt_audio.c`, `prompt_hooks.c`):

- gives the stream `WCP_PROMPT_BUFFER_MS` (default 100 ms) of buffer when it is opened (`pa_simple_new`, imported by
  libcarplayserver through its PLT);
- lets that stream's thread sleep 2 ms instead of 4.8 (`usleep`, on that thread only), so it runs ahead and
  `pa_simple_write`, which waits while the buffer is full, keeps it at real time with the buffer full.

Prompts start up to that many ms later. `WCP_PROMPT_BUFFER_MS=0` keeps the stock stream. (Wired prompts were heard
clean; the same Android Auto symptom on a cable, desay-rcd330-android-auto issue #4, made it both.)

In every session, wired or wireless, `carplay.log` gets a `prompt audio` line for each stream when it ends and every
minute it plays: the seconds of audio written for the seconds it was open (under 100% means the thread fell behind),
the share of writes that waited for room (the buffer was full), and how many times PulseAudio ran dry (its underflow
callback, set on the `pa_simple`'s stream; not after libcarplayserver's `pa_simple_drain`, which ends each stream
and runs it out on purpose). The radio pausing a CarPlay audio type (`carplayserver_pauseaudio`) is
logged too: for prompts (type 6) it ends the stream's thread, mid-prompt if one plays.

## One phone at a time

`wcpd` is the broker for both wireless services: wireless CarPlay, and, on a radio with the desay-aa add-on
(`WCP_ANDROID=1`), wireless Android Auto. Its decisions are in `src/wcp/src/broker.rs`, a state machine with no I/O
whose tests replay what was seen in the car; `ui.rs` carries them out (hostapd, the sessions' stops, the files).

- **New phones.** Pairing offers both: an iPhone opens iAP2, and a phone with no iAP2 service is an Android phone,
  nudged into Android Auto's wireless setup. Nothing has to be chosen. The nudge opens the phone's headset gateway
  and holds it until the phone opens the set-up, 3 s at most (closed at once, it was a race Android Auto mostly
  lost).
- **New pairings only when asked for.** The car takes new pairings while no phone is known, and afterwards only
  while the pairing window is open (App-Connect's Add phone, `pair` on `ui.sock`): a numeric comparison, or a pairing
  the phone shows no code for (Just Works; each pairing is logged with which it was, from its link key's type, as
  the kernel answers a Just Works pairing without asking the agent). Outside the window the dongle
  is not visible and not bondable, and the pairing agent refuses; passkeys and PINs are always refused.
  `WCP_PAIR_AT_START=1` also opens the window for `WCP_DISCOVERABLE_SECS` after each start, as before.
- **Paired phones only.** Both RFCOMM services (iAP2, and Android Auto's set-up) ask for an authenticated, encrypted
  link (`BT_SECURITY` medium), so a device has to be paired before it gets either; outside the pairing window `wcpd`
  refuses any phone it has not paired with, and keeps no link key for one. The access point's password goes only to
  a paired phone, and to an iPhone only once it has identified itself.
- **What each phone is.** Kept with it in `/storage/data/wcp/phones` (`cp` or `aa`, from its first use).
- **One at a time.** A phone's Bluetooth link is admitted, or refused, in one step: while a phone is connecting or
  connected, any other one is refused and none is tried. Each session has an id, and an event that comes late for a
  session already ended (its AirPlay end after a switch, its link closing) is ignored.
- **Switching.** Choosing another phone ends the running session at once: CarPlay's, or an Android phone's set-up
  link and its Android Auto session (through the shim's lease, below). An old iPhone may stay on the access point,
  idle (the dongle's driver ignored hostapd's deny list, and an iPhone sent off rejoined 0.1 s later); an old
  Android phone is sent off (hostapd `DEAUTHENTICATE`), as Android Auto left on the car's Wi-Fi waits to resume
  its session and ignores the next nudge. Either is left out wherever stations are counted, and the lease refuses
  it Android Auto.
  The chosen phone keeps the car for up to 10 minutes, until its session starts.
- **A session that ends by itself** (the radio's brief standby as the engine starts, the phone's CarPlay or Android
  Auto stopping, a dropped link) keeps the car for its phone for 60 s: only it is tried and let in. An Android phone
  is nudged again at once. The keep must be earned: the session ran for 20 s, or it is at most the second short one
  in a row; after that the car is open to any phone (a phone whose sessions fail at once cannot hold it).
- **The radio off.** The CarPlay hook sends the radio's power as an event (`event power` on `carplay.sock`), in order
  with AirPlay's end, after writing `/tmp/run/wcp/power`. While the radio is in standby, no phone is called or let
  in, and a session still setting up is ended. A session that ends as the radio goes off (before or after its end is
  seen) keeps the car for its phone for 60 s from when the radio is on again. The radio off for 5 s ends
  Disconnect's quiet and the list of phones switched away from; the dip of an engine start does not.
- **Calling phones.** Paging a phone holds the dongle's Bluetooth for up to 5 s, and meanwhile no phone can call the
  car. So the car pages each known phone once at start, then each at most every 30 s to 5 minutes, at least 2 s apart,
  and a phone chosen on the screen at once (its first page 10 s long). Some iPhones never answer the car's page and
  connect only by calling it themselves: a phone that calls the car within 20 s of its second unanswered page is
  marked (`/storage/data/wcp/calls-in`) and then paged once per keep and every 10 minutes, so a wrong mark heals when
  it answers. A phone that was simply away (it connects long after) is not marked.
- **Android Auto's sessions.** The desay-aa shim asks `wcpd` before it starts each wireless Android Auto session and
  keeps that connection open while the session runs (`aa-session` on `ui.sock`, `src/wcp/fixtures/README.md`). So a
  phone that is not the one allowed (after Disconnect, a phone switched away from, any other station) is refused at
  once, the screen can end the session, and its end is known at once, even when the shim or the phone's Android Auto
  crashes. When the shim refuses a phone for a reason of its own (a session running), it says so (`aa-refused`), and
  that phone's set-up ends. Without the lease (an older shim), the session's end is its phone leaving the access
  point; once a lease has been seen, a joined Android phone whose session never asks for one is ended after 45 s.
  Once the lease is granted, the phone's Bluetooth set-up link is closed (3 s later), as CarPlay's iAP2
  link is 8 s after AirPlay is up: the session runs over Wi-Fi only, and the phone keeps Bluetooth with the car's own
  radio alone, for calls (it showed the dongle connected beside the radio for the whole session, car 2026-12-13).
- **Time limits.** An iPhone that does not start CarPlay within 90 s of its Bluetooth link, an iPhone sent the Wi-Fi
  details that does not start AirPlay within 30 s, and an Android set-up that does not get its phone onto the access
  point within 60 s are ended, so none of them holds the car.
- **CarPlay's sessions are numbered.** The hook answers `start` with the session's number and sends it with each
  `event iap`; AirPlay is credited only to the session that started it, and a stop names its session, so a late stop
  never ends the next phone's CarPlay.
- **Restarts.** The holds, Disconnect's quiet and the phones switched away from are kept in `/tmp/run/wcp/broker`.
  The phone that had the car keeps it: an iPhone for 60 s (the hook ends its session when `wcpd`'s connection
  closes), an Android phone for 15 s and nudged after 6 s, so the shim can take a lease again.

## Forgetting a phone

Each phone in App-Connect's Phones list ends in a cross. The first tap changes the row to "Forget this phone?" for
5 seconds; a second tap on the cross sends `forget <address>` to `wcpd` on `/tmp/run/wcp/ui.sock`. `wcpd` then:

- ends the session if that phone is in use;
- removes its link key from `/storage/data/wcp/bt-keys` and from the kernel (mgmt Unpair Device), and its entry
  from `/storage/data/wcp/phones`, `calls-in` and `last-phone`;
- asks for a new access point name and password (`/storage/data/wcp/ap.renew`): `wcp-init` makes them at its next
  bring-up (the next start of the radio, or after a standby of more than 2 minutes), so the forgotten phone, which
  still knows the old ones, can no longer join. The phones kept get the new ones at their next session over Bluetooth,
  as at every session; a laptop for SSH needs the new ones, from `wifi.txt` or App-Connect's Settings > About;
- opens the pairing window if no phone is left.

The phone keeps its own pairing; forget **RCD330 AIR** in its Bluetooth settings too before pairing again.

## The car's cluster

With the patched radio.bin, the instrument cluster can show CarPlay's turn-by-turn arrows and the playing track.
`wcp-car` sends them to the cluster ([cluster-and-rds.md](cluster-and-rds.md)), or the desay-aa Android Auto add-on
does on its own image. `wcpd` only asks the iPhone for them and passes them on (`src/wcp/src/cluster.rs`):

- **Asking.** In the iAP2 session inside AirPlay (not the Bluetooth one), the identification adds the
  RouteGuidanceDisplayComponent (parameter 30) and the route guidance and now-playing messages. Once identified
  and authenticated, `wcpd` sends StartRouteGuidanceUpdates (0x5200) and StartNowPlayingUpdates (0x5000).
- **Passing on.** The iPhone's 0x5201, 0x5202, 0x5204 and 0x5001 go unchanged, as datagrams, to
  `/tmp/run/wcp/cluster.sock` (`wcp-car`), or to `/tmp/run/aa/cpnav.sock` (the add-on) when only that one listens.
  They use the format of the wired path, which sends the same from `ipodservice` (link number 64).
- **Only when wanted.** Nothing is declared while nobody listens on either socket, so without them the
  identification is the same as before. `WCP_CLUSTER=0` turns it off; `WCP_CLUSTER_NOWPLAYING=0` keeps now
  playing out.
- **A rejection.** If the iPhone rejects an identification that declared them, it goes out again at once without
  them, and a flag file keeps them off: `/storage/data/wcp/cluster-np.rejected` (now playing, when it was declared)
  or `cluster-nav.rejected` (both). Delete the file to try again.

### Wired CarPlay

A cabled iPhone's iAP2 does not run in `wcpd` but in the stock `ipodservice` (`libiAP2.so` over the USB gadget,
`/dev/ttyGS0`), whose CarPlay identification declares neither. `libwcp-cpnav.so`, preloaded into it, adds them
(`src/libwcp-cpnav/wcp_cpnav.c`), with the same messages and datagrams as `wcpd`:

- **The wrapper.** `/svp/bin/ipodservice` is replaced by a small wrapper (`src/boot/ipodservice`); the stock program
  is kept, byte for byte, as `/svp/wcp/stock/ipodservice`, so `procguard` and `pidof` still see `ipodservice`. The
  wrapper runs it plain (no preload, nothing else changed) on `wcp-off`, `WCP_CLUSTER=0`, `WCP_CLUSTER_WIRED=0`,
  `cluster-nav.rejected`, a missing library, or three starts in a row that did not last 90 seconds (`ipod-fails`,
  cleared by a run that lasts or by a `wcp-on` card). Otherwise it preloads the library.
- **Only SW0317's libiAP2.** The library checks its BuildID (`92c7dddf7c18984cddfd0eccf2880dfc8e350221`), the code
  and the table it relies on in memory, and every symbol, and otherwise passes every call through. iPod links (no
  CarPlay) are never touched.
- **Through the PLT, no binary patch.** After the stock copy of a CarPlay link's message tables (`iAP2_OptionCpy`) it
  adds route guidance's (and now playing's) messages with a handler of its own, and wraps the identification's
  accepted and rejected and the authentication's callbacks; the identification (`link_PutPacketInSequence`) gets
  parameter 30. Once identified and authenticated it sends 0x5200, then 0x5000.
- **Passing on.** The iPhone's 0x5201, 0x5202, 0x5204 and 0x5001 go unchanged as datagrams to
  `/tmp/run/wcp/cluster.sock`, or, when nobody listens there, to the add-on's `/tmp/run/aa/cpnav.sock`. The link
  number is libiAP2's, 1 to 16 (`wcpd`'s is 64). As for `wcpd`, nothing is declared while nobody listens on either,
  so the identification is then the stock one.
- **A rejection** puts the link back to its stock tables before the stock code sends the identification again, so
  the iPhone gets exactly the stock one. As `wcpd` does, it is put on route guidance and now playing only when it
  names parameter 6, 7 or 30, or nothing, and then in the same two flag files, which both paths share. After
  `cluster-nav.rejected` the next cabled link is stock at once, and the wrapper keeps `ipodservice` stock from its
  next start.
- **Its log** is `cpnav.log` ([switches-and-logs.md](switches-and-logs.md#logs)).

`tests/cpnav/run.sh` runs the library against the radio's own libiAP2 ([testing.md](testing.md)). This port has not
yet run in a car; its hooks and SW0317 offsets are those of the desay-aa add-on's `libcpnav.so`.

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
