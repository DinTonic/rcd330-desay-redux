/*
 * vp_overlay.c: vp-player's on-screen controls, in the manner of iOS's video player: a tap on the picture shows them,
 * dimming it; a round close button top left, back 15 s / play-pause / forward 15 s in the middle, and the progress bar
 * along the bottom with the elapsed and remaining time. Included into vp_player.c.
 *
 * Drawn here in software, 800x480 premultiplied ARGB, with anti-aliased shapes (signed distances) and the digits of
 * vp_overlay_font.h (tools/overlay_font.py, Inter), and shown as a subsurface of the picture (see below). The player
 * takes the touches itself (touch_thread) and acts on them in its loop (cmd_play).
 *
 * Built on its own (cc -DVP_OVERLAY_PREVIEW) it writes a picture of each state, to look at without the car.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vp_overlay_font.h"

#define OV_W 800
#define OV_H 480

/* The state the player sends ("s ..." lines). */
struct ov_state {
    int visible, playing, loading;
    long pos_ms, dur_ms, drag_ms;   /* drag_ms: where the finger is on the bar, or -1 */
    int press;                      /* the control under a finger (OV_*), drawn lighter */
};

/* Where the picture is: its buffer (pw x ph), the part of it shown (source rectangle cx,cy cw x ch; ILM, the zoom) and
 * where on the screen that goes (destination rx,ry rw x rh; the letterbox). The controls are a subsurface of the
 * picture, so they get its transform; they are drawn on the screen's grid and mapped back through it (ov_present). */
struct ov_geom { unsigned pw, ph, cx, cy, cw, ch, rx, ry, rw, rh; };

/* Layout, shared with the player's touch handling. */
enum { OV_NONE, OV_CLOSE, OV_BACK, OV_PLAY, OV_FWD, OV_BAR };
#define OV_CLOSE_X 50
#define OV_CLOSE_Y 50
#define OV_CLOSE_R 27
#define OV_MID_Y 232
#define OV_PLAY_X 400
#define OV_BACK_X 248
#define OV_FWD_X 552
#define OV_BAR_X0 118
#define OV_BAR_X1 682
#define OV_BAR_Y 428
#define OV_SKIP_MS 15000

static int ov_hit(int x, int y) {
    long dx, dy;
#define IN(cx, cy, r) (dx = x - (cx), dy = y - (cy), dx * dx + dy * dy <= (long)(r) * (r))
    if (IN(OV_CLOSE_X, OV_CLOSE_Y, 46)) return OV_CLOSE;
    if (IN(OV_PLAY_X, OV_MID_Y, 66)) return OV_PLAY;
    if (IN(OV_BACK_X, OV_MID_Y, 60)) return OV_BACK;
    if (IN(OV_FWD_X, OV_MID_Y, 60)) return OV_FWD;
#undef IN
    if (y >= OV_BAR_Y - 38 && y <= OV_BAR_Y + 38 && x >= OV_BAR_X0 - 28 && x <= OV_BAR_X1 + 28) return OV_BAR;
    return OV_NONE;
}
/* The position under x on the bar. */
static long ov_bar_ms(int x, long dur_ms) {
    double f = (double)(x - OV_BAR_X0) / (OV_BAR_X1 - OV_BAR_X0);
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    return (long)(f * (double)dur_ms);
}

/* ------------------------------------------------------------------ drawing */
static uint32_t *ov_px;   /* the frame being drawn */

/* A colour, straight (not premultiplied), 0..255, laid over a pixel with coverage cov (0..1). */
static void ov_blend(int x, int y, int r, int g, int b, int a, float cov) {
    uint32_t d, *p; float sa, ia; int dr, dg, db, da;
    if (x < 0 || y < 0 || x >= OV_W || y >= OV_H || cov <= 0) return;
    if (cov > 1) cov = 1;
    sa = a / 255.0f * cov; ia = 1 - sa;
    p = ov_px + y * OV_W + x; d = *p;
    da = (int)(d >> 24); dr = (int)(d >> 16 & 255); dg = (int)(d >> 8 & 255); db = (int)(d & 255);
    da = (int)(255 * sa + da * ia + 0.5f);
    dr = (int)(r * sa + dr * ia + 0.5f); dg = (int)(g * sa + dg * ia + 0.5f); db = (int)(b * sa + db * ia + 0.5f);
    *p = (uint32_t)da << 24 | (uint32_t)dr << 16 | (uint32_t)dg << 8 | (uint32_t)db;
}
static float ov_clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float ov_len(float x, float y) { return sqrtf(x * x + y * y); }
/* Coverage of a pixel by a shape whose signed distance at its centre is d (negative inside). */
static float ov_cov(float d) { return ov_clampf(0.5f - d, 0, 1); }

static void ov_fill(int r, int g, int b, int a) {
    int i;
    for (i = 0; i < OV_W * OV_H; i++) ov_blend(i % OV_W, i / OV_W, r, g, b, a, 1);
}
static void ov_circle(float cx, float cy, float rad, int r, int g, int b, int a) {
    int x, y;
    for (y = (int)(cy - rad - 1); y <= (int)(cy + rad + 1); y++)
        for (x = (int)(cx - rad - 1); x <= (int)(cx + rad + 1); x++)
            ov_blend(x, y, r, g, b, a, ov_cov(ov_len(x + 0.5f - cx, y + 0.5f - cy) - rad));
}
/* A rectangle with rounded corners (radius rr), from x0,y0 to x1,y1. */
static void ov_rrect(float x0, float y0, float x1, float y1, float rr, int r, int g, int b, int a) {
    float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hx = (x1 - x0) / 2 - rr, hy = (y1 - y0) / 2 - rr; int x, y;
    for (y = (int)y0 - 1; y <= (int)y1 + 1; y++)
        for (x = (int)x0 - 1; x <= (int)x1 + 1; x++) {
            float qx = fabsf(x + 0.5f - cx) - hx, qy = fabsf(y + 0.5f - cy) - hy;
            float d = ov_len(qx > 0 ? qx : 0, qy > 0 ? qy : 0) + (qx > qy ? (qx < 0 ? qx : 0) : (qy < 0 ? qy : 0)) - rr;
            ov_blend(x, y, r, g, b, a, ov_cov(d));
        }
}
/* A line from (ax,ay) to (bx,by), w wide, with round ends. */
static void ov_line(float ax, float ay, float bx, float by, float w, int r, int g, int b, int a) {
    float minx = (ax < bx ? ax : bx) - w, maxx = (ax > bx ? ax : bx) + w, miny = (ay < by ? ay : by) - w, maxy = (ay > by ? ay : by) + w;
    float vx = bx - ax, vy = by - ay, l2 = vx * vx + vy * vy; int x, y;
    for (y = (int)miny; y <= (int)maxy; y++)
        for (x = (int)minx; x <= (int)maxx; x++) {
            float px = x + 0.5f - ax, py = y + 0.5f - ay, t = l2 > 0 ? ov_clampf((px * vx + py * vy) / l2, 0, 1) : 0;
            ov_blend(x, y, r, g, b, a, ov_cov(ov_len(px - t * vx, py - t * vy) - w / 2));
        }
}
/* A filled triangle (any winding), its corners rounded by rr. */
static void ov_tri(const float *p, float rr, int r, int g, int b, int a) {
    float minx = p[0], maxx = p[0], miny = p[1], maxy = p[1]; int i, x, y;
    for (i = 1; i < 3; i++) {
        if (p[i * 2] < minx) minx = p[i * 2];
        if (p[i * 2] > maxx) maxx = p[i * 2];
        if (p[i * 2 + 1] < miny) miny = p[i * 2 + 1];
        if (p[i * 2 + 1] > maxy) maxy = p[i * 2 + 1];
    }
    for (y = (int)(miny - rr - 1); y <= (int)(maxy + rr + 1); y++)
        for (x = (int)(minx - rr - 1); x <= (int)(maxx + rr + 1); x++) {
            float qx = x + 0.5f, qy = y + 0.5f, d = 1e9f, s = 1; int inside = 1, sign0 = 0;
            for (i = 0; i < 3; i++) {
                float ax = p[i * 2], ay = p[i * 2 + 1], bx = p[(i + 1) % 3 * 2], by = p[(i + 1) % 3 * 2 + 1];
                float vx = bx - ax, vy = by - ay, wx = qx - ax, wy = qy - ay;
                float t = ov_clampf((wx * vx + wy * vy) / (vx * vx + vy * vy), 0, 1), ex = wx - t * vx, ey = wy - t * vy;
                float dd = ov_len(ex, ey), cr = vx * wy - vy * wx; int sg = cr > 0 ? 1 : -1;
                if (dd < d) d = dd;
                if (!sign0) sign0 = sg; else if (sg != sign0) inside = 0;
            }
            s = inside ? -1 : 1;
            ov_blend(x, y, r, g, b, a, ov_cov(s * d - rr));
        }
}
/* An arc of a circle (centre cx,cy, radius rad, w wide, round ends) from angle a0 to a1 (radians, a0 < a1; 0 = right,
 * increasing clockwise on screen). */
static void ov_arc(float cx, float cy, float rad, float w, float a0, float a1, int r, int g, int b, int a) {
    int x, y; float e0x = cx + rad * cosf(a0), e0y = cy + rad * sinf(a0), e1x = cx + rad * cosf(a1), e1y = cy + rad * sinf(a1);
    for (y = (int)(cy - rad - w - 1); y <= (int)(cy + rad + w + 1); y++)
        for (x = (int)(cx - rad - w - 1); x <= (int)(cx + rad + w + 1); x++) {
            float px = x + 0.5f - cx, py = y + 0.5f - cy, ang = atan2f(py, px), d;
            while (ang < a0) ang += 2 * (float)M_PI;
            while (ang > a0 + 2 * (float)M_PI) ang -= 2 * (float)M_PI;
            if (ang <= a1) d = fabsf(ov_len(px, py) - rad) - w / 2;
            else {
                float d0 = ov_len(x + 0.5f - e0x, y + 0.5f - e0y), d1 = ov_len(x + 0.5f - e1x, y + 0.5f - e1y);
                d = (d0 < d1 ? d0 : d1) - w / 2;
            }
            ov_blend(x, y, r, g, b, a, ov_cov(d));
        }
}
static const struct vp_glyph *ov_glyph(const struct vp_font *f, char c) {
    int i;
    for (i = 0; i < f->n; i++) if (f->g[i].c == c) return &f->g[i];
    return NULL;
}
static int ov_text_w(const struct vp_font *f, const char *s) {
    int w = 0; const struct vp_glyph *g;
    for (; *s; s++) if ((g = ov_glyph(f, *s))) w += g->adv;
    return w;
}
/* Text with its left edge at x and its middle (of the digits' height) at cy. */
static void ov_text(const struct vp_font *f, int x, int cy, const char *s, int a) {
    const struct vp_glyph *g; int y0 = cy - f->ascent * 5 / 8 - (f->h - f->ascent) / 2 + 1;
    for (; *s; s++) {
        int gx, gy;
        if (!(g = ov_glyph(f, *s))) continue;
        for (gy = 0; gy < f->h; gy++)
            for (gx = 0; gx < g->w; gx++) {
                unsigned v = f->bits[g->off + (unsigned)(gy * g->w + gx)];
                if (v) ov_blend(x + gx, y0 + gy, 255, 255, 255, a, v / 255.0f);
            }
        x += g->adv;
    }
}
static void ov_time(char *b, size_t n, long ms, int neg) {
    long s = ms < 0 ? 0 : (ms + 500) / 1000;
    if (s >= 3600) snprintf(b, n, "%s%ld:%02ld:%02ld", neg ? "-" : "", s / 3600, s / 60 % 60, s % 60);
    else snprintf(b, n, "%s%ld:%02ld", neg ? "-" : "", s / 60, s % 60);
}
/* The skip glyph: an open circle with an arrowhead, "15" inside; back turns anticlockwise. */
static void ov_skip(float cx, float cy, int back, int a) {
    const float R = 23, W = 3.8f, pi = (float)M_PI; float tip[6]; char n[4];
    /* The gap at the top, a little to the side the arrow points to. */
    if (back) {
        float a0 = -pi / 2 + 0.55f, a1 = -pi / 2 + 2 * pi - 0.15f;
        float ex = cx + R * cosf(a0), ey = cy + R * sinf(a0);
        ov_arc(cx, cy, R, W, a0, a1, 255, 255, 255, a);
        /* Arrowhead at the arc's start (top, right of centre), pointing left along the circle. */
        tip[0] = ex - 12; tip[1] = ey; tip[2] = ex + 1.5f; tip[3] = ey - 8; tip[4] = ex + 1.5f; tip[5] = ey + 8;
        ov_tri(tip, 0.8f, 255, 255, 255, a);
    } else {
        float a0 = -pi / 2 + 0.15f, a1 = -pi / 2 + 2 * pi - 0.55f;
        float ex = cx + R * cosf(a1), ey = cy + R * sinf(a1);
        ov_arc(cx, cy, R, W, a0, a1, 255, 255, 255, a);
        tip[0] = ex + 12; tip[1] = ey; tip[2] = ex - 1.5f; tip[3] = ey - 8; tip[4] = ex - 1.5f; tip[5] = ey + 8;
        ov_tri(tip, 0.8f, 255, 255, 255, a);
    }
    snprintf(n, sizeof n, "%d", OV_SKIP_MS / 1000);
    ov_text(&vp_font_badge, (int)cx - ov_text_w(&vp_font_badge, n) / 2, (int)cy + 1, n, a);
}

/* One frame of the controls for state s, into px (OV_W x OV_H, premultiplied ARGB). */
static void ov_draw(uint32_t *px, const struct ov_state *s, int spin) {
    char t[24]; long pos; int i, hi;
    ov_px = px;
    memset(px, 0, (size_t)OV_W * OV_H * 4);
    if (s->loading) {   /* black, with a spinner: between a seek and the picture */
        for (i = 0; i < OV_W * OV_H; i++) px[i] = 0xff000000u;
        for (i = 0; i < 8; i++) {
            float ang = (float)(i * M_PI / 4), fade = (float)((i - spin + 16) % 8) / 8.0f;
            ov_line(OV_PLAY_X + 9 * cosf(ang), OV_MID_Y + 9 * sinf(ang), OV_PLAY_X + 17 * cosf(ang), OV_MID_Y + 17 * sinf(ang),
                    3.2f, 255, 255, 255, (int)(60 + 195 * fade));
        }
        return;
    }
    if (!s->visible) return;
    ov_fill(0, 0, 0, 100);   /* the picture dimmed, as iOS does */
    for (i = 340; i < OV_H; i++) {   /* and darker towards the bar */
        int x, a = (i - 340) * 120 / (OV_H - 340);
        for (x = 0; x < OV_W; x++) ov_blend(x, i, 0, 0, 0, a, 1);
    }
    /* Close: a light round button with a cross. */
    hi = s->press == OV_CLOSE;
    ov_circle(OV_CLOSE_X, OV_CLOSE_Y, OV_CLOSE_R, 255, 255, 255, hi ? 100 : 62);
    ov_line(OV_CLOSE_X - 8.5f, OV_CLOSE_Y - 8.5f, OV_CLOSE_X + 8.5f, OV_CLOSE_Y + 8.5f, 3.6f, 255, 255, 255, 250);
    ov_line(OV_CLOSE_X + 8.5f, OV_CLOSE_Y - 8.5f, OV_CLOSE_X - 8.5f, OV_CLOSE_Y + 8.5f, 3.6f, 255, 255, 255, 250);
    /* Back 15 s, play/pause, forward 15 s: plain white glyphs, a soft disc behind the one pressed. */
    if (s->press == OV_BACK) ov_circle(OV_BACK_X, OV_MID_Y, 46, 255, 255, 255, 55);
    if (s->press == OV_PLAY) ov_circle(OV_PLAY_X, OV_MID_Y, 58, 255, 255, 255, 55);
    if (s->press == OV_FWD) ov_circle(OV_FWD_X, OV_MID_Y, 46, 255, 255, 255, 55);
    ov_skip(OV_BACK_X, OV_MID_Y, 1, 250);
    ov_skip(OV_FWD_X, OV_MID_Y, 0, 250);
    if (s->playing) {
        ov_rrect(OV_PLAY_X - 19, OV_MID_Y - 26, OV_PLAY_X - 5, OV_MID_Y + 26, 3.5f, 255, 255, 255, 252);
        ov_rrect(OV_PLAY_X + 5, OV_MID_Y - 26, OV_PLAY_X + 19, OV_MID_Y + 26, 3.5f, 255, 255, 255, 252);
    } else {
        float tri[6] = { OV_PLAY_X - 16, OV_MID_Y - 27, OV_PLAY_X - 16, OV_MID_Y + 27, OV_PLAY_X + 29, OV_MID_Y };
        ov_tri(tri, 3.5f, 255, 255, 255, 252);
    }
    /* The bar: thin and rounded, filled to the position; thicker while dragged. */
    pos = s->drag_ms >= 0 ? s->drag_ms : s->pos_ms;
    {
        float h = s->drag_ms >= 0 ? 7.0f : 4.0f, x1 = OV_BAR_X0;
        if (s->dur_ms > 0) x1 = OV_BAR_X0 + (float)(OV_BAR_X1 - OV_BAR_X0) * ov_clampf((float)pos / (float)s->dur_ms, 0, 1);
        ov_rrect(OV_BAR_X0, OV_BAR_Y - h, OV_BAR_X1, OV_BAR_Y + h, h, 255, 255, 255, 95);
        if (x1 > OV_BAR_X0 + 0.5f) ov_rrect(OV_BAR_X0, OV_BAR_Y - h, x1 < OV_BAR_X0 + 2 * h ? OV_BAR_X0 + 2 * h : x1, OV_BAR_Y + h, h,
                                             255, 255, 255, 235);
    }
    ov_time(t, sizeof t, pos, 0);
    ov_text(&vp_font_time, OV_BAR_X0 - 16 - ov_text_w(&vp_font_time, t), OV_BAR_Y, t, 240);
    if (s->dur_ms > 0) {
        ov_time(t, sizeof t, s->dur_ms - pos, 1);
        ov_text(&vp_font_time, OV_BAR_X1 + 16, OV_BAR_Y, t, 240);
    }
}

#ifndef VP_OVERLAY_PREVIEW
/* ------------------------------------------------------------------ shown as a subsurface of the picture
 * The controls are a wl_subsurface of Desay's waylandsink's own wl_surface, made on the sink's own Wayland connection
 * by a thread of the player (ov_thread), with objects on a private event queue so that the sink's own dispatching is
 * left alone. Weston (1.9) draws a subsurface with its parent, above it: no ILM surface of its own. A second ILM
 * client in another process (the first try, 16 December 2026) left phantom surfaces (ids 0, 7, 147456) in the layer
 * service that broke every ILM control client, CarPlay's surface left hidden until a restart.
 * Requests by opcode, as the headers' inline functions make them (wayland.xml): wl_display.get_registry 1,
 * wl_registry.bind 0, wl_compositor.create_surface 0, wl_subcompositor.get_subsurface 1, wl_subsurface.set_position 1
 * / set_desync 5 / destroy 0, wl_shm.create_pool 0, wl_shm_pool.create_buffer 0 / destroy 1, wl_buffer.destroy 0,
 * wl_surface.attach 1 / damage 2 / commit 6 / destroy 0, wl_registry: no destroy request (wl_proxy_destroy). */
#include <sys/mman.h>
static struct {
    void *(*ctor)(void *, uint32_t, const void *, ...); void (*marshal)(void *, uint32_t, ...);
    int (*add_listener)(void *, void (**)(void), void *); void (*destroy)(void *); void (*set_queue)(void *, void *);
    void *(*create_queue)(void *); void (*queue_destroy)(void *); int (*roundtrip_queue)(void *, void *);
    int (*dispatch_pending_queue)(void *, void *); int (*flush)(void *); int (*get_error)(void *);
    const void *i_registry, *i_compositor, *i_shm, *i_pool, *i_buffer, *i_surface, *i_subcomp, *i_subsurface;
    void *display, *queue, *registry, *compositor, *shm, *subcomp, *surface, *sub;
    unsigned comp_ver; int ok;
    struct ov_geom g; int scale, bw, bh;   /* the geometry the buffers are for; their scale and size */
} wl;
struct ovbuf { void *buf; uint32_t *px; volatile int busy; };
static struct ovset { void *pool; uint8_t *mem; size_t size; struct ovbuf b[2]; } ovs;   /* the buffers in use */
static uint32_t ov_screen[OV_W * OV_H];   /* the controls on the screen's grid, before the mapping */
static void ov_reg_global(void *data, void *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)data; (void)ver;
    if (!strcmp(iface, "wl_compositor") && !wl.compositor) {   /* version 3 for wl_surface.set_buffer_scale */
        wl.comp_ver = ver < 3 ? ver : 3;
        wl.compositor = wl.ctor(reg, 0, wl.i_compositor, name, *(const char **)wl.i_compositor, wl.comp_ver, NULL);
    }
    else if (!strcmp(iface, "wl_shm") && !wl.shm) wl.shm = wl.ctor(reg, 0, wl.i_shm, name, *(const char **)wl.i_shm, 1, NULL);
    else if (!strcmp(iface, "wl_subcompositor") && !wl.subcomp) wl.subcomp = wl.ctor(reg, 0, wl.i_subcomp, name, *(const char **)wl.i_subcomp, 1, NULL);
}
static void ov_reg_remove(void *data, void *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static void ov_buf_release(void *data, void *buf) { (void)buf; ((struct ovbuf *)data)->busy = 0; }

static int ov_load(void) {
    void *h = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { say("controls: libwayland-client: %s", dlerror()); return -1; }
#define W(f, n) if (!(*(void **)&wl.f = dlsym(h, n))) { say("controls: no %s", n); return -1; }
    W(ctor, "wl_proxy_marshal_constructor"); W(marshal, "wl_proxy_marshal"); W(add_listener, "wl_proxy_add_listener");
    W(destroy, "wl_proxy_destroy"); W(set_queue, "wl_proxy_set_queue"); W(create_queue, "wl_display_create_queue");
    W(queue_destroy, "wl_event_queue_destroy"); W(roundtrip_queue, "wl_display_roundtrip_queue");
    W(dispatch_pending_queue, "wl_display_dispatch_queue_pending"); W(flush, "wl_display_flush");
    W(get_error, "wl_display_get_error");
    W(i_registry, "wl_registry_interface"); W(i_compositor, "wl_compositor_interface"); W(i_shm, "wl_shm_interface");
    W(i_pool, "wl_shm_pool_interface"); W(i_buffer, "wl_buffer_interface"); W(i_surface, "wl_surface_interface");
    W(i_subcomp, "wl_subcompositor_interface"); W(i_subsurface, "wl_subsurface_interface");
#undef W
    return 0;
}
/* Makes the controls' subsurface on display, above parent (the sink's wl_surface). 0 when it is ready. */
static int ov_attach(void *display, void *parent) {
    static void (*reg_listener[2])(void) = { (void (*)(void))ov_reg_global, (void (*)(void))ov_reg_remove };
    int tries;
    if (!wl.ctor && ov_load()) return -1;
    wl.display = display;
    if (!(wl.queue = wl.create_queue(display))) return -1;
    /* The registry is made on the default queue and moved to ours at once (no wl_proxy_create_wrapper in this
     * libwayland, 1.9): should the sink's thread dispatch its globals first, they are asked for again. */
    for (tries = 0; tries < 5 && !(wl.compositor && wl.shm && wl.subcomp); tries++) {
        if (wl.registry) wl.destroy(wl.registry);
        wl.registry = wl.ctor(display, 1, wl.i_registry, NULL);
        wl.set_queue(wl.registry, wl.queue);
        wl.add_listener(wl.registry, reg_listener, NULL);
        if (wl.roundtrip_queue(display, wl.queue) < 0) { say("controls: roundtrip failed"); return -1; }
    }
    if (!wl.compositor || !wl.shm || !wl.subcomp) { say("controls: no %s", !wl.subcomp ? "wl_subcompositor" : "compositor or shm"); return -1; }
    wl.surface = wl.ctor(wl.compositor, 0, wl.i_surface, NULL);
    wl.sub = wl.ctor(wl.subcomp, 1, wl.i_subsurface, NULL, wl.surface, parent);
    wl.marshal(wl.sub, 1, 0, 0);   /* set_position 0,0 */
    wl.marshal(wl.sub, 5);         /* set_desync: our commits show without waiting for the picture's */
    wl.flush(display);
    if (wl.get_error(display)) { say("controls: the sink's Wayland connection reports error %d", wl.get_error(display)); return -1; }
    wl.ok = 1;
    say("controls: subsurface made on the picture's surface");
    return 0;
}
/* Two buffers of bw x bh in one shared-memory file (on /run: /tmp is a 32 MB RAM disk), into ovs. */
static int ov_buffers(int bw, int bh) {
    static void (*buf_listener[1])(void) = { (void (*)(void))ov_buf_release };
    size_t one = (size_t)bw * (size_t)bh * 4; char path[64]; int fd, i;
    snprintf(path, sizeof path, "/run/vp-controls-%d", (int)getpid());
    if ((fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
        snprintf(path, sizeof path, "/tmp/vp-controls-%d", (int)getpid());
        if ((fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) { say("controls: %s: %s", path, strerror(errno)); return -1; }
    }
    unlink(path);
    ovs.size = one * 2;
    if (ftruncate(fd, (off_t)ovs.size) || (ovs.mem = mmap(NULL, ovs.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
        say("controls: shared memory: %s", strerror(errno)); close(fd); ovs.mem = NULL; return -1;
    }
    ovs.pool = wl.ctor(wl.shm, 0, wl.i_pool, NULL, fd, (int32_t)ovs.size);
    close(fd);
    for (i = 0; i < 2; i++) {
        ovs.b[i].px = (uint32_t *)(ovs.mem + one * (size_t)i); ovs.b[i].busy = 0;
        ovs.b[i].buf = wl.ctor(ovs.pool, 0, wl.i_buffer, NULL, (int32_t)(one * (size_t)i), bw, bh, bw * 4, 0 /* ARGB8888 */);
        wl.add_listener(ovs.b[i].buf, buf_listener, &ovs.b[i]);
    }
    return 0;
}
static void ov_buffers_free(struct ovset *o) {
    int i;
    for (i = 0; i < 2; i++) if (o->b[i].buf) { wl.marshal(o->b[i].buf, 0); wl.destroy(o->b[i].buf); o->b[i].buf = NULL; }
    if (o->pool) { wl.marshal(o->pool, 1); wl.destroy(o->pool); o->pool = NULL; }
    if (o->mem) { munmap(o->mem, o->size); o->mem = NULL; }
}
/* ov_screen at (x, y) (screen pixels, centres at .5), interpolated; outside it: clear. */
static uint32_t ov_sample(float x, float y) {
    int x0, y0, k; float fx, fy; uint32_t c[4], out = 0;
    x -= 0.5f; y -= 0.5f;
    if (x < -1 || y < -1 || x >= OV_W || y >= OV_H) return 0;
    x0 = (int)floorf(x); y0 = (int)floorf(y); fx = x - (float)x0; fy = y - (float)y0;
    c[0] = x0 >= 0 && y0 >= 0 ? ov_screen[y0 * OV_W + x0] : 0;
    c[1] = x0 + 1 < OV_W && y0 >= 0 ? ov_screen[y0 * OV_W + x0 + 1] : 0;
    c[2] = x0 >= 0 && y0 + 1 < OV_H ? ov_screen[(y0 + 1) * OV_W + x0] : 0;
    c[3] = x0 + 1 < OV_W && y0 + 1 < OV_H ? ov_screen[(y0 + 1) * OV_W + x0 + 1] : 0;
    if (!(c[0] | c[1] | c[2] | c[3])) return 0;
    for (k = 0; k < 32; k += 8) {   /* premultiplied channels interpolate as they are */
        float v = ((float)(c[0] >> k & 255) * (1 - fx) + (float)(c[1] >> k & 255) * fx) * (1 - fy) +
                  ((float)(c[2] >> k & 255) * (1 - fx) + (float)(c[3] >> k & 255) * fx) * fy;
        out |= (uint32_t)(v + 0.5f) << k;
    }
    return out;
}
/* Draws s and shows it, when a buffer is free. 1 if shown. */
static int ov_present(const struct ov_state *s, const struct ov_geom *g, int spin) {
    struct ov_geom e = *g; struct ovset old; int k, x, y, newgeom; float kx, ky;
    if (!wl.ok) return 0;
    if (!e.pw || !e.ph || !e.rw || !e.rh) return 0;   /* the picture's place not known yet */
    if (!e.cw || !e.ch) { e.cx = 0; e.cy = 0; e.cw = e.pw; e.ch = e.ph; }   /* no source rectangle: the whole buffer */
    wl.dispatch_pending_queue(wl.display, wl.queue);   /* buffer releases, read by the sink's thread */
    newgeom = memcmp(&e, &wl.g, sizeof e) != 0;
    if (newgeom) {   /* buffers to match, the subsurface over the part of the picture shown */
        float fx = (float)e.rw / (float)e.cw, fy = (float)e.rh / (float)e.ch, f = fx > fy ? fx : fy;
        int sc = wl.comp_ver >= 3 && f > 1.15f ? 2 : 1;   /* zoomed: twice the pixels, so the controls stay sharp */
        old = ovs; memset(&ovs, 0, sizeof ovs);
        if (ov_buffers((int)e.cw * sc, (int)e.ch * sc)) { ovs = old; return 0; }
        wl.g = e; wl.scale = sc; wl.bw = (int)e.cw * sc; wl.bh = (int)e.ch * sc;
        if (wl.comp_ver >= 3) wl.marshal(wl.surface, 8, sc);   /* set_buffer_scale */
        wl.marshal(wl.sub, 1, (int32_t)e.cx, (int32_t)e.cy);   /* set_position (applied with the picture's next frame) */
        k = 0;
    } else if ((k = !ovs.b[0].busy ? 0 : !ovs.b[1].busy ? 1 : -1) < 0) return 0;
    if (s->visible || s->loading) ov_draw(ov_screen, s, spin);
    /* A buffer pixel's centre is at the picture's (cx + (bx + .5) / scale, ...), shown on the screen at
     * rx + (that - cx) * rw / cw, ...: the controls' pixel there. */
    kx = (float)e.rw / ((float)e.cw * (float)wl.scale); ky = (float)e.rh / ((float)e.ch * (float)wl.scale);
    if (!s->visible && !s->loading) memset(ovs.b[k].px, 0, (size_t)wl.bw * (size_t)wl.bh * 4);
    else
        for (y = 0; y < wl.bh; y++) {
            uint32_t *row = ovs.b[k].px + (size_t)y * (size_t)wl.bw; float sy = (float)e.ry + ((float)y + 0.5f) * ky;
            for (x = 0; x < wl.bw; x++) row[x] = ov_sample((float)e.rx + ((float)x + 0.5f) * kx, sy);
        }
    ovs.b[k].busy = 1;
    wl.marshal(wl.surface, 1, ovs.b[k].buf, 0, 0);                    /* attach */
    wl.marshal(wl.surface, 2, 0, 0, (int32_t)e.cw, (int32_t)e.ch);    /* damage (surface coordinates) */
    wl.marshal(wl.surface, 6);                                        /* commit */
    wl.flush(wl.display);
    if (newgeom) ov_buffers_free(&old);   /* the new buffer is attached: the old ones may go */
    return 1;
}
/* Takes the subsurface away (before the pipeline, and with it the sink's connection, stops). */
static void ov_detach(void) {
    if (!wl.display) return;
    if (wl.sub) { wl.marshal(wl.sub, 0); wl.destroy(wl.sub); wl.sub = NULL; }
    if (wl.surface) { wl.marshal(wl.surface, 0); wl.destroy(wl.surface); wl.surface = NULL; }
    ov_buffers_free(&ovs);
    memset(&wl.g, 0, sizeof wl.g);
    if (wl.registry) { wl.destroy(wl.registry); wl.registry = NULL; }
    if (wl.compositor) { wl.destroy(wl.compositor); wl.compositor = NULL; }
    if (wl.shm) { wl.destroy(wl.shm); wl.shm = NULL; }
    if (wl.subcomp) { wl.marshal(wl.subcomp, 0); wl.destroy(wl.subcomp); wl.subcomp = NULL; }
    wl.flush(wl.display);
    if (wl.queue) { wl.queue_destroy(wl.queue); wl.queue = NULL; }
    wl.ok = 0; wl.display = NULL;
    say("controls: subsurface taken away");
}
#endif

#ifdef VP_OVERLAY_PREVIEW
/* cc -DVP_OVERLAY_PREVIEW -O2 -o ovp src/video-player/vp_overlay.c -lm && ./ovp out.ppm: the controls over a test
 * picture, one frame per state, stacked. */
#include <stdlib.h>
int main(int argc, char **argv) {
    static uint32_t frame[OV_W * OV_H]; FILE *f; int k, x, y;
    struct ov_state st[4] = {
        { 1, 1, 0, 754000, 2765000, -1, 0 },
        { 1, 0, 0, 754000, 2765000, -1, OV_PLAY },
        { 1, 1, 0, 754000, 2765000, 1900000, 0 },
        { 0, 1, 1, 0, 0, -1, 0 },
    };
    if (argc < 2 || !(f = fopen(argv[1], "wb"))) return 1;
    fprintf(f, "P6\n%d %d\n255\n", OV_W, OV_H * 4);
    for (k = 0; k < 4; k++) {
        ov_draw(frame, &st[k], 3);
        for (y = 0; y < OV_H; y++)
            for (x = 0; x < OV_W; x++) {   /* over a picture: a sky-to-grass gradient */
                uint32_t p = frame[y * OV_W + x]; int a = (int)(p >> 24), c;
                int br = 60 + y * 120 / OV_H, bg = 110 + x * 80 / OV_W, bb = 200 - y * 150 / OV_H;
                c = (int)(p >> 16 & 255) + br * (255 - a) / 255; fputc(c > 255 ? 255 : c, f);
                c = (int)(p >> 8 & 255) + bg * (255 - a) / 255; fputc(c > 255 ? 255 : c, f);
                c = (int)(p & 255) + bb * (255 - a) / 255; fputc(c > 255 ? 255 : c, f);
            }
    }
    fclose(f);
    return 0;
}
#endif
