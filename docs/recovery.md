# Recovery over the serial console

Only needed when the radio no longer reaches its screen, or an update failed part way. Nothing here has been
tried on our radio; it is collected from community guides (drive2.ru user 4u3ou, 2017, and r/RCD_330 user
571Pro, both citing 4PDA thread `showtopic=799958`).

## Connection

On the main board, at the header marked **"CSR Debug"** (next to "MCU Debug"):

| Signal | Pad | Connect to the adapter's |
|---|---|---|
| GND | Large mounting pad at the left end | GND |
| Radio TX | 3rd small pad from the left | RX |
| Radio RX | 4th small pad from the left | TX |

- Use a 3.3 V USB-serial adapter, and measure the radio's TX pad against GND first. Do not connect the
  adapter's power pin. If nothing appears, swap TX and RX.
- 115200 baud, 8 data bits, no parity, 1 stop bit, no flow control.
- On the bench: 12 V at 2 A or more, with VBAT and ACC tied together.

## Boot menu

Hold the space bar in the terminal while powering on:

```
[1] Upload Bootloader             [2] LAUNCH existing Boot Media image
[3] Update image via USB          [4] UPDATE image from SD/MMC card
[5] DOWNLOAD image via USB RNDIS  [6] Reset TOC
[7] Erase MBR                     [8] Config menu
[9] Debug Boot Media              [A] Storage Menu
[D] Desay OEM Data menu           [E] Erase boot media
[M] Config New Feature for MMC v4.3/4.4 card
```

**To recover:** put the stock SW0317 image on the root of an SD card, then choose **4**, then **1**. This needs
the boot menu itself to work; a damaged bootloader is not covered.

Avoid `[1]`, `[6]`, `[7]`, `[E]`, `[M]`, `NAND_WriteSector` and any "Save Configuration". Where `Dump Flash`
writes its output is not documented, so do not rely on it as a backup.
