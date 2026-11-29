# Radio station names and preset logos

The SW0317 radio is FM/AM only (no DAB). As stock, it shows "99.7 MHz" large with the station's 8-character RDS
name small underneath, and its preset tiles show only frequencies. With a station list on a card:

- the header shows the station's full name ("BBC Radio 1") with the frequency underneath;
- a preset tile shows a short name and the station's logo;
- a station not in the list that sends an RDS name shows that name instead of the frequency;
- anything else looks exactly as stock.

Changes show within 2 seconds of the card going in or out. With the card out, logos disappear and names stay.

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

## Switches

On by default. `wcp-radio-off` on a card gives the stock radio app from its next start; `wcp-radio-on` turns it
back on and clears its crash counter. After three radio-app starts in a row whose screen never appears, the stock
app runs until `wcp-radio-on`.

The radio app itself is never changed on disk: a patched copy in RAM is used instead, and the stock app runs if
anything about it is unexpected.
