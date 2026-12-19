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
| `wcp.conf` | Two settings for wireless CarPlay ([below](#settings-from-a-card)) |

Switches are kept on the radio, and a flash keeps them: a feature switched off stays off until its `-on` card.
`wcp-theme`, `wcp-ssh-key.pub` and `wcp.conf` are read when the card is put in (or at start-up with the card in).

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
- **Three `ipodservice` starts in a row that do not last 90 seconds** (`ipod-fails`): the stock `ipodservice`,
  without wired CarPlay's route guidance and now playing, until a `wcp-on` card.
- **`wcpd` exiting five times in a row** (`WCP_MAX_DAEMON_RESTARTS`) within one plug-in: it is not started again
  until the next plug-in, standby or start. A run of at least 10 minutes starts the count again, so only a quick
  crash loop stops it. Each exit removes `/tmp/run/wcp/ui-state`, so App-Connect never shows a dead `wcpd`'s state.

None of these protect against a failed update or a kernel crash; see [recovery.md](recovery.md).

## Logs

Make an empty folder named `wcp-logs` at the root of a card. The radio copies its logs there (unless
`WCP_CARD_LOGS=0`, [below](#a-card-copier-of-an-add-on)):

- when the card (or the folder) appears;
- when a phone stops projecting: the end of a CarPlay session, wired or wireless (an add-on can add its own, the
  desay-aa image adds Android Auto on screen: `WCP_PROJECTING_FILES`);
- when the radio goes to standby (the car switched off).

Never while a phone projects: each copy remounts the card, writes up to a few MB and syncs, on the single core the
phone's video and audio need ([how-it-works.md](how-it-works.md#the-helpers-and-the-cpu)). So for the logs of a drive,
leave the card in until the car is off, or put it in afterwards. Until 15 December 2026 the radio copied every 10
seconds while the logs changed and at least once a minute; `WCP_LOG_LIVE=1` does that again. `wcp.log` notes each copy
and why (`cards: logs copied to /media/sdcard0 (standby)`). Logs from earlier starts survive a restart, so a card
inserted after a failure still gets them.

SW0317 mounts every card and stick read-only. For the copy only, the radio remounts a card that has a `wcp-logs`
folder read-write and then read-only again; nothing else on any card is written. If the remount is refused, that
card gets no logs (`wcp.log` says so) and they stay on `/storage`. `state.txt` is made in memory at each copy, which
waits up to 3 seconds for it (a stuck driver leaves the previous one). On a card with several partitions, only the
first is looked at (`sdcard0/p1`, `usbstorage1/p1`).

| File | Contents |
|---|---|
| `wcp.log` | Start-up step by step (dongle, drivers, Bluetooth, access point) and `wcpd` (pairing, iAP2, Wi-Fi hand-over) |
| `carplay.log` | The CarPlay service: AirPlay start, session start and end, audio. `realtime audio` lines give each prompt/Siri/call stream's buffer and its late, missing, gap and re-buffer counts (every minute while they change, with the CPU load, and when the stream ends). `video stream started` / `ended` mark each session's video, wired or wireless, with its frames per second at the end. `load` lines, once a minute while the video runs: frames per second and the slowest second, then the CPU's load by process ([how-it-works.md](how-it-works.md#the-helpers-and-the-cpu)). `prompt audio` lines, for each prompt or ring stream when it ends and every minute it plays, wired or wireless: its buffer, how much audio was written for the time it was open, how many writes waited for room, and how many times PulseAudio ran dry; and each time the radio pauses a CarPlay audio type ([how-it-works.md](how-it-works.md#prompt-audio)) |
| `hostapd.log` | Phones joining and leaving the access point |
| `radio.log`, `appconnect.log`, `info.log`, `ssh.log` | The radio app, App-Connect, Settings and SSH |
| `car.log` | `wcp-car`: the MCU bridge's status, route guidance for the cluster, the AUDIO page's lines, RDS counts and the station's texts ([cluster-and-rds.md](cluster-and-rds.md)) |
| `cpnav.log` | Wired CarPlay's route guidance and now playing in `ipodservice`: how it started (or why stock), each link's steps, the first three of each message in hex, and at the link's end how many went to the cluster ([how-it-works.md](how-it-works.md#wired-carplay)). `ipodservice` starts before the logs are rotated, so this start's first lines are at the end of `cpnav.log.1` |
| `vp-player.log` | The video player, one block per video: proxy, TLS, relay requests, pipeline, screen, sound, and the details of any crash ([carplay-video.md](carplay-video.md)) |
| `dmesg.txt`, `dmesg.prev.txt` | Kernel messages from this start and the previous one |
| `state.txt` | Modules, network, Wi-Fi, Bluetooth (with its page timeout and class), processes, memory and storage |
| `usb.txt` | Every USB device and its ID |
| `wifi.txt` | The access point's name and password, and the SSH host key |
| `stock/` | The radio's own services' log (up to 2 MB of it), only while `wcp-debug` is on |
| `*.1`, `*.2`, `*.first`, `*.prev` | Earlier starts, and the parts of a log that grew past its limit |

Each log is limited to 128 KB (`WCP_LOG_CAP_KB`), about 3 MB in total. Below 20 MB free on the radio
(`WCP_LOG_MIN_FREE_KB`), logs are emptied instead of written. A card cannot show the last seconds before a freeze.

The access point's name and password are also on App-Connect's Phones screen, under Settings > About, which reads
them each time it opens ([phones-screen.md](phones-screen.md)): no card needed to join from a laptop.

`wifi.txt` holds the Wi-Fi password in plain text. After a phone is forgotten, the access point gets a new name and
password at the radio's next start (or after a standby of more than 2 minutes); `wifi.txt` then has the new ones. Delete it from the card when you no longer need it, or set
`WCP_LOG_WIFI=0`.

### A card copier of an add-on

An add-on that copies logs to cards itself sets `WCP_CARD_LOGS=0` (the desay-aa image does, in its
`/svp/wcp/wcp.d/50-desay-aa.conf`: one folder named `logs` for both projects, with names and addresses replaced
by tokens). Then the card watcher never copies to a `wcp-logs` folder; every card switch, `wcp-theme`, SSH keys
and `wcp.conf` still work, and the logs on `/storage/data/wcp` are kept and capped as before. Such a copier takes
the files above from `/storage/data/wcp` (never `ap.secret` or `ssh/`), and the state snapshot from:

```
sh /svp/wcp/wcp-init state FILE
```

It writes what `state.txt` holds to FILE (no Wi-Fi password; DHCP leases without the phones' host names) and runs
nothing else of `wcp-init`. A stuck driver can make `iw` or `hciconfig` hang, so the snapshot runs in the background:
the command returns within about 3 seconds, exit status 1 and no FILE when it did not finish (or while an earlier one
still hangs), 0 when FILE was written.

## Settings

The defaults are in `src/boot/wcp.conf` and are built into the image. They are read in this order, each file
overriding the ones before it, by the wrapper, `wcp-init` and `wcp-hotplug`:

1. `/svp/wcp/wcp.conf`, the defaults;
2. `/svp/wcp/wcp.d/*.conf`, in name order, if there are any: an add-on built into the image puts its own values
   here instead of editing `wcp.conf` (the desay-aa image: `50-desay-aa.conf`);
3. `/storage/data/wcp/wcp.conf`, a copy on the radio (over SSH), from the next start.

Two of them can also come from a card, below.

| Setting | Default | Meaning |
|---|---|---|
| `WCP_NAME` | `RCD330 AIR` | Bluetooth name the iPhone sees |
| `WCP_COUNTRY`, `WCP_CHANNEL` | `GB`, `36` | Wi-Fi country and 5 GHz channel |
| `WCP_FALLBACK_CHANNEL` | `6` | 2.4 GHz channel if no 5 GHz mode starts |
| `WCP_USB_IDS`, `WCP_USB_CDROM_IDS` | RTL8821CU IDs | Dongles to use, and the virtual-CD ID to eject |
| `WCP_PAIR_AT_START` | `0` | `0`: until the first phone has paired, the car is always visible; after that, it is visible and takes new phones only while App-Connect's **Add phone** is open. `1`: also for `WCP_DISCOVERABLE_SECS` after each start, as before. With App-Connect stock (`wcp-appconnect-off`) there is no Add phone, so set `1` to pair another phone |
| `WCP_DISCOVERABLE_SECS` | `300` | How long the car is visible for pairing after Add phone, and after each start with `WCP_PAIR_AT_START=1` |
| `WCP_STANDBY_GRACE` | `120` | Seconds after car-off before the access point and Bluetooth go off |
| `WCP_MAX_FPS` | `60` | Wireless CarPlay's video frame rate offered to the iPhone (1-60). Stock and wired CarPlay use 30; set 30 here if 60 stutters |
| `WCP_AUDIO_BUFFER_MS` | `250` | Wireless CarPlay's realtime audio (navigation prompts, Siri, calls): how many ms the radio buffers against Wi-Fi stalls (0, or 10-1000). The stock CarPlay service keeps only 80 ms over Wi-Fi, which made prompts rattly with short pauses; music is buffered separately and is not affected. `0` keeps the stock buffer. Wired CarPlay always keeps the stock buffer |
| `WCP_PROMPT_BUFFER_MS` | `100` | CarPlay's prompt audio (navigation prompts, alerts), wired and wireless, on its way to the radio's PulseAudio: how many ms are buffered (0, or 20-500). Stock is 20 ms, filled by a thread that sleeps 4.8 ms after each 5 ms it writes, which runs dry under a wireless session's load: crackle and cut-offs. With a buffer of ours the thread also sleeps 2 ms instead, so PulseAudio's full buffer paces it. Prompts start that much later. `0`: as stock, still counted ([how-it-works.md](how-it-works.md#prompt-audio)) |
| `WCP_SSH`, `WCP_LOG_WIFI` | `1`, `1` | SSH, and writing `wifi.txt` |
| `WCP_VIDEO_PROBE` | empty | Video from the iPhone ([carplay-video.md](carplay-video.md)): empty for none, `play` to play it (**experimental: nothing checks that the car is parked**) |
| `WCP_CARD_LOGS` | `1` | Logs to a card's `wcp-logs` folder; `0`: never, for an add-on that copies them itself ([above](#a-card-copier-of-an-add-on)). Every other card switch still works |
| `WCP_LOG_LIVE` | `0` | `1`: logs also go to the card every 10 seconds while they change and at least once a minute, during sessions too, as before 15 December 2026 ([Logs](#logs)) |
| `WCP_PROJECTING_FILES` | `/tmp/run/wcp/projecting` | Files that say a phone is projecting, each `<pid> <1\|0> ...`: no log copies to a card while one holds a `1` from a live process. The CarPlay hook writes the first; an add-on adds its own (desay-aa: Android Auto on screen) |
| `WCP_RADIO`, `WCP_APPCONNECT`, `WCP_HOTPLUG`, `WCP_INFO` | `1` | The radio, App-Connect, plug-in and System information features |
| `WCP_CLUSTER`, `WCP_CLUSTER_NOWPLAYING` | `1`, `1` | CarPlay route guidance and now playing for the car's cluster, asked for while `wcp-car` or the desay-aa add-on listens ([how-it-works.md](how-it-works.md#the-cars-cluster)) |
| `WCP_CLUSTER_WIRED` | `1` | The same for CarPlay over the cable (`ipodservice` with `libwcp-cpnav.so`, [how-it-works.md](how-it-works.md#wired-carplay)); `0`, or `WCP_CLUSTER=0`, keeps `ipodservice` entirely stock from its next start |
| `WCP_RDS_LINE` | `1` | The station's RadioText on a line under its name in the radio app ([radio-stations.md](radio-stations.md#the-rds-text-line)); `0` leaves it out from the next radio start |
| `WCP_CAR`, `WCP_MCU_BRIDGE` | `1`, `0` | `wcp-car`, the car side: route guidance and the track in the cluster, RDS for the radio app, the car's data. All of it needs the bridge in the patched radio.bin, and a build with `WCP_RADIO_BIN=1` sets `WCP_MCU_BRIDGE=1`. Its other settings are in [cluster-and-rds.md](cluster-and-rds.md#running) |
| `WCP_UI_PHONES`, `WCP_UI_ADD_PHONE`, `WCP_UI_FORGET`, `WCP_UI_IDLE` | `Phones`, `+ Add phone`, `Forget this phone?`, `CarPlay` | App-Connect labels |
| `WCP_UI_SCREEN` | `1` | App-Connect's Phones screen ([phones-screen.md](phones-screen.md)); `0` for the Phones button and list |
| `WCP_UI_TIPS` | `1` | The Phones screen's dialogs as the radio's own pop-ups, over the status bar like App-Connect's; `0` draws them in App-Connect |
| `WCP_APPC_OWNER`, `WCP_APPC_MD5` | empty | For an add-on that changes App-Connect itself. With `WCP_APPC_OWNER` set, App-Connect is mounted only by `wcp-init appconnect` called with the same `WCP_CALLER` (desay-aa: `aa`, from its own launcher); that caller passes the MD5 of the program now in place as `WCP_APPC_MD5`. Empty: SW0317's App-Connect, mounted at start-up |

### Settings from a card

A text file named `wcp.conf` at the root of a card can set three of the settings, with no SSH:

```
WCP_MAX_FPS=30
WCP_AUDIO_BUFFER_MS=400
WCP_PROMPT_BUFFER_MS=0
```

- Only `WCP_MAX_FPS` (1-60), `WCP_AUDIO_BUFFER_MS` (0, or 10-1000) and `WCP_PROMPT_BUFFER_MS` (0, or 20-500) are
  taken, as whole numbers. Other keys are left
  out and noted in `wcp.log`. The file is read line by line when the card is put in, never run.
- They go to `/storage/data/wcp/card.conf` and apply from the next wireless CarPlay session: no restart.
  `carplay.log` notes them at each session start (`card settings for this session`).
- The card's values win over the radio's own `wcp.conf` and the defaults. They stay after the card is taken out.
- The last card's `wcp.conf` wins. One without any of the keys clears them, and the radio's own values apply again.
