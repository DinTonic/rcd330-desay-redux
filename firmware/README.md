# Firmware

Nothing from Volkswagen or Desay SV is included in this repository, and none will be provided on request.
Use firmware for a radio you own.

Put your stock SW0317 update here, unchanged:

```
firmware/
├── 6RD_035_187B_TR7247_SW0317_20200303.bin
└── 6RD_035_187B_TR7247_SW0317_20200303.bin.md5
```

`./build.sh` refuses any image whose SHA-256 differs from `config/pins.env`. To keep the image somewhere else,
run `FIRMWARE=/path/to/6RD_035_187B_TR7247_SW0317_20200303.bin ./build.sh`.

## Unpacked (for reverse engineering and the QEMU emulator)

```bash
scripts/unpack_firmware.sh          # about 25 seconds; --force to unpack again
```

checks the image against `config/pins.env` like the build, then unpacks it into `firmware/extracted/`, in the
tools Docker image (`./build.sh` once first). Nothing from the image is run.

```
firmware/extracted/
├── os/                  os.bin's items as they are: uImage, dra7-mib2-g.dtb, MLO, mbr.bin, targetfs.bin, ...
├── kernel.decompressed  the plain kernel image (for Ghidra or REA)
├── rootfs/              the root file system
├── minifs/              the small recovery file system
├── svp/                 /svp: the radio's services, libraries and scripts
├── app-pkg/             the app packages as shipped
├── apps/<package>/      each app unpacked (bin/ and res/), e.g. apps/sv.g5.mib2.setting-1.0.0/bin/setting
└── radio.bin            the update's radio.bin, as it is
```

[vw-rcd330-desay-b-version-qemu](https://github.com/mofman/vw-rcd330-desay-b-version-qemu) boots `os/` and
`rootfs/` from here. The build does not use this folder.

The root file system has 42 names that differ only in case from another (iptables extensions and terminfo
entries, such as `libxt_MARK.so` and `libxt_mark.so`). A Mac disk keeps one of each pair, and the script says how
many; the emulators use none of them. Device nodes are left out.

Everything in this folder except this file is ignored by git.
