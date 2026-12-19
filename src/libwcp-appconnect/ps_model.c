/*
 * The Phones screen's model (ps_model.h): ui-state read, and every decision and text of the screen's views. The
 * columns and rows of what it shows are here too, as they follow from those decisions (the selected tile is larger, so
 * its neighbours move; the status line sits lower on the Pair screen); sizes, depths and images are phones_screen.c's.
 * Each text is written as T("key", "English"): the key is its row in desay-aa's sheet (lit:wcp:<key>), the English
 * what shows without a translation, and the call is what the sheet's inventory is read from. Texts are laid out from
 * their widths (ps_fit), as translations run longer.
 *
 * Written as C89 with GNU extensions, as the radio's toolchain (GCC 4.7) builds it: no declarations in for loops.
 * Its own helpers start with pm_: in the unity build they share a file with wcp_appconnect.c's names (bar, info,
 * dlg, ...) and phones_screen.c's (ps_*).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps_model.h"

#define PS_LINE 512   /* a line of ui-state: names are at most 64 bytes, so a line is under 140 */
#define TILE_GAP 7.0f /* between two tiles */

/* ---- reading ui-state ---- */

PS_API void copy_field(char *dst, size_t n, const char *src) { snprintf(dst, n, "%s", src); }

PS_API void copy_name(char *dst, size_t n, const char *src) {
    size_t len = strlen(src);
    if (!n) return;
    if (len >= n) {
        len = n - 1;
        /* src[len] is the first byte left out: while it continues a character, that character began inside the copy,
         * so the copy ends before the character's first byte */
        while (len > 0 && ((unsigned char)src[len] & 0xc0) == 0x80) len--;
    }
    memcpy(dst, src, len);
    dst[len] = 0;
}

/* The line at l into `line` (cut to its size, without its line end); the next line's start, or NULL after the last. */
static const char *pm_next_line(const char *l, char *line, size_t size) {
    const char *e = strchr(l, '\n');
    size_t len = e ? (size_t)(e - l) : strlen(l);
    if (len && l[len - 1] == '\r') len--;
    if (len >= size) len = size - 1;
    memcpy(line, l, len);
    line[len] = 0;
    return e ? e + 1 : NULL;
}

/* An address and a '|' at the start of v: what pairing=, failed= and phone= lines begin with. */
static int pm_addr_bar(const char *v) { return strlen(v) > 17 && v[17] == '|'; }

static void pm_parse_ui_line(char *line, struct ui *u) {
    char *v = strchr(line, '=');
    if (!v) return;
    *v++ = 0;
    if (!strcmp(line, "v")) u->version = atoi(v);
    else if (!strcmp(line, "state")) copy_field(u->state, sizeof u->state, v);
    else if (!strcmp(line, "name")) copy_name(u->name, sizeof u->name, v);
    else if (!strcmp(line, "last")) copy_name(u->last, sizeof u->last, v);
    else if (!strcmp(line, "btname")) copy_name(u->btname, sizeof u->btname, v);
    else if (!strcmp(line, "visible")) u->visible = strtol(v, NULL, 10);
    else if (!strcmp(line, "quiet")) u->quiet = v[0] == '1';
    else if (!strcmp(line, "starting")) u->bt_starting = v[0] == '1';
    else if (!strcmp(line, "paired")) copy_field(u->paired, sizeof u->paired, v);
    else if (!strcmp(line, "held")) copy_field(u->held, sizeof u->held, v);
    else if (!strcmp(line, "confirm")) copy_field(u->confirm, sizeof u->confirm, v);
    else if (!strcmp(line, "pairing") && pm_addr_bar(v)) { /* ADDR|CODE|NAME, the name last (it may hold '|') */
        char *code = v + 18, *bar = strchr(code, '|');
        if (bar) { *bar = 0; copy_name(u->pairing_name, sizeof u->pairing_name, bar + 1); }
        memcpy(u->pairing, v, 17); u->pairing[17] = 0;
        copy_field(u->pairing_code, sizeof u->pairing_code, code);
    } else if (!strcmp(line, "failed") && pm_addr_bar(v)) {
        memcpy(u->failed, v, 17); u->failed[17] = 0;
        copy_field(u->failed_why, sizeof u->failed_why, v + 18);
    } else if (!strcmp(line, "phone") && pm_addr_bar(v) && u->n < MAX_PHONES) {
        char *b = v + 17, *c = strchr(b + 1, '|');
        if (c) {
            struct phone *p = &u->p[u->n++];
            const char *name = c + 1;
            memcpy(p->addr, v, 17); p->addr[17] = 0;
            p->active = b[1] == '1';
            p->kind = KIND_NONE;
            /* addr|active|kind|name (wcpd with kinds); addr|active|name before */
            if (!strncmp(name, "cp|", 3)) { p->kind = KIND_CP; name += 3; }
            else if (!strncmp(name, "aa|", 3)) { p->kind = KIND_AA; name += 3; }
            else if (!strncmp(name, "-|", 2)) name += 2;
            copy_name(p->name, sizeof p->name, name);
        }
    }
}

PS_API void parse_ui(const char *text, struct ui *u) {
    const char *l = text;
    char line[PS_LINE];
    memset(u, 0, sizeof *u);
    u->valid = 1;
    while (l && *l) {
        l = pm_next_line(l, line, sizeof line);
        pm_parse_ui_line(line, u);
    }
}

PS_API void parse_registry(const char *text, struct ui *u) {
    unsigned long order[MAX_PHONES] = { 0 };
    const char *l = text;
    char line[PS_LINE];
    memset(u, 0, sizeof *u);
    u->starting = 1;
    copy_field(u->state, sizeof u->state, "starting");
    while (l && *l) {
        char *f[5]; int k = 0, i, at; unsigned long o;
        l = pm_next_line(l, line, sizeof line);
        if (!strncmp(line, "stage=", 6)) { copy_field(u->stage, sizeof u->stage, line + 6); continue; }
        f[k++] = line;
        for (i = 0; line[i] && k < 5; i++) if (line[i] == '\t') { line[i] = 0; f[k++] = line + i + 1; }
        if (k < 4 || strlen(f[0]) != 17 || !f[3][0]) continue;
        o = strtoul(f[1], NULL, 10);
        /* the MAX_PHONES most recently used, wherever they are in the file */
        if (u->n == MAX_PHONES && order[MAX_PHONES - 1] >= o) continue;
        at = u->n < MAX_PHONES ? u->n++ : MAX_PHONES - 1;
        while (at > 0 && order[at - 1] < o) { u->p[at] = u->p[at - 1]; order[at] = order[at - 1]; at--; }
        memset(&u->p[at], 0, sizeof u->p[at]);
        copy_field(u->p[at].addr, sizeof u->p[at].addr, f[0]);
        copy_name(u->p[at].name, sizeof u->p[at].name, f[3]);
        u->p[at].kind = k == 5 && !strcmp(f[4], "cp") ? KIND_CP : k == 5 && !strcmp(f[4], "aa") ? KIND_AA : KIND_NONE;
        order[at] = o;
    }
}

/* ---- texts and their layout ---- */

static struct ps_env pm_env;
PS_API void ps_set_env(const struct ps_env *e) {
    if (e) pm_env = *e;
    else memset(&pm_env, 0, sizeof pm_env);
}

/* A printf format's conversions in order, flags, width, precision and length included ("%s|%02ld|"), into sig; "%%"
 * is none. 0 for a conversion this screen never uses ('*', %n, a float, or one cut short), which no translation may
 * bring in. */
static int pm_convs(const char *f, char *sig, size_t n) {
    size_t at = 0;
    sig[0] = 0;
    while ((f = strchr(f, '%'))) {
        const char *start = f++;
        size_t len;
        if (*f == '%') { f++; continue; }
        while (*f && strchr("-+ #0", *f)) f++;
        while (*f >= '0' && *f <= '9') f++;
        if (*f == '.') { f++; while (*f >= '0' && *f <= '9') f++; }
        while (*f && strchr("hljzt", *f)) f++;
        if (!*f || !strchr("diouxXcs", *f)) return 0;
        f++;
        len = (size_t)(f - start);
        if (at + len + 2 > n) return 0;
        memcpy(sig + at, start, len);
        at += len;
        sig[at++] = '|';
        sig[at] = 0;
    }
    return 1;
}

PS_API const char *ps_text_of(const char *key, const char *en) {
    char want[64], got[64];
    const char *t = pm_env.text ? pm_env.text(key, en) : NULL;
    if (!t || !*t || !strcmp(t, en)) return en;
    /* used as a format with the English's arguments: the same conversions in the same order, or the English */
    if (!pm_convs(en, want, sizeof want) || !pm_convs(t, got, sizeof got) || strcmp(want, got)) return en;
    return t;
}
#define T(key, en) ps_text_of(key, en)

/* One of App-Connect's phrases, in the radio's language; `en` without it. */
static const char *pm_phrase(int id, const char *en) {
    const char *t = pm_env.phrase ? pm_env.phrase(id) : NULL;
    return t && *t ? t : en;
}

/* The bytes of the UTF-8 character at s (1 for a stray byte), and its code point. */
static size_t pm_cp_len(const char *s) {
    unsigned char c = (unsigned char)*s;
    size_t n = c < 0xc0 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4, i;
    for (i = 1; i < n; i++) if (((unsigned char)s[i] & 0xc0) != 0x80) return i;
    return n;
}
static unsigned pm_cp(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    size_t n = pm_cp_len(s), i;
    unsigned c = n == 1 ? p[0] : n == 2 ? p[0] & 0x1fu : n == 3 ? p[0] & 0x0fu : p[0] & 0x07u;
    for (i = 1; i < n; i++) c = c << 6 | (p[i] & 0x3fu);
    return c;
}
/* Chinese (and Japanese, Korean) text has no spaces: a line may break before or after any such character, except
 * before closing punctuation, which never starts a line, and after opening punctuation, which never ends one. */
static int pm_cjk(unsigned c) {
    return (c >= 0x2e80 && c <= 0x9fff) || (c >= 0xac00 && c <= 0xd7af) || (c >= 0xf900 && c <= 0xfaff) || (c >= 0xff00 && c <= 0xffef);
}
static int pm_no_start(unsigned c) {
    return c == 0x3001 || c == 0x3002 || c == 0x300b || c == 0x300d || c == 0x300f || c == 0x3011 || c == 0xff01 ||
           c == 0xff09 || c == 0xff0c || c == 0xff0e || c == 0xff1a || c == 0xff1b || c == 0xff1f || c == 0x2026 ||
           c == 0x201d || c == 0x2019 || c == 0x3009;
}
static int pm_no_end(unsigned c) {
    return c == 0x201c || c == 0x2018 || c == 0xff08 || c == 0x3008 || c == 0x300a || c == 0x300c || c == 0x300e ||
           c == 0x3010;
}

/* Without the screen's measure (tests, the first frames before Kanzi's measurer answers): px per character at k 1,
 * about the label font's (a Latin letter 9.5 px on average, measured in the emulator; a CJK character a square). */
static float pm_estimate(const char *s) {
    float w = 0;
    while (*s) {
        unsigned c = pm_cp(s);
        w += pm_cjk(c) ? 17.0f : 10.0f;
        s += pm_cp_len(s);
    }
    return w;
}

PS_API float ps_width(const char *s, float k) {
    float w = pm_env.width ? pm_env.width(s) : 0;
    if (!(w > 0)) w = pm_estimate(s);
    return w * k;
}

/* ps_wrap, and *cut set when a word had to be cut inside (it was wider than the line). */
static int pm_wrap(const char *s, float k, float max_px, char (*out)[PS_TEXT], int max, int *cut) {
    char cand[PS_TEXT];
    int n = 0;
    size_t len;
    *cut = 0;
    while (*s == ' ') s++;
    while (*s) {
        const char *q = s, *end = NULL; /* end: where the longest line that fits so far ends */
        unsigned prev = 0;
        for (;;) {
            unsigned cur = *q ? pm_cp(q) : 0;
            if (q > s && (!*q || *q == ' ' ||
                          (prev != ' ' && (pm_cjk(prev) || pm_cjk(cur)) && !pm_no_start(cur) && !pm_no_end(prev)))) {
                const char *t = q;
                while (t > s && t[-1] == ' ') t--;
                len = (size_t)(t - s);
                if (len >= sizeof cand) break;
                memcpy(cand, s, len);
                cand[len] = 0;
                if (ps_width(cand, k) > max_px) break;
                end = t;
            }
            if (!*q) break;
            prev = cur;
            q += pm_cp_len(q);
        }
        if (!end) { /* the first word alone is too wide: cut inside it, after as many characters as fit (one at least) */
            const char *t = s + pm_cp_len(s);
            *cut = 1;
            end = t;
            while (*t && *t != ' ') {
                const char *u = t + pm_cp_len(t);
                len = (size_t)(u - s);
                if (len >= sizeof cand) break;
                memcpy(cand, s, len);
                cand[len] = 0;
                if (ps_width(cand, k) > max_px) break;
                end = t = u;
            }
        }
        if (n < max) {
            len = (size_t)(end - s);
            if (len >= PS_TEXT) len = PS_TEXT - 1;
            memcpy(out[n], s, len);
            out[n][len] = 0;
        }
        n++;
        s = end;
        while (*s == ' ') s++;
    }
    if (!n && max > 0) out[0][0] = 0;
    return n;
}
PS_API int ps_wrap(const char *s, float k, float max_px, char (*out)[PS_TEXT], int max) {
    int cut;
    return pm_wrap(s, k, max_px, out, max, &cut);
}

/* `line` ending in an ellipsis, as much of it kept as fits in max_px at k. */
static void pm_ellipsize(char *line, float k, float max_px) {
    char t[PS_TEXT];
    size_t len = strlen(line);
    for (;;) {
        while (len > 0 && line[len - 1] == ' ') len--;
        while (len + 4 > sizeof t || (len > 0 && ((unsigned char)line[len] & 0xc0) == 0x80)) len--;
        snprintf(t, sizeof t, "%.*s\xe2\x80\xa6", (int)len, line);
        if (!len || ps_width(t, k) <= max_px) break;
        len--;
    }
    memcpy(line, t, strlen(t) + 1);
}

/* A smaller scale is tried before a word is cut inside: a long German compound on a tile is better a little smaller on
 * one line than broken in two. Only at kmin is a word cut, and only where that makes it fit. */
PS_API int ps_fit(const char *s, float k0, float kmin, float max_px, int max_lines, char (*out)[PS_TEXT], float *k) {
    float kk = k0;
    int n, cut;
    for (;;) {
        n = pm_wrap(s, kk, max_px, out, max_lines, &cut);
        if ((n <= max_lines && !cut) || kk <= kmin) break;
        kk = kk * 0.96f > kmin ? kk * 0.96f : kmin;
    }
    *k = kk;
    if (n > max_lines) {
        n = max_lines;
        pm_ellipsize(out[n - 1], kk, max_px);
    }
    return n < 1 ? 1 : n;
}

/* ---- the screen ---- */

/* Settings' rows (R_*); a help topic's title is its row's. */
static const char *pm_row(int r) {
    switch (r) {
    case R_DEVICES: return T("row_devices", "Paired phones");
    case R_PAIRING: return T("row_pairing", "Pairing a phone");
    case R_TROUBLE: return T("row_trouble", "Troubleshooting");
    }
    return T("row_about", "About");
}

static const struct phone *pm_find_phone(const struct ui *u, const char *addr) {
    int i;
    for (i = 0; i < u->n; i++) if (!strcmp(u->p[i].addr, addr)) return &u->p[i];
    return NULL;
}
static const struct phone *pm_in_use(const struct ui *u) {
    int i;
    for (i = 0; i < u->n; i++) if (u->p[i].active) return &u->p[i];
    return NULL;
}
/* The dongle coming up: wcp-init's bring-up (no ui-state yet), or wcpd running before its Bluetooth is up
 * (starting=1). Nothing can connect yet. */
static int pm_is_starting(const struct ui *u) { return (!u->valid && u->starting) || (u->valid && u->bt_starting); }
/* Names, never translated. */
static const char *pm_tech(int kind) { return kind == KIND_CP ? "Apple CarPlay" : kind == KIND_AA ? "Android Auto" : ""; }
static const char *pm_bt_name(const struct ui *u) { return u->btname[0] ? u->btname : "RCD330 AIR"; }
/* The phone in use waits on a question on its own screen (wcpd's confirm=): what to tell the driver. An iPhone after
 * pairing asks "Use CarPlay?" before its session can start, and the car sees it: the phone's wireless CarPlay update
 * comes, its CarPlay request does not (5.4 s after the iPhone SE's pairing on 2026-12-13, 2.2 s after another's on
 * 2026-12-12; never more than 0.8 s on a known phone in any drive). */
static const char *pm_confirm_line(int kind) {
    return kind == KIND_CP ? T("confirm_cp", "Check your iPhone and allow CarPlay")
         : kind == KIND_AA ? T("confirm_aa", "Check your phone and allow Android Auto")
                           : T("confirm_any", "Check the phone and allow it to connect");
}
static int pm_asks(const struct ui *u, const struct phone *p) {
    return p && u->confirm[0] && !strcmp(u->confirm, p->addr) && strcmp(u->state, "connected");
}

/* `s` cut to n bytes at most on a UTF-8 boundary, with "..." when cut: a name inside a sentence. */
static void pm_cut(char *dst, size_t size, const char *s, size_t n) {
    if (strlen(s) <= n) { copy_name(dst, size, s); return; }
    while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80) n--;
    snprintf(dst, size, "%.*s\xe2\x80\xa6", (int)n, s);
}

static void pm_text(struct ps_text *t, const char *s, float k, float x, float y, int align, float max_px) {
    t->on = 1;
    copy_name(t->s, sizeof t->s, s);
    t->k = k; t->x = x; t->y = y; t->align = align; t->max_px = max_px;
}
/* `s` fitted into up to n of `t`'s lines (n is 1 or 2), from k0 down to kmin; the first line's middle at row y, the
 * next `pitch` px under it at k0 (closer at a smaller scale). */
static void pm_block(struct ps_text *t, int n, const char *s, float k0, float kmin, float x, float y, float pitch, float max_px) {
    char lines[2][PS_TEXT];
    float k;
    int i, got = ps_fit(s, k0, kmin, max_px, n < 2 ? 1 : 2, lines, &k);
    for (i = 0; i < got; i++) pm_text(&t[i], lines[i], k, x, y + i * pitch * k / k0, 0, max_px);
}
/* The heading (one line: a phone's name, or a title of ours) and the line under it (up to two): over the tiles, under
 * the status bar. The tiles' tops are at row 182 (the larger tile), so the second line under the heading ends above
 * them. */
static void pm_header(struct ps_model *m, const char *title, const char *sub) {
    pm_block(&m->title, 1, title, 1.75f, 1.3f, 400, 80, 0, 640);
    if (sub && *sub) pm_block(m->sub, 2, sub, 0.95f, 0.78f, 400, 128, 31, 700);
}
static void pm_set_cmd(struct ps_cmd *c, int verb, const char *addr) {
    c->verb = verb;
    copy_field(c->addr, sizeof c->addr, addr ? addr : "");
}

/* The tiles' order: the phone in use first, then most recently used first (wcpd's order). It is kept while the screen
 * is open, so a tapped tile does not move (docs/phones-screen.md R6); made again when the screen opens and when a
 * phone is added or forgotten. */
PS_API void ps_reorder(const struct ui *u, struct ps_local *l) {
    int i;
    l->order_n = 0;
    for (i = 0; i < u->n; i++) if (u->p[i].active) copy_field(l->order[l->order_n++], sizeof l->order[0], u->p[i].addr);
    for (i = 0; i < u->n; i++) if (!u->p[i].active) copy_field(l->order[l->order_n++], sizeof l->order[0], u->p[i].addr);
    l->page = 0;
}
static void pm_keep_order(const struct ui *u, struct ps_local *l) {
    int i, same = l->order_n == u->n;
    for (i = 0; same && i < l->order_n; i++) same = pm_find_phone(u, l->order[i]) != NULL;
    if (!same) ps_reorder(u, l);
}

/* The middles of n tiles, the sel-th the larger (or none: -1), centred on the screen, TILE_GAP apart: the selected
 * tile does not overlap its neighbours, nor its reflection theirs. */
static void pm_tile_xs(int n, int sel, float xs[PS_TILES]) {
    float x = (800 - (n * 143 + (n - 1) * TILE_GAP + (sel >= 0 && sel < n ? 24 : 0))) / 2;
    int i;
    for (i = 0; i < n && i < PS_TILES; i++) {
        float w = i == sel ? 167 : 143;
        xs[i] = x + w / 2;
        x += w + TILE_GAP;
    }
}
/* A tile; its mark (cp, aa) gives way to the spinner, which sits where the mark would. A label of ours (fit) is laid
 * out for the space under the tile's divider: one line at the tile's own size down to 0.7 of the bar label's, else two
 * lines down to 0.58; a phone's name is left to the renderer, cut with "..." as before. */
static void pm_tile(struct ps_tile *t, float x, int img, int sel, const char *label, int fit, int mark, int spin,
                    const char *num, const char *addr) {
    t->on = 1; t->x = x; t->img = img; t->sel = sel; t->spin = spin;
    t->mark = spin ? KIND_NONE : mark;
    t->k = 0;
    t->label2[0] = 0;
    copy_name(t->label, sizeof t->label, label);
    if (fit) {
        char lines[2][PS_TEXT];
        float w = (sel ? 167 : 143) - 16, k;
        int n = ps_fit(label, sel ? 0.98f : 0.88f, 0.7f, w, 1, lines, &k);
        if (n == 1 && !strcmp(lines[0], label)) copy_name(t->label, sizeof t->label, lines[0]);
        else {
            n = ps_fit(label, 0.7f, 0.58f, w, 2, lines, &k);
            copy_name(t->label, sizeof t->label, lines[0]);
            if (n > 1) copy_name(t->label2, sizeof t->label2, lines[1]);
        }
        t->k = k;
    }
    copy_field(t->num, sizeof t->num, num);
    copy_field(t->addr, sizeof t->addr, addr);
}

/* The "Starting..." line: the step wcp-init is at, or wcpd's Bluetooth. */
static const char *pm_stage_line(const struct ui *u) {
    if (u->valid || !strcmp(u->stage, "phones")) return T("stage_phones", "Almost ready\xe2\x80\xa6");
    if (!strcmp(u->stage, "standby")) return T("stage_standby", "Wireless starts when the radio is on\xe2\x80\xa6");
    if (!strcmp(u->stage, "bluetooth")) return T("stage_bluetooth", "Starting Bluetooth\xe2\x80\xa6");
    if (!strcmp(u->stage, "wifi")) return T("stage_wifi", "Starting the Wi-Fi network\xe2\x80\xa6");
    return T("stage_adapter", "Wireless adapter found. Getting it ready\xe2\x80\xa6");
}

static void pm_phones_view(const struct ui *u, struct ps_local *l, long now, struct ps_model *m) {
    const struct phone *use = pm_in_use(u), *held;
    char sub[PS_PARA], name[96];
    int i, n, first, page_n, sel;
    float xs[PS_TILES];
    if (l->pending[0] && (now - l->pending_at > PS_PENDING_SECS || (use && !strcmp(use->addr, l->pending)))) l->pending[0] = 0;
    pm_keep_order(u, l);
    n = l->order_n;
    /* The dongle coming up: the progress circle and the step, in the middle of the page (between the status bar's
     * line, row 41, and the bar's, row 408); no title, no tiles. Past PS_START_SLOW on one step, what to do instead.
     * The time is counted per step, and not in standby: wcp-init stops wcpd after 2 minutes of standby, and the count
     * then ran through the whole standby, so the advice met the driver as soon as the radio came on (car,
     * 2026-12-13). The line may take two lines, under the circle. */
    if (pm_is_starting(u)) {
        const char *step = u->valid ? "wcpd" : u->stage;
        int standby = !u->valid && !strcmp(u->stage, "standby");
        if (!l->start_seen || strcmp(step, l->start_step)) {
            l->start_seen = now;
            copy_field(l->start_step, sizeof l->start_step, step);
        }
        m->starting = 1;
        m->slow = !standby && now - l->start_seen >= PS_START_SLOW;
        m->big_spin = !m->slow;
        memset(l->tile_addr, 0, sizeof l->tile_addr);
        pm_block(m->status, 2, m->slow ? T("start_slow", "Wireless is not starting. Unplug the adapter and plug it back in.")
                                       : pm_stage_line(u),
                 1.2f, 0.9f, 400, m->slow ? 224 : 262, 40, 700);
        return;
    }
    l->start_seen = 0;
    l->start_step[0] = 0;
    held = u->held[0] ? pm_find_phone(u, u->held) : NULL;
    if (use) {
        const char *t = use->kind != KIND_NONE ? pm_tech(use->kind) : "";
        const char *st = !strcmp(u->state, "connected") ? T("connected", "Connected") : T("connecting", "Connecting\xe2\x80\xa6");
        pm_cut(name, sizeof name, use->name, 40);
        if (pm_asks(u, use)) copy_field(sub, sizeof sub, pm_confirm_line(use->kind));
        else snprintf(sub, sizeof sub, "%s%s%s", t, *t ? " \xc2\xb7 " : "", st);
        pm_header(m, name, sub);
    } else if (!n) pm_header(m, T("no_phones_title", "No phones yet"), T("no_phones_sub", "Pair a phone to use CarPlay or Android Auto without a cable"));
    else if (held) {
        /* The car waits for this phone (wcpd's hold: chosen here, or its session ended by itself): only it may come. */
        pm_cut(name, sizeof name, held->name, 40);
        pm_header(m, name, T("held_sub", "Waiting for the phone to connect\xe2\x80\xa6 Tap another phone to switch"));
    }
    /* Else no title: the tiles say it all. "Disconnected" over them said nothing they did not. */
    memset(l->tile_addr, 0, sizeof l->tile_addr);
    if (!n) {
        pm_tile(&m->tile[0], 400, TILE_PLUS, 0, T("tile_pair", "Pair new phone"), 1, KIND_NONE, 0, "", "");
        return;
    }
    if (l->page * PS_TILES >= n) l->page = 0;
    first = l->page * PS_TILES;
    page_n = n - first < PS_TILES ? n - first : PS_TILES;
    for (i = 0, sel = -1; i < page_n; i++) {
        const struct phone *p = pm_find_phone(u, l->order[first + i]);
        if (p && p->active) sel = i;
    }
    pm_tile_xs(page_n, sel, xs);
    for (i = 0; i < page_n; i++) {
        const struct phone *p = pm_find_phone(u, l->order[first + i]);
        if (!p) continue;
        copy_field(l->tile_addr[i], sizeof l->tile_addr[i], p->addr);
        /* the spinner: the phone in use until it is connected; with none in use, the phone tapped here or the one the
         * car waits for */
        pm_tile(&m->tile[i], xs[i], TILE_PHONE, i == sel, p->name, 0, p->kind,
             (p->active && strcmp(u->state, "connected")) || (!use && (!strcmp(p->addr, l->pending) || !strcmp(p->addr, u->held))),
             "", p->addr);
    }
    m->arrows = n > PS_TILES; /* more than a page: the radio's arrows beside the heading */
}

/* The Pair screen, following wcpd: waiting (with the window's time left), a phone pairing (and its code), paired, then
 * its session starting; back to Phones once it is the phone in use. */
static void pm_pair_view(const struct ui *u, struct ps_local *l, long now, struct ps_model *m, struct ps_cmd *cmd) {
    char title[PS_PARA], sub[PS_PARA], status[PS_PARA], name[96];
    int step = 0;
    long left = u->visible > 0 ? u->visible - now : 0;
    const struct phone *use = pm_in_use(u);
    float xs[PS_TILES];
    if (u->visible > 0 && !u->pairing[0] && !l->pair_armed) l->pair_armed = 1; /* our window is open: what pairs from now is new */
    copy_field(title, sizeof title, T("pair_title", "Pair a new phone"));
    /* the phones' own menus, as they name them */
    copy_field(sub, sizeof sub, T("pair_sub", "iPhone: Settings \xe2\x80\xba General \xe2\x80\xba CarPlay \xc2\xb7 Android: Settings \xe2\x80\xba Bluetooth"));
    if (left < 0) left = 0;
    snprintf(status, sizeof status, T("pair_waiting", "Waiting for a phone\xe2\x80\xa6 %ld:%02ld"), left / 60, left % 60);
    if (l->pair_armed && u->pairing[0]) {
        const struct phone *p = pm_find_phone(u, u->pairing);
        int kind = p ? p->kind : KIND_NONE;
        pm_cut(name, sizeof name, u->pairing_name[0] ? u->pairing_name : p ? p->name : u->pairing, 28);
        if (!u->paired[0]) {
            step = 2;
            if (u->pairing_code[0])
                snprintf(sub, sizeof sub, T("pair_code", "On %s, check the code is %.3s %.3s and tap Pair"), name, u->pairing_code, u->pairing_code + 3);
            else snprintf(sub, sizeof sub, T("pair_confirm", "Confirm the pairing on %s"), name);
            snprintf(status, sizeof status, T("pair_pairing", "%s is pairing\xe2\x80\xa6"), name);
        } else {
            step = 3;
            l->pair_armed = 2; /* a phone paired in this window */
            snprintf(title, sizeof title, T("pair_paired", "%s paired"), name);
            copy_field(sub, sizeof sub, kind == KIND_CP ? T("pair_use_cp", "Choose Use CarPlay on the phone")
                                      : kind == KIND_AA ? T("pair_accept_aa", "Accept the Android Auto prompts on the phone")
                                                        : T("pair_accept", "Accept the prompts on the phone"));
            if (pm_asks(u, p)) copy_field(sub, sizeof sub, pm_confirm_line(kind));
            copy_field(status, sizeof status, kind == KIND_CP ? T("pair_starting_cp", "Starting Apple CarPlay\xe2\x80\xa6")
                                            : kind == KIND_AA ? T("pair_starting_aa", "Starting Android Auto\xe2\x80\xa6")
                                                              : T("connecting", "Connecting\xe2\x80\xa6"));
            if (use && !strcmp(use->addr, u->pairing)) { /* its session began: back to Phones, the new phone first (R26) */
                l->view = PS_PHONES;
                l->pair_armed = 0;
                ps_reorder(u, l);
                pm_set_cmd(cmd, C_PAIR_STOP, NULL);
                return; /* ps_build makes Phones next */
            }
        }
    } else if (l->pair_armed && l->dlg == D_NONE && (u->visible <= 0 || left == 0)) {
        /* The window is over: its time ran out, or wcpd has already taken visible= away (a dialog was open over this
         * view when the window ended, and 0:00 kept spinning behind it). With no phone paired in it, "No phone" (R28);
         * a phone that paired and has not started within wcpd's 5 minutes is in the list: back to Phones. */
        if (l->pair_armed == 1) l->dlg = D_NOPHONE;
        else { l->view = PS_PHONES; ps_reorder(u, l); }
        l->pair_armed = 0;
        if (l->view == PS_PHONES) return;
    }
    pm_header(m, title, sub);
    pm_tile_xs(3, step - 1, xs);
    pm_tile(&m->tile[0], xs[0], TILE_STEP1, step == 1, T("step_settings", "Phone settings"), 1, KIND_NONE, 0, "1", "");
    pm_tile(&m->tile[1], xs[1], TILE_STEP2, step == 2, pm_bt_name(u), 0, KIND_NONE, 0, "2", "");
    pm_tile(&m->tile[2], xs[2], TILE_STEP3, step == 3, T("step_allow", "Allow on phone"), 1, KIND_NONE, 0, "3", "");
    memset(l->tile_addr, 0, sizeof l->tile_addr);
    /* one line, over the tiles' reflections and above the bar: made smaller rather than wrapped */
    pm_block(m->status, 1, status, 1.05f, 0.8f, 414, 362, 0, 600);
    m->status_spin = 1;
}

static void pm_settings_view(struct ps_model *m) {
    int i;
    m->rows = 1;
    for (i = 0; i < R_COUNT; i++) {
        char line[1][PS_TEXT];
        ps_fit(pm_row(i), 1.35f, 1.0f, 680, 1, line, &m->row_k[i]);
        copy_name(m->row[i], sizeof m->row[i], line[0]);
    }
}

/* Settings' phone list, as the radio's Bluetooth device list (Phone › Setup › Bluetooth › Paired devices): one row per
 * phone in the tiles' order (the phone in use first), PS_LIST_ROWS to a page, each with its technology's mark, lit for
 * the phone in use, and the bin that forgets it. Forget lives here, not on the Phones screen. */
static void pm_devices_view(const struct ui *u, struct ps_local *l, struct ps_model *m) {
    int i, first, n, pages, starting = pm_is_starting(u);
    const struct phone *use = pm_in_use(u);
    pm_keep_order(u, l);
    n = l->order_n;
    memset(l->row_addr, 0, sizeof l->row_addr);
    pages = (n + PS_LIST_ROWS - 1) / PS_LIST_ROWS;
    if (l->list_page >= pages) l->list_page = pages ? pages - 1 : 0;
    m->list_more = n > PS_LIST_ROWS;
    if (!n) {
        pm_block(m->status, 2, T("no_phones_paired", "No phones paired"), 1.2f, 0.9f, 400, 224, 40, 700);
        return;
    }
    first = l->list_page * PS_LIST_ROWS;
    for (i = 0; i < PS_LIST_ROWS && first + i < n; i++) {
        const struct phone *p = pm_find_phone(u, l->order[first + i]);
        struct ps_row *r = &m->list[i];
        if (!p) continue;
        r->on = 1; r->active = p->active; r->kind = p->kind; r->bin = !starting;
        r->spin = (p->active && strcmp(u->state, "connected")) || (!use && !strcmp(p->addr, u->held));
        copy_name(r->name, sizeof r->name, p->name);
        copy_field(r->addr, sizeof r->addr, p->addr);
        copy_field(l->row_addr[i], sizeof l->row_addr[i], p->addr);
    }
}

/* An Info page: its paragraphs, a heading starting with '#'. Wrapped to the page's 740 px at the largest scale from
 * 0.95 down to 0.72 at which every line fits between the title and the bar (row 124 to row 380 for the lines'
 * middles; headings 1.18 times the text's size, the lines closer at a smaller scale). What does not fit even then is cut
 * after the last line, with an ellipsis. */
#define PM_INFO_TOP 124.0f
#define PM_INFO_BOTTOM 380.0f
#define PM_INFO_W 740.0f
static void pm_info(struct ps_model *m, char (*para)[PS_PARA], int np) {
    char lines[PS_LINES + 1][PS_TEXT];
    int head[PS_LINES + 1];
    float k = 0.95f, pitch = 34;
    int n = 0, i, p, fits = 0;
    for (;;) {
        pitch = 34 * k / 0.95f;
        n = 0;
        for (p = 0; p < np && n <= PS_LINES; p++) {
            int h = para[p][0] == '#', got, j;
            got = ps_wrap(para[p] + h, h ? k * 1.18f : k, PM_INFO_W, lines + n, PS_LINES + 1 - n);
            for (j = 0; j < got && n + j <= PS_LINES; j++) head[n + j] = h;
            n += got;
        }
        fits = n <= PS_LINES && PM_INFO_TOP + pitch * (n - 1) <= PM_INFO_BOTTOM;
        if (fits || k <= 0.72f) break;
        k = k * 0.96f > 0.72f ? k * 0.96f : 0.72f;
    }
    if (!fits) { /* as many lines as fit at the smallest scale, the last cut */
        int most = (int)((PM_INFO_BOTTOM - PM_INFO_TOP) / pitch) + 1;
        if (most > PS_LINES) most = PS_LINES;
        n = most;
        pm_ellipsize(lines[n - 1], head[n - 1] ? k * 1.18f : k, PM_INFO_W);
    }
    for (i = 0; i < n; i++) pm_text(&m->info[i + 1], lines[i], head[i] ? k * 1.18f : k, 34, PM_INFO_TOP + pitch * i, -1, PM_INFO_W);
}

/* The Info pages, as whole paragraphs: the layout makes the lines. */
static void pm_topic_view(const struct ui *u, const struct ps_local *l, struct ps_model *m) {
    char para[PS_LINES][PS_PARA];
    const char *bt = pm_bt_name(u);
    int n = 0;
    if (l->topic == 0) {
        /* wcpd lets a new phone pair only while the Pair screen's window is open, or while it knows no phone at all
         * (then Pair new phone is the only tile): the car is not visible after a start any more. */
        copy_field(para[n++], PS_PARA, T("help_pair_intro", "In Phones, tap Add phone (or Pair new phone), then pair the phone before the countdown ends:"));
        copy_field(para[n++], PS_PARA, "#iPhone");
        snprintf(para[n++], PS_PARA, T("help_pair_iphone", "Settings \xe2\x80\xba General \xe2\x80\xba CarPlay, then %s, then Use CarPlay. Allow CarPlay while locked."), bt);
        snprintf(para[n++], PS_PARA, "#%s", T("help_pair_android_head", "Android 11 or newer"));
        snprintf(para[n++], PS_PARA, T("help_pair_android", "Settings \xe2\x80\xba Bluetooth, then %s. Unlock the phone and accept Android Auto's prompts."), bt);
    } else if (l->topic == 1) {
        snprintf(para[n++], PS_PARA, "#%s", T("help_trouble_connect_head", "A phone doesn't connect"));
        copy_field(para[n++], PS_PARA, T("help_trouble_connect", "Turn its Bluetooth and Wi-Fi on, then tap it in Phones."));
        /* An iPhone that lost its pairing says it "can no longer connect"; pairing again needs the window (Add phone). */
        snprintf(para[n++], PS_PARA, T("help_trouble_repair", "Still failing, or the phone says it can no longer connect: on it, forget %s and its Wi-Fi, then tap Add phone here."), bt);
        snprintf(para[n++], PS_PARA, "#%s", T("help_trouble_audio_head", "Calls or music go to the wrong place"));
        copy_field(para[n++], PS_PARA, T("help_trouble_audio", "On the phone, forget the radio's own Bluetooth name."));
        snprintf(para[n++], PS_PARA, "#%s", T("help_trouble_cable_head", "Using a cable"));
        copy_field(para[n++], PS_PARA, T("help_trouble_cable", "Unplug the wireless adapter first."));
    } else {
        /* The access point's name and password: to join it from a laptop (SSH), read here rather than from a card. */
        snprintf(para[n++], PS_PARA, T("about_air", "330 Air: %s"), l->versions[0][0] ? l->versions[0] : "-");
        snprintf(para[n++], PS_PARA, T("about_aa", "desay-aa: %s"), l->versions[1][0] ? l->versions[1] : "-");
        snprintf(para[n++], PS_PARA, T("about_bt_name", "Bluetooth name: %s"), bt);
        snprintf(para[n++], PS_PARA, T("about_phones", "Paired phones: %d"), u->n);
        snprintf(para[n++], PS_PARA, T("about_wifi_name", "Wi-Fi network: %s"), l->ssid[0] ? l->ssid : "-");
        snprintf(para[n++], PS_PARA, T("about_wifi_password", "Wi-Fi password: %s"), l->psk[0] ? l->psk : "-");
        snprintf(para[n++], PS_PARA, T("about_address", "Radio address (SSH): %s"), l->ip[0] ? l->ip : "-");
    }
    pm_block(&m->info[0], 1, pm_row(l->topic + 1), 1.5f, 1.1f, 34, 76, 0, 730);
    m->info[0].align = -1;
    pm_info(m, para, n);
}

static void pm_button(struct ps_button *b, int on, int icon, const char *label, float x) {
    char line[1][PS_TEXT];
    b->on = on; b->icon = icon; b->x = x; b->dim = 0;
    /* under its icon, in its slot of the bar (125 px from one button's middle to the next) */
    ps_fit(label, 1.0f, 0.7f, 112, 1, line, &b->k);
    copy_name(b->label, sizeof b->label, line[0]);
}
/* The bar for a view: Phones has Disconnect first, as App-Connect's wired screen has its own,
 * dimmed while no phone is in use so that Add phone never moves under a finger; then Add phone; and Settings, the
 * radio's cog, at the right end. While the adapter starts, or with no phone paired (the tile pairs), Settings alone.
 * Pair has Cancel; Settings, a help topic and the phone list have Back. App-Connect's own Info and Close-Connection
 * buttons stay hidden: Close-Connection would cut the port's power, and the dongle with it. Disconnect and Cancel are
 * App-Connect's own phrases. */
static void pm_bar(struct ps_model *m, const struct ps_local *l, int phones, int in_use) {
    int main_view = l->view == PS_PHONES;
    pm_button(&m->bar[B_DISC], main_view && phones > 0, IC_DISC, pm_phrase(PS_VW_DISCONNECT, "Disconnect"), 65);
    m->bar[B_DISC].dim = !in_use;
    pm_button(&m->bar[B_ADD], main_view && phones > 0, IC_ADD, T("bar_add", "Add phone"), 190.5f);
    pm_button(&m->bar[B_SETTINGS], main_view, IC_SETTINGS, T("bar_settings", "Settings"), 735);
    pm_button(&m->bar[B_BACK], !main_view, l->view == PS_PAIR ? IC_CANCEL : IC_BACK,
              l->view == PS_PAIR ? pm_phrase(PS_VW_CANCEL, "Cancel") : T("bar_back", "Back"), 65);
    m->line = main_view && phones > 0; /* App-Connect's own line after the first slot */
    m->sep[0] = 0;                     /* ours after the second: no third button now */
    m->sep[1] = 0;                     /* none before Settings, as the radio has none before its Setup */
}

/* The dialog's lines: its first (a question, or what happened) and its text, wrapped as the radio's system tip shows
 * them, at 1.2 times the bar label. toptip cuts a line with its own "..." at about 620 px: in the emulator (2026-12-18)
 * lines up to 619 px showed whole and longer ones were cut, which lost the last word of most translated lines when they
 * were wrapped at 630 px (English, widest 600 px, always fitted). So 590 px, with room to spare; our own dialog takes
 * the same lines. toptip has templates for up to 4 lines with one button and 5 with two. Text that needs more is made
 * smaller, down to 0.9: then only our own dialog can show it (dlg.tip 0); and what does not fit even then ends in an
 * ellipsis. */
#define PM_DLG_W 590.0f
/* Chinese: toptip draws it 4-5% wider than our measure (lines wrapped at 590 px showed 605-617 px wide in the
 * emulator, 2026-12-18), and it breaks between characters, so its lines always run close to the width. */
#define PM_DLG_W_CJK 560.0f
#define PM_DLG_K 1.2f
static int pm_has_cjk(const char *s) { /* a UTF-8 lead byte of U+3000-U+9FFF (CJK punctuation, kana, ideographs) */
    for (; *s; s++)
        if ((unsigned char)*s >= 0xe3 && (unsigned char)*s <= 0xe9) return 1;
    return 0;
}
static void pm_dlg(struct ps_model *m, const char *first, const char *text, int buttons) {
    char lines[PS_DLG_LINES + 1][PS_TEXT];
    int most = buttons == 2 ? 5 : 4, n, n1;
    float k = PM_DLG_K, w = pm_has_cjk(first) || pm_has_cjk(text) ? PM_DLG_W_CJK : PM_DLG_W;
    for (;;) {
        n1 = ps_wrap(first, k, w, lines, most + 1);
        n = n1 + (n1 <= most ? ps_wrap(text, k, w, lines + n1, most + 1 - n1) : 0);
        if (n <= most || k <= 0.9f) break;
        k = k * 0.96f > 0.9f ? k * 0.96f : 0.9f;
    }
    if (n > most) {
        n = most;
        pm_ellipsize(lines[n - 1], k, w);
    }
    for (m->dlg.n = 0; m->dlg.n < n; m->dlg.n++) copy_name(m->dlg.line[m->dlg.n], PS_TEXT, lines[m->dlg.n]);
    m->dlg.k = k;
    m->dlg.tip = k >= PM_DLG_K;
}
static void pm_dlg_buttons(struct ps_model *m, int vw0, const char *b0, int vw1, const char *b1) {
    copy_name(m->dlg.b0, sizeof m->dlg.b0, b0 ? b0 : "");
    copy_name(m->dlg.b1, sizeof m->dlg.b1, b1);
    m->dlg.b0_vw = vw0;
    m->dlg.b1_vw = vw1;
}
static void pm_dialog(const struct ui *u, const struct ps_local *l, struct ps_model *m) {
    char nm[96], cur[96], first[PS_PARA], text[PS_PARA];
    const struct phone *p, *c;
    m->dlg.kind = l->dlg;
    if (l->dlg == D_NONE) return;
    p = pm_find_phone(u, l->dlg_addr);
    pm_cut(nm, sizeof nm, p ? p->name : l->dlg_addr, 28);
    pm_dlg_buttons(m, 0, NULL, PS_VW_OK, pm_phrase(PS_VW_OK, "OK"));
    if (l->dlg == D_SWITCH) {
        c = pm_in_use(u);
        pm_cut(cur, sizeof cur, c ? c->name : "", 24);
        snprintf(first, sizeof first, T("dlg_switch_title", "Switch to %s?"), nm);
        if (c && c->kind != KIND_NONE) /* %s: Apple CarPlay or Android Auto, as it is */
            snprintf(text, sizeof text, T("dlg_switch_tech", "%s on %s ends, and %s connects."), pm_tech(c->kind), cur, nm);
        else snprintf(text, sizeof text, T("dlg_switch", "The session on %s ends, and %s connects."), cur, nm);
        pm_dlg_buttons(m, PS_VW_CANCEL, pm_phrase(PS_VW_CANCEL, "Cancel"), 0, T("dlg_switch_button", "Switch"));
    } else if (l->dlg == D_FORGET) {
        snprintf(first, sizeof first, T("dlg_forget_title", "Forget %s?"), nm);
        if (p && p->active)
            snprintf(text, sizeof text, T("dlg_forget_active", "Its session ends, and the car stops connecting to it. Also remove %s from its Bluetooth list."), pm_bt_name(u));
        else snprintf(text, sizeof text, T("dlg_forget", "The car stops connecting to it. On the phone, also remove %s from its Bluetooth list."), pm_bt_name(u));
        pm_dlg_buttons(m, PS_VW_CANCEL, pm_phrase(PS_VW_CANCEL, "Cancel"), 0, T("dlg_forget_button", "Forget"));
    } else if (l->dlg == D_FAILED && !strcmp(u->failed_why, "nosetup")) {
        snprintf(first, sizeof first, T("dlg_nosetup_title", "%s: Android Auto did not start."), nm);
        copy_field(text, sizeof text, T("dlg_nosetup", "On the phone, check that Android Auto \xe2\x80\xba Wireless Android Auto is on."));
    } else if (l->dlg == D_FAILED && p && p->kind == KIND_CP) {
        /* Some iPhones never answer the car's Bluetooth call and connect only when they call the car themselves (car,
         * 2026-12-12): tapping the car in the iPhone's Bluetooth list does that. The car keeps waiting for it. */
        snprintf(first, sizeof first, T("dlg_noanswer_title", "%s did not answer."), nm);
        snprintf(text, sizeof text, T("dlg_noanswer_cp", "On it, open Settings \xe2\x80\xba Bluetooth and tap %s."), pm_bt_name(u));
    } else if (l->dlg == D_FAILED) {
        snprintf(first, sizeof first, T("dlg_noanswer_title", "%s did not answer."), nm);
        copy_field(text, sizeof text, T("dlg_noanswer", "Check that its Bluetooth and Wi-Fi are on and that it is near the car."));
    } else { /* D_NOPHONE */
        copy_field(first, sizeof first, T("dlg_nophone_title", "No phone paired."));
        copy_field(text, sizeof text, T("dlg_nophone", "The car is no longer visible to phones. Tap Add phone to try again."));
    }
    pm_dlg(m, first, text, m->dlg.b0[0] ? 2 : 1);
}

/* A dialog whose reason has gone closes by itself: a system tip stays up over every app until it is answered, so a
 * stale one must not linger. Its phone forgotten (here or elsewhere); the phone "Switch to" asks for now in use (it came
 * by itself, or another tap chose it); the phone reported as not answering now connected after all. Only with wcpd
 * running: during a start-up the list is the stored one. */
static void pm_dialog_reason(const struct ui *u, struct ps_local *l) {
    const struct phone *p;
    if (!u->valid || (l->dlg != D_SWITCH && l->dlg != D_FORGET && l->dlg != D_FAILED)) return;
    p = pm_find_phone(u, l->dlg_addr);
    if (!p || (l->dlg == D_SWITCH && p->active) || (l->dlg == D_FAILED && p->active && !strcmp(u->state, "connected")))
        l->dlg = D_NONE;
}

PS_API int ps_build(const struct ui *u, struct ps_local *l, long now_s, struct ps_model *m, struct ps_cmd *cmd) {
    int starting = pm_is_starting(u), in_use_now = pm_in_use(u) != NULL;
    memset(m, 0, sizeof *m);
    pm_set_cmd(cmd, C_NONE, NULL);
    /* A phone chosen on the screen that did not connect: once per failure (R20, R27). */
    if (u->failed[0]) {
        char key[48];
        snprintf(key, sizeof key, "%s|%s", u->failed, u->failed_why);
        if (strcmp(key, l->failed_seen)) {
            copy_field(l->failed_seen, sizeof l->failed_seen, key);
            if (l->dlg == D_NONE || l->dlg == D_FAILED) { l->dlg = D_FAILED; copy_field(l->dlg_addr, sizeof l->dlg_addr, u->failed); }
            if (!strcmp(l->pending, u->failed)) l->pending[0] = 0;
        }
    } else l->failed_seen[0] = 0;
    pm_dialog_reason(u, l);
    if (l->view == PS_PAIR) pm_pair_view(u, l, now_s, m, cmd); /* may go back to Phones */
    if (l->view == PS_PHONES) pm_phones_view(u, l, now_s, m);
    else if (l->view == PS_SETTINGS) pm_settings_view(m);
    else if (l->view == PS_TOPIC) pm_topic_view(u, l, m);
    else if (l->view == PS_DEVICES) pm_devices_view(u, l, m);
    pm_bar(m, l, starting ? 0 : u->n, in_use_now);
    pm_dialog(u, l, m);
    m->view = l->view;
    /* the countdown, and the start-up's advice after PS_START_SLOW; not under a dialog (its buttons would be kicked
     * every second) */
    m->tick_s = (l->view == PS_PAIR || starting) && l->dlg == D_NONE;
    return cmd->verb != C_NONE;
}

/* A phone's tile tapped. */
static void pm_tap_phone(const struct ui *u, struct ps_local *l, const char *addr, long now, struct ps_cmd *cmd) {
    const struct phone *p = pm_find_phone(u, addr), *use = pm_in_use(u);
    if (!p) return;
    if (p->active) {                                   /* R16, R21: its CarPlay or Android Auto screen */
        if (!strcmp(u->state, "connected")) pm_set_cmd(cmd, C_OPEN, addr);
        return;
    }
    if (use) {                                         /* another phone in use: ask first (R17) */
        l->dlg = D_SWITCH;
        copy_field(l->dlg_addr, sizeof l->dlg_addr, addr);
        return;
    }
    copy_field(l->pending, sizeof l->pending, addr);   /* R18, R19: its spinner until wcpd says more */
    l->pending_at = now;
    pm_set_cmd(cmd, C_SELECT, addr);
}

PS_API int ps_tap(const struct ui *u, struct ps_local *l, int target, int index, long now_s, struct ps_cmd *cmd) {
    pm_set_cmd(cmd, C_NONE, NULL);
    if (l->dlg != D_NONE) {                            /* the dialog takes every tap */
        if (target == T_DLG0) l->dlg = D_NONE;
        else if (target == T_DLG1) {
            if (l->dlg == D_SWITCH) {
                copy_field(l->pending, sizeof l->pending, l->dlg_addr);
                l->pending_at = now_s;
                pm_set_cmd(cmd, C_SELECT, l->dlg_addr);
            } else if (l->dlg == D_FORGET) pm_set_cmd(cmd, C_FORGET, l->dlg_addr);
            else if (l->dlg == D_NOPHONE) l->view = PS_PHONES;
            l->dlg = D_NONE;
        } else if (target != T_SHADE) return 0;
        return 1;
    }
    switch (target) {
    case T_TILE:
        /* while starting, wcpd is not running yet: nothing to ask */
        if (l->view != PS_PHONES || index < 0 || index >= PS_TILES || pm_is_starting(u)) return 0;
        if (!l->tile_addr[index][0]) { l->view = PS_PAIR; l->pair_armed = 0; pm_set_cmd(cmd, C_PAIR, NULL); } /* Pair new phone */
        else pm_tap_phone(u, l, l->tile_addr[index], now_s, cmd);
        return 1;
    case T_BIN: /* the phone list's bin: "Forget ...?" first; while starting there is none (wcpd cannot forget yet) */
        if (l->view != PS_DEVICES || index < 0 || index >= PS_LIST_ROWS || !l->row_addr[index][0] || pm_is_starting(u)) return 0;
        l->dlg = D_FORGET;
        copy_field(l->dlg_addr, sizeof l->dlg_addr, l->row_addr[index]);
        return 1;
    case T_ARR_L: case T_ARR_R: {
        int per = l->view == PS_DEVICES ? PS_LIST_ROWS : PS_TILES, pages = (l->order_n + per - 1) / per;
        int *pg = l->view == PS_DEVICES ? &l->list_page : &l->page;
        if (l->view != PS_PHONES && l->view != PS_DEVICES) return 0;
        if (pages > 1) *pg = (*pg + (target == T_ARR_R ? 1 : pages - 1)) % pages;
        return 1;
    }
    case T_BAR:
        if (index == B_SETTINGS && l->view == PS_PHONES) l->view = PS_SETTINGS;
        else if (index == B_ADD && l->view == PS_PHONES) { l->view = PS_PAIR; l->pair_armed = 0; pm_set_cmd(cmd, C_PAIR, NULL); }
        else if (index == B_DISC && l->view == PS_PHONES) {
            if (!pm_in_use(u)) return 0; /* dimmed */
            l->pending[0] = 0;
            pm_set_cmd(cmd, C_DISCONNECT, NULL); /* no question (a decision) */
        } else if (index == B_BACK && l->view != PS_PHONES) {
            if (l->view == PS_PAIR) pm_set_cmd(cmd, C_PAIR_STOP, NULL);
            l->view = l->view == PS_TOPIC || l->view == PS_DEVICES ? PS_SETTINGS : PS_PHONES;
            if (l->view == PS_PHONES) ps_reorder(u, l);
        } else return 0;
        return 1;
    case T_ROW:
        if (l->view != PS_SETTINGS || index < 0 || index >= R_COUNT) return 0;
        if (index == R_DEVICES) { l->view = PS_DEVICES; l->list_page = 0; }
        else { l->topic = index - 1; l->view = PS_TOPIC; }
        return 1;
    }
    return 0;
}

/* toptip's templates, in its DlgTypeTab's order: PopDlg1Txt, 1Txt1Btn, 1Txt2Btn, 1Txt3Btn, 2Txt, ... 3Txt3Btn are 0-11
 * (four to a line count, none to three buttons); 4Txt1Btn-4Txt3Btn 12-14 (no 4Txt), 5Txt2Btn and 5Txt3Btn 15 and 16.
 * App-Connect's own tips agree: 2 lines and 1 button 5, 4 and 1 12, 4 and 3 14, 5 and 2 15. */
PS_API int ps_tip_type(int lines, int buttons) {
    if (lines >= 1 && lines <= 3 && buttons >= 0 && buttons <= 3) return (lines - 1) * 4 + buttons;
    if (lines == 4 && buttons >= 1 && buttons <= 3) return 11 + buttons;
    if (lines == 5 && buttons >= 2 && buttons <= 3) return 13 + buttons;
    return -1;
}

static void pm_tip_button(struct ps_tip_button *b, int vw, const char *label, int target) {
    b->vw = vw;
    b->label = label;
    b->target = target;
}

/* A question (two buttons: Cancel, then what it asks) or a notice (OK alone), both with PS_TIP_PROP: a touch beside
 * the tip or a hard key closes it, as Cancel on a question and as OK on a notice. Cancel first, as App-Connect orders
 * its own question's buttons (0 Cancel, 1 Connect). Lines made smaller than toptip draws them stay our own dialog. */
PS_API int ps_tip_of(const struct ps_model *m, struct ps_tip *t) {
    int i;
    memset(t, 0, sizeof *t);
    if (m->dlg.kind == D_NONE || !m->dlg.b1[0] || m->dlg.n < 1 || m->dlg.n > PS_DLG_LINES || !m->dlg.tip) return 0;
    t->n = m->dlg.n;
    for (i = 0; i < t->n; i++) t->line[i] = m->dlg.line[i];
    if (m->dlg.b0[0]) pm_tip_button(&t->b[t->nb++], m->dlg.b0_vw, m->dlg.b0, T_DLG0);
    pm_tip_button(&t->b[t->nb++], m->dlg.b1_vw, m->dlg.b1, T_DLG1);
    t->prop = PS_TIP_PROP;
    t->closed = t->nb == 2 ? T_DLG0 : T_DLG1;
    t->type = ps_tip_type(t->n, t->nb);
    return t->type >= 0;
}

PS_API int ps_tip_hk_closes(unsigned key, long state) {
    return state == PS_HK_SHORT && key != PS_VKEY_OK && key != PS_VKNOB_TUNE;
}

static int pm_mine_find(const struct ps_tip_mine *m, int id) {
    int i;
    for (i = 0; i < m->n; i++) if (m->h[i].id == id) return i;
    return -1;
}
static void pm_mine_drop(struct ps_tip_mine *m, int i) {
    m->n--;
    if (i < m->n) memmove(&m->h[i], &m->h[i + 1], (size_t)(m->n - i) * sizeof m->h[0]);
}
/* Hidden PS_TIP_FORGET_S ago or more, with no closing event from toptip: forgotten. */
static void pm_mine_expire(struct ps_tip_mine *m, long now_s) {
    int i = 0;
    while (i < m->n)
        if (m->h[i].hidden && now_s - m->h[i].hidden_s >= PS_TIP_FORGET_S) pm_mine_drop(m, i);
        else i++;
}

PS_API void ps_mine_shown(struct ps_tip_mine *m, int id) {
    int i = pm_mine_find(m, id);
    if (i < 0) {
        /* Full (never seen: a tip waits at most PS_TIP_FORGET_S after it is hidden): the longest hidden goes. */
        if (m->n == PS_TIP_MINE) {
            int k, old = 0;
            for (k = 1; k < m->n; k++)
                if (m->h[k].hidden && (!m->h[old].hidden || m->h[k].hidden_s < m->h[old].hidden_s)) old = k;
            pm_mine_drop(m, old);
        }
        i = m->n++;
    }
    m->h[i].id = id;
    m->h[i].hidden = m->h[i].closed = 0;
    m->h[i].hidden_s = 0;
}

PS_API void ps_mine_hidden(struct ps_tip_mine *m, int id, long now_s) {
    int i = pm_mine_find(m, id);
    if (i < 0 || m->h[i].hidden) return;
    if (m->h[i].closed) { pm_mine_drop(m, i); return; } /* toptip closed it itself: its closing event is in */
    m->h[i].hidden = 1;
    m->h[i].hidden_s = now_s;
}

PS_API int ps_mine_event(struct ps_tip_mine *m, int id, int type, long now_s) {
    int i;
    pm_mine_expire(m, now_s);
    if ((i = pm_mine_find(m, id)) < 0) return 0;
    if (type == PS_TIP_EV_CLOSED) {
        if (m->h[i].hidden) pm_mine_drop(m, i);
        else m->h[i].closed = 1; /* closed by toptip: forgotten when the screen has taken it as hidden */
    }
    return 1;
}

PS_API const char *ps_cmd_verb(int verb) {
    switch (verb) {
    case C_SELECT: return "select";
    case C_PAIR: return "pair";
    case C_PAIR_STOP: return "pair-stop";
    case C_DISCONNECT: return "disconnect";
    case C_FORGET: return "forget";
    }
    return NULL;
}

PS_API int ps_spin_step(long now_ms) {
    long r = now_ms % PS_SPIN_TURN_MS;
    if (r < 0) r += PS_SPIN_TURN_MS;
    return (int)(r * PS_SPIN_STEPS / PS_SPIN_TURN_MS);
}

#undef T
