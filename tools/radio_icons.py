#!/usr/bin/env python3
"""Copy the radio's station-list icon out of the user's own SW0317 firmware, for App-Connect's Phones button
(docs/how-it-works.md). No VW image is kept in this repository: the PNGs are found by their SHA-256 in the radio app's kzb.

    radio_icons.py <app-pkg.bin> <out dir>

app-pkg.bin (a gzip tar) holds sv.g5.mib2.radio-1.0.0.pkg (a gzip tar) holding res/VW_MP2017_RADIO.kzb. A kzb
stores each image as 4 zero bytes and a PNG that stops after the IEND chunk type, without its CRC (the radio's
libpng accepts that). Each stored PNG is hashed as it is in the kzb; the pinned ones are written with the CRC.
"""
import hashlib, io, sys, tarfile

ICONS = {  # Resource Files/Images/<name> in VW_MP2017_RADIO.kzb, 58x39 like App-Connect's own bar icons
    "wcp-list-N.png": "bee3d7907317dd8f42dcac84fe78871ce585039456abeb3ff27bf4e19daf8067",  # Mat_Radio_List-N
    "wcp-list-P.png": "c67c7dec0246bea89cd6e29d67260aabb641bc613a8a83dc070270f36e46ca03",  # Mat_Radio_List-P
}
PNG, IEND, IEND_CRC = b"\x89PNG\r\n\x1a\n", b"IEND", b"\xaeB`\x82"


def member(tar_bytes, suffix):
    with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:gz") as t:
        for m in t.getmembers():
            if m.isfile() and m.name.endswith(suffix):
                return t.extractfile(m).read()
    sys.exit("%s not found" % suffix)


def main(app_pkg, out):
    kzb = member(member(open(app_pkg, "rb").read(), "sv.g5.mib2.radio-1.0.0.pkg"), "res/VW_MP2017_RADIO.kzb")
    found, at = {}, 0
    while (at := kzb.find(PNG, at)) >= 0:
        end = kzb.find(IEND, at)
        if end < 0:
            break
        png = kzb[at:end + len(IEND)]  # as stored: no CRC after IEND
        found[hashlib.sha256(png).hexdigest()] = png + IEND_CRC
        at = end
    for name, sha in ICONS.items():
        if sha not in found:
            sys.exit("%s (%s) not in the radio kzb: not the SW0317 radio app" % (name, sha))
        with open(out + "/" + name, "wb") as f:
            f.write(found[sha])
        print("%s %s" % (name, sha))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
