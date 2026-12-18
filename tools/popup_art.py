#!/usr/bin/env python3
"""Draw the pieces of App-Connect's Phones pop-up (docs/how-it-works.md) to match the radio's FM/AM band pop-up, as measured
in the emulator's screenshots of the radio app (SW0318): a black box with a 1 px light frame whose bottom edge
lies on the bar's red line, rows 61 px apart with a 1 px grey line between them (7 px short of the frame), and an
open arrow under the bottom edge, 11 px deep, pointing at the button. Plain shapes drawn here, no VW image.

    popup_art.py <out dir>

Writes wcp-pop-<part>-<N|P>.png (part = top, mid, bot, one; P is the pressed row), wcp-pop-dim.png, the
shade the radio lays over the screen behind its pop-up, wcp-del-<N|P>.png, the cross at the end of a phone's
row that forgets the phone, and wcp-kind-<cp|aa>.png, the mark at the start of a phone's row for what it was last
used for: wireless CarPlay (a rounded square with a play triangle) or wireless Android Auto (a navigation arrow in a
circle). Plain marks, not the brands' logos. One texture pixel is one screen pixel.

A row piece is line 0 (the frame's top edge, or the line between rows) then 60 px of row. bot and one, the
last row, add the frame's bottom edge (line 61, over the red line) and the arrow below it (lines 62-72).
"""
import struct, sys, zlib

W = 400                 # box width (the radio's is 281; the phones' names need more)
ROW = 60                # a row, without its line; the pitch is 61 (the radio's 285 -> 346 -> 407)
ARROW_H, ARROW_X = 11, 92  # the arrow's depth below the frame; its tip's column from the box's left edge
INSET = 8               # the line between rows starts 8 px in from the frame (7 black pixels between)
FRAME_TOP, FRAME_LEFT, FRAME_RIGHT = (209, 209, 209, 255), (195, 195, 195, 255), (166, 166, 166, 255)  # the radio's
FRAME = FRAME_TOP
FRAME_ON_LINE = (164, 164, 164, 218)  # its bottom edge over the red line (198,67,40) -> the radio's 193,174,170;
                                      # premultiplied: Kanzi blends ONE, ONE_MINUS_SRC_ALPHA (192 x 0.855)
LINE = (123, 123, 123, 255)      # the radio's line between rows
ARROW = (176, 176, 176, 255)     # the radio's arrow sides: 173-183, with a softer pixel outside
ARROW_SOFT = (90, 90, 90, 255)
FILL = {"N": (0, 0, 0, 255), "P": (0, 0, 0, 255)}  # the radio's pressed row stays black: the label glows (state manager)
CLEAR = (0, 0, 0, 0)
# The radio's corners are rounded by about a pixel: the corner pixel dimmed, a faint one inside it (measured).
CORNER_TOP, INSIDE_TL, INSIDE_TR = (126, 126, 126, 255), (32, 32, 32, 255), (34, 34, 34, 255)
CORNER_ON_LINE = (105, 105, 105, 153)  # bottom corners over the red line: the radio's 145 (premultiplied, as FRAME_ON_LINE)
INSIDE_BL, INSIDE_BR = (74, 74, 74, 255), (50, 50, 50, 255)
DEL = 60                         # the cross's square: one row tall
DEL_ARM, DEL_STROKE = 9, 1.4     # half the cross's span, half its stroke width (px)
DEL_COLOUR = {"N": 176, "P": 255}  # grey as the arrow's sides; white while pressed (the glow is the state manager's)
DIM = (0, 0, 0, 184)             # the radio's shade: 255 -> 71 behind the pop-up (28 %)
KIND = 44                        # a phone's mark: a square at the row's start, its glyph about 26 px
KIND_GREY = 200                  # a little brighter than the cross: it is read, not pressed


def png(w, h, px):
    raw = b"".join(b"\0" + bytes(c for p in px[y * w:(y + 1) * w] for c in p) for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def piece(part, state):
    first, last = part in ("top", "one"), part in ("bot", "one")
    h = 1 + ROW + (1 + ARROW_H if last else 0)
    px = [CLEAR] * (W * h)
    put = lambda x, y, c: px.__setitem__(y * W + x, c) if 0 <= x < W and 0 <= y < h else None
    side = lambda x: FRAME_LEFT if x == 0 else FRAME_RIGHT
    for x in range(W):  # line 0: the frame's top edge, or the line between rows
        put(x, 0, FRAME_TOP if first else side(x) if x in (0, W - 1) else LINE if INSET <= x < W - INSET else FILL[state])
    for y in range(1, 1 + ROW):
        for x in range(W):
            put(x, y, side(x) if x in (0, W - 1) else FILL[state])
    if first:
        put(0, 0, CORNER_TOP); put(W - 1, 0, CORNER_TOP); put(1, 1, INSIDE_TL); put(W - 2, 1, INSIDE_TR)
    if last:
        put(1, ROW, INSIDE_BL); put(W - 2, ROW, INSIDE_BR)
    if last:
        y = 1 + ROW  # the frame's bottom edge, over the red line, open where the arrow is
        for x in range(W):
            put(x, y, FILL[state] if abs(x - ARROW_X) < ARROW_H - 1 else CORNER_ON_LINE if x in (0, W - 1) else FRAME_ON_LINE)
        for k in range(1, ARROW_H + 1):  # the arrow: 45 degree sides, black inside, down to its tip
            half = ARROW_H - k
            for x in range(ARROW_X - half + 1, ARROW_X + half):
                put(x, y + k, FILL[state])
            put(ARROW_X - half, y + k, ARROW)
            put(ARROW_X + half, y + k, ARROW)
            if half:
                put(ARROW_X - half - 1, y + k, ARROW_SOFT)
                put(ARROW_X + half + 1, y + k, ARROW_SOFT)
    return png(W, h, px)


def cross(state):
    """Two 45 degree strokes, antialiased by coverage, premultiplied (as FRAME_ON_LINE) on a clear square."""
    c, px = (DEL - 1) / 2, []
    def seg(x, y, sx, sy):  # distance from (x, y) to the stroke from c - arm*(sx, sy) to c + arm*(sx, sy)
        dx, dy = x - c, y - c
        t = max(-DEL_ARM, min(DEL_ARM, (dx * sx + dy * sy) / 2))
        return ((dx - t * sx) ** 2 + (dy - t * sy) ** 2) ** 0.5
    for y in range(DEL):
        for x in range(DEL):
            d = min(seg(x, y, 1, 1), seg(x, y, 1, -1))
            a = max(0.0, min(1.0, DEL_STROKE + 0.5 - d))
            v = round(DEL_COLOUR[state] * a)
            px.append((v, v, v, round(255 * a)))
    return png(DEL, DEL, px)


def kind(which):
    """A mark drawn from signed distances (negative inside), antialiased by coverage, premultiplied, on a clear square."""
    c = (KIND - 1) / 2
    def rounded_box(x, y, half, r):  # distance to a rounded square centred on c
        qx, qy = abs(x - c) - half + r, abs(y - c) - half + r
        return (max(qx, 0) ** 2 + max(qy, 0) ** 2) ** 0.5 + min(max(qx, qy), 0) - r
    def polygon(x, y, pts):  # distance to a closed polygon, negative inside (even-odd)
        d, inside = 1e9, False
        for i in range(len(pts)):
            (ax, ay), (bx, by) = pts[i], pts[i - 1]
            ex, ey, wx, wy = bx - ax, by - ay, x - ax, y - ay
            t = max(0.0, min(1.0, (wx * ex + wy * ey) / (ex * ex + ey * ey)))
            d = min(d, ((wx - t * ex) ** 2 + (wy - t * ey) ** 2) ** 0.5)
            if (ay > y) != (by > y) and x < ax + (y - ay) * ex / ey:
                inside = not inside
        return -d if inside else d
    px = []
    for y in range(KIND):
        for x in range(KIND):
            if which == "cp":  # an outlined rounded square, a play triangle inside
                ring = abs(rounded_box(x, y, 13, 5)) - 1.1
                tri = polygon(x, y, [(c - 4, c - 6.5), (c - 4, c + 6.5), (c + 7, c)])
                d = min(ring, tri)
            else:  # an outlined circle, a navigation arrow inside, pointing up
                ring = abs(((x - c) ** 2 + (y - c) ** 2) ** 0.5 - 13) - 1.1
                arrow = polygon(x, y, [(c, c - 8), (c + 6.5, c + 7), (c, c + 3.5), (c - 6.5, c + 7)])
                d = min(ring, arrow)
            a = max(0.0, min(1.0, 0.5 - d))
            v = round(KIND_GREY * a)
            px.append((v, v, v, round(255 * a)))
    return png(KIND, KIND, px)


def main(out):
    for part in ("top", "mid", "bot", "one"):
        for state in ("N", "P"):
            with open("%s/wcp-pop-%s-%s.png" % (out, part, state), "wb") as f:
                f.write(piece(part, state))
    for state in ("N", "P"):
        with open("%s/wcp-del-%s.png" % (out, state), "wb") as f:
            f.write(cross(state))
    with open(out + "/wcp-pop-dim.png", "wb") as f:
        f.write(png(1, 1, [DIM]))
    for which in ("cp", "aa"):
        with open("%s/wcp-kind-%s.png" % (out, which), "wb") as f:
            f.write(kind(which))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(sys.argv[1])
