# Radio station names and preset logos

The SW0317 radio is FM/AM only (no DAB). As stock, it shows "99.7 MHz" large with the station's 8-character RDS
name small underneath, and its preset tiles show only frequencies. With a station list on a card:

- the header shows the station's full name ("BBC Radio 1") with the frequency underneath;
- a preset tile shows a short name and the station's logo;
- a station not in the list that sends an RDS name shows that name instead of the frequency;
- anything else looks exactly as stock.

Changes show within 2 seconds of the card going in or out. With the card out, logos disappear and names stay.

When a program on the radio decodes RDS itself, the station's RadioText also shows on a line under its name
([below](#the-rds-text-line)); no card is needed for that.

## The card

```
radio/
  fm/
    stations.txt
    logos/BBC-Radio-1.png  Heart.png ...
  am/
    stations.txt
    logos/Absolute-Radio.png ...
```

`stations.txt` has one station per line, fields separated by `|`:

```
# freq | RDS name (optional) | name | tile name (optional) | logo file (optional)
99.7  | BBC R1  | BBC Radio 1 | BBC R1  | BBC-Radio-1.png
97.0  | HEART   | Heart       | Heart   | Heart.png
101.0 |         | Classic FM  | Classic | Classic-FM.png
*     | BBC R2  | BBC Radio 2 | BBC R2  | BBC-Radio-2.png
```

| Field | Rules |
|---|---|
| Frequency | FM in MHz, AM in kHz, or `*` to find the station by its RDS name on any frequency |
| RDS name | What the station sends, up to 8 characters (case and spaces ignored). Also finds the station on another frequency; the frequency wins when both match |
| Name | The header text, up to 47 characters |
| Tile name | The preset tile text, about 9 characters fit. Empty: the RDS name, else the name |
| Logo | A `.png` file in `logos/` beside the list, at most 512 KB. 128 × 128 works well |

At most 128 stations and 16 KB per list. Lines starting with `#` are skipped; the first matching line wins. A
line that breaks the rules is skipped and logged. Every RDS name the radio hears is written once to `radio.log`
(`RDS on 97.4: "COOL FM"`), which gives the names to use.

## Making the folder

```bash
tools/radio_stations.py build LOGO_DIR fm.txt am.txt /Volumes/CARD   # writes /Volumes/CARD/radio with only the logos used
tools/radio_stations.py check /Volumes/CARD                          # checks it as the radio will read it
```

`tools/radio-lists/` has ready-made UK lists: `uk.txt` (FM) and `uk-am.txt` (AM).

## The RDS text line

The stock app gets only the station's 8-character RDS name (PS) from the tuner service: the radio MCU decodes the
RadioText but never passes it on. A program that decodes RDS itself (`wcp-car`) writes the station it receives to
`/tmp/run/wcp/rds`, and `libwcp-radio.so` shows its text on a line under the station name:

- on FM, while the radio shows an RDS name;
- RadioText+'s "artist - title" when the station tags both, else the RadioText;
- nothing otherwise: AM, no RDS name, no file, or nothing in it.

The RDS name on screen need not match the file's: many stations scroll text through it ("dynamic PS"), and two
decoders then rarely hold the same 8 characters. The file is the station being received all the same; its writer
removes it when the station changes or RDS stops.

The file is a few `key=value` lines, written to a temporary name and renamed over the old one
(`src/libwcp-radio/rds_line.h`; the desay-aa add-on's shim writes the same format):

```
AARDS1
seq=7
pi=C201
pty=10
ps=TESTFM
rt=Now playing: Jungle - The Wave
artist=Jungle
title=The Wave
```

| Key | Meaning |
|---|---|
| `AARDS1` | The first line; without it the file is ignored |
| `seq` | One more at every change |
| `pi`, `pty` | The station's PI code (4 hex digits) and programme type; not shown |
| `ps` | The RDS name, UTF-8 |
| `rt` | The RadioText, UTF-8 |
| `artist`, `title` | RadioText+'s items tagged artist and title, or empty |

Unknown keys are ignored. Files of 2 KB or more are ignored. Control characters are shown as spaces, and bytes that
are not well-formed UTF-8 as `?`.

- **Where.** An instance of the app's own text prefab (`kzb://VW_MP2017/Prefabs/Text_Content`), named `WCP_RDS_Text`,
  is added beside `Text_PS_Name` once per main dialog. It is 0.62 units lower and 15.5 units wide (the space between
  the < and > buttons), with the RDS name's alignment. It is made only when there is first something to show, so
  without a file the screen is as before. (`Text_PS_Name` is a single line cut with an ellipsis, so the text cannot go
  there. A copy of its node, `kzuObjectNodeCopy`, crashed the app when drawn.)
- **When.** The line is redrawn on the radio app's UI thread: when the header changes, and when the file changes.
  A watcher looks at the file twice a second and posts an event of its own, never in standby.
- **The switch.** `WCP_RDS_LINE=1` by default; `0` in a settings file (`wcp.conf`, an add-on's `wcp.d/*.conf`, or
  the radio's own copy, read in that order at each radio start) leaves the line out. The line is part of the radio
  feature: `WCP_RADIO=0` or `wcp-radio-off` turn it off too. `radio.log` says which at each start (`RDS line: on, from
  /tmp/run/wcp/rds`), and when the line is made.

In the emulator: `emulator/radio-test.sh rds "Some RadioText"` writes such a file ([testing.md](testing.md)).

## Switches

On by default. `wcp-radio-off` on a card gives the stock radio app from its next start; `wcp-radio-on` turns it
back on and clears its crash counter. After three radio-app starts in a row whose screen never appears, the stock
app runs until `wcp-radio-on`. `WCP_RDS_LINE=0` leaves out only the RDS text line ([above](#the-rds-text-line)).

The radio app itself is never changed on disk: a patched copy in RAM is used instead, and the stock app runs if
anything about it is unexpected.
