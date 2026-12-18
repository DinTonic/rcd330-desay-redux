#!/usr/bin/env python3
"""Draw the images of App-Connect's Phones screen (desay-aa; docs/phones-screen.md): the phone tiles in the style of the
radio's preset tiles and their reflections, the Pair screen's step tiles, the bottom bar's icons, the bin under a
tile, the spinner, the dialog frames in the style of App-Connect's own dialog, the Info list's rows and the page
arrows. The colours were measured on the radio's own screens in the emulator (SW0317): the FM preset tiles,
App-Connect's "Could not connect" dialog and its "Connecting through ..." spinner. Plain shapes drawn here, no VW
image, and no brand's logo.

    phones_art.py <out dir>

Like tools/popup_art.py: one texture pixel is one screen pixel, colours premultiplied (Kanzi blends ONE,
ONE_MINUS_SRC_ALPHA), shapes antialiased by coverage from signed distances. N is a part at rest, P pressed, S the
selected tile (the playing preset's style: larger, a bright frame and a line under the glyph).
"""
import math, struct, sys, zlib

TILE_W, TILE_H = 143, 130          # the radio's preset tile
SEL_W, SEL_H = 167, 152            # the playing preset's
ICON_W, ICON_H = 57, 39            # a bar button's icon (the prefab's Plane, 56.66 x 39)
BIN_W, BIN_H = 56, 40              # the bin under a tile in forget mode
SPIN = 24
SPIN_L = 56                           # the start-up's progress circle
DLG_W = 661                        # App-Connect's dialog: x 69 to 729
ROW_W, ROW_H = 760, 59             # an Info topic row
ARROW = 60                         # the radio's page arrow box
REFL_N, REFL_S = 44, 51           # the reflection's height under a tile, under the selected one
REFL_K, REFL_A = 0.3, 0.05         # at its top: the light it adds (of the tile's), and how much floor it hides
WHITE = (242, 242, 242)
SPINNER = (250, 189, 0)            # App-Connect's spinner
SEL_LINE = (226, 226, 226)         # the playing preset's line is the theme colour; a light line suits every theme


class Img:
    """Premultiplied RGBA: rgb 0-255 already multiplied by alpha (0-1)."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.p = [[0.0, 0.0, 0.0, 0.0] for _ in range(w * h)]

    def over(self, x, y, rgb, a):
        if a <= 0 or not (0 <= x < self.w and 0 <= y < self.h):
            return
        q, k = self.p[y * self.w + x], 1 - a
        q[0], q[1], q[2], q[3] = rgb[0] * a + q[0] * k, rgb[1] * a + q[1] * k, rgb[2] * a + q[2] * k, a + q[3] * k

    def rect(self, x0, y0, x1, y1, rgb, a=1.0):
        for y in range(max(0, y0), min(self.h, y1)):
            for x in range(max(0, x0), min(self.w, x1)):
                self.over(x, y, rgb, a)

    def shape(self, dist, rgb, box=None):
        """Fill where dist(x, y) < 0 (pixel centres), antialiased over one pixel."""
        x0, y0, x1, y1 = box or (0, 0, self.w, self.h)
        for y in range(max(0, int(y0)), min(self.h, int(math.ceil(y1)))):
            for x in range(max(0, int(x0)), min(self.w, int(math.ceil(x1)))):
                a = max(0.0, min(1.0, 0.5 - dist(x + 0.5, y + 0.5)))
                if a > 0:
                    self.over(x, y, rgb, a)

    def png(self):
        rows = []
        for y in range(self.h):
            r = bytearray(b"\0")
            for q in self.p[y * self.w:(y + 1) * self.w]:
                r += bytes((min(255, round(q[0])), min(255, round(q[1])), min(255, round(q[2])), min(255, round(q[3] * 255))))
            rows.append(bytes(r))
        chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
        return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", self.w, self.h, 8, 6, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(b"".join(rows), 9)) + chunk(b"IEND", b""))


# ---- signed distances (negative inside) ----
def seg(x, y, ax, ay, bx, by):
    ex, ey, wx, wy = bx - ax, by - ay, x - ax, y - ay
    t = max(0.0, min(1.0, (wx * ex + wy * ey) / (ex * ex + ey * ey or 1)))
    return math.hypot(wx - t * ex, wy - t * ey)


def lines(pts, half):
    """A stroked polyline, `half` its half-width, round ends."""
    return lambda x, y: min(seg(x, y, *pts[i], *pts[i + 1]) for i in range(len(pts) - 1)) - half


def rbox(cx, cy, hw, hh, r):
    def d(x, y):
        qx, qy = abs(x - cx) - hw + r, abs(y - cy) - hh + r
        return math.hypot(max(qx, 0), max(qy, 0)) + min(max(qx, qy), 0) - r
    return d


def ring(f, half):
    return lambda x, y: abs(f(x, y)) - half


def circle(cx, cy, r):
    return lambda x, y: math.hypot(x - cx, y - cy) - r


def union(*fs):
    return lambda x, y: min(f(x, y) for f in fs)


def poly(pts):
    def d(x, y):
        best, inside = 1e9, False
        for i in range(len(pts)):
            (ax, ay), (bx, by) = pts[i], pts[i - 1]
            best = min(best, seg(x, y, ax, ay, bx, by))
            if (ay > y) != (by > y) and x < ax + (y - ay) * (bx - ax) / (by - ay):
                inside = not inside
        return -best if inside else best
    return d


# ---- glyphs, centred on (cx, cy), scale s ----
def phone(cx, cy, s):
    return union(ring(rbox(cx, cy, 17 * s, 29 * s, 7 * s), 1.25 * s), rbox(cx, cy - 22.5 * s, 6 * s, 1.5 * s, 1.5 * s))


def glyph(img, kind, cx, cy, s, rgb=WHITE):
    if kind in ("phone", "list", "check"):
        img.shape(phone(cx, cy, s), rgb)
    if kind == "plus":
        img.shape(union(lines([(cx, cy - 24 * s), (cx, cy + 24 * s)], 1.75 * s), lines([(cx - 24 * s, cy), (cx + 24 * s, cy)], 1.75 * s)), rgb)
    elif kind == "gear":
        teeth = [lines([(cx + 14 * s * math.cos(a), cy + 14 * s * math.sin(a)), (cx + 20 * s * math.cos(a), cy + 20 * s * math.sin(a))], 2.6 * s)
                 for a in (i * math.pi / 4 for i in range(8))]
        img.shape(union(ring(circle(cx, cy, 14 * s), 1.25 * s), ring(circle(cx, cy, 5 * s), 1.25 * s), *teeth), rgb)
    elif kind == "list":
        grey = (156, 156, 156)
        img.shape(lines([(cx - 10 * s, cy - 10 * s), (cx + 10 * s, cy - 10 * s)], 1.25 * s), grey)
        img.shape(lines([(cx - 10 * s, cy + 11 * s), (cx + 10 * s, cy + 11 * s)], 1.25 * s), grey)
        img.shape(rbox(cx, cy, 12 * s, 3 * s, 1 * s), rgb)
    elif kind == "check":
        img.shape(lines([(cx - 9 * s, cy + 1 * s), (cx - 3 * s, cy + 7 * s), (cx + 9 * s, cy - 6 * s)], 1.5 * s), rgb)


def tile_body(w, h, sel, lift=0):
    """A preset tile's body: a 1 px edge on top, a gradient from 28 to 76 (reached 85 % down), a lighter left edge;
    the selected tile's frame is bright."""
    img = Img(w, h)
    for y in range(h):
        v = 28 + 48 * min(1.0, max(0, y - 1) / (0.85 * h)) + lift
        img.rect(0, y, w, y + 1, (v, v, v))
    edge = (184, 126) if sel else (47, None)
    img.rect(0, 0, w, 1, (edge[0],) * 3)
    if edge[1]:
        img.rect(1, 1, w - 1, 2, (edge[1],) * 3)
    img.rect(0, 1, 1, h, ((144,) if sel else (68,)) * 3)
    img.rect(w - 1, 1, w, h, ((110,) if sel else (40,)) * 3)
    img.rect(0, h - 1, w, h, ((120,) if sel else (34,)) * 3)
    return img


def tile(w, h, sel, state, kind):
    """A preset tile: its body, the divider two-thirds down (dark, 89, 97); the selected tile: a bright frame and the
    line under the glyph."""
    img = tile_body(w, h, sel, 16 if state == "P" else 0)
    d = round(0.67 * h)
    if sel:
        img.rect(10, d - 1, w - 10, d, (40, 40, 40))
        img.rect(10, d, w - 10, d + 2, SEL_LINE)
        img.rect(10, d + 2, w - 10, d + 3, (41, 41, 41))
    else:
        img.rect(10, d - 1, w - 10, d, (58, 58, 58))
        img.rect(10, d, w - 10, d + 1, (89, 89, 89))
        img.rect(10, d + 1, w - 10, d + 2, (97, 97, 97))
    glyph(img, kind, w / 2, h * 0.35, 1.12 if sel else 1.0)
    return img


def reflection(w, h, sel):
    """The tile's reflection on the floor under it, as under the radio's presets: the body mirrored (not the glyph
    or the divider), as light added to the floor (premultiplied colour over a near-zero alpha), 0.2 of the body at
    the top, fading linearly over a third of the tile's height. Measured on the FM screen: +15 over the floor at the
    top, gone 44 px under a preset tile. Added light keeps that on App-Connect's floor, twice as bright as the
    radio's, where a see-through copy would barely show."""
    body, n = tile_body(w, h, sel), REFL_N if not sel else REFL_S
    img = Img(w, n)
    for r in range(n):
        k = 1 - r / n
        for x in range(w):
            q = body.p[(h - 1 - r) * w + x]
            img.p[r * w + x] = [q[0] * REFL_K * k, q[1] * REFL_K * k, q[2] * REFL_K * k, REFL_A * k]
    return img


def icon(kind, state):
    """A bar button's icon, as the stock ones: thin white lines, about 24 px; D: dimmed (a disabled button)."""
    img, c = Img(ICON_W, ICON_H), ((96, 96, 96) if state == "D" else WHITE if state == "N" else (255, 255, 255))
    cx, cy = ICON_W / 2, ICON_H / 2
    if kind in ("info", "add"):
        img.shape(ring(rbox(cx, cy, 11, 12, 0.5), 0.9), c)
    if kind == "info":
        img.shape(circle(cx, cy - 6, 1.7), c)
        img.shape(lines([(cx, cy - 1.5), (cx, cy + 7.5)], 1.1), c)
    elif kind == "add":
        img.shape(union(lines([(cx, cy - 6), (cx, cy + 6)], 1.0), lines([(cx - 6, cy), (cx + 6, cy)], 1.0)), c)
    elif kind == "trash":
        img.shape(union(lines([(cx - 11, cy - 7), (cx + 11, cy - 7)], 1.0), lines([(cx - 4, cy - 7), (cx - 4, cy - 11), (cx + 4, cy - 11), (cx + 4, cy - 7)], 0.9),
                        lines([(cx - 8, cy - 7), (cx - 6.5, cy + 12), (cx + 6.5, cy + 12), (cx + 8, cy - 7)], 1.0),
                        lines([(cx - 2.5, cy - 2), (cx - 2.5, cy + 8)], 0.9), lines([(cx + 2.5, cy - 2), (cx + 2.5, cy + 8)], 0.9)), c)
    elif kind == "done":
        img.shape(lines([(cx - 11, cy), (cx - 4, cy + 7), (cx + 11, cy - 8)], 1.3), c)
    elif kind == "cancel":
        img.shape(union(lines([(cx - 9, cy - 9), (cx + 9, cy + 9)], 1.3), lines([(cx + 9, cy - 9), (cx - 9, cy + 9)], 1.3)), c)
    elif kind == "back":
        img.shape(lines([(cx + 10, cy), (cx - 10, cy)], 1.3), c)
        img.shape(lines([(cx - 3, cy - 7), (cx - 10, cy), (cx - 3, cy + 7)], 1.3), c)
    elif kind == "gear":  # Settings, only if the radio's own cog is not found (libwcp-appconnect)
        teeth = [lines([(cx + 7.5 * math.cos(a), cy + 7.5 * math.sin(a)), (cx + 11 * math.cos(a), cy + 11 * math.sin(a))], 1.6)
                 for a in (i * math.pi / 4 for i in range(8))]
        img.shape(union(ring(circle(cx, cy, 7.5), 0.9), ring(circle(cx, cy, 3), 0.9), *teeth), c)
    elif kind == "unplug":
        img.shape(ring(rbox(cx, cy, 7, 5, 2), 0.9), c)
        img.shape(union(lines([(cx - 4, cy - 5), (cx - 4, cy - 11)], 1.0), lines([(cx + 4, cy - 5), (cx + 4, cy - 11)], 1.0),
                        lines([(cx, cy + 5), (cx, cy + 12)], 1.0), lines([(cx - 12, cy + 11), (cx + 12, cy - 11)], 1.0)), c)
    return img


def bin_box(state):
    """The bin under a tile in forget mode: a box as the radio's page arrows, a bin inside."""
    img = Img(BIN_W, BIN_H)
    img.rect(0, 0, BIN_W, BIN_H, (40, 40, 40) if state == "P" else (12, 12, 12))
    img.rect(0, 0, BIN_W, 1, (126,) * 3)
    img.rect(0, 0, 1, BIN_H, (91,) * 3)
    img.rect(BIN_W - 1, 0, BIN_W, BIN_H, (91,) * 3)
    img.rect(0, BIN_H - 1, BIN_W, BIN_H, (70,) * 3)
    ic = icon("trash", state)
    ox, oy = (BIN_W - ICON_W) // 2, (BIN_H - ICON_H) // 2
    for y in range(ICON_H):
        for x in range(ICON_W):
            q = ic.p[y * ICON_W + x]
            if q[3] > 0:
                img.over(x + ox, y + oy, (q[0] / q[3], q[1] / q[3], q[2] / q[3]), q[3])
    return img


def spinner(size=SPIN):
    """A stand-in for the radio's spinner (Mat_BT_Loading_An), which the library reads out of the radio's Bluetooth
    app at run time: used only if that is not found. Two arcs, a quarter turn each, opposite; the library recolours it
    to the accent colour, as it does the radio's."""
    img, c, r, hw = Img(size, size), size / 2, 8.5 * size / SPIN, 1.6 * size / SPIN

    def arcs(x, y):
        a = math.atan2(y - c, x - c) % (2 * math.pi)
        on = (math.pi <= a <= 1.5 * math.pi) or (0 <= a <= 0.5 * math.pi)
        if on:
            return abs(math.hypot(x - c, y - c) - r) - hw
        ends = [(c + r * math.cos(t), c + r * math.sin(t)) for t in (math.pi, 1.5 * math.pi, 0, 0.5 * math.pi)]
        return min(math.hypot(x - ex, y - ey) for ex, ey in ends) - hw
    img.shape(arcs, SPINNER)
    return img


def dialog(lines_n, buttons):
    """App-Connect's dialog, measured on "Could not connect": black, a 1 px frame (169) whose top is off the screen,
    the bottom edge 125 over 57, the line above the buttons 97 over 33 from 11 px inside; lines 40 px apart."""
    div = 39 + 40 * (lines_n - 1) + 24
    h = div + 59
    img = Img(DLG_W, h)
    img.rect(0, 0, DLG_W, h, (0, 0, 0))
    img.rect(0, 0, 1, h, (169,) * 3)
    img.rect(DLG_W - 1, 0, DLG_W, h, (169,) * 3)
    img.rect(1, h - 2, DLG_W - 1, h - 1, (57,) * 3)
    img.rect(0, h - 1, DLG_W, h, (125,) * 3)
    img.rect(11, div, DLG_W - 11, div + 1, (97,) * 3)
    img.rect(11, div + 1, DLG_W - 11, div + 2, (33,) * 3)
    if buttons == 2:
        img.rect(DLG_W // 2, div + 9, DLG_W // 2 + 1, h - 10, (97,) * 3)
    return img


def dialog_button(state):
    img = Img(300, 46)
    if state == "P":
        img.shape(rbox(150, 23, 146, 21, 4), (44, 44, 44))
    return img


def info_row(state, last):
    img = Img(ROW_W, ROW_H)
    if state == "P":
        img.rect(0, 0, ROW_W, ROW_H - 1, (40, 40, 40))
    if not last:
        img.rect(0, ROW_H - 1, ROW_W, ROW_H, (69,) * 3)
    img.shape(lines([(ROW_W - 23, ROW_H / 2 - 9), (ROW_W - 14, ROW_H / 2), (ROW_W - 23, ROW_H / 2 + 9)], 1.0), (216, 216, 216))
    return img


def arrow(side, state):
    """The radio's page arrow: a box (top 126, sides 91) with a chevron."""
    img = Img(ARROW, ARROW)
    img.rect(0, 0, ARROW, ARROW, (40, 40, 40) if state == "P" else (0, 0, 0))
    img.rect(0, 0, ARROW, 1, (126,) * 3)
    img.rect(0, 0, 1, ARROW, (91,) * 3)
    img.rect(ARROW - 1, 0, ARROW, ARROW, (91,) * 3)
    img.rect(0, ARROW - 1, ARROW, ARROW, (60,) * 3)
    c, k = ARROW / 2, (1 if side == "r" else -1)
    img.shape(lines([(c - 6 * k, c - 13), (c + 7 * k, c), (c - 6 * k, c + 13)], 1.4), (255, 255, 255))
    return img


def main(out):
    def save(name, img):
        with open("%s/%s.png" % (out, name), "wb") as f:
            f.write(img.png())
    for state in ("N", "P"):
        save("wcp-tile-" + state, tile(TILE_W, TILE_H, False, state, "phone"))
        save("wcp-tile-plus-" + state, tile(TILE_W, TILE_H, False, state, "plus"))
    save("wcp-tile-S", tile(SEL_W, SEL_H, True, "N", "phone"))
    # the phone in use pressed (it opens its CarPlay or Android Auto screen): lit as the other tiles are when pressed,
    # now that the prefab's label glow no longer shows on a press (libwcp-appconnect ps_no_glow)
    save("wcp-tile-S-P", tile(SEL_W, SEL_H, True, "P", "phone"))
    save("wcp-refl-N", reflection(TILE_W, TILE_H, False))
    save("wcp-refl-S", reflection(SEL_W, SEL_H, True))
    for step in ("gear", "list", "check"):
        save("wcp-step-%s-N" % step, tile(TILE_W, TILE_H, False, "N", step))
        save("wcp-step-%s-S" % step, tile(SEL_W, SEL_H, True, "N", step))
    for kind in ("add", "cancel", "back", "unplug", "gear"):
        for state in ("N", "P"):
            save("wcp-b-%s-%s" % (kind, state), icon(kind, state))
    save("wcp-b-unplug-D", icon("unplug", "D"))  # Disconnect with no phone in use
    for state in ("N", "P"):
        save("wcp-bin-" + state, bin_box(state))
        save("wcp-dlgb-" + state, dialog_button(state))
        save("wcp-row-" + state, info_row(state, False))
        save("wcp-row-last-" + state, info_row(state, True))
        for side in ("l", "r"):
            save("wcp-arr-%s-%s" % (side, state), arrow(side, state))
    for n in (3, 4):
        for b in (1, 2):
            save("wcp-dlg-%d-%d" % (n, b), dialog(n, b))
    save("wcp-spin-l", spinner(SPIN_L))  # only if the radio's own spinner is not found (libwcp-appconnect)
    sep = Img(1, 66)  # the bar's line between two buttons (the radio's: 132)
    sep.rect(0, 0, 1, 66, (132, 132, 132))
    save("wcp-sep", sep)
    clear = Img(1, 1)
    save("wcp-clear", clear)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(sys.argv[1])
