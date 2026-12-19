# Testing without a car

| Tool | What it runs | Good for |
|---|---|---|
| Docker emulator (`emulator/`) | The radio's apps and UI under `qemu-user`, in a browser | The CarPlay service, App-Connect and radio app with fake hardware; quick UI checks |
| [vw-rcd330-desay-b-version-qemu](https://github.com/mofman/vw-rcd330-desay-b-version-qemu) | The radio's own kernel and userland in QEMU | The drivers on the real kernel, a real dongle passed through, plug-in and SSH tests, the UI in a faceplate |
| Dongle VM (`tools/dongle-vm/`) | A small ARM Linux VM | Trying a dongle, pairing an iPhone, reading the dongle's eFuse |

None of them can test the car's power, video timing, the Apple chip with a real session, or flashing.

## Docker emulator

Built from your firmware and the community [RCD330-Plus-Desay-Emulator](https://github.com/Alonia123/RCD330-Plus-Desay-Emulator).

```bash
emulator/prepare.sh        # once: builds the emulator volume from your firmware
emulator/start.sh          # then open http://localhost:6080/vnc.html?autoconnect=1&resize=scale (3-4 minutes)
emulator/stop.sh
```

After `./build.sh`:

| Script | What it does |
|---|---|
| `emulator/wcp-test.sh` | Installs the payload with fake hardware and a scripted iPhone, checks the switches, fallbacks, a missing dongle and two sessions, then restores stock. Every check must pass |
| `emulator/wcp-install.sh` | Leaves the payload installed, as a radio without a dongle; `--remove` restores stock |
| `emulator/radio-test.sh on` | The radio app with station names and logos and a fake tuner (`tune`, `card in/out`, `rds TEXT` for the RDS text line, `shot`, `off`) |
| `emulator/appconnect-test.sh on` | App-Connect with two fake phones (`connected`, `tap X Y`, `shot`, `off`) |
| `emulator/info-test.sh on` | Settings with the System information row (`version TEXT`, `tap X Y`, `shot`, `log`, `off`) |

After changing one preload library, `scripts/build_lib.sh appconnect|carplay|info|radio` rebuilds only that
library into `out/payload` in a few seconds; the emulator scripts above pick it up. Run `scripts/quick-build.sh`
before flashing.

A shell in the emulated radio: `docker exec -it rcd330-emu /home/ubuntu/mib2emu/scripts/chroot.sh`.

## Tests without the emulator

| Command | What it checks |
|---|---|
| `tests/c/run.sh` | Host C tests of the preloads' logic, the RDS text line's file and text rule among them (`test_rds_line.c`) |

## Dongle VM

```bash
tools/dongle-vm/build.sh                                 # once
sudo tools/dongle-vm/run.sh --usb 0bda:1a2b --auto --eject  # the dongle's CD ejected, then checked
sudo tools/dongle-vm/run.sh --usb 0bda:c820 --pair --wcpd   # pair an iPhone with our wcpd as RCD330 AIR
tools/dongle-vm/build.sh --wifi                          # also the Wi-Fi driver, for --efuse
sudo tools/dongle-vm/run.sh --usb 0bda:c820 --efuse      # read-only eFuse dump (holds the MAC)
```

USB passthrough needs `sudo` on macOS. `--vnc` adds a screen at `vnc://127.0.0.1:5901` (password `dongle`). To
turn a dongle's virtual CD off permanently, use [rtl-nocd](https://github.com/mofman/rtl-nocd).
