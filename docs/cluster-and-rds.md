# The cluster and RDS

`wcp-car` (`src/wcp-car`) is the car side of the radio. It needs the patched radio.bin
([radio-mcu.md](radio-mcu.md)) for everything that reaches the car:

- **Route guidance in the instrument cluster.** CarPlay's turn-by-turn arrows, distances, the bargraph, roundabout
  exits, the distance and time to the destination. These are drawn by the cluster itself, as with a factory
  navigation radio.
- **The track on the cluster's AUDIO page.** What plays: FM (the station and its RadioText), Bluetooth music, USB,
  SD or CarPlay.
- **RDS RadioText in the radio app.** The stock radio shows only the station name. With RDS decoded here, a line
  under it shows "artist - title" (RadioText+) or the RadioText ([radio-stations.md](radio-stations.md)).
- **The car's data.** Fuel, range, odometer, outside temperature and rpm, in a file for other programs.

Without the patched radio.bin, `wcp-car` only logs what CarPlay sends. The stock radio MCU has no way to put these
frames on the car's CAN bus.

Only the PQ radio (`6RD 035 187B`, SW0317) and a PQ cluster that speaks BAP NavSD data format 3.0 (the layouts of
the RNS 315) are covered.

## How it works

```text
 iPhone ──wireless── wcpd ──┐
 iPhone ──wired── ipodservice + libwcp-cpnav ──┤ /tmp/run/wcp/cluster.sock
                                               ▼
                                            wcp-car ── canservice ── radio MCU (patched) ── CAN ── cluster
                                               │  ▲                                   │
              /tmp/run/wcp/rds ◄── RDS ────────┘  └──── RDS bits, car frames ─────────┘
              (libwcp-radio's line)    /tmp/run/wcp/car (the car's data)
```

- **The bridge.** The stock services reach the MCU only through `canservice`. Its `SendCanServiceMessage` (RCF
  method 31 on SW0317) passes commands 0x72E1 to 0x72FE to the MCU unchanged. It hands MCU messages 0x73E1 to 0x73FE
  to its listeners as `OnCanServiceMessage`. No stock program uses either range. The patched radio.bin answers in
  it: 0x72F0 sends a frame (allowlist: 0x67D), 0x72F1 subscribes to frames, 0x72F2 asks for the status, 0x72F3 for
  the car's frames, and 0x72F4 for the raw RDS bits ([radio-mcu.md](radio-mcu.md) has the full list).
  - `wcp-car` asks for the status every 10 s. It subscribes again whenever the MCU's BAP stack has restarted (each
    ignition on).
  - It sends nothing else until the MCU says which features it has.
- **Route guidance** (`navsd.rs`). CarPlay's route guidance (iAP2 0x5201, 0x5202, 0x5204) comes from `wcpd` for
  wireless sessions and from `libwcp-cpnav` in the stock `ipodservice` for wired ones. Both send the same datagrams.
  - `wcp-car` serves VW BAP Navigation_SD (LSG 0x32) as a factory navigation radio would. Its frames go out on
    0x67D, and the cluster's requests come in from 0x67C.
  - Distances follow the car's own unit setting (`WCP_NAV_UNITS=car`), or `metric` or `imperial`.
  - The cluster drops its navigation page about 5 s after guidance ends.
- **The AUDIO page** (`kombi.rs`). The MCU is the cluster's AudioSD server and takes its two lines from SoC
  command 0x72DF.
  - Stock, the cluster shows those lines as a phone call. The patched radio.bin gives them a player source of their
    own: the AUDIO page.
  - `wcp-car` shows the track of the source that has the speakers (`sourcemgr`). It sends the lines again every
    5 s, as each ignition clears them.
  - It sends nothing during a phone call, when the Bluetooth app shows the caller there.
- **RDS** (`rds.rs`). The MCU forwards the tuner's raw bits: 32 data bits a read, about 1,200 bits a second.
  - `wcp-car` decodes the blocks, groups, PS, RadioText and RadioText+, PTY, AF and the clock time.
  - The current station goes to `/tmp/run/wcp/rds`, which `libwcp-radio` reads for the radio app's line.
  - The format: an `AARDS1` line, then `seq=`, `pi=` (hex), `pty=`, `ps=`, `rt=`, `artist=` and `title=` lines. The
    file is replaced whole and removed when the station has no RDS.
- **The car's data** (`carframes.rs`, `carfile.rs`). The MCU forwards 0x621, 0x35B, 0x60E, 0x527, 0x629, 0x62B,
  0x62D and 0x555 when one changes, and at least every second.
  - `/tmp/run/wcp/car` holds the latest line of each kind: `fuel <percent> <range km> <low 0|1>`,
    `odometer <km> [<trip km>]`, `temp <outside °C>` and `rpm <rpm>`.
  - The fuel percentage needs the tank size (`WCP_TANK_LITRES`), which is not on the bus.

## Running

`wcp-init`'s card watcher starts `wcp-car` and checks every minute that it runs. `wcp-car` is started again after
each exit, at normal priority. After `WCP_MAX_DAEMON_RESTARTS` quick exits in a row it stays off until the next boot.
It does not start with `wcp-off` or `WCP_CAR=0`.

`wcp-car` takes every `WCP_` setting from the environment:

| Setting | Default | Meaning |
|---|---|---|
| `WCP_CAR` | `1` | `0`: not started |
| `WCP_MCU_BRIDGE` | `0` | The bridge. A build with `WCP_RADIO_BIN=1` (the patched radio.bin) sets `1` |
| `WCP_CLUSTER_NAV` | `1` | Route guidance in the cluster |
| `WCP_NAV_UNITS` | `car` | `car` (the cluster's own setting), `metric` or `imperial` |
| `WCP_CLUSTER_NAV_IDLE` | `0` | `1`: the cluster's navigation page also while no route is set |
| `WCP_KOMBI` | `1` | The track on the AUDIO page |
| `WCP_KOMBI_SOURCES` | `fm,bt,usb,sd,carplay` | The sources whose track is shown |
| `WCP_KOMBI_LINES` | `artist,title` | The two lines: each one or more of `title`, `artist`, `album`, `app`, joined by `+` |
| `WCP_RDS` | `1` | RDS from the MCU |
| `WCP_RDS_FILE` | `/tmp/run/wcp/rds` | The station's RDS for the radio app; empty: none |
| `WCP_CAR_DATA` | `1` | The car's data |
| `WCP_CAR_FILE` | `/tmp/run/wcp/car` | Where the car's data goes; empty: nowhere |
| `WCP_TANK_LITRES` | `55` | The fuel tank, for the fuel percentage |
| `WCP_CAR_VERBOSE` | `0` | `1`: debug lines in the log |

`wcpd`'s `WCP_CLUSTER` and `WCP_CLUSTER_NOWPLAYING` decide what the iPhone is asked for, in both wireless and wired
sessions ([how-it-works.md](how-it-works.md#the-cars-cluster)).

The log is `car.log`, which goes to a card's `wcp-logs` folder like the others
([switches-and-logs.md](switches-and-logs.md#logs)). It records:

- the bridge's status and features;
- each route-guidance change;
- the AUDIO page's lines as they change;
- every 30 s, a line of RDS counts (bits a second, groups, bad blocks);
- the station's name, RadioText and clock time as they change.

## With the Android Auto add-on

The [desay-aa](https://github.com/dniHze/desay-rcd330-android-auto) Android Auto image does all of this itself,
for Android Auto as well. It sets `WCP_CAR=0` so that only one program sends to the cluster. `wcpd` then sends
CarPlay's route guidance to the add-on's `/tmp/run/aa/cpnav.sock`, as before.

## Trying it

Over SSH ([ssh.md](ssh.md)), with the patched radio.bin:

```sh
pkill wcp-car                                    # the loop starts it again after 5 s, so be quick
/svp/wcp/bin/wcp-car --mcu-probe 40              # 40 s: the status, the car's data, and a test route
/svp/wcp/bin/wcp-car --kombi 4 "Artist" "Title"  # one frame on the AUDIO page
```

`--mcu-probe` logs what the MCU answers, the car's data lines, and the RDS counts. With `WCP_CLUSTER_NAV=1` it also
drives a made-up route through the cluster: a turn in 1.8 km, a right turn counting down, a roundabout's second
exit, then arrival.

## Tests

`src/wcp-car`'s unit tests run on ARM during `./build.sh`, as `wcpd`'s do. They cover:

- the bridge's messages and subscriptions, against a stand-in canservice;
- NavSD's frames, byte for byte against the reference server's, and a session with a stand-in cluster;
- RDS: group decoding, RadioText+, the clock, and reads taken in a car;
- the car's frames and their lines;
- the AUDIO page's frames, the call hold, and which source shows.

`tests/test_wcp_init_replug.sh` checks the start-up loop. The MCU side is in [radio-mcu.md](radio-mcu.md#tests).
