# Parked video from the iPhone (experimental)

iOS 27 can hand a video to the car while parked: in Safari (and other apps that use AirPlay), press AirPlay and
choose the car. The car fetches the video itself, through the iPhone's internet connection, and plays it on its own
screen with sound. This radio's stock CarPlay receiver predates the feature; this project adds it.

**Status, 2 December 2026:** works end to end from Safari on iOS 27.0.1 (an MP4 with H.264 and AAC): picture and
sound about 2 s after choosing the car, the start position honoured, pause and scrubbing from the iPhone, and on
stop the CarPlay screen and the radio's previous source come back. **Nothing yet checks that the car is parked**, so
**the image has it switched off**: `vp-player` is installed (`/svp/wcp/bin/vp-player`, with root certificates in
`/svp/wcp/ca.pem`), but the car offers video only with `WCP_VIDEO_PROBE=play` in `/storage/data/wcp/wcp.conf` (from
the next start; at your own risk). For trying changes, the copies in `/tmp` below are used in place of the
image's.

## How it works

| Part | Where | What it does |
|---|---|---|
| Video receiver | `src/libwcp-carplay/video_probe.c` (in the preload, `WCP_VIDEO_PROBE=play`) | Offers `videoPlayback` in SETUP and `videoPlaybackInfo` in `/info`; answers the iPhone's settings and video remote-control streams (type 130); starts `vp-player` on `insertPlayQueueItem`; passes `setRate`, `seek` and `stop` to it; answers `playbackInfo` |
| Proxy details | the preload | The iPhone sends `setProxyParameters` (address, port, a 32-byte key, an identity and a login) at the start of every session; they are written to `/tmp/run/wcp/video-proxy` (mode 0600, RAM only) |
| Player | `src/video-player/vp_player.c` | Fetches the video through the iPhone's proxy, serves it to GStreamer on a local port, puts the picture on screen and asks for the audio source |
| Index mover | `src/video-player/vp_mp4.c` | Serves MP4 files whose index is at the end as if it were at the start |
| Audio source | the preload, FIFO `/tmp/run/wcp/video-audio` | Switches the radio to its CarPlay media source while the video has sound |

### The iPhone's proxy

The video's URL is on the internet; the radio only reaches it through the iPhone.

- TCP to the iPhone's IPv6 link-local address on the access point, then **TLS 1.3 with an external pre-shared key**:
  the 32-byte key as is, the 16-byte identity, **SHA-384** (with SHA-256 the binder fails, alert 51; TLS 1.2 gets
  alert 70). mbedTLS 3.6 fixes SHA-256 for external PSKs, so `scripts/build_video_player.sh` patches it.
- Then `CONNECT host:port` with `Proxy-Authorization` (the login), then TLS to the website inside that connection,
  checked against `/tmp/vp-ca.pem`. The radio's clock reads 2017, so certificate dates are not checked; the chain,
  signatures and host name are.
- The proxy answers `200` at once and connects onwards only when the radio sends something.
- About 2 MB/s was measured through it. 720p is comfortable; 1080p was choppy once over it, though the radio plays
  1080p60 smoothly from a local file.

### Playback

`souphttpsrc ! qtdemux ! h264parse ! ducatih264decvpe ! waylandsink`, with `aacparse ! ci_aacdec ! alsasink` for
sound. Findings on the car:

- **Decoder:** Desay's `ducatih264decvpe` (IVA-HD decoder with VPE scaling built in, as the stock media code uses it)
  gives a clean 800×480 picture. The plain decoder straight into the sink showed its padding and flickered.
- **Screen:** Desay's `waylandsink` makes ILM surface 20000000 + pid. It needs a `wl_display.sync` on its own
  connection before it creates the surface. The player puts it on top of layer 2000, letterboxed (16:9 is 800×450),
  and sets CarPlay's surfaces on that layer to opacity 0 while playing; they are restored on quit, SIGTERM, SIGINT,
  SIGHUP and crashes, but not after SIGKILL. `ilm_surfaceSetOpacity` takes a **double** in this ILM build.
- **Sound device:** ALSA `default` is `hw:MIB2HiFi`, a plain hardware device. The iPhone sets up its own music
  stream just before handing over the video and closes it about 0.2–0.6 s later, so the player waits up to 5 s for
  the device. PulseAudio is no fallback: the radio's `pulsesink` does not match its GStreamer (the pipeline never
  starts). If ALSA stays busy, the video plays without sound.
- **Audio source:** ALSA `default` is heard only while the source manager has CarPlay media (source 25) active;
  otherwise FM keeps playing. `carplayservice` switches with `SVPCarPlay_Server::Audio_StatusChange(this, type,
  status)` (type 0 media; status 0 request, 1 release, 2 confirm), which calls
  `SVPSourceStub_CarPlay::RequestSource(this + 0x6a8, 25)` (`SVPSource::Request`, then `Confirm`) in SW0317. It is
  normally called only when the iPhone takes main audio. The player writes `on` to the FIFO when its file has sound
  and `off` when it stops; the preload releases the source only if it took it.
- **Index at the end:** many MP4s keep their index (`moov`) after the media (`mdat`). GStreamer 1.2.4's `qtdemux`
  reads the start, jumps to the index, parses it, and never asks for the media again. The player probes the file
  before the pipeline starts, fetches the end of the file once, adds the index's size to every chunk offset
  (`stco`/`co64`), and serves a view with the index first; each range GStreamer asks for is mapped onto the
  original. Files that are already index-first, fragmented, or would overflow a 32-bit offset are served as they are.

### Double-tap zoom (built 9 December 2026, not yet tried in the car)

`carplayservice` reads the touch screen itself, not through Wayland (REA/Ghidra of SW0317):
`SVPCarPlay_Server::_carplaySingleTouchReadThread` polls libinput (`SVPCarPlay_TouchEvent::HandleEvent`, slot 0
only, coordinates scaled to `/dev/fb0`'s 800×480), and `_carplaySingleTouchThread` hands each one to
`carplayserver_SingleTouchReport(pressed, x, y)` in `libcarplayserver.so` (through the PLT; pressed is repeated
about every 16 ms while a finger rests), which posts the HID report to the iPhone. The preload wraps that function.

- While the picture is on screen (the player's status line says `shown=1`: it is up and CarPlay's surfaces are
  hidden), **touches do not reach the iPhone**; they would press buttons on a CarPlay screen nobody can see. If a
  finger is resting when the video appears, the iPhone is sent a release first.
- A double tap (two taps under 300 ms each, the second starting within 400 ms and 60 px of the first) sends
  `zoom <x> <y>` to the player. It zooms 2× with the tapped point kept under the finger, filling the screen as far
  as the picture allows; a second double tap zooms back out. Only the ILM source and destination rectangles change,
  so the decoder and the stream are untouched. A new picture (an HLS restart when the phone turns) starts unzoomed.

## Building

```bash
scripts/build_video_player.sh      # out/video-player/vp-player and libwcp-carplay.so (with the receiver)
tests/vp_mp4_test.sh               # host test of the index mover: decoded frames must match (needs cc and ffmpeg)
```

These are the SSH-test copies; the image builds the same `vp-player` (`scripts/build_vp_player.sh`, called from
`scripts/build_kernel.sh` and `scripts/quick-build.sh`) and library. `build_video_player.sh` needs the toolchain a
full `./build.sh` left in the work volume; mbedTLS 3.6.8 is pinned in `config/pins.env` with the other downloads.

## Trying it

Parked, with wireless CarPlay connected and a laptop on the access point ([SSH](ssh.md)). Delete the old library
before copying: a running `carplayservice` may have it loaded.

```bash
ssh -i ~/.ssh/rcd330 root@192.168.43.1 rm -f /tmp/libwcp-carplay.probe.so /tmp/vp-player
scp -O -i ~/.ssh/rcd330 out/video-player/libwcp-carplay.so root@192.168.43.1:/tmp/libwcp-carplay.probe.so
scp -O -i ~/.ssh/rcd330 out/video-player/vp-player root@192.168.43.1:/tmp/vp-player
scp -O -i ~/.ssh/rcd330 /etc/ssl/cert.pem root@192.168.43.1:/tmp/vp-ca.pem
ssh -i ~/.ssh/rcd330 root@192.168.43.1 chmod 755 /tmp/vp-player
ssh -i ~/.ssh/rcd330 root@192.168.43.1 sh -s play < scripts/video_probe_radio.sh
```

`play` restarts `carplayservice` with the test library (the iPhone reconnects after about 20 s). Do not simply kill
`carplayservice`: its supervisor would rerun `wcp-init` and start a second access point. The script explains, and
also offers `status`, `off`, `log` and `on`. Each switch restarts `wcpd` once, and five are allowed per radio start:
after about four, restart the radio.

Then, in Safari, play a video, press AirPlay and choose the car. `vp-player` is started fresh for each video, so a
new build only needs copying (delete the old file first).

**By hand**, without the iPhone's AirPlay button (CarPlay must still be connected for the proxy):

```bash
ssh -i ~/.ssh/rcd330 root@192.168.43.1 'export XDG_RUNTIME_DIR=/tmp/weston/0-runtime-dir;
  sleep 30 | /tmp/vp-player play "https://…/some.mp4"'      # plays until its input closes
ssh -i ~/.ssh/rcd330 root@192.168.43.1 '/tmp/vp-player fetch "https://…/some.mp4" 2000000'   # network only
```

### Logs

| File (on the radio) | Contents |
|---|---|
| `vp-player.log` | The player: proxy, TLS, relay requests, pipeline, screen, sound. In `/storage/data/wcp` (capped like the others, copied to a card's `wcp-logs`); `/tmp/vp-player.log` if `/storage` refuses |
| `/storage/data/wcp/carplay.log` | Short `video …` markers from the preload |
| `/storage/data/wcp/video-probe/run-NN/probe.log` | Every message to and from the iPhone, decoded (contains session keys: keep private). Recorded in `log` and `on` mode, and in `play` mode only with `WCP_VIDEO_RECORD=1` (the test script sets it) |
| `/tmp/vp-carplayservice.log` | The stock AirPlay library's own log while the test library runs |

### Player settings (environment)

| Variable | Effect |
|---|---|
| `VP_PIPELINE` | Replaces the pipeline (`%s` is the local media URL), e.g. `filesrc` for local files |
| `VP_AUDIO=0` | No sound branch |
| `VP_AUDIO_SINK` | The whole sound sink, properties included |
| `VP_AUDIO_WAIT_MS` | How long to wait for a busy ALSA device (default 5000) |
| `VP_AUDIO_SOURCE=0` | Leave the radio's audio source alone |
| `VP_FASTSTART=0` | Serve files as they are, without moving the index |
| `VP_FILL=1` | Fill the screen and trim the sides instead of letterboxing |
| `VP_HIDE_OTHERS=0` | Leave CarPlay's surfaces visible |
| `VP_RAISE=0`, `VP_SURFACE`, `VP_LAYER`, `VP_CROP`, `VP_RECT` | Screen placement |
| `VP_TLS_DEBUG=1`–`4`, `VP_QUIET=1` | More or no messages |

## Screen casting (HLS)

Tested in the car on 9 December 2026 with **CarTV** (screen-recording cast), and working: portrait and landscape,
whole picture, no flicker, the phone turned while casting.

- **What the app sends.** Low-Latency HLS from its own server on the iPhone (`/mirror/index.m3u8`, reached through the
  iPhone's proxy like any other video): fragmented MP4, 1 s segments made of 0.2 s parts, no sound. Portrait is
  592x1280, landscape 1280x592; turning the phone starts a new init segment (`init_1.mp4`, a new
  `EXT-X-DISCONTINUITY-SEQUENCE`). The server keeps only the last few segments.
- **How vp-player plays it.** The radio's GStreamer has no HLS element, so the player reads the playlist itself (logged
  as `hls playlist: ...`), picks an H.264 variant from a master playlist, and relays the init segment and then the
  parts (or whole segments when there are no parts) through the iPhone's proxy as one stream into qtdemux (fragmented
  MP4) or tsdemux (MPEG-TS). A live stream starts at the newest independent part, re-reads the playlist every 150 ms
  (`VP_HLS_POLL_MS`; `VP_HLS_PARTS=0` uses whole segments), shows frames as decoded (`sync=false`, 1 s queue) and waits
  at most 0.5 s for the sound device. When the init segment changes (the phone turned), the player starts itself
  again in place (same process, so the receiver and the iPhone see nothing) and sizes the pipeline for the new picture.
- **Tall pictures go around vpe.** vpe takes at most about 1080 lines of input: a 592x1280 picture through it lost its
  bottom, looked narrow and was garbled in motion. So HLS taller than 1080 goes straight from `ducatih264dec` to the
  sink ("direct"); everything else (landscape casts, files) keeps Desay's `ducatih264decvpe`. On the direct path the
  sink shows the decoder's own buffers, which flickered as the decoder reused them, so the player keeps the last 6
  (`VP_HOLD`); and the picture is cropped at x 16, y 24 (the decoder's padding), which showed it whole.
- **Delay.** Two things on the radio's side mattered (car, 9 December 2026, "a lot better"): the decoder held up to
  16 frames (about 0.5 s) because CarTV's H.264 (High profile) says nothing about frame order, so the player checks a
  fresh part's `trun` boxes and, when no frame has a composition offset (CarTV's do not), sets `max-reorder-frames=0`
  (`VP_REORDER_AUTO=0` leaves it); and the part being made (`EXT-X-PRELOAD-HINT`) is asked for at once, the phone
  answering the moment it exists (`VP_HLS_HINTS=0` polls only). A hint fails only where the phone is turned (the new
  init segment), which is expected. What is left is mostly the phone's (screen recording, encoding, packaging).
- **Not supported:** encrypted segments (`EXT-X-KEY`), seeking in a live stream.

Ruled out on the way (car, 9 December 2026), for whoever tries again: a capsfilter after the decoder is refused
("Output caps are unfixed: EMPTY"); vpe's output `width` must be a multiple of 16 (296 garbled every frame); a
software `videoscale` after the decoder misreads its padded buffers (four small wrongly coloured copies); vpe at any
output size still cuts tall pictures. The decoder itself handles 592x1280.

**Settings for tests** (environment of vp-player; on the radio, `/tmp/vp-player` can be a small script that sets them
and runs the real player): `VP_DIRECT=1|0`, `VP_HOLD`, `VP_CROP=x,y,w,h` (the shape is kept), `VP_DEC_PROPS` (e.g.
`max-reorder-frames=0` on the direct path, or `vpe::width=... vpe::height=...`), `VP_SINK_SYNC`, `VP_QUEUE_MS`,
`VP_HLS`, `VP_HLS_PARTS`, `VP_HLS_POLL_MS`, `VP_HLS_HINTS`, `VP_REORDER_AUTO`, `VP_HLS_MAX_BW`, and `VP_PIPELINE` for the
whole pipeline.

## Limits and open work

- **Speed lock (2026-12-09).** vp-player stops the video when the car moves (5 km/h or more for 0.6 s) and refuses
  one asked for while moving, ending it as a finished video ("ended"), not an error: an error made the iPhone restart
  the CarPlay session, and with it the proxy. The speed is canservice's (libcan listener, MCU
  message `7342`, 0.01 km/h, checked against the speedometer); no value within 1 s of asking counts as standing
  still, and no canservice refuses the video. There is deliberately no setting on the radio to turn it off or change
  the limit: that takes a rebuild (`VP_SPEED_LOCK=0` leaves it out, `-DVP_SPEED_LIMIT_KMH=` in
  `scripts/build_vp_player.sh` changes the limit). Checked in the emulator (refused at 32 km/h; stopped 0.6 s after
  30 km/h) and in the car (stopped at 7.08 km/h). Standing still is not proof of being parked (no handbrake signal on
  this car), so this is the check, not a guarantee.
- **Switching source during a video** (pressing FM, a call) leaves the video playing silently; the iPhone is not told.
- **Formats:** MP4 (and MOV), and HLS (above). HEVC cannot be decoded (no hardware decoder). FairPlay-protected video
  (Netflix, Apple TV+) is refused.
- **Sound can be lost to CarPlay audio:** `audio: ALSA default busy (Device or resource busy)`, then the video plays
  without sound.
- **Off in the image** until the speed lock has had more car testing (`WCP_VIDEO_PROBE=play` turns it on).
- Plex has not been tried directly (only inside a screen cast, where it plays).
