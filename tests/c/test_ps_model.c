/*
 * The Phones screen's model (src/libwcp-appconnect/ps_model.c), run natively: ui-state's samples parsed, and the
 * screen's views and taps for the cases the car showed. usage: test_ps_model <src/wcp/fixtures/ui-state>
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps_model.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(a, b) do { const char *a_ = (a), *b_ = (b); checks++; \
    if (!a_ || !b_ || strcmp(a_, b_)) { fails++; fprintf(stderr, "%s:%d: %s is \"%s\", not \"%s\"\n", __FILE__, __LINE__, #a, a_ ? a_ : "(null)", b_ ? b_ : "(null)"); } } while (0)

static const char *dir;
#define IPHONE "0C:DB:EA:F0:BE:C3"
#define PIXEL "02:00:00:00:AA:01"
#define SECOND "4A:11:22:33:44:55"
#define ELLIPSIS "\xe2\x80\xa6"

static char *slurp(const char *name) {
    static char buf[65536];
    char path[1024]; size_t n; FILE *f;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (!(f = fopen(path, "rb"))) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return buf;
}
static struct ui fixture(const char *name) { struct ui u; parse_ui(slurp(name), &u); return u; }

/* Whole UTF-8 characters only (no sequence cut short, no stray continuation byte). */
static int utf8_ok(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int n = *p < 0x80 ? 0 : (*p & 0xe0) == 0xc0 ? 1 : (*p & 0xf0) == 0xe0 ? 2 : (*p & 0xf8) == 0xf0 ? 3 : -1, i;
        if (n < 0) return 0;
        for (i = 1; i <= n; i++) if ((p[i] & 0xc0) != 0x80) return 0;
        p += n + 1;
    }
    return 1;
}
static int all_utf8(const struct ui *u) {
    int i, ok = utf8_ok(u->name) && utf8_ok(u->last) && utf8_ok(u->btname) && utf8_ok(u->pairing_name);
    for (i = 0; i < u->n; i++) ok = ok && utf8_ok(u->p[i].name);
    return ok;
}
static const char *ZH32 = /* 32 x U+0416, 64 bytes: the samples' longest name */
    "\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96"
    "\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96";

/* The screen as the renderer keeps it: build, and tap, at a time. */
/* cmd: what the last tap asked for; built: what the last build did (sent when it has a command) */
struct screen { struct ps_local l; struct ps_model m; struct ps_cmd cmd, built; int sent; };
static void open_screen(struct screen *s, const struct ui *u) { memset(s, 0, sizeof *s); ps_reorder(u, &s->l); }
static void build(struct screen *s, const struct ui *u, long now) { s->sent = ps_build(u, &s->l, now, &s->m, &s->built); }
static int tap(struct screen *s, const struct ui *u, int target, int index, long now) {
    int redraw = ps_tap(u, &s->l, target, index, now, &s->cmd);
    if (redraw) build(s, u, now);
    return redraw;
}
static int tiles_on(const struct ps_model *m) { int i, n = 0; for (i = 0; i < PS_TILES; i++) n += m->tile[i].on; return n; }
static int any_spin(const struct ps_model *m) {
    int i, on = m->big_spin || m->status_spin;
    for (i = 0; i < PS_TILES; i++) on = on || (m->tile[i].on && m->tile[i].spin);
    return on;
}
/* Lines laid out at run time, joined again with spaces: what they say, however they were wrapped. */
static const char *joined(const char *const *lines, int n) {
    static char b[4096];
    int i;
    b[0] = 0;
    for (i = 0; i < n; i++) {
        if (!lines[i][0]) continue;
        if (b[0]) strcat(b, " ");
        strcat(b, lines[i]);
    }
    return b;
}
static const char *dlg_text(const struct ps_model *m) {
    const char *l[PS_DLG_LINES]; int i;
    for (i = 0; i < m->dlg.n; i++) l[i] = m->dlg.line[i];
    return joined(l, m->dlg.n);
}
static const char *block_text(const struct ps_text *t, int n) {
    const char *l[PS_LINES + 1]; int i, k = 0;
    for (i = 0; i < n; i++) if (t[i].on) l[k++] = t[i].s;
    return joined(l, k);
}
static int info_has(const struct ps_model *m, const char *what) { return strstr(block_text(m->info + 1, PS_LINES), what) != NULL; }

/* ---- parsing ---- */

static void test_every_fixture(void) {
    DIR *d = opendir(dir); struct dirent *e; int n = 0;
    CHECK(d != NULL);
    while (d && (e = readdir(d))) {
        size_t len = strlen(e->d_name); struct ui u;
        if (len < 5 || strcmp(e->d_name + len - 4, ".txt")) continue;
        u = fixture(e->d_name);
        n++;
        CHECK(u.valid);
        CHECK(all_utf8(&u));
        CHECK_STR(u.btname, "RCD330 AIR");
        CHECK(u.state[0]);
        CHECK(u.version == (strcmp(e->d_name, "legacy.txt") ? 1 : 0));
    }
    if (d) closedir(d);
    CHECK(n >= 10);
}

static void test_fixture_fields(void) {
    struct ui u = fixture("connected-cp.txt");
    CHECK_STR(u.state, "connected"); CHECK_STR(u.name, "Test iPhone"); CHECK_STR(u.last, "Test iPhone");
    CHECK(u.n == 2 && u.visible == 0 && !u.held[0] && !u.failed[0] && !u.quiet && !u.bt_starting);
    CHECK_STR(u.p[0].addr, IPHONE); CHECK(u.p[0].active && u.p[0].kind == KIND_CP); CHECK_STR(u.p[0].name, "Test iPhone");
    CHECK_STR(u.p[1].addr, PIXEL); CHECK(!u.p[1].active && u.p[1].kind == KIND_AA); CHECK_STR(u.p[1].name, "Pixel 8");

    u = fixture("connecting-aa.txt");
    CHECK_STR(u.state, "connecting"); CHECK_STR(u.held, PIXEL); CHECK(u.p[0].active && u.p[0].kind == KIND_AA);

    u = fixture("empty.txt");
    CHECK(u.n == 0 && u.visible == 12345); CHECK_STR(u.state, "idle");

    u = fixture("held-failed.txt");
    CHECK_STR(u.failed, SECOND); CHECK_STR(u.failed_why, "noanswer"); CHECK_STR(u.held, SECOND);
    CHECK(u.n == 2); CHECK_STR(u.p[0].name, "Second iPhone");

    u = fixture("idle.txt");
    CHECK(u.n == 2 && !u.p[0].active && !u.p[1].active); CHECK_STR(u.last, "Test iPhone");

    u = fixture("pairing.txt");
    CHECK(u.visible == 12345); CHECK_STR(u.pairing, PIXEL); CHECK_STR(u.pairing_code, "123456");
    CHECK_STR(u.pairing_name, "Pixel 8"); CHECK_STR(u.paired, PIXEL); CHECK(u.p[1].kind == KIND_NONE);
    CHECK_STR(u.p[1].name, "Pixel 8");

    u = fixture("quiet.txt");
    CHECK(u.quiet && u.n == 1);

    u = fixture("starting.txt");
    CHECK(u.bt_starting && u.n == 1);

    /* before version 1: the screen's lines after the phones */
    u = fixture("legacy.txt");
    CHECK(u.version == 0); CHECK_STR(u.state, "connected"); CHECK_STR(u.btname, "RCD330 AIR"); CHECK_STR(u.held, IPHONE);
    CHECK(u.n == 2 && u.p[0].active && u.p[0].kind == KIND_CP);
}

static void test_eight_long_names(void) {
    struct ui u = fixture("eight-long-names.txt");
    int i;
    CHECK(u.visible == 12345);
    CHECK_STR(u.held, "02:00:00:00:00:18"); CHECK_STR(u.failed, "02:00:00:00:00:18"); CHECK_STR(u.failed_why, "noanswer");
    CHECK(u.n == 8);
    CHECK_STR(u.last, ZH32);
    for (i = 0; i < u.n; i++) {
        char a[18];
        snprintf(a, sizeof a, "02:00:00:00:00:%d", 18 - i);
        CHECK_STR(u.p[i].addr, a);
        CHECK(strlen(u.p[i].name) == 64);
        CHECK_STR(u.p[i].name, ZH32);
        CHECK(u.p[i].kind == (i % 2 ? KIND_AA : KIND_CP));
    }
}

static void test_malformed(void) {
    static char text[8192];
    char long_name[256] = "", too_long[700];
    struct ui u;
    int i;
    for (i = 0; i < 100; i++) strcat(long_name, "\xd0\x96"); /* 200 bytes */
    memset(too_long, 'x', sizeof too_long - 1); too_long[sizeof too_long - 1] = 0;
    snprintf(text, sizeof text,
             "v=1\r\n"
             "garbage\n=\n\n=1\nv\n"
             "phone=\nphone=AA:BB|1|cp|short address\nphone=02:00:00:00:00:01|1\n"
             "pairing=02:00:00:00:00:01\nfailed=02:00:00:00:00:01\nfailed=nonsense|x\n"
             "visible=abc\nquiet=yes\nstarting=\n"
             "state=connected-and-much-longer-than-a-state\n"
             "held=%s\n"
             "phone=02:00:00:00:00:02|0|zz|Name|with|bars\n"
             "phone=02:00:00:00:00:03|0|cp|%s\n"
             "phone=02:00:00:00:00:04|1|aa|\n"
             "btname=%s\n"
             "pairing=02:00:00:00:00:05|12\n",
             too_long, long_name, long_name);
    parse_ui(text, &u);
    CHECK(u.valid && u.version == 1);
    CHECK(u.visible == 0 && !u.quiet && !u.bt_starting && !u.failed[0]);
    CHECK(strlen(u.state) < sizeof u.state);
    CHECK(strlen(u.held) == 17);
    CHECK(u.n == 3);
    /* an unknown kind: read as the old addr|active|name, the name all of it */
    CHECK_STR(u.p[0].addr, "02:00:00:00:00:02"); CHECK(u.p[0].kind == KIND_NONE); CHECK_STR(u.p[0].name, "zz|Name|with|bars");
    /* a name longer than the field: cut before the character it would split */
    CHECK(u.p[1].kind == KIND_CP && strlen(u.p[1].name) == 70 && utf8_ok(u.p[1].name));
    CHECK(u.p[2].active && u.p[2].kind == KIND_AA && u.p[2].name[0] == 0);
    CHECK(strlen(u.btname) == 70 && utf8_ok(u.btname));
    CHECK_STR(u.pairing, "02:00:00:00:00:05"); CHECK_STR(u.pairing_code, "12"); CHECK(!u.pairing_name[0]);

    /* more phones than the screen keeps, and nothing at all */
    text[0] = 0;
    for (i = 0; i < 12; i++) snprintf(text + strlen(text), sizeof text - strlen(text), "phone=02:00:00:00:01:%02d|0|aa|P%d\n", i, i);
    parse_ui(text, &u);
    CHECK(u.n == MAX_PHONES); CHECK_STR(u.p[7].name, "P7");
    parse_ui("", &u);
    CHECK(u.valid && u.n == 0 && !u.state[0]);
}

/* Order-independent, with no size of its own: 12 KB of lines first, the screen's lines last. */
static void test_large_file(void) {
    static char text[16384];
    size_t n = 0;
    int i;
    struct ui u;
    for (i = 0; i < 8; i++) n += (size_t)snprintf(text + n, sizeof text - n, "phone=02:00:00:00:00:1%d|0|cp|%s\n", i, ZH32);
    while (n < 12000) n += (size_t)snprintf(text + n, sizeof text - n, "x-future-key=%0100d\n", 0);
    snprintf(text + n, sizeof text - n, "state=idle\nquiet=1\nheld=02:00:00:00:00:13\nfailed=02:00:00:00:00:13|nosetup\nvisible=99\n");
    parse_ui(text, &u);
    CHECK(u.n == 8 && u.quiet && u.visible == 99);
    CHECK_STR(u.held, "02:00:00:00:00:13"); CHECK_STR(u.failed_why, "nosetup"); CHECK_STR(u.p[7].name, ZH32);
}

static void test_copy_name(void) {
    char d[8];
    copy_name(d, sizeof d, "abcdefgh");                     CHECK_STR(d, "abcdefg");
    copy_name(d, sizeof d, "abcde\xd0\x96" "x");            CHECK_STR(d, "abcde\xd0\x96");
    copy_name(d, sizeof d, "abcdef\xd0\x96");               CHECK_STR(d, "abcdef");
    copy_name(d, sizeof d, "abcde\xe2\x80\xa6");            CHECK_STR(d, "abcde");
    copy_name(d, sizeof d, "abc\xf0\x9f\x93\xb1" "d");      CHECK_STR(d, "abc\xf0\x9f\x93\xb1");
    copy_name(d, sizeof d, "abcd\xf0\x9f\x93\xb1");         CHECK_STR(d, "abcd");
    copy_name(d, sizeof d, "");                             CHECK_STR(d, "");
}

static void test_registry(void) {
    static char text[4096];
    struct ui u;
    size_t n = (size_t)snprintf(text, sizeof text, "stage=wifi\n");
    int i;
    /* ten phones, the orders shuffled: the eight most recent, most recent first */
    static const int orders[10] = { 5, 12, 3, 9, 1, 11, 7, 2, 10, 4 };
    for (i = 0; i < 10; i++)
        n += (size_t)snprintf(text + n, sizeof text - n, "02:00:00:00:02:%02d\t%d\t-\tPhone %d%s\n", orders[i], orders[i], orders[i],
                              orders[i] == 12 ? "\tcp" : orders[i] == 11 ? "\taa" : "");
    snprintf(text + n, sizeof text - n, "bad line\n02:00:00:00:02:99\t99\t-\t\n");
    parse_registry(text, &u);
    CHECK(u.starting && !u.valid); CHECK_STR(u.state, "starting"); CHECK_STR(u.stage, "wifi");
    CHECK(u.n == 8);
    CHECK_STR(u.p[0].name, "Phone 12"); CHECK(u.p[0].kind == KIND_CP);
    CHECK_STR(u.p[1].name, "Phone 11"); CHECK(u.p[1].kind == KIND_AA);
    CHECK_STR(u.p[7].name, "Phone 3"); CHECK(u.p[7].kind == KIND_NONE);
    for (i = 0; i < u.n; i++) CHECK(!u.p[i].active);
}

/* ---- the screen ---- */

static void test_phone_in_use(void) {
    struct ui u = fixture("connected-cp.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(s.m.view == PS_PHONES && !s.sent);
    CHECK_STR(s.m.title.s, "Test iPhone"); CHECK_STR(s.m.sub[0].s, "Apple CarPlay \xc2\xb7 Connected");
    CHECK(tiles_on(&s.m) == 2 && !any_spin(&s.m) && !s.m.arrows);
    CHECK(s.m.tile[0].sel && s.m.tile[0].mark == KIND_CP && !s.m.tile[1].sel && s.m.tile[1].mark == KIND_AA);
    CHECK(s.m.tile[0].x + 167 / 2.0f + 7 <= s.m.tile[1].x - 143 / 2.0f + 0.01f); /* the larger tile pushes its neighbour */
    /* the bar: Disconnect first (App-Connect's own), Add phone, and the radio's cog at the right end */
    CHECK(s.m.bar[B_DISC].on && !s.m.bar[B_DISC].dim && s.m.bar[B_DISC].x == 65 && s.m.bar[B_DISC].icon == IC_DISC);
    CHECK(s.m.bar[B_ADD].on && s.m.bar[B_ADD].x == 190.5f && s.m.bar[B_SETTINGS].on && s.m.bar[B_SETTINGS].x == 735);
    CHECK(s.m.bar[B_SETTINGS].icon == IC_SETTINGS && !s.m.bar[B_BACK].on);
    CHECK(s.m.line && !s.m.sep[0] && !s.m.sep[1] && !s.m.tick_s && s.m.dlg.kind == D_NONE);

    u = fixture("connecting-aa.txt");
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.title.s, "Pixel 8"); CHECK_STR(s.m.sub[0].s, "Android Auto \xc2\xb7 Connecting" ELLIPSIS);
    CHECK(s.m.tile[0].sel && s.m.tile[0].spin && s.m.tile[0].mark == KIND_NONE && !s.m.tile[1].spin);
}

static void test_held(void) {
    struct ui u = fixture("held-failed.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.title.s, "Second iPhone");
    CHECK_STR(s.m.sub[0].s, "Waiting for the phone to connect" ELLIPSIS " Tap another phone to switch");
    CHECK_STR(s.m.tile[0].addr, SECOND); CHECK(s.m.tile[0].spin && s.m.tile[0].mark == KIND_NONE && !s.m.tile[0].sel);
    CHECK(!s.m.tile[1].spin && s.m.tile[1].mark == KIND_CP);
    CHECK(s.m.bar[B_DISC].on && s.m.bar[B_DISC].dim); /* shown, dimmed: no phone in use */
    CHECK(!tap(&s, &u, T_BAR, B_DISC, 1000) && s.cmd.verb == C_NONE);

    /* eight long names: the held phone's name cut whole in the title */
    u = fixture("eight-long-names.txt");
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(s.m.tile[0].spin && utf8_ok(s.m.title.s) && strlen(s.m.title.s) == 40 + 3);
    CHECK_STR(s.m.tile[0].label, ZH32);
}

static void test_quiet(void) {
    struct ui u = fixture("quiet.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    /* no "Disconnected" over the tiles: no title at all */
    CHECK(!s.m.title.on && !s.m.sub[0].on);
    CHECK(tiles_on(&s.m) == 1 && !any_spin(&s.m) && s.m.bar[B_DISC].on && s.m.bar[B_DISC].dim && s.m.bar[B_ADD].on);

    u = fixture("idle.txt");
    build(&s, &u, 1000);
    CHECK(!s.m.title.on && !s.m.sub[0].on && tiles_on(&s.m) == 2);
}

static void test_no_phones(void) {
    struct ui u = fixture("empty.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.title.s, "No phones yet");
    CHECK(tiles_on(&s.m) == 1 && s.m.tile[0].img == TILE_PLUS && s.m.tile[0].x == 400); CHECK_STR(s.m.tile[0].label, "Pair new phone");
    CHECK(s.m.bar[B_SETTINGS].on && !s.m.bar[B_ADD].on && !s.m.bar[B_DISC].on && !s.m.line && !s.m.sep[1]);
    CHECK(tap(&s, &u, T_TILE, 0, 1000) && s.cmd.verb == C_PAIR && s.l.view == PS_PAIR);
}

static void test_starting(void) {
    struct ui u = fixture("starting.txt"), r;
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(s.m.starting && s.m.big_spin && !s.m.slow && s.m.tick_s && !s.m.title.on && tiles_on(&s.m) == 0);
    CHECK_STR(s.m.status[0].s, "Almost ready" ELLIPSIS); CHECK(s.m.status[0].y == 262);
    CHECK(s.m.bar[B_SETTINGS].on && !s.m.bar[B_ADD].on && !s.m.bar[B_DISC].on);
    CHECK(!tap(&s, &u, T_TILE, 0, 1000) && s.cmd.verb == C_NONE); /* nothing to ask yet */
    build(&s, &u, 1089);
    CHECK(!s.m.slow && s.m.big_spin);
    build(&s, &u, 1090); /* 90 s: the advice instead of the circle */
    CHECK(s.m.slow && !s.m.big_spin && !any_spin(&s.m) && s.m.tick_s);
    CHECK_STR(block_text(s.m.status, 2), "Wireless is not starting. Unplug the adapter and plug it back in."); CHECK(s.m.status[0].y == 224);
    u = fixture("idle.txt"); /* up: the phones, and the start's clock starts over */
    build(&s, &u, 1100);
    CHECK(!s.m.starting && tiles_on(&s.m) == 2 && !s.m.tick_s && s.l.start_seen == 0);

    /* before wcpd: wcp-init's step, from the stored list */
    parse_registry("stage=bluetooth\n0C:DB:EA:F0:BE:C3\t3\t-\tTest iPhone\tcp\n", &r);
    open_screen(&s, &r);
    build(&s, &r, 500);
    CHECK(s.m.starting && s.m.big_spin); CHECK_STR(s.m.status[0].s, "Starting Bluetooth" ELLIPSIS);

    /* standby (car 2026-12-13): hours of it are not a slow start, and the radio coming on starts the count anew */
    parse_registry("stage=standby\n0C:DB:EA:F0:BE:C3\t3\t-\tTest iPhone\tcp\n", &r);
    build(&s, &r, 600);
    build(&s, &r, 600 + 4 * 3600);
    CHECK(s.m.starting && !s.m.slow); CHECK_STR(s.m.status[0].s, "Wireless starts when the radio is on" ELLIPSIS);
    parse_registry("stage=bluetooth\n0C:DB:EA:F0:BE:C3\t3\t-\tTest iPhone\tcp\n", &r);
    build(&s, &r, 600 + 4 * 3600 + 1);
    CHECK(s.m.starting && !s.m.slow && s.m.big_spin); CHECK_STR(s.m.status[0].s, "Starting Bluetooth" ELLIPSIS);
    /* each new step counts anew; one step stuck past PS_START_SLOW still gets the advice */
    parse_registry("stage=wifi\n0C:DB:EA:F0:BE:C3\t3\t-\tTest iPhone\tcp\n", &r);
    build(&s, &r, 600 + 4 * 3600 + 80);
    build(&s, &r, 600 + 4 * 3600 + 80 + PS_START_SLOW - 1);
    CHECK(!s.m.slow);
    build(&s, &r, 600 + 4 * 3600 + 80 + PS_START_SLOW);
    CHECK(s.m.slow); CHECK_STR(block_text(s.m.status, 2), "Wireless is not starting. Unplug the adapter and plug it back in.");
}

static void test_switch_and_select(void) {
    struct ui u = fixture("connected-cp.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.tile[1].addr, PIXEL);
    /* another phone while one is in use: ask first */
    CHECK(tap(&s, &u, T_TILE, 1, 1000) && s.cmd.verb == C_NONE && s.l.dlg == D_SWITCH);
    CHECK(s.m.dlg.kind == D_SWITCH && s.m.dlg.n >= 2 && s.m.dlg.n <= 3 && s.m.dlg.tip && s.m.dlg.k == 1.2f);
    CHECK_STR(s.m.dlg.line[0], "Switch to Pixel 8?");
    CHECK_STR(dlg_text(&s.m), "Switch to Pixel 8? Apple CarPlay on Test iPhone ends, and Pixel 8 connects.");
    CHECK_STR(s.m.dlg.b0, "Cancel"); CHECK_STR(s.m.dlg.b1, "Switch"); CHECK(s.m.dlg.b0_vw == PS_VW_CANCEL && s.m.dlg.b1_vw == 0);
    CHECK(!tap(&s, &u, T_TILE, 0, 1000)); /* the dialog takes every tap */
    CHECK(tap(&s, &u, T_DLG0, 0, 1000) && s.cmd.verb == C_NONE && s.m.dlg.kind == D_NONE);
    tap(&s, &u, T_TILE, 1, 1000);
    CHECK(tap(&s, &u, T_DLG1, 0, 1001) && s.cmd.verb == C_SELECT); CHECK_STR(s.cmd.addr, PIXEL);
    CHECK_STR(ps_cmd_verb(s.cmd.verb), "select"); CHECK_STR(s.l.pending, PIXEL);

    /* none in use: select at once, and its tile spins until wcpd says more (or 60 s) */
    u = fixture("idle.txt");
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(tap(&s, &u, T_TILE, 1, 1000) && s.cmd.verb == C_SELECT && s.l.dlg == D_NONE); CHECK_STR(s.cmd.addr, PIXEL);
    CHECK(s.m.tile[1].spin && !s.m.tile[0].spin);
    build(&s, &u, 1060);
    CHECK(s.m.tile[1].spin);
    build(&s, &u, 1061);
    CHECK(!s.m.tile[1].spin && !s.l.pending[0]);
}

static void test_open_session(void) {
    struct ui u = fixture("connected-cp.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(tap(&s, &u, T_TILE, 0, 1000) && s.cmd.verb == C_OPEN && ps_cmd_verb(s.cmd.verb) == NULL && s.l.dlg == D_NONE);
    u = fixture("connecting-aa.txt"); /* in use, not connected yet: nothing to open */
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(tap(&s, &u, T_TILE, 0, 1000) && s.cmd.verb == C_NONE && s.l.dlg == D_NONE);
}

static void test_failed_once(void) {
    struct ui u = fixture("held-failed.txt"), ok = fixture("idle.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(s.m.dlg.kind == D_FAILED && s.m.dlg.n >= 2 && !s.m.dlg.b0[0]); CHECK_STR(s.m.dlg.b1, "OK"); CHECK(s.m.dlg.b1_vw == PS_VW_OK);
    CHECK_STR(s.m.dlg.line[0], "Second iPhone did not answer.");
    CHECK_STR(dlg_text(&s.m), "Second iPhone did not answer. On it, open Settings \xe2\x80\xba Bluetooth and tap RCD330 AIR.");
    CHECK(tap(&s, &u, T_DLG1, 0, 1001) && s.m.dlg.kind == D_NONE);
    build(&s, &u, 1002); /* the same failure: not again */
    CHECK(s.m.dlg.kind == D_NONE);
    build(&s, &ok, 1003); /* cleared, then a new failure: again */
    build(&s, &u, 1004);
    CHECK(s.m.dlg.kind == D_FAILED);
    tap(&s, &u, T_SHADE, 0, 1005);
    CHECK(s.m.dlg.kind == D_FAILED); /* the shade does not close it */

    /* an Android phone that never opened its setup */
    parse_ui("v=1\nfailed=02:00:00:00:AA:01|nosetup\nstate=idle\nphone=02:00:00:00:AA:01|0|aa|Pixel 8\n", &u);
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.dlg.line[0], "Pixel 8: Android Auto did not start.");
}

/* The pairing window as wcpd shows it: visible= until its end, then gone. */
static struct ui window(long until, const char *extra) {
    char text[512], vis[32] = ""; struct ui u;
    if (until) snprintf(vis, sizeof vis, "visible=%ld\n", until);
    snprintf(text, sizeof text, "v=1\nbtname=RCD330 AIR\n%s%sstate=idle\nphone=" IPHONE "|0|cp|Test iPhone\n", vis, extra);
    parse_ui(text, &u);
    return u;
}

static void test_no_phone_paired(void) {
    struct ui closed = window(0, ""), open = window(1120, ""), failed = window(1120, "failed=" IPHONE "|noanswer\n");
    struct ui gone_failed = window(0, "failed=" IPHONE "|noanswer\n");
    struct screen s;
    open_screen(&s, &closed);
    build(&s, &closed, 1000);
    CHECK(tap(&s, &closed, T_BAR, B_ADD, 1000) && s.cmd.verb == C_PAIR && s.l.view == PS_PAIR);
    CHECK(s.m.dlg.kind == D_NONE); /* wcpd has not opened the window yet: not over */
    build(&s, &open, 1000);
    CHECK_STR(s.m.title.s, "Pair a new phone"); CHECK_STR(s.m.status[0].s, "Waiting for a phone" ELLIPSIS " 2:00");
    CHECK(s.m.status_spin && s.m.tick_s && tiles_on(&s.m) == 3 && s.m.bar[B_BACK].on); CHECK_STR(s.m.bar[B_BACK].label, "Cancel");
    CHECK_STR(s.m.tile[1].label, "RCD330 AIR"); CHECK_STR(s.m.tile[1].num, "2");
    build(&s, &open, 1119);
    CHECK_STR(s.m.status[0].s, "Waiting for a phone" ELLIPSIS " 0:01"); CHECK(s.m.dlg.kind == D_NONE);
    build(&s, &open, 1120); /* its time ran out */
    CHECK(s.m.dlg.kind == D_NOPHONE && s.m.dlg.n == 3); CHECK_STR(s.m.dlg.line[0], "No phone paired.");
    CHECK(!s.m.tick_s);
    CHECK(tap(&s, &open, T_DLG1, 0, 1121) && s.l.view == PS_PHONES && s.m.dlg.kind == D_NONE);

    /* a dialog open over the Pair screen when the window ends: wcpd takes visible= away meanwhile */
    open_screen(&s, &closed);
    tap(&s, &closed, T_BAR, B_ADD, 2000);
    build(&s, &open, 1000);
    build(&s, &failed, 1050);
    CHECK(s.m.dlg.kind == D_FAILED);
    build(&s, &gone_failed, 1130);
    CHECK(s.m.dlg.kind == D_FAILED && !s.m.tick_s); CHECK_STR(s.m.status[0].s, "Waiting for a phone" ELLIPSIS " 0:00");
    CHECK(tap(&s, &gone_failed, T_DLG1, 0, 1131)); /* OK: the window is over, with no phone */
    CHECK(s.m.dlg.kind == D_NOPHONE && s.l.view == PS_PAIR);
    tap(&s, &gone_failed, T_DLG1, 0, 1132);
    CHECK(s.l.view == PS_PHONES && s.m.dlg.kind == D_NONE && !s.m.tick_s);

    /* Cancel: pair-stop, and Phones */
    open_screen(&s, &closed);
    tap(&s, &closed, T_BAR, B_ADD, 1000);
    build(&s, &open, 1000);
    CHECK(tap(&s, &open, T_BAR, B_BACK, 1001) && s.cmd.verb == C_PAIR_STOP && s.l.view == PS_PHONES && s.m.dlg.kind == D_NONE);
}

static void test_new_phone_takes_over(void) {
    struct ui open = window(12100, ""), pairing, paired = fixture("pairing.txt"), in_use, gone;
    struct screen s;
    parse_ui("v=1\nvisible=12100\npairing=" PIXEL "|123456|Pixel 8\nstate=idle\nphone=" IPHONE "|0|cp|Test iPhone\n", &pairing);
    parse_ui("v=1\nstate=connecting\naddr=" PIXEL "\nkind=aa\nname=Pixel 8\npairing=" PIXEL "||Pixel 8\npaired=" PIXEL "\n"
             "phone=" PIXEL "|1|aa|Pixel 8\nphone=" IPHONE "|0|cp|Test iPhone\n", &in_use);
    open_screen(&s, &open);
    tap(&s, &open, T_BAR, B_ADD, 12000);
    build(&s, &open, 12000);
    build(&s, &pairing, 12010);
    CHECK_STR(s.m.sub[0].s, "On Pixel 8, check the code is 123 456 and tap Pair"); CHECK(s.m.tile[1].sel);
    CHECK_STR(s.m.status[0].s, "Pixel 8 is pairing" ELLIPSIS);
    build(&s, &paired, 12020);
    CHECK_STR(s.m.title.s, "Pixel 8 paired"); CHECK_STR(s.m.sub[0].s, "Accept the prompts on the phone"); CHECK(s.m.tile[2].sel);
    CHECK(!s.sent);
    build(&s, &in_use, 12030); /* its session began: Phones, the new phone first, and the window closed */
    CHECK(s.sent && s.built.verb == C_PAIR_STOP && s.l.view == PS_PHONES && s.m.view == PS_PHONES);
    CHECK_STR(s.m.tile[0].addr, PIXEL); CHECK(s.m.tile[0].sel); CHECK_STR(s.m.title.s, "Pixel 8");

    /* paired, but no session within wcpd's 5 minutes: pairing= goes, and so does the Pair screen, with no "No phone" */
    parse_ui("v=1\nstate=idle\nphone=" PIXEL "|0|-|Pixel 8\nphone=" IPHONE "|0|cp|Test iPhone\n", &gone);
    open_screen(&s, &open);
    tap(&s, &open, T_BAR, B_ADD, 12000);
    build(&s, &open, 12000);
    build(&s, &paired, 12020);
    build(&s, &gone, 12400);
    CHECK(s.l.view == PS_PHONES && s.m.dlg.kind == D_NONE && !s.sent && tiles_on(&s.m) == 2);
}

static void test_fixed_order(void) {
    struct ui u = fixture("connected-cp.txt"), swapped, more;
    struct screen s;
    parse_ui("v=1\nstate=connected\nphone=" PIXEL "|1|aa|Pixel 8\nphone=" IPHONE "|0|cp|Test iPhone\n", &swapped);
    parse_ui("v=1\nstate=idle\nphone=" SECOND "|0|cp|Second iPhone\nphone=" PIXEL "|0|aa|Pixel 8\nphone=" IPHONE "|0|cp|Test iPhone\n", &more);
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.tile[0].addr, IPHONE); CHECK_STR(s.m.tile[1].addr, PIXEL);
    build(&s, &swapped, 1001); /* the other phone in use: the tiles stay put, the larger one moves */
    CHECK_STR(s.m.tile[0].addr, IPHONE); CHECK_STR(s.m.tile[1].addr, PIXEL); CHECK(!s.m.tile[0].sel && s.m.tile[1].sel);
    build(&s, &more, 1002); /* a phone added: made again */
    CHECK_STR(s.m.tile[0].addr, SECOND); CHECK(tiles_on(&s.m) == 3);
    open_screen(&s, &swapped); /* the screen opened again: the phone in use first */
    build(&s, &swapped, 1003);
    CHECK_STR(s.m.tile[0].addr, PIXEL);
}

static void test_paging(void) {
    struct ui u = fixture("eight-long-names.txt");
    struct screen s;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    s.l.dlg = D_NONE; /* the sample's failure dialog aside */
    build(&s, &u, 1000);
    CHECK(s.m.arrows && tiles_on(&s.m) == 5);
    CHECK_STR(s.m.tile[0].addr, "02:00:00:00:00:18"); CHECK_STR(s.m.tile[4].addr, "02:00:00:00:00:14");
    CHECK(tap(&s, &u, T_ARR_R, 0, 1001) && s.l.page == 1 && tiles_on(&s.m) == 3);
    CHECK_STR(s.m.tile[0].addr, "02:00:00:00:00:13"); CHECK_STR(s.m.tile[2].addr, "02:00:00:00:00:11");
    CHECK(s.m.tile[1].x == 400 && !s.m.tile[3].on && !s.l.tile_addr[3][0]);
    CHECK(tap(&s, &u, T_TILE, 2, 1002) && s.cmd.verb == C_SELECT); CHECK_STR(s.cmd.addr, "02:00:00:00:00:11");
    tap(&s, &u, T_ARR_R, 0, 1003);
    CHECK(s.l.page == 0);
    tap(&s, &u, T_ARR_L, 0, 1004);
    CHECK(s.l.page == 1);
}

/* Settings' phone list: the radio's Bluetooth device list, the phone in use first and marked, its technology under each
 * name, and the bin at each row's end that forgets it (Forget left the Phones screen). */
static void test_devices_and_disconnect(void) {
    struct ui u = fixture("connected-cp.txt"), r;
    struct screen s;
    int i;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(tap(&s, &u, T_BAR, B_SETTINGS, 1000) && s.m.view == PS_SETTINGS);
    CHECK(tap(&s, &u, T_ROW, R_DEVICES, 1000) && s.m.view == PS_DEVICES && !s.m.title.on && !s.m.list_more);
    CHECK(s.m.list[0].on && s.m.list[0].active && !s.m.list[0].spin && s.m.list[0].bin && s.m.list[0].kind == KIND_CP);
    CHECK_STR(s.m.list[0].name, "Test iPhone"); CHECK_STR(s.m.list[0].addr, IPHONE);
    CHECK(s.m.list[1].on && !s.m.list[1].active && s.m.list[1].bin && s.m.list[1].kind == KIND_AA && !s.m.list[1].spin);
    CHECK(!s.m.list[2].on && tiles_on(&s.m) == 0);
    CHECK(s.m.bar[B_BACK].on && !s.m.bar[B_DISC].on && !s.m.bar[B_ADD].on && !s.m.bar[B_SETTINGS].on && !s.m.line);
    CHECK(!tap(&s, &u, T_TILE, 0, 1000) && s.cmd.verb == C_NONE); /* no tiles here */
    CHECK(tap(&s, &u, T_BIN, 1, 1000) && s.m.dlg.kind == D_FORGET);
    CHECK_STR(s.m.dlg.line[0], "Forget Pixel 8?"); CHECK(s.m.dlg.n >= 3 && s.m.dlg.n <= 4);
    CHECK_STR(dlg_text(&s.m), "Forget Pixel 8? The car stops connecting to it. On the phone, also remove RCD330 AIR from its Bluetooth list.");
    CHECK(tap(&s, &u, T_DLG1, 0, 1001) && s.cmd.verb == C_FORGET); CHECK_STR(s.cmd.addr, PIXEL);
    CHECK(s.m.view == PS_DEVICES); /* stays on the list */
    tap(&s, &u, T_BIN, 0, 1002); /* the phone in use: its session ends too */
    CHECK_STR(dlg_text(&s.m), "Forget Test iPhone? Its session ends, and the car stops connecting to it. Also remove RCD330 AIR from its Bluetooth list.");
    tap(&s, &u, T_DLG0, 0, 1002);
    CHECK(s.m.dlg.kind == D_NONE && s.cmd.verb == C_NONE);
    tap(&s, &u, T_BAR, B_BACK, 1003);
    CHECK(s.m.view == PS_SETTINGS);
    tap(&s, &u, T_BAR, B_BACK, 1003);
    CHECK(s.m.view == PS_PHONES);
    /* Disconnect asks nothing */
    CHECK(tap(&s, &u, T_BAR, B_DISC, 1003) && s.cmd.verb == C_DISCONNECT && s.l.dlg == D_NONE && s.m.dlg.kind == D_NONE);

    /* connecting: the spinner on its row */
    u = fixture("connecting-aa.txt");
    open_screen(&s, &u);
    s.l.view = PS_DEVICES;
    build(&s, &u, 1000);
    CHECK(s.m.list[0].active && s.m.list[0].spin && s.m.list[0].kind == KIND_AA);
    /* the phone the car waits for */
    u = fixture("held-failed.txt");
    open_screen(&s, &u);
    s.l.view = PS_DEVICES;
    build(&s, &u, 1000);
    CHECK_STR(s.m.list[0].addr, SECOND); CHECK(s.m.list[0].spin && !s.m.list[0].active);

    /* eight phones: two pages of five, with the arrows; a bin on page 2 forgets that page's phone */
    u = fixture("eight-long-names.txt");
    open_screen(&s, &u);
    s.l.view = PS_DEVICES;
    build(&s, &u, 1000);
    CHECK(s.m.list_more && s.m.list[4].on && s.m.dlg.kind == D_FAILED);
    for (i = 0; i < PS_LIST_ROWS; i++) CHECK(utf8_ok(s.m.list[i].name));
    CHECK(!tap(&s, &u, T_ARR_R, 0, 1000) && s.l.list_page == 0); /* the failure's report takes every tap */
    tap(&s, &u, T_DLG1, 0, 1000);
    tap(&s, &u, T_ARR_R, 0, 1000);
    CHECK(s.l.list_page == 1 && s.l.page == 0 && s.m.list[2].on && !s.m.list[3].on);
    tap(&s, &u, T_BIN, 0, 1000);
    CHECK(s.m.dlg.kind == D_FORGET); CHECK_STR(s.l.dlg_addr, s.l.order[5]);
    tap(&s, &u, T_DLG0, 0, 1000);
    tap(&s, &u, T_ARR_R, 0, 1000);
    CHECK(s.l.list_page == 0);

    /* none paired */
    u = fixture("empty.txt");
    open_screen(&s, &u);
    s.l.view = PS_DEVICES;
    build(&s, &u, 1000);
    CHECK(!s.m.list[0].on); CHECK_STR(s.m.status[0].s, "No phones paired");
    CHECK(!tap(&s, &u, T_BIN, 0, 1000));

    /* while the adapter starts: the stored list, no bins (wcpd is not there to forget) */
    parse_registry("stage=bluetooth\n0C:DB:EA:F0:BE:C3\t3\t-\tTest iPhone\tcp\n", &r);
    open_screen(&s, &r);
    s.l.view = PS_DEVICES;
    build(&s, &r, 500);
    CHECK(s.m.list[0].on && !s.m.list[0].bin && s.m.list[0].kind == KIND_CP && !s.m.list[0].active);
    CHECK(!tap(&s, &r, T_BIN, 0, 500) && s.l.dlg == D_NONE);
}

/* The cog: Settings, the phone list and the three help topics, in the radio's list style. */
static void test_settings(void) {
    struct ui u = fixture("idle.txt");
    struct screen s;
    int i;
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(tap(&s, &u, T_BAR, B_SETTINGS, 1000) && s.m.view == PS_SETTINGS && s.m.rows && !s.m.title.on);
    CHECK_STR(s.m.row[R_DEVICES], "Paired phones"); CHECK_STR(s.m.row[R_PAIRING], "Pairing a phone");
    CHECK_STR(s.m.row[R_TROUBLE], "Troubleshooting"); CHECK_STR(s.m.row[R_ABOUT], "About");
    CHECK_STR(s.m.bar[B_BACK].label, "Back"); CHECK(!s.m.bar[B_SETTINGS].on && !s.m.sep[1]);
    CHECK(tap(&s, &u, T_ROW, R_PAIRING, 1001) && s.m.view == PS_TOPIC);
    CHECK_STR(s.m.info[0].s, "Pairing a phone");
    CHECK(info_has(&s.m, "Add phone") && info_has(&s.m, "Settings \xe2\x80\xba General \xe2\x80\xba CarPlay, then RCD330 AIR"));
    for (i = 1; i <= PS_LINES; i++) CHECK(!s.m.info[i].on || ps_width(s.m.info[i].s, s.m.info[i].k) <= 740); /* the page's width */
    tap(&s, &u, T_BAR, B_BACK, 1002);
    CHECK(s.m.view == PS_SETTINGS);
    tap(&s, &u, T_ROW, R_TROUBLE, 1003);
    CHECK_STR(s.m.info[0].s, "Troubleshooting");
    CHECK(info_has(&s.m, "can no longer connect") && info_has(&s.m, "forget RCD330 AIR") && info_has(&s.m, "Add phone here"));
    for (i = 1; i <= PS_LINES; i++) CHECK(!s.m.info[i].on || ps_width(s.m.info[i].s, s.m.info[i].k) <= 740);
    tap(&s, &u, T_BAR, B_BACK, 1004);
    strcpy(s.l.versions[0], "2026.12.12-abc");
    tap(&s, &u, T_ROW, R_ABOUT, 1005);
    CHECK_STR(s.m.info[0].s, "About");
    CHECK(info_has(&s.m, "330 Air: 2026.12.12-abc") && info_has(&s.m, "desay-aa: -") && info_has(&s.m, "Paired phones: 2"));
    CHECK(!tap(&s, &u, T_ROW, R_DEVICES, 1005)); /* rows only on Settings itself */
    tap(&s, &u, T_BAR, B_BACK, 1006);
    CHECK(!tap(&s, &u, T_ROW, R_COUNT, 1006) && s.m.view == PS_SETTINGS);
    tap(&s, &u, T_BAR, B_BACK, 1007);
    CHECK(s.m.view == PS_PHONES);
}

/* An iPhone asking "Use CarPlay?" on its own screen (wcpd's confirm=): said in the line under its name, on its list row,
 * and on the Pair screen, until its session is up. */
static void test_confirm_on_phone(void) {
    struct ui u;
    struct screen s;
    char t[1024];
    snprintf(t, sizeof t, "v=1\nstate=connecting\nconfirm=%s\nphone=%s|1|cp|Test iPhone\nphone=%s|0|aa|Pixel 8\n", IPHONE, IPHONE, PIXEL);
    parse_ui(t, &u);
    CHECK_STR(u.confirm, IPHONE);
    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.title.s, "Test iPhone"); CHECK_STR(s.m.sub[0].s, "Check your iPhone and allow CarPlay");
    CHECK(s.m.tile[0].spin);
    s.l.view = PS_DEVICES;
    build(&s, &u, 1000);
    CHECK(s.m.list[0].active && s.m.list[0].spin); /* the list says it as the stock one would: still connecting */
    /* once connected, a stale confirm= says nothing */
    snprintf(t, sizeof t, "v=1\nstate=connected\nconfirm=%s\nphone=%s|1|cp|Test iPhone\n", IPHONE, IPHONE);
    parse_ui(t, &u);
    s.l.view = PS_PHONES;
    build(&s, &u, 1000);
    CHECK_STR(s.m.sub[0].s, "Apple CarPlay \xc2\xb7 Connected");
    /* another phone's question: not this one's line */
    snprintf(t, sizeof t, "v=1\nstate=connecting\nconfirm=%s\nphone=%s|1|aa|Pixel 8\n", IPHONE, PIXEL);
    parse_ui(t, &u);
    build(&s, &u, 1000);
    CHECK_STR(s.m.sub[0].s, "Android Auto \xc2\xb7 Connecting" ELLIPSIS);
    /* the Pair screen, a phone just paired and asking */
    snprintf(t, sizeof t, "v=1\nvisible=1200\nstate=idle\npairing=%s||Test iPhone\npaired=%s\nconfirm=%s\nphone=%s|0|cp|Test iPhone\n",
             IPHONE, IPHONE, IPHONE, IPHONE);
    open_screen(&s, &u);
    s.l.view = PS_PAIR; s.l.pair_armed = 1;
    parse_ui(t, &u);
    build(&s, &u, 1000);
    CHECK(s.m.view == PS_PAIR); CHECK_STR(s.m.sub[0].s, "Check your iPhone and allow CarPlay");
}

/* Each dialog as the radio's system tip: App-Connect's notice's property for questions too (a touch beside it or a
 * hard key closes it), toptip's template for its lines and buttons, App-Connect's own OK and Cancel phrases, and what
 * each button (by toptip's button id) and a close by toptip do. */
static void test_tips(void) {
    struct ui u = fixture("connected-cp.txt"), failed = fixture("held-failed.txt"), closed = window(0, ""), open = window(1120, "");
    struct screen s;
    struct ps_tip t;
    CHECK(ps_tip_type(1, 0) == 0 && ps_tip_type(2, 1) == 5 && ps_tip_type(3, 1) == 9 && ps_tip_type(3, 2) == 10);
    CHECK(ps_tip_type(4, 1) == 12 && ps_tip_type(4, 2) == 13 && ps_tip_type(4, 3) == 14 && ps_tip_type(5, 2) == 15);
    CHECK(ps_tip_type(4, 0) == -1 && ps_tip_type(5, 1) == -1 && ps_tip_type(6, 2) == -1 && ps_tip_type(0, 1) == -1);

    open_screen(&s, &u);
    build(&s, &u, 1000);
    CHECK(!ps_tip_of(&s.m, &t) && t.nb == 0); /* no dialog, no tip */
    tap(&s, &u, T_TILE, 1, 1000); /* Switch to Pixel 8? */
    CHECK(ps_tip_of(&s.m, &t) && t.prop == PS_TIP_PROP && t.prop == 73 && t.type == ps_tip_type(s.m.dlg.n, 2) && t.n == s.m.dlg.n && t.nb == 2 && t.closed == T_DLG0);
    CHECK_STR(t.line[0], "Switch to Pixel 8?"); CHECK_STR(joined(t.line, t.n), "Switch to Pixel 8? Apple CarPlay on Test iPhone ends, and Pixel 8 connects.");
    CHECK_STR(t.b[0].label, "Cancel"); CHECK(t.b[0].vw == PS_VW_CANCEL && t.b[0].target == T_DLG0);
    CHECK_STR(t.b[1].label, "Switch"); CHECK(t.b[1].vw == 0 && t.b[1].target == T_DLG1);
    CHECK(tap(&s, &u, t.b[1].target, 0, 1001) && s.cmd.verb == C_SELECT); CHECK_STR(s.cmd.addr, PIXEL);

    s.l.view = PS_DEVICES; /* Settings > Paired phones */
    build(&s, &u, 1002);
    tap(&s, &u, T_BIN, 1, 1002); /* Forget Pixel 8? */
    CHECK(ps_tip_of(&s.m, &t) && t.prop == PS_TIP_PROP && t.type == ps_tip_type(t.n, 2) && t.n >= 3 && t.nb == 2);
    CHECK_STR(t.b[1].label, "Forget"); CHECK(t.b[1].vw == 0);
    CHECK(tap(&s, &u, t.closed, 0, 1003) && s.cmd.verb == C_NONE && s.m.dlg.kind == D_NONE); /* closed by toptip: Cancel */

    open_screen(&s, &failed);
    build(&s, &failed, 1000); /* Second iPhone did not answer, with the iPhone's advice */
    CHECK(ps_tip_of(&s.m, &t) && t.prop == PS_TIP_PROP && t.type == ps_tip_type(t.n, 1) && t.n >= 2 && t.nb == 1 && t.closed == T_DLG1);
    CHECK_STR(joined(t.line, t.n), "Second iPhone did not answer. On it, open Settings \xe2\x80\xba Bluetooth and tap RCD330 AIR.");
    CHECK_STR(t.b[0].label, "OK"); CHECK(t.b[0].vw == PS_VW_OK && t.b[0].target == T_DLG1);
    CHECK(tap(&s, &failed, t.b[0].target, 0, 1001) && s.m.dlg.kind == D_NONE);

    open_screen(&s, &closed); /* No phone paired: OK, or a close by toptip, goes back to Phones */
    tap(&s, &closed, T_BAR, B_ADD, 1000);
    build(&s, &open, 1000);
    build(&s, &open, 1120);
    CHECK(ps_tip_of(&s.m, &t) && t.prop == PS_TIP_PROP && t.type == ps_tip_type(t.n, 1) && t.nb == 1);
    CHECK_STR(t.line[0], "No phone paired.");
    CHECK(tap(&s, &open, t.closed, 0, 1121) && s.l.view == PS_PHONES && s.m.dlg.kind == D_NONE);
}

/* The hard keys that close a tip of ours, as toptip closes one itself (TopTipMgr::IsHKAvailable): let go after a short
 * press, not OK or the tune knob. */
static void test_tip_hard_keys(void) {
    CHECK(ps_tip_hk_closes(0x300, PS_HK_SHORT));  /* VKEY_RADIO */
    CHECK(ps_tip_hk_closes(0x30B, PS_HK_SHORT));  /* VKEY_MEDIA */
    CHECK(ps_tip_hk_closes(0x323, PS_HK_SHORT));  /* VKEY_APP */
    CHECK(ps_tip_hk_closes(0x325, PS_HK_SHORT));  /* VKEY_MFL_PHONE, on the steering wheel */
    CHECK(!ps_tip_hk_closes(0x300, 0) && !ps_tip_hk_closes(0x300, 1) && !ps_tip_hk_closes(0x300, 2)); /* pressed, held */
    CHECK(!ps_tip_hk_closes(PS_VKEY_OK, PS_HK_SHORT));
    CHECK(!ps_tip_hk_closes(PS_VKNOB_TUNE, PS_HK_SHORT) && !ps_tip_hk_closes(PS_VKNOB_TUNE, 1));
}

/* Our tips' handles: ours while shown; once hidden, until toptip's closing event or PS_TIP_FORGET_S; a tip toptip closed
 * itself, once the screen has taken it as hidden. A handle number given to one of App-Connect's own tips afterwards is
 * App-Connect's. */
static int mine_has(struct ps_tip_mine *m, int id, long now_s) { /* "up" changes nothing but the time */
    return ps_mine_event(m, id, PS_TIP_EV_SHOWN, now_s);
}
static void test_tip_handles(void) {
    struct ps_tip_mine m;
    int i;
    memset(&m, 0, sizeof m);
    CHECK(!mine_has(&m, 0x4d0001, 100) && !ps_mine_event(&m, 0x4d0001, PS_TIP_EV_SHOWN, 100));

    ps_mine_shown(&m, 0x4d0001); /* shown, then hidden by us; toptip's closing event drops it */
    CHECK(ps_mine_event(&m, 0x4d0001, PS_TIP_EV_SHOWN, 100) && mine_has(&m, 0x4d0001, 100));
    CHECK(ps_mine_event(&m, 0x4d0001, PS_TIP_EV_BUTTON, 101)); /* a button: still ours, and still up */
    ps_mine_hidden(&m, 0x4d0001, 101);
    CHECK(mine_has(&m, 0x4d0001, 101));
    CHECK(ps_mine_event(&m, 0x4d0001, PS_TIP_EV_CLOSED, 102)); /* its closing event is ours, the last */
    CHECK(!mine_has(&m, 0x4d0001, 102) && m.n == 0);
    CHECK(!ps_mine_event(&m, 0x4d0001, PS_TIP_EV_SHOWN, 103)); /* the number again, for App-Connect's own tip */

    ps_mine_shown(&m, 0x4d0002); /* hidden, and no closing event: ours for PS_TIP_FORGET_S */
    ps_mine_hidden(&m, 0x4d0002, 200);
    CHECK(ps_mine_event(&m, 0x4d0002, PS_TIP_EV_BUTTON, 200 + PS_TIP_FORGET_S - 1)); /* a late event: ours */
    CHECK(!ps_mine_event(&m, 0x4d0002, PS_TIP_EV_SHOWN, 200 + PS_TIP_FORGET_S) && m.n == 0);

    ps_mine_shown(&m, 0x4d0003); /* shown for long: ours as long as it shows */
    CHECK(mine_has(&m, 0x4d0003, 100000));
    /* closed by toptip (a touch beside it, a hard key): ours until the screen takes it as hidden, then gone */
    CHECK(ps_mine_event(&m, 0x4d0003, PS_TIP_EV_CLOSED, 100001) && mine_has(&m, 0x4d0003, 100001));
    ps_mine_hidden(&m, 0x4d0003, 100001);
    CHECK(!mine_has(&m, 0x4d0003, 100001) && m.n == 0);
    ps_mine_hidden(&m, 0x4d0003, 100002); /* hidden twice, or a stranger's: nothing */
    ps_mine_hidden(&m, 0x123, 100002);
    CHECK(m.n == 0);

    ps_mine_shown(&m, 0x4d0004); /* hidden twice: the first time counts */
    ps_mine_hidden(&m, 0x4d0004, 300);
    ps_mine_hidden(&m, 0x4d0004, 305);
    CHECK(!mine_has(&m, 0x4d0004, 300 + PS_TIP_FORGET_S));

    ps_mine_shown(&m, 0x4d0005); /* a number ours again: shown anew, its old hiding forgotten */
    ps_mine_hidden(&m, 0x4d0005, 400);
    ps_mine_shown(&m, 0x4d0005);
    CHECK(m.n == 1 && mine_has(&m, 0x4d0005, 400 + 3 * PS_TIP_FORGET_S));
    ps_mine_hidden(&m, 0x4d0005, 500);
    ps_mine_event(&m, 0x4d0005, PS_TIP_EV_CLOSED, 500);
    CHECK(m.n == 0);

    for (i = 0; i < PS_TIP_MINE; i++) { /* full: the one hidden longest goes first */
        ps_mine_shown(&m, 0x100 + i);
        ps_mine_hidden(&m, 0x100 + i, 600 + (i == 5 ? 0 : 1));
    }
    ps_mine_shown(&m, 0x200);
    CHECK(m.n == PS_TIP_MINE && !mine_has(&m, 0x105, 601) && mine_has(&m, 0x100, 601) && mine_has(&m, 0x200, 601));
    CHECK(!mine_has(&m, 0x10f, 601 + PS_TIP_FORGET_S) && m.n == 1 && mine_has(&m, 0x200, 601 + PS_TIP_FORGET_S));
}

/* A dialog whose reason has gone closes by itself: as a system tip it would stay over every app. */
static void test_dialog_reason(void) {
    struct ui u = fixture("connected-cp.txt"), gone, switched, ok, connected, failed = fixture("held-failed.txt");
    struct screen s;
    parse_ui("v=1\nstate=idle\nphone=" SECOND "|0|cp|Second iPhone\nphone=" IPHONE "|0|cp|Test iPhone\n", &ok);
    parse_ui("v=1\nstate=connected\naddr=" IPHONE "\nkind=cp\nname=Test iPhone\nphone=" IPHONE "|1|cp|Test iPhone\n", &gone);
    parse_ui("v=1\nstate=connecting\naddr=" PIXEL "\nkind=aa\nname=Pixel 8\nphone=" PIXEL "|1|aa|Pixel 8\n"
             "phone=" IPHONE "|0|cp|Test iPhone\n", &switched);
    parse_ui("v=1\nstate=connected\naddr=" SECOND "\nkind=cp\nname=Second iPhone\nphone=" SECOND "|1|cp|Second iPhone\n"
             "phone=" IPHONE "|0|cp|Test iPhone\n", &connected);

    open_screen(&s, &u);
    build(&s, &u, 1000);
    tap(&s, &u, T_TILE, 1, 1000);
    CHECK(s.m.dlg.kind == D_SWITCH);
    build(&s, &u, 1001); /* nothing changed: it stays */
    CHECK(s.m.dlg.kind == D_SWITCH);
    build(&s, &switched, 1002); /* Pixel 8 came by itself: nothing to ask */
    CHECK(s.m.dlg.kind == D_NONE && s.l.dlg == D_NONE);

    open_screen(&s, &u);
    build(&s, &u, 1000);
    tap(&s, &u, T_TILE, 1, 1000);
    build(&s, &gone, 1001); /* Pixel 8 forgotten meanwhile */
    CHECK(s.m.dlg.kind == D_NONE);

    open_screen(&s, &u);
    s.l.view = PS_DEVICES;
    build(&s, &u, 1000);
    tap(&s, &u, T_BIN, 1, 1000);
    CHECK(s.m.dlg.kind == D_FORGET);
    build(&s, &switched, 1001); /* still known, now in use: the question stays (its lines follow) */
    CHECK(s.m.dlg.kind == D_FORGET); CHECK(!strncmp(s.m.dlg.line[1], "Its session ends,", 17));
    build(&s, &gone, 1002);
    CHECK(s.m.dlg.kind == D_NONE);

    open_screen(&s, &failed);
    build(&s, &failed, 1000);
    CHECK(s.m.dlg.kind == D_FAILED);
    build(&s, &ok, 1001); /* the failure line gone, the phone not in use: the report stays until OK */
    CHECK(s.m.dlg.kind == D_FAILED);
    build(&s, &connected, 1002); /* it connected after all */
    CHECK(s.m.dlg.kind == D_NONE);

    /* no ui-state (wcpd not running yet): the stored list is not taken as phones forgotten */
    open_screen(&s, &u);
    build(&s, &u, 1000);
    tap(&s, &u, T_TILE, 1, 1000);
    memset(&gone, 0, sizeof gone);
    gone.starting = 1;
    build(&s, &gone, 1001);
    CHECK(s.l.dlg == D_SWITCH);
}

static void test_spin_step(void) {
    CHECK(ps_spin_step(0) == 0);
    CHECK(ps_spin_step(1000) == PS_SPIN_STEPS / 2);
    CHECK(ps_spin_step(1999) == PS_SPIN_STEPS - 1);
    CHECK(ps_spin_step(2000) == 0);
    CHECK(ps_spin_step(999999) == PS_SPIN_STEPS - 1); /* the renderer's clock wraps at 1000 s, after a whole turn */
    CHECK(ps_spin_step(-500) == PS_SPIN_STEPS * 3 / 4);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <ui-state fixtures>\n", argv[0]); return 2; }
    dir = argv[1];
    test_every_fixture();
    test_fixture_fields();
    test_eight_long_names();
    test_malformed();
    test_large_file();
    test_copy_name();
    test_registry();
    test_phone_in_use();
    test_held();
    test_quiet();
    test_no_phones();
    test_starting();
    test_switch_and_select();
    test_open_session();
    test_failed_once();
    test_no_phone_paired();
    test_new_phone_takes_over();
    test_fixed_order();
    test_paging();
    test_devices_and_disconnect();
    test_settings();
    test_confirm_on_phone();
    test_tips();
    test_tip_hard_keys();
    test_tip_handles();
    test_dialog_reason();
    test_spin_step();
    printf("ps_model: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
