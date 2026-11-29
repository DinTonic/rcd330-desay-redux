# Installing

Flashing rewrites boot components and formats `/svp` and `/storage`. Read this page to the end first.

## Before you flash

1. **Check the radio.** Settings > System information must show hardware `036` and software `0317`, or `0318`
   if it still runs SW0318 (stock or this project's earlier build). The image is made from SW0317 only; never use
   it on another radio. **Coming from SW0318:** flash the stock SW0317 image first and check that the radio works
   and shows `0317`; then flash this image. SW0317 is newer than SW0318 (its OS goes from V11 to V20) and both
   carry the same rollback numbers, so this is an upgrade, but do it with stock first.
2. **Check the dongle** on a computer ([dongles.md](dongles.md)). Its USB ID must be in `WCP_USB_IDS` in
   `src/boot/wcp.conf`; add it before building if not. If it first appears as a CD (`0bda:1a2b`), **turn the CD
   off with [rtl-nocd](https://github.com/mofman/rtl-nocd)** so it connects seamlessly
   ([dongles.md](dongles.md#the-virtual-cd-turn-it-off-before-use)).
3. **Build** the image ([building.md](building.md)) and note its MD5: `cat out/*.md5`.
4. **Optionally test** it in the emulators ([testing.md](testing.md)).
5. **Note your presets and settings.** Every flash so far has kept them, but it costs nothing.

## Prepare the cards

| Card (FAT32, MBR) | Contents |
|---|---|
| Update card | Only the new `.bin` and `.md5` from `out/`, at the root. Copy on a Mac with `COPYFILE_DISABLE=1 cp`, delete `.fseventsd` and `.Spotlight-V100`, and check the MD5 on the card |
| Recovery card | The untouched stock SW0317 `.bin` and `.md5` |
| Log card | An empty folder named `wcp-logs` at the root |
| Off card | An empty file named `wcp-off` at the root |

## Flash

1. Unplug the dongle. Keep the car's battery healthy (a charger, or the engine running); do not crank the engine
   during the update.
2. Boot the radio once without a card, then insert the update card.
3. **Hold SETUP for about 10 seconds**, past the 5-second service menu, to open the engineering menu.
4. Open **Software system > SWDL**. On "Select release", choose the release it lists, then **Continue**. It is
   the radio version in the `.md5` file: `07.54_200303__C` for SW0317 (SW0318's was `0318_RED`).
5. Touch nothing until the radio restarts by itself. If the update stands still for a long time, disconnect the
   car's battery for a minute with the card left in; the update then resumes.

Settings > System information > Update software only updates the Bluetooth module. It reports "no update
available" for a system image.

## After the flash

1. **Without the dongle**, check the radio, Settings, phone Bluetooth and wired CarPlay.
2. **With the dongle**: plug it in, then connect the iPhone ([carplay.md](carplay.md)). Collect the `wcp-logs`
   card even if everything works.
3. **If anything misbehaves**: unplug the dongle. If that is not enough, insert the off card and restart the
   radio. If it still misbehaves, flash the recovery card the same way.

## What a flash keeps

The updater keeps `/storage/data` and the presets (in NOR flash). That includes everything in
`/storage/data/wcp`: paired phones, the access point's name and password, logs, station-list copies, and **the
switches and crash counters**. A flash does not turn a feature back on: after `wcp-off`, a `-off` switch or a
crash fallback, use the matching `-on` card ([switches-and-logs.md](switches-and-logs.md)).

## Going back to stock

Flash the stock SW0317 image from the recovery card, the same way. It replaces `/svp`, which removes everything
this project added.

## If the radio does not reach its screen

A card cannot help then: the radio must reach its screen to run the updater. That needs the serial console
inside the unit; see [recovery.md](recovery.md). The kernel and boot files are not changed by this project, and
the drivers load only when the dongle is present, so first boot with the dongle unplugged.
