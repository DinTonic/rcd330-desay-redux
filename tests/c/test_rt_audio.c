/*
 * Realtime audio's buffer and counts (src/libwcp-carplay/rt_audio.c), run natively against a stand-in for libAirPlay's
 * RTPJitterBuffer context: the buffer at RT_JB_MS, the four counts at RT_JB_COUNTS, the name at RT_JB_NAME.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "rt_audio.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char lines[16][300];
static int nlines;
static void capture(const char *fmt, ...) {
    va_list ap;
    if (nlines >= 16) return;
    va_start(ap, fmt); vsnprintf(lines[nlines++], sizeof lines[0], fmt, ap); va_end(ap);
}
static int logged(const char *part) {
    int i;
    for (i = 0; i < nlines; i++) if (strstr(lines[i], part)) return 1;
    return 0;
}
static void show(void) { int i; for (i = 0; i < nlines; i++) fprintf(stderr, "  log: %s\n", lines[i]); }

/* What RTPJitterBufferInit leaves: zeroed, then the buffer; the setup names the stream afterwards. */
struct jb { unsigned char b[RT_JB_NAME + sizeof(char *) + 8]; };
static void jb_init(struct jb *j, uint32_t ms) { memset(j, 0, sizeof *j); memcpy(j->b + RT_JB_MS, &ms, sizeof ms); }
static void jb_name(struct jb *j, const char *n) { memcpy(j->b + RT_JB_NAME, &n, sizeof n); }
static void jb_count(struct jb *j, int which, uint32_t add) {
    uint32_t v;
    memcpy(&v, j->b + RT_JB_COUNTS + 4 * which, 4); v += add; memcpy(j->b + RT_JB_COUNTS + 4 * which, &v, 4);
}

int main(void) {
    struct jb main_, alt, other;
    rt_audio_set_log(capture);

    /* The setting. */
    CHECK(rt_audio_configure(NULL) == RT_AUDIO_DEFAULT_MS);
    CHECK(rt_audio_configure("") == RT_AUDIO_DEFAULT_MS);
    CHECK(rt_audio_configure("0") == 0);
    CHECK(rt_audio_configure("400") == 400);
    nlines = 0;
    CHECK(rt_audio_configure("5") == RT_AUDIO_DEFAULT_MS && logged("not 0 or 10-1000"));
    CHECK(rt_audio_configure("2000") == RT_AUDIO_DEFAULT_MS);
    CHECK(rt_audio_configure("12x") == RT_AUDIO_DEFAULT_MS);

    /* Only wireless sessions get the larger buffer; a stream that asks for more keeps its own. */
    rt_audio_configure("250");
    CHECK(rt_audio_buffer_ms(80, 1) == 250);
    CHECK(rt_audio_buffer_ms(10, 0) == 10);
    CHECK(rt_audio_buffer_ms(80, 0) == 80);
    CHECK(rt_audio_buffer_ms(400, 1) == 400);
    rt_audio_configure("0");
    CHECK(rt_audio_buffer_ms(80, 1) == 80);
    rt_audio_configure(NULL);

    /* A wireless session's two streams: counts when they change, totals when they end. */
    nlines = 0;
    jb_init(&main_, 250); jb_init(&alt, 250);
    CHECK(rt_audio_started(&main_, 80, 250, 1, 100) == 0);
    CHECK(rt_audio_started(&alt, 80, 250, 1, 100) == 0);
    CHECK(logged("buffer 80 -> 250 ms (wireless)"));
    jb_name(&main_, "Main"); jb_name(&alt, "Alt");
    CHECK(rt_audio_active() == 2);
    nlines = 0;
    rt_audio_poll(160, "CPU 40% busy");
    CHECK(nlines == 0); /* nothing changed: nothing logged */
    jb_count(&alt, 0, 3); jb_count(&alt, 3, 2);
    rt_audio_poll(220, "CPU 85% busy");
    CHECK(nlines == 1 && logged("realtime audio Alt (wireless, 250 ms buffer): late +3, missing +0, gaps +0, re-buffers +2 in 120 s; CPU 85% busy"));
    nlines = 0;
    jb_count(&alt, 0, 1);
    rt_audio_poll(280, NULL);
    CHECK(nlines == 1 && logged("late +1, missing +0, gaps +0, re-buffers +0 in 60 s") && !logged(";"));
    nlines = 0;
    rt_audio_ended(&alt, 300);
    CHECK(logged("realtime audio Alt ended (wireless, 250 ms buffer, 200 s): late 4, missing 0, gaps 0, re-buffers 2"));
    rt_audio_ended(&alt, 301); /* freed twice: logged once */
    CHECK(nlines == 1);
    CHECK(rt_audio_active() == 1);
    rt_audio_ended(&main_, 302);
    CHECK(logged("realtime audio Main ended (wireless, 250 ms buffer, 202 s): late 0, missing 0, gaps 0, re-buffers 0"));
    CHECK(rt_audio_active() == 0);

    /* A wired stream keeps the stock buffer and is still counted. */
    nlines = 0;
    jb_init(&other, 10);
    CHECK(rt_audio_started(&other, 10, 10, 0, 400) == 0 && logged("buffer 10 ms (wired)"));
    rt_audio_ended(&other, 410);
    CHECK(logged("realtime audio stream ended (wired, 10 ms buffer, 10 s)")); /* not named yet: "stream" */

    /* A context that does not hold the buffer just set is never read. */
    nlines = 0;
    jb_init(&other, 80);
    CHECK(rt_audio_started(&other, 80, 250, 1, 500) == -1 && logged("layout not recognised"));
    CHECK(rt_audio_active() == 0);
    jb_count(&other, 1, 5);
    rt_audio_poll(560, NULL);
    rt_audio_ended(&other, 600);
    CHECK(!logged("missing"));

    /* More streams than slots: the oldest is dropped, the same stream again reuses its slot. */
    {
        struct jb s[6]; int i;
        for (i = 0; i < 6; i++) { jb_init(&s[i], 250); CHECK(rt_audio_started(&s[i], 80, 250, 1, 700 + i) == 0); }
        CHECK(rt_audio_active() == 4);
        CHECK(rt_audio_started(&s[5], 80, 250, 1, 710) == 0 && rt_audio_active() == 4);
        nlines = 0;
        for (i = 0; i < 6; i++) rt_audio_ended(&s[i], 800);
        CHECK(nlines == 4 && rt_audio_active() == 0);
    }

    if (fails) show();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
