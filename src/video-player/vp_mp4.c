/* MP4 files whose index (moov) comes after the media (mdat), served as if the index came first ("fast start").
 *
 * The radio's GStreamer 1.2.4 cannot play them from souphttpsrc: qtdemux, in push mode, reads the start, jumps to
 * the index at the end, parses it and then never asks for the media (car run, 2 December 2026, Blender's Sintel
 * trailer: "qtdemux_parse_tree ... duration: 52209", then no further request). Many web videos are stored this way.
 *
 * mp4_probe() walks the top-level atoms (one ranged read per atom past the first block), fetches the index, and adds
 * its size to every chunk offset (stco, co64) that points into the moved media. The result is a list of segments: the
 * atoms before the media, the rewritten index (from memory), the media, and anything after the index. Files that are
 * already fast start, not MP4, fragmented, or would overflow a 32-bit chunk offset are left alone (returns 0).
 *
 * Included from vp_player.c; tests/vp_mp4_test.c builds it on its own against local files. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef long (*mp4_read_fn)(void *ctx, uint64_t off, uint64_t len, unsigned char *out);   /* bytes read, < 0 error */
typedef struct { uint64_t voff, len, ooff; const unsigned char *mem; } mp4_seg;   /* mem: from memory, else origin */
typedef struct { int active; uint64_t total; unsigned char *moov; int nseg; mp4_seg seg[4]; } mp4_layout;

#define MP4_MAX_MOOV (64u << 20)
#define MP4_TAIL (4u << 20)   /* past the first block, up to this much is read at once: the index is usually last */

static uint32_t mp4_be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t mp4_be64(const unsigned char *p) { return (uint64_t)mp4_be32(p) << 32 | mp4_be32(p + 4); }
static void mp4_put32(unsigned char *p, uint64_t v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }
static void mp4_put64(unsigned char *p, uint64_t v) { mp4_put32(p, v >> 32); mp4_put32(p + 4, v & 0xffffffffu); }

/* Adds delta to chunk offsets in [lo, hi) inside the atoms in p[0, n). 0 ok, -1 malformed or fragmented, -2 a 32-bit
 * offset would overflow. */
static int mp4_shift(unsigned char *p, uint64_t n, uint64_t lo, uint64_t hi, uint64_t delta, int depth) {
    uint64_t i = 0;
    while (i + 8 <= n) {
        uint64_t sz = mp4_be32(p + i), hdr = 8, k, cnt; unsigned char *t = p + i + 4, *b;
        if (sz == 1) { if (i + 16 > n) return -1; sz = mp4_be64(p + i + 8); hdr = 16; }
        else if (sz == 0) sz = n - i;
        if (sz < hdr || sz > n - i) return -1;
        b = p + i + hdr;
        if (!memcmp(t, "trak", 4) || !memcmp(t, "mdia", 4) || !memcmp(t, "minf", 4) || !memcmp(t, "stbl", 4)) {
            int r;
            if (depth > 8) return -1;
            if ((r = mp4_shift(b, sz - hdr, lo, hi, delta, depth + 1))) return r;
        } else if (!memcmp(t, "mvex", 4)) {
            return -1;   /* fragmented: offsets live in the fragments */
        } else if (!memcmp(t, "stco", 4) || !memcmp(t, "co64", 4)) {
            unsigned w = t[1] == 't' ? 4 : 8;
            if (sz - hdr < 8) return -1;
            cnt = mp4_be32(b + 4);
            if (cnt > (sz - hdr - 8) / w) return -1;
            for (k = 0; k < cnt; k++) {
                unsigned char *e = b + 8 + k * w;
                uint64_t v = w == 4 ? mp4_be32(e) : mp4_be64(e);
                if (v < lo || v >= hi) continue;
                v += delta;
                if (w == 4) { if (v > 0xffffffffu) return -2; mp4_put32(e, v); }
                else mp4_put64(e, v);
            }
        }
        i += sz;
    }
    return 0;
}

/* first/first_len: the file's first bytes, already read. 1 rewritten (layout active), 0 left alone, < 0 error. */
static int mp4_probe(mp4_read_fn rd, void *ctx, uint64_t total, const unsigned char *first, uint64_t first_len,
                     mp4_layout *L, const char **why) {
    uint64_t off = 0, mdat = UINT64_MAX, toff = 0, tlen = 0; unsigned char *tail = NULL; int n;
    memset(L, 0, sizeof *L); L->total = total;
    *why = "no index found";
    for (n = 0; n < 64 && off + 8 <= total; n++) {
        unsigned char h[16]; uint64_t want = total - off < 16 ? total - off : 16, sz, hdr = 8; int j;
        if (off + want <= first_len) memcpy(h, first + off, (size_t)want);
        else {
            if (!tail || off < toff || off + want > toff + tlen) {   /* one read for the rest, the index included */
                long got;
                free(tail);
                tlen = total - off < MP4_TAIL ? total - off : MP4_TAIL; toff = off;
                if (!(tail = malloc((size_t)tlen))) { *why = "no memory"; return -1; }
                if ((got = rd(ctx, off, tlen, tail)) < (long)(want < 8 ? want : 8)) { free(tail); *why = "atom header not read"; return -1; }
                tlen = (uint64_t)got;
                if (off + want > toff + tlen) { free(tail); *why = "atom header not read"; return -1; }
            }
            memcpy(h, tail + (off - toff), (size_t)want);
        }
        for (j = 4; j < 8; j++) if (h[j] < 0x20 || h[j] > 0x7e) { free(tail); *why = "not MP4"; return 0; }
        if (!n && memcmp(h + 4, "ftyp", 4) && memcmp(h + 4, "moov", 4) && memcmp(h + 4, "mdat", 4) &&
            memcmp(h + 4, "free", 4) && memcmp(h + 4, "skip", 4) && memcmp(h + 4, "wide", 4) && memcmp(h + 4, "styp", 4)) {
            *why = "not MP4"; return 0;
        }
        sz = mp4_be32(h);
        if (sz == 1) { if (want < 16) { free(tail); *why = "truncated"; return 0; } sz = mp4_be64(h + 8); hdr = 16; }
        else if (sz == 0) sz = total - off;
        if (sz < hdr || sz > total - off) { free(tail); *why = "atom past the end"; return 0; }
        if (!memcmp(h + 4, "mdat", 4) && mdat == UINT64_MAX) mdat = off;
        if (!memcmp(h + 4, "moov", 4)) {
            int r;
            if (mdat == UINT64_MAX) { free(tail); *why = "index already first"; return 0; }
            if (sz > MP4_MAX_MOOV) { free(tail); *why = "index too large"; return -1; }
            if (!(L->moov = malloc((size_t)sz))) { free(tail); *why = "no memory"; return -1; }
            if (tail && off >= toff && off + sz <= toff + tlen) memcpy(L->moov, tail + (off - toff), (size_t)sz);
            else if (rd(ctx, off, sz, L->moov) != (long)sz) { free(tail); free(L->moov); L->moov = NULL; *why = "index not read"; return -1; }
            free(tail); tail = NULL;
            r = mp4_shift(L->moov + hdr, sz - hdr, mdat, off, sz, 0);
            if (r) { free(L->moov); L->moov = NULL; *why = r == -2 ? "32-bit offsets would overflow" : "index not understood"; return 0; }
            L->seg[0] = (mp4_seg){ 0, mdat, 0, NULL };
            L->seg[1] = (mp4_seg){ mdat, sz, 0, L->moov };
            L->seg[2] = (mp4_seg){ mdat + sz, off - mdat, mdat, NULL };
            L->nseg = 3;
            if (off + sz < total) L->seg[L->nseg++] = (mp4_seg){ off + sz, total - off - sz, off + sz, NULL };
            L->active = 1;
            *why = "index moved to the front";
            return 1;
        }
        off += sz;
    }
    free(tail);
    return 0;
}
