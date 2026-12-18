/*
 * The prompt stream's buffer, pacing and counts (src/libwcp-carplay/prompt_audio.c), natively. The hooks themselves
 * run against a stand-in PulseAudio in tests/c/run-hooks.sh.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "prompt_audio.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char last[600];
static int lines;
static void logline(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt); vsnprintf(last, sizeof last, fmt, ap); va_end(ap);
    lines++;
}

int main(void) {
    struct prompt_spec mono = { PROMPT_S16LE, 48000, 1 }, stereo = { PROMPT_S16LE, 48000, 2 }, f32 = { 5, 48000, 1 };
    struct prompt_attr stock = { (uint32_t)-1, 1920, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1 }, out;
    int a = 1, b = 2, c = 3;
    prompt_audio_set_log(logline);

    /* The setting. */
    CHECK(prompt_audio_configure(NULL) == PROMPT_DEFAULT_MS && prompt_audio_configure("") == PROMPT_DEFAULT_MS);
    CHECK(prompt_audio_configure("0") == 0 && prompt_audio_ms() == 0);
    CHECK(prompt_audio_configure("250") == 250);
    lines = 0;
    CHECK(prompt_audio_configure("10") == PROMPT_DEFAULT_MS && lines == 1 && strstr(last, "not 0 or 20-500"));
    CHECK(prompt_audio_configure("501") == PROMPT_DEFAULT_MS && prompt_audio_configure("1e2") == PROMPT_DEFAULT_MS);

    /* Which streams: carplayservice's two PulseAudio playback streams only. */
    CHECK(prompt_audio_stream("sv-as-carplay-prompt") && prompt_audio_stream("sv-as-carplay-ring"));
    CHECK(!prompt_audio_stream("sv-as-carplay-prompt2") && !prompt_audio_stream("record") && !prompt_audio_stream(NULL));

    /* The buffer: 100 ms of the stream's own format, prebuf as tlength, the rest to the server. */
    prompt_audio_configure(NULL);
    CHECK(prompt_audio_attr(&mono, &stock, &out) == 1);
    CHECK(out.tlength == 4800 * 2 && out.prebuf == (uint32_t)-1 && out.minreq == (uint32_t)-1 &&
          out.maxlength == (uint32_t)-1 && out.fragsize == (uint32_t)-1);
    CHECK(prompt_audio_attr(&stereo, &stock, &out) == 1 && out.tlength == 4800 * 4);
    CHECK(prompt_audio_attr(&mono, NULL, &out) == 1 && out.tlength == 9600);
    CHECK(prompt_audio_attr(&f32, &stock, &out) == 0);    /* not S16LE: left alone */
    stock.tlength = 48000 * 2;                                /* already a second: never less */
    CHECK(prompt_audio_attr(&mono, &stock, &out) == 0);
    stock.tlength = 1920;
    prompt_audio_configure("0");
    CHECK(prompt_audio_attr(&mono, &stock, &out) == 0);    /* 0: stock */

    /* The feeder's sleep: shorter only on the thread of a stream with our buffer, and only for the 4800 us one. */
    prompt_audio_configure(NULL);
    prompt_audio_opened(&a, 11, "sv-as-carplay-prompt", &mono, 1920, 100, 1, 0);
    prompt_audio_opened(&b, 22, "sv-as-carplay-ring", &stereo, 7680, 0, 0, 0);
    CHECK(prompt_audio_active() == 2);
    CHECK(prompt_audio_sleep(11, PROMPT_STOCK_SLEEP_US) == PROMPT_FEED_SLEEP_US);
    CHECK(prompt_audio_sleep(11, 3000) == 3000 && prompt_audio_sleep(11, 4500) == 4500);
    CHECK(prompt_audio_sleep(22, PROMPT_STOCK_SLEEP_US) == PROMPT_STOCK_SLEEP_US); /* stock stream */
    CHECK(prompt_audio_sleep(33, PROMPT_STOCK_SLEEP_US) == PROMPT_STOCK_SLEEP_US); /* another thread */

    /* The counts: 2 s open, 1.9 s written (480 bytes = 5 ms of 48 kHz mono each), half the writes waited. */
    {
        int i;
        prompt_audio_counting(&a, 1);
        for (i = 0; i < 380; i++) prompt_audio_wrote(&a, 480, i % 2 ? 4000 : 100, 0, i * 5000);
        prompt_audio_wrote(&a, 480, 100, 1, 1900000);
        prompt_audio_underflow(&a); prompt_audio_underflow(&a); prompt_audio_underflow(&c); /* c: not a stream */
        lines = 0;
        prompt_audio_poll(1000000);
        CHECK(lines == 1 && strstr(last, "prompt audio sv-as-carplay-prompt (wireless, 100 ms buffer, 48000 Hz 1 ch) in the last 1.0 s"));
        CHECK(strstr(last, "1.9 s of audio written (190%)") && strstr(last, "49% of writes waited for room")); /* 190 of 381 */
        CHECK(strstr(last, "ran dry 2 times") && strstr(last, "1 writes failed"));
        lines = 0;
        prompt_audio_poll(1500000); /* nothing new: nothing said */
        CHECK(lines == 0);
        prompt_audio_wrote(&a, 480, 100, 0, 1500000);
        prompt_audio_poll(1600000);
        CHECK(lines == 1 && strstr(last, "in the last 0.6 s: 0.0 s of audio written (1%)") && strstr(last, "ran dry 0 times"));
        prompt_audio_draining(&a);
        prompt_audio_underflow(&a); /* the drain's own end: not a break */
        prompt_audio_closed(&a, 2000000);
        CHECK(strstr(last, "ended after 2.0 s: 1.9 s of audio written (95%)") && strstr(last, "ran dry 2 times"));
        CHECK(prompt_audio_active() == 1 && prompt_audio_sleep(11, PROMPT_STOCK_SLEEP_US) == PROMPT_STOCK_SLEEP_US);
    }
    /* A stock wired stream whose underflows could not be counted. */
    prompt_audio_wrote(&b, 960, 100, 0, 0);
    prompt_audio_closed(&b, 1000000);
    CHECK(strstr(last, "sv-as-carplay-ring (wired, stock 40 ms buffer, 48000 Hz 2 ch) ended after 1.0 s") &&
          strstr(last, "running dry not counted"));
    CHECK(prompt_audio_active() == 0);
    prompt_audio_closed(&c, 0); /* unknown: nothing */
    CHECK(prompt_audio_active() == 0);

    /* More streams than slots: the oldest goes. */
    {
        int h[5], i;
        for (i = 0; i < 5; i++) prompt_audio_opened(&h[i], 100 + i, "sv-as-carplay-prompt", &mono, 1920, 100, 1, i);
        CHECK(prompt_audio_active() == 4 && prompt_audio_sleep(100, PROMPT_STOCK_SLEEP_US) == PROMPT_STOCK_SLEEP_US &&
              prompt_audio_sleep(104, PROMPT_STOCK_SLEEP_US) == PROMPT_FEED_SLEEP_US);
        for (i = 0; i < 5; i++) prompt_audio_closed(&h[i], 10);
        CHECK(prompt_audio_active() == 0);
    }

    /* The radio pausing prompts. */
    prompt_audio_radio("pauses", 6, 1);
    CHECK(!strcmp(last, "prompt audio: the radio pauses CarPlay audio type 6 (prompts and alerts), 1"));
    prompt_audio_radio("pauses", 9, 1);
    CHECK(strstr(last, "type 9 (?)"));

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
