# wcpd's interfaces to App-Connect and the desay-aa shim

`wcpd` writes `/tmp/run/wcp/ui-state` and serves `/tmp/run/wcp/ui.sock`. Two programs read the file: the App-Connect
preload (`src/libwcp-appconnect`, C) and the desay-aa CarLife shim (Rust). The files in `ui-state/` are its samples:
`wcpd`'s tests render them byte for byte, and both readers' tests parse them.

## ui-state, version 1

UTF-8 text, one `key=value` per line, `\n` line ends. Written whole (a temporary file renamed over it, by one writer
at a time). Removed when `wcpd` is not running.

Order: `v=1`, then the screen's lines, then the phone in use, then the phone list. A reader must accept the lines in
any order, ignore keys it does not know, and treat a missing key as absent. Files from before version 1 (no `v=`, the
screen's lines last: `legacy.txt`) must still read. Names are at most 64 bytes, cut on a character boundary, with no
control characters; on a `phone=` or `pairing=` line the name is last and may contain `|`.

| Line | Meaning |
|---|---|
| `v=1` | the format; additions keep the number, a change that breaks a reader raises it |
| `btname=NAME` | the name phones see (`WCP_NAME`) |
| `visible=N` | the pairing window's end, in seconds of CLOCK_MONOTONIC |
| `pairing=ADDR\|CODE\|NAME` | a phone pairing now: its code (6 digits, or empty) and its name (or empty) |
| `paired=ADDR` | that phone's pairing is stored |
| `failed=ADDR\|noanswer` or `\|nosetup` | the phone chosen on the screen did not connect |
| `quiet=1` | Disconnect was chosen: no phone is tried or let in until one is chosen |
| `starting=1` | `wcpd`'s Bluetooth is not up yet |
| `held=ADDR` | the car waits for this phone: only it is tried and let in |
| `confirm=ADDR` | the phone in use waits on a question on its own screen (an iPhone asking "Use CarPlay?" after pairing): the screen says to check the phone |
| `state=idle\|connecting\|connected` | the car's session |
| `addr=ADDR`, `kind=cp\|aa\|-`, `name=NAME` | the phone in use (with `connecting` or `connected` only) |
| `last=NAME` | the phone used last |
| `phone=ADDR\|ACTIVE\|KIND\|NAME` | each known phone, most recently used first; ACTIVE is 1 for the phone in use |

Addresses are Bluetooth addresses, upper case, `AA:BB:CC:DD:EE:FF`.

## ui.sock

A Unix stream socket. One request per line; each gets one reply line (`list` gets ui-state's text and then `end`).

| Request | Reply | From |
|---|---|---|
| `list` | ui-state's lines, then `end` | |
| `select ADDR` | `ok` or `err WHY` | the screen: hand the car to that phone |
| `pair`, `pair-stop` | `ok` | the screen: open or close the pairing window |
| `disconnect` | `ok` | the screen: end the session, then keep quiet |
| `forget ADDR` | `ok` or `err WHY` | the screen: forget the phone |
| `aa-session IP` | `ok ADDR` or `err WHY` | the shim: may the phone at IP (on the access point) start Android Auto? |
| `aa-refused IP WHY` | `ok` | the shim: it refused the phone at IP for a reason of its own (a session runs, no bring-up, `AA_WIRELESS=0`). `wcpd` ends that phone's set-up, with no keep. Not sent when `wcpd` itself said `err` |

Replies come at once: `wcpd` never waits for the session or a program before it answers.

### The Android Auto lease (`aa-session`)

The shim asks before it starts a wireless Android Auto session for a phone that connected to the receiver over Wi-Fi.

- `ok ADDR`: the session may run; ADDR is the phone's Bluetooth address. **The shim keeps this connection open for as
  long as the session runs.** Closing it (or the shim's process ending) tells `wcpd` the session is over. The shim
  may send `aa-ended` first.
- `err WHY`: the shim refuses the phone (the receiver closes its connection at once). WHY is one word (`off`, `quiet`,
  `away`, `busy`, `other`, `inuse`, `unknown`, `held`), then text.
- While the lease is open, `wcpd` may send `end WHY`: the screen chose another phone, Disconnect or Forget. The shim
  ends the session (the receiver's `stop`) and closes the connection.
- If the connection closes without `end` (`wcpd` restarted), the shim asks again with `aa-session IP` on a new
  connection, every 2 s for up to 60 s, while the session runs: on `ok` it carries on, on `err` it ends the session,
  and with no `wcpd` after 60 s it carries on without one.
- With no `ui.sock` at all (no 330 Air), the shim allows the session. When `ui.sock` exists but no one answers within
  3 s, the shim falls back to reading ui-state: it refuses while `quiet=1`, or while a phone of kind `cp` or `-` is
  `connecting` or `connected`, or when the file exists without a `state=` line.

## carplay.sock (`libwcp-carplay`, in the stock CarPlay service)

A Unix stream socket served by the preload; one client, `wcpd`. Requests are lines; each gets one reply line, in the
order asked. Lines the hook sends by itself start with `event `; a reader must take every such line as an event, and
ignore the events it does not know (anything else is a reply).

| Request | Reply |
|---|---|
| `ping` | `ok` |
| `info` | `ok port=… deviceid=… pk=… srcvers=… features=… name=…` or `err not-advertised` |
| `start` | `ok GEN` (or `ok` from a hook before the session token): the wireless session is ours, number GEN |
| `stop GEN` | `ok`: stops that session only; a stop for any other GEN (an ended session) changes nothing |
| `stop` | `ok`: stops whatever wireless session runs (the old form) |
| `mfi-cert`, `mfi-sign HEX` | `ok HEX` |

| Event | Meaning |
|---|---|
| `event iap 1 GEN`, `event iap 0 GEN` | the stock Wi-Fi iAP session (AirPlay) is up / down, for session GEN (GEN may be missing from an older hook) |
| `event power 1`, `event power 0` | the radio is on / in standby (PS_USER_ON / PS_USER_OFF), sent in order with the `event iap` lines |

A client that connects is sent `event power N` (when known) and, while AirPlay is up, `event iap 1 GEN` at once.
