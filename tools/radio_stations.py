#!/usr/bin/env python3
"""Builds or checks the SD card's radio/ folder for the station names and preset logos (docs/radio-stations.md).

  radio_stations.py build LOGO_DIR FM_LIST [AM_LIST] CARD_DIR
      writes CARD_DIR/radio/fm/stations.txt and radio/fm/logos/ (and the same for am) with only the logos the
      lists name, copied from LOGO_DIR with their names unchanged
  radio_stations.py check CARD_DIR
      checks CARD_DIR/radio/ as the radio will read it

The rules are the radio's (src/libwcp-radio/stations.h): one station per line,
  freq | RDS name (optional) | name | tile name (optional) | logo file (optional)
FM in MHz (87.5-108), AM in kHz, or * for any frequency (matched by RDS name); at most 128 stations and 16 KB per list, 160 characters a line; an RDS name of up
to 8 characters, a name of up to 47, a tile name of up to 23; a logo is a plain .png file name of at most 512 KB.
Nothing is ever written outside CARD_DIR/radio.
"""
import os, re, shutil, sys

MAX_STATIONS, MAX_FILE, MAX_LINE, MAX_LOGO = 128, 16384, 160, 512 * 1024
LIMITS = (None, 8, 47, 23, 63)


def freq_ok(text, band):
    if band == "fm":
        m = re.fullmatch(r"(\d{2,3})(?:\.(\d{1,2}))?", text)
        return bool(m) and 6400 <= int(m.group(1)) * 100 + int((m.group(2) or "0").ljust(2, "0")) <= 10800
    return bool(re.fullmatch(r"\d{3,5}", text)) and 100 <= int(text) <= 30000


def parse(path, band):
    """(stations, problems): stations as lists of 5 fields."""
    data = open(path, "rb").read()
    problems, stations = [], []
    if len(data) >= MAX_FILE:
        return [], ["%s: %d bytes; the radio reads at most %d" % (path, len(data), MAX_FILE - 1)]
    for n, raw in enumerate(data.decode("utf-8", "replace").split("\n"), 1):
        line = raw.rstrip("\r")
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        where = "%s line %d" % (path, n)
        f = [x.strip() for x in line.split("|")]
        if len(line) > MAX_LINE:
            problems.append(where + ": longer than %d characters" % MAX_LINE); continue
        if not 3 <= len(f) <= 5:
            problems.append(where + ": needs 3 to 5 fields separated by |"); continue
        f += [""] * (5 - len(f))
        if f[0] == "*" and not f[1]:
            problems.append(where + ": a '*' station needs an RDS name"); continue
        if f[0] != "*" and not freq_ok(f[0], band):
            problems.append(where + ": %r is not an %s frequency" % (f[0], band.upper())); continue
        if not f[2]:
            problems.append(where + ": no name"); continue
        long_ = [i for i in range(1, 5) if len(f[i].encode()) > LIMITS[i]]
        if long_:
            problems.append(where + ": field %d too long" % (long_[0] + 1)); continue
        if f[4] and (not f[4].lower().endswith(".png") or "/" in f[4] or "\\" in f[4] or ".." in f[4] or f[4].startswith(".")):
            problems.append(where + ": logo %r must be a plain .png file name" % f[4]); continue
        if len(stations) >= MAX_STATIONS:
            problems.append(where + ": more than %d stations" % MAX_STATIONS); continue
        stations.append(f)
    return stations, problems


def check_logo(path):
    if not os.path.isfile(path):
        return "missing"
    if os.path.getsize(path) > MAX_LOGO:
        return "larger than 512 KB"
    if open(path, "rb").read(8) != b"\x89PNG\r\n\x1a\n":
        return "not a PNG file"
    return None


def build(logo_dir, lists, card):
    ok = True
    for band, lst in lists:
        stations, problems = parse(lst, band)
        for p in problems:
            print("skip  " + p); ok = False
        out = os.path.join(card, "radio", band)
        os.makedirs(os.path.join(out, "logos"), exist_ok=True)
        shutil.copyfile(lst, os.path.join(out, "stations.txt"))
        for f in stations:
            if not f[4]:
                continue
            why = check_logo(os.path.join(logo_dir, f[4]))
            if why:
                print("logo  %s (%s): %s" % (f[4], f[2], why)); ok = False; continue
            shutil.copyfile(os.path.join(logo_dir, f[4]), os.path.join(out, "logos", f[4]))
        print("%s: %d station(s) -> %s" % (band.upper(), len(stations), out))
    return ok


def check(card):
    ok, found = True, False
    for band in ("fm", "am"):
        lst = os.path.join(card, "radio", band, "stations.txt")
        if not os.path.isfile(lst):
            continue
        found = True
        stations, problems = parse(lst, band)
        for p in problems:
            print("skip  " + p); ok = False
        for f in stations:
            why = f[4] and check_logo(os.path.join(card, "radio", band, "logos", f[4]))
            if why:
                print("logo  %s (%s): %s" % (f[4], f[2], why)); ok = False
        print("%s: %d station(s)" % (band.upper(), len(stations)))
    if not found:
        print("no radio/fm/stations.txt or radio/am/stations.txt in " + card); ok = False
    return ok


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) in (4, 5) and a[0] == "build":
        lists = [("fm", a[2])] + ([("am", a[3])] if len(a) == 5 else [])
        sys.exit(0 if build(a[1], lists, a[-1]) else 1)
    if len(a) == 2 and a[0] == "check":
        sys.exit(0 if check(a[1]) else 1)
    sys.exit(__doc__)
