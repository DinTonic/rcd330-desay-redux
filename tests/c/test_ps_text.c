/*
 * The Phones screen's texts (src/libwcp-appconnect/ps_model.c), run natively: translations looked up by key and checked
 * against the English's printf conversions, and the layout that makes long ones fit (wrapped, made smaller, cut last).
 * German and Hungarian run about a third longer than the English, so every view is built here with made-up
 * translations half as long again, a few by hand with German's long compound words, and every line is checked against
 * its box. usage: test_ps_text
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps_model.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(a, b) do { const char *a_ = (a), *b_ = (b); checks++; \
    if (!a_ || !b_ || strcmp(a_, b_)) { fails++; fprintf(stderr, "%s:%d: %s is \"%s\", not \"%s\"\n", __FILE__, __LINE__, #a, a_ ? a_ : "(null)", b_ ? b_ : "(null)"); } } while (0)
#define FITS(s, k, max) (ps_width((s), (k)) <= (max) + 0.01f)

/* ---- made-up translations ---- */

static const struct { const char *key, *text; } german[] = {
    { "tile_pair", "Neues Telefon koppeln" },
    { "step_settings", "Telefoneinstellungen" },
    { "step_allow", "Auf dem Telefon erlauben" },
    { "bar_add", "Telefon hinzuf\xc3\xbcgen" },
    { "bar_settings", "Einstellungen" },
    { "bar_back", "Zur\xc3\xbc" "ck" },
    { "row_devices", "Gekoppelte Telefone" },
    { "dlg_forget_active", "Die Sitzung endet, und das Fahrzeug verbindet sich nicht mehr mit diesem Telefon. Entfernen Sie "
                           "au\xc3\x9f" "erdem %s aus der Bluetooth-Ger\xc3\xa4teliste des Telefons." },
    { "pair_sub", "iPhone: Einstellungen \xe2\x80\xba Allgemein \xe2\x80\xba CarPlay \xc2\xb7 Android: Einstellungen \xe2\x80\xba "
                  "Verbundene Ger\xc3\xa4te \xe2\x80\xba Bluetooth" },
    { "pair_code", "Pr\xc3\xbc" "fen Sie auf %s, ob der Kopplungscode %.3s %.3s lautet, und tippen Sie auf \xe2\x80\x9e" "Koppeln\xe2\x80\x9c" },
    { "pair_waiting", "Warten auf ein Telefon\xe2\x80\xa6 %ld:%02ld" },
    { "about_phones", "Gekoppelte Telefone: %d" },
    { "start_slow", "Die drahtlose Verbindung startet nicht. Ziehen Sie den Adapter ab und stecken Sie ihn wieder ein." },
};
/* Each word of three letters or more half as long again and two letters more, from its own letters ("Phone" ->
 * "Phonehonhe"), conversions kept: the whole about 1.6 times the English. */
static void lengthen(const char *en, char *out, size_t size) {
    size_t n = 0;
    const char *p = en;
    while (*p && n + 1 < size) {
        const char *w = p;
        size_t len, k;
        while (*p && *p != ' ') p++;
        len = (size_t)(p - w);
        if (n + len + len / 2 + 4 >= size) break;
        memcpy(out + n, w, len);
        n += len;
        if (len > 2 && !memchr(w, '%', len) && !memchr(w, 0xe2, len))
            for (k = 0; k < len / 2 + 2; k++) out[n++] = (char)(w[1 + k % (len - 1)] | 0x20);
        while (*p == ' ' && n + 1 < size) out[n++] = *p++;
    }
    out[n] = 0;
}
enum { L_EN, L_DE, L_BAD, L_HUGE, L_ZH };
static int lang;
static int asked; /* lookups made */
static const char *bad_text; /* L_BAD: every key gets this */
static const char *lookup(const char *key, const char *en) {
    static char ring[32][1024];
    static int at;
    size_t i;
    char *r = ring[at++ % 32];
    asked++;
    switch (lang) {
    case L_DE:
        for (i = 0; i < sizeof german / sizeof german[0]; i++) if (!strcmp(german[i].key, key)) return german[i].text;
        lengthen(en, r, 512);
        return r;
    case L_BAD: return bad_text;
    case L_HUGE: /* a translation four times the English: cut at the end, never over a box */
        snprintf(r, 1024, "%s %s %s %s", en, en, en, en);
        return r;
    case L_ZH: /* each Latin letter as a CJK character, with Chinese commas */
        for (i = 0; *en && i + 4 < 1024; en++) {
            if (*en == '%') { r[i++] = *en++; while (*en && !strchr("sdl", *en)) r[i++] = *en++; if (*en == 'l') r[i++] = *en++; r[i++] = *en; }
            else if (*en == ',' || *en == '.') { memcpy(r + i, "\xef\xbc\x8c", 3); i += 3; }
            else if (*en != ' ') { memcpy(r + i, "\xe6\x89\x8b", 3); i += 3; }
        }
        r[i] = 0;
        return r;
    }
    return NULL;
}

/* ---- every view against its boxes ---- */

static void check_text(const struct ps_text *t, float kmin, int line) {
    if (!t->on) return;
    checks++;
    if (!FITS(t->s, t->k, t->max_px) || t->k < kmin - 0.001f || !t->s[0]) {
        fails++;
        fprintf(stderr, "%s:%d: \"%s\" at %.2f is %.0f px of %.0f\n", __FILE__, line, t->s, t->k, ps_width(t->s, t->k), t->max_px);
    }
}
static void check_model(const struct ps_model *m) {
    int i;
    check_text(&m->title, 1.3f, __LINE__);
    for (i = 0; i < 2; i++) { check_text(&m->sub[i], 0.78f, __LINE__); check_text(&m->status[i], 0.8f, __LINE__); }
    CHECK(!m->sub[1].on || (m->sub[1].y > m->sub[0].y && m->sub[1].y < 170)); /* the second line ends above the tiles */
    for (i = 0; i <= PS_LINES; i++) {
        check_text(&m->info[i], i ? 0.72f : 1.1f, __LINE__);
        if (i && m->info[i].on) CHECK(m->info[i].y <= 380.5f && m->info[i].y >= 124);
    }
    for (i = 0; i < B_COUNT; i++)
        if (m->bar[i].on) CHECK(m->bar[i].label[0] && FITS(m->bar[i].label, m->bar[i].k, 112) && m->bar[i].k >= 0.7f - 0.001f);
    for (i = 0; m->rows && i < R_COUNT; i++) CHECK(m->row[i][0] && FITS(m->row[i], m->row_k[i], 680));
    for (i = 0; i < PS_TILES; i++) {
        const struct ps_tile *t = &m->tile[i];
        float w = (t->sel ? 167 : 143) - 16;
        if (!t->on || !t->k) continue;
        CHECK(FITS(t->label, t->k, w) && (!t->label2[0] || FITS(t->label2, t->k, w)) && t->k >= 0.58f - 0.001f);
    }
    if (m->dlg.kind != D_NONE) {
        CHECK(m->dlg.n >= 1 && m->dlg.n <= (m->dlg.b0[0] ? 5 : 4) && m->dlg.b1[0]);
        for (i = 0; i < m->dlg.n; i++) CHECK(m->dlg.line[i][0] && FITS(m->dlg.line[i], m->dlg.k, 590));
        CHECK(m->dlg.k >= 0.9f - 0.001f && (!m->dlg.tip || m->dlg.k == 1.2f));
    }
}
/* Every view, help topic and dialog, for a few ui-states and two clocks (the start-up's advice after 90 s); returns the
 * dialogs that had to be made smaller than a system tip draws them. */
static int every_view(void) {
    static const char *states[] = {
        "v=1\nbtname=RCD330 AIR\nstate=connected\nphone=02:00:00:00:00:01|1|cp|Test Phone\nphone=02:00:00:00:00:02|0|aa|Second Test Phone\n",
        "v=1\nbtname=RCD330 AIR\nstate=connecting\nconfirm=02:00:00:00:00:01\nphone=02:00:00:00:00:01|1|cp|Test Phone\n",
        "v=1\nbtname=RCD330 AIR\nstate=idle\nheld=02:00:00:00:00:02\nfailed=02:00:00:00:00:02|nosetup\n"
            "phone=02:00:00:00:00:01|0|cp|Test Phone\nphone=02:00:00:00:00:02|0|aa|Second Test Phone\n",
        "v=1\nbtname=RCD330 AIR\nstate=idle\nvisible=1200\npairing=02:00:00:00:00:03|123456|A Test Phone With A Long Name\n"
            "phone=02:00:00:00:00:01|0|cp|Test Phone\n",
        "v=1\nbtname=RCD330 AIR\nstate=idle\n",
        "v=1\nbtname=RCD330 AIR\nstarting=1\nstate=idle\nphone=02:00:00:00:00:01|0|cp|Test Phone\n",
    };
    size_t i;
    int v, t, d, small = 0;
    for (i = 0; i < sizeof states / sizeof states[0]; i++) {
        struct ui u;
        parse_ui(states[i], &u);
        for (v = PS_PHONES; v <= PS_DEVICES; v++)
            for (t = 0; t < (v == PS_TOPIC ? 3 : 1); t++)
                for (d = D_NONE; d <= D_NOPHONE; d++) {
                    struct ps_local l;
                    struct ps_model m;
                    struct ps_cmd c;
                    long now;
                    memset(&l, 0, sizeof l);
                    ps_reorder(&u, &l);
                    l.view = v; l.topic = t; l.dlg = d; l.pair_armed = v == PS_PAIR;
                    snprintf(l.dlg_addr, sizeof l.dlg_addr, "02:00:00:00:00:02");
                    snprintf(l.versions[0], sizeof l.versions[0], "2026.12.17-test");
                    snprintf(l.ssid, sizeof l.ssid, "RCD330-0a1b2c3d");
                    snprintf(l.psk, sizeof l.psk, "00112233445566778899aabbccddeeff");
                    snprintf(l.ip, sizeof l.ip, "192.168.43.1");
                    for (now = 1000; now <= 1100; now += 100) {
                        ps_build(&u, &l, now, &m, &c);
                        check_model(&m);
                        small += m.dlg.kind != D_NONE && !m.dlg.tip;
                    }
                }
    }
    return small;
}

/* ---- the tests ---- */

static void test_lookup(void) {
    struct ps_env env = { lookup, NULL, NULL };
    ps_set_env(NULL);
    CHECK_STR(ps_text_of("bar_add", "Add phone"), "Add phone");
    ps_set_env(&env);
    lang = L_DE;
    CHECK_STR(ps_text_of("bar_add", "Add phone"), "Telefon hinzuf\xc3\xbcgen");
    CHECK_STR(ps_text_of("pair_waiting", "Waiting for a phone\xe2\x80\xa6 %ld:%02ld"), "Warten auf ein Telefon\xe2\x80\xa6 %ld:%02ld");
    CHECK_STR(ps_text_of("about_phones", "Paired phones: %d"), "Gekoppelte Telefone: %d");
    /* the translation's conversions differ from the English's: the English */
    CHECK_STR(ps_text_of("about_phones", "Paired phones: %s"), "Paired phones: %s");
    CHECK_STR(ps_text_of("pair_waiting", "Waiting %ld:%ld"), "Waiting %ld:%ld"); /* %02ld is not %ld */
    CHECK_STR(ps_text_of("bar_back", "Back %s"), "Back %s");
    lang = L_EN;
    CHECK_STR(ps_text_of("bar_add", "Add phone"), "Add phone");
    /* conversions a translation may never bring in, and ones in another order */
    lang = L_BAD;
    bad_text = "%n"; CHECK_STR(ps_text_of("k", "Plain"), "Plain");
    bad_text = "%*d"; CHECK_STR(ps_text_of("k", "%d phones"), "%d phones");
    bad_text = "%f"; CHECK_STR(ps_text_of("k", "%d phones"), "%d phones");
    bad_text = "100 %"; CHECK_STR(ps_text_of("k", "Plain"), "Plain");
    bad_text = "%s %s"; CHECK_STR(ps_text_of("k", "%s"), "%s");
    bad_text = "%d: %s"; CHECK_STR(ps_text_of("k", "%s: %d"), "%s: %d");
    bad_text = "100 %% sicher: %s"; CHECK_STR(ps_text_of("k", "Sure: %s"), "100 %% sicher: %s"); /* %% is no conversion */
    bad_text = ""; CHECK_STR(ps_text_of("k", "Plain"), "Plain");
    ps_set_env(NULL);
}

static void test_wrap(void) {
    char out[8][PS_TEXT];
    float k;
    int n;
    ps_set_env(NULL); /* the estimate: 10 px a Latin character, 17 a CJK one, at k 1 */
    n = ps_wrap("one two three four", 1, 100, out, 8);
    CHECK(n == 2); CHECK_STR(out[0], "one two"); CHECK_STR(out[1], "three four");
    n = ps_wrap("  spaced   out  ", 1, 1000, out, 8);
    CHECK(n == 1); CHECK_STR(out[0], "spaced   out");
    /* a word wider than the line is cut inside, after as many characters as fit */
    n = ps_wrap("Telefoneinstellungen ok", 1, 100, out, 8);
    CHECK(n == 3); CHECK_STR(out[0], "Telefonein"); CHECK_STR(out[1], "stellungen"); CHECK_STR(out[2], "ok");
    /* more lines than asked for: counted, not written */
    n = ps_wrap("a b c d e f", 1, 10, out, 2);
    CHECK(n == 6); CHECK_STR(out[1], "b");
    /* Chinese: between any two characters, but never before a closing comma */
    n = ps_wrap("\xe6\x89\x8b\xe6\x89\x8b\xe6\x89\x8b\xef\xbc\x8c\xe6\x89\x8b\xe6\x89\x8b", 1, 17 * 3, out, 8);
    CHECK(n == 3); CHECK_STR(out[0], "\xe6\x89\x8b\xe6\x89\x8b"); CHECK_STR(out[1], "\xe6\x89\x8b\xef\xbc\x8c\xe6\x89\x8b");
    /* nor before a closing quote, nor after an opening quote or bracket: the zh rows' 轻点“添加电话”（或…）, at any width
     * from two characters and a quote up (narrower, a character is cut off alone wherever it falls) */
    {
        static const char zh[] = "\xe8\xbd\xbb\xe7\x82\xb9\xe2\x80\x9c\xe6\xb7\xbb\xe5\x8a\xa0\xe7\x94\xb5\xe8\xaf\x9d\xe2\x80\x9d"
                                 "\xef\xbc\x88\xe6\x88\x96\xe9\x85\x8d\xef\xbc\x89\xe5\x8f\xaf\xe9\x87\x8d\xe8\xaf\x95";
        int w, i;
        for (w = 35; w <= 200; w += 3) {
            n = ps_wrap(zh, 1, (float)w, out, 8);
            for (i = 0; i < n && i < 8; i++) {
                size_t l = strlen(out[i]);
                CHECK(strncmp(out[i], "\xe2\x80\x9d", 3) && strncmp(out[i], "\xef\xbc\x89", 3));
                CHECK(l < 3 || (strcmp(out[i] + l - 3, "\xe2\x80\x9c") && strcmp(out[i] + l - 3, "\xef\xbc\x88")));
            }
        }
    }
    /* never half a UTF-8 character */
    n = ps_wrap("\xc3\xa4\xc3\xb6\xc3\xbc\xc3\xa4\xc3\xb6\xc3\xbc", 1, 25, out, 8);
    CHECK(n == 3); CHECK_STR(out[0], "\xc3\xa4\xc3\xb6");
    /* fit: smaller first, then two lines, then cut */
    n = ps_fit("Settings", 1.0f, 0.7f, 75, 1, out, &k);
    CHECK(n == 1 && k < 1.0f && k >= 0.7f); CHECK_STR(out[0], "Settings");
    n = ps_fit("Neues Telefon koppeln", 0.88f, 0.7f, 127, 1, out, &k);
    CHECK(n == 1 && k == 0.7f); CHECK(!strcmp(out[0] + strlen(out[0]) - 3, "\xe2\x80\xa6") && FITS(out[0], k, 127));
    n = ps_fit("Neues Telefon koppeln", 0.7f, 0.58f, 127, 2, out, &k);
    CHECK(n == 2 && k == 0.7f); CHECK_STR(out[0], "Neues Telefon"); CHECK_STR(out[1], "koppeln");
    n = ps_fit("A very long sentence that will never fit in two short lines at all", 1.0f, 0.9f, 100, 2, out, &k);
    CHECK(n == 2 && k == 0.9f && FITS(out[1], k, 100)); CHECK(!strcmp(out[1] + strlen(out[1]) - 3, "\xe2\x80\xa6"));
    n = ps_fit("", 1.0f, 0.9f, 100, 2, out, &k);
    CHECK(n == 1); CHECK_STR(out[0], "");
}

/* A measure of the screen's own (Kanzi's, on the radio) is used; one that cannot answer yet (0), the estimate. */
static float wide(const char *s) { return 20.0f * (float)strlen(s); }
static float mute(const char *s) { (void)s; return 0; }
static void test_measure(void) {
    struct ps_env env = { NULL, NULL, wide };
    ps_set_env(&env);
    CHECK(ps_width("abc", 1) == 60 && ps_width("abc", 0.5f) == 30);
    env.width = mute;
    ps_set_env(&env);
    CHECK(ps_width("abc", 1) == 30);
    ps_set_env(NULL);
}

/* Every view in English, made-up German, a translation four times too long, and made-up Chinese: nothing over its box. */
static void test_every_view(void) {
    struct ps_env env = { lookup, NULL, NULL };
    int small;
    ps_set_env(&env);
    lang = L_EN;
    CHECK(every_view() == 0); /* English: every dialog fits a system tip */
    lang = L_DE;
    asked = 0;
    small = every_view();
    CHECK(asked > 0);
    printf("ps_text: German-like: %d dialog builds made smaller than a tip\n", small);
    lang = L_HUGE;
    every_view();
    lang = L_ZH;
    every_view();
    ps_set_env(NULL);
}

/* What German-like texts look like on a few boxes: the tiles' labels on two lines, the bar's smaller, the Info pages
 * wrapped and smaller, and About's Wi-Fi details. */
static void test_german_layout(void) {
    struct ps_env env = { lookup, NULL, NULL };
    struct ui u;
    struct ps_local l;
    struct ps_model m;
    struct ps_cmd c;
    int i, n;
    ps_set_env(&env);
    lang = L_DE;
    parse_ui("v=1\nbtname=RCD330 AIR\nstate=idle\n", &u);
    memset(&l, 0, sizeof l);
    ps_build(&u, &l, 1000, &m, &c);
    CHECK_STR(m.tile[0].label, "Neues Telefon"); CHECK_STR(m.tile[0].label2, "koppeln"); CHECK(m.tile[0].k <= 0.7f);
    CHECK_STR(m.bar[B_SETTINGS].label, "Einstellungen"); CHECK(m.bar[B_SETTINGS].k < 1.0f && m.bar[B_SETTINGS].k >= 0.7f);
    parse_ui("v=1\nbtname=RCD330 AIR\nstate=idle\nvisible=1200\n", &u);
    l.view = PS_PAIR;
    ps_build(&u, &l, 1000, &m, &c);
    CHECK_STR(m.tile[0].label, "Telefoneinstellungen"); CHECK(!m.tile[0].label2[0] && m.tile[0].k >= 0.58f);
    CHECK(m.sub[1].on); /* the menus' path takes two lines */
    CHECK_STR(m.status[0].s, "Warten auf ein Telefon\xe2\x80\xa6 3:20");
    l.view = PS_TOPIC; l.topic = 1;
    ps_build(&u, &l, 1000, &m, &c);
    for (i = 1, n = 0; i <= PS_LINES; i++) n += m.info[i].on;
    CHECK(n > 8 && m.info[2].k < 0.95f);
    for (i = 0; i <= PS_LINES; i++) if (getenv("PS_TEXT_SHOW") && m.info[i].on) printf("%.2f %3.0f |%s|\n", m.info[i].k, m.info[i].y, m.info[i].s);
    l.view = PS_TOPIC; l.topic = 2;
    snprintf(l.ssid, sizeof l.ssid, "RCD330-0a1b2c3d");
    snprintf(l.psk, sizeof l.psk, "00112233445566778899aabbccddeeff");
    snprintf(l.ip, sizeof l.ip, "192.168.43.1");
    ps_build(&u, &l, 1000, &m, &c);
    for (i = 1, n = 0; i <= PS_LINES; i++) n += m.info[i].on && (strstr(m.info[i].s, "RCD330-0a1b2c3d") ||
        strstr(m.info[i].s, "00112233445566778899aabbccddeeff") || strstr(m.info[i].s, "192.168.43.1"));
    CHECK(n == 3);
    CHECK(strstr(m.info[4].s, "Gekoppelte Telefone: 0") != NULL);
    ps_set_env(NULL);
    lang = L_EN;
}

int main(void) {
    test_lookup();
    test_wrap();
    test_measure();
    test_every_view();
    test_german_layout();
    printf("ps_text: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
