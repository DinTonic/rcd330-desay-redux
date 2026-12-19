# Documentation

Guides for wireless CarPlay on the Volkswagen RCD 330 (Desay `6RD 035 187B`, firmware SW0317).

## Using it

| Guide | Contents |
|---|---|
| [install.md](install.md) | Before flashing, the cards, flashing through the engineering menu, what a flash keeps, going back to stock |
| [carplay.md](carplay.md) | Pairing an iPhone, everyday use, several phones, troubleshooting |
| [radio-stations.md](radio-stations.md) | Station names and preset logos from a card |
| [cluster-and-rds.md](cluster-and-rds.md) | Route guidance and the track in the instrument cluster, RDS RadioText, the car's data (with the patched radio.bin) |
| [ssh.md](ssh.md) | A shell on the radio from a laptop |
| [switches-and-logs.md](switches-and-logs.md) | Every card switch, the automatic fallbacks, the log files, the settings |
| [dongles.md](dongles.md) | Which dongle to buy, checking it, and its virtual CD |
| [recovery.md](recovery.md) | The serial console and boot menu, if the radio stops reaching its screen |
| [status.md](status.md) | What has been tested in the car, known limits, ideas |

## Developing it

| Guide | Contents |
|---|---|
| [how-it-works.md](how-it-works.md) | How a session is set up, the parts, start-up and safety, what needed fixing on this radio |
| [building.md](building.md) | Building the image, quick builds, what the build does, tests |
| [testing.md](testing.md) | The Docker emulator, the QEMU machine and the dongle VM |
| [radio-mcu.md](radio-mcu.md) | Optional: the radio MCU firmware with a CAN bridge (`WCP_RADIO_BIN=1`), its safety gates, going back to stock, SWD recovery |
| [carplay-video.md](carplay-video.md) | Experimental: parked video from the iPhone (AirPlay to the car), how it works, trying it over SSH, limits |
