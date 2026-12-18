/*
 * CarPlay's prompt audio: navigation prompts and alerts (the alt audio stream, 101, and alert sounds of the main one),
 * which libcarplayserver plays through PulseAudio. Car, 14-15 December 2026 (three test images and a second
 * tester; a 250 ms jitter buffer did not cure it): in wireless sessions the navigation channel crackles
 * and cuts out, while music (buffered AAC, its own path) plays cleanly.
 *
 * How libcarplayserver plays them (SW0317, read from its code): audio type 6 (every alt stream, and alerts) and 2
 * (the ring) open pa_simple_new(NULL, "carplayservice", PLAYBACK, NULL, "sv-as-carplay-prompt" or "-ring", ...)
 * with tlength 20 ms (0x11d48; 40 ms for the ring) and every other buffer field left to the server. One thread per
 * stream (audio_thread, 0x12b40) opens it, then pulls 5 ms from libAirPlay, writes it (PlayAudio, pa_simple_write)
 * and sleeps 4800 us (0x12d2c), round after round. That leaves 0.2 ms per round for the pull, the write and the
 * wake-up. On the radio's one core, under a wireless session's load (Wi-Fi over USB, 60 fps video, the Opus decoder
 * at the same priority), a round that takes longer makes the thread slower than real time, and a 20 ms buffer
 * soon runs dry: PulseAudio plays silence, then waits for the buffer to fill again before it goes on.
 *
 * In every session, wired or wireless (prompt_hooks.c), the stream gets
 * WCP_PROMPT_BUFFER_MS (default 100 ms) of buffer instead, and the thread's 4800 us sleep becomes 2000 us, so it runs
 * ahead and pa_simple_write, which waits while the buffer is full, keeps it at real time with the buffer full.
 * Prompts start that much later. 0 leaves the stream as stock. Every stream is counted: how much audio was written
 * for the time it was open, how many writes waited for room (the buffer was full), and how many times PulseAudio ran
 * out of its audio (its underflow callback) before libcarplayserver drained it at its end, in carplay.log when the
 * stream ends and every minute.
 */
#include "prompt_audio.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLOTS 4 /* the prompt and the ring, and a stream that opens before the last one is freed */
struct counts { uint64_t bytes; uint32_t writes, waited, failed, dry; };
static struct pslot {
    const void *h; unsigned long thread; char name[28]; int ms, wireless, counting, draining;
    uint32_t rate, frame, stock_ms; int64_t start, from;
    struct counts all, part;
} pslots[SLOTS];
static pthread_mutex_t prompt_lock = PTHREAD_MUTEX_INITIALIZER;
static int prompt_ms = PROMPT_DEFAULT_MS;
static void prompt_no_log(const char *fmt, ...) { (void)fmt; }
static prompt_log_fn psay = prompt_no_log;

void prompt_audio_set_log(prompt_log_fn log) { psay = log ? log : prompt_no_log; }

int prompt_audio_configure(const char *s) {
    char *e; long v;
    prompt_ms = PROMPT_DEFAULT_MS;
    if (!s || !*s) return prompt_ms;
    v = strtol(s, &e, 10);
    if (*e || (v != 0 && (v < PROMPT_MIN_MS || v > PROMPT_MAX_MS)))
        psay("WCP_PROMPT_BUFFER_MS=%s: not 0 or %d-%d; %d ms", s, PROMPT_MIN_MS, PROMPT_MAX_MS, PROMPT_DEFAULT_MS);
    else prompt_ms = (int)v;
    return prompt_ms;
}
int prompt_audio_ms(void) { return prompt_ms; }

int prompt_audio_stream(const char *name) {
    return name && (!strcmp(name, "sv-as-carplay-prompt") || !strcmp(name, "sv-as-carplay-ring"));
}

static uint32_t frame_bytes(const struct prompt_spec *ss) {
    return ss && ss->format == PROMPT_S16LE && ss->channels >= 1 && ss->channels <= 8 ? 2u * ss->channels : 0;
}

int prompt_audio_attr(const struct prompt_spec *ss, const struct prompt_attr *in, struct prompt_attr *out) {
    uint32_t frame = frame_bytes(ss), stock = in ? in->tlength : (uint32_t)-1, want;
    if (prompt_ms <= 0 || !frame || !ss->rate || ss->rate > 192000 || !out) return 0;
    want = (uint32_t)((uint64_t)ss->rate * (uint32_t)prompt_ms / 1000u) * frame;
    if (stock != (uint32_t)-1 && stock >= want) return 0; /* never less than the stock buffer */
    out->maxlength = (uint32_t)-1; out->tlength = want; out->prebuf = (uint32_t)-1; /* = tlength */
    out->minreq = (uint32_t)-1; out->fragsize = (uint32_t)-1;
    return 1;
}

/* The slot of <h>; with <take>, a free one (else the oldest) for it. Under prompt_lock. */
static struct pslot *slot_of(const void *h, int take) {
    int i, pick = 0;
    for (i = 0; i < SLOTS; i++) if (pslots[i].h == h) return &pslots[i];
    if (!take) return NULL;
    for (i = 0; i < SLOTS; i++) if (!pslots[i].h || (pslots[pick].h && pslots[i].start < pslots[pick].start)) pick = i;
    return &pslots[pick];
}

void prompt_audio_opened(const void *h, unsigned long thread, const char *name, const struct prompt_spec *ss,
                         uint32_t stock_tlength, int ms, int wireless, int64_t now) {
    struct pslot *s;
    uint32_t frame = frame_bytes(ss);
    if (!h || !frame || !ss->rate) return;
    pthread_mutex_lock(&prompt_lock);
    s = slot_of(h, 1);
    memset(s, 0, sizeof *s);
    s->h = h; s->thread = thread; s->ms = ms; s->wireless = wireless;
    snprintf(s->name, sizeof s->name, "%s", name ? name : "stream");
    s->rate = ss->rate; s->frame = frame; s->start = s->from = now;
    s->stock_ms = stock_tlength == (uint32_t)-1 ? 0 : (uint32_t)((uint64_t)stock_tlength * 1000u / ((uint64_t)ss->rate * frame));
    pthread_mutex_unlock(&prompt_lock);
}

void prompt_audio_wrote(const void *h, size_t bytes, int64_t write_us, int failed, int64_t now) {
    struct pslot *s;
    (void)now;
    pthread_mutex_lock(&prompt_lock);
    if ((s = slot_of(h, 0))) {
        struct counts *c[2] = { &s->all, &s->part }; int i;
        for (i = 0; i < 2; i++) {
            c[i]->writes++;
            if (failed) c[i]->failed++;
            else c[i]->bytes += bytes;
            if (write_us >= PROMPT_WAITED_US) c[i]->waited++;
        }
    }
    pthread_mutex_unlock(&prompt_lock);
}

void prompt_audio_underflow(const void *h) {
    struct pslot *s;
    pthread_mutex_lock(&prompt_lock);
    if ((s = slot_of(h, 0)) && !s->draining) { s->all.dry++; s->part.dry++; }
    pthread_mutex_unlock(&prompt_lock);
}

void prompt_audio_draining(const void *h) {
    struct pslot *s;
    pthread_mutex_lock(&prompt_lock);
    if ((s = slot_of(h, 0))) s->draining = 1;
    pthread_mutex_unlock(&prompt_lock);
}

void prompt_audio_counting(const void *h, int on) {
    struct pslot *s;
    pthread_mutex_lock(&prompt_lock);
    if ((s = slot_of(h, 0))) s->counting = on;
    pthread_mutex_unlock(&prompt_lock);
}

/* One line for <c>, counted over <us> of wall time. Under prompt_lock. */
static void report(const struct pslot *s, const struct counts *c, int64_t us, const char *when) {
    char buf[40], dry[40];
    double secs = (double)us / 1e6, audio = (double)c->bytes / ((double)s->rate * s->frame);
    if (s->ms > 0) snprintf(buf, sizeof buf, "%d ms buffer", s->ms);
    else if (s->stock_ms) snprintf(buf, sizeof buf, "stock %u ms buffer", s->stock_ms);
    else snprintf(buf, sizeof buf, "stock buffer");
    if (s->counting) snprintf(dry, sizeof dry, "ran dry %u times", c->dry);
    else snprintf(dry, sizeof dry, "running dry not counted");
    psay("prompt audio %s (%s, %s, %u Hz %u ch) %s %.1f s: %.1f s of audio written (%.0f%%), %u%% of writes waited for "
         "room, %s, %u writes failed", s->name, s->wireless ? "wireless" : "wired", buf, s->rate, s->frame / 2, when,
         secs, audio, secs > 0 ? 100.0 * audio / secs : 0.0, c->writes ? 100u * c->waited / c->writes : 0u, dry,
         c->failed);
}

void prompt_audio_closed(const void *h, int64_t now) {
    struct pslot *s;
    pthread_mutex_lock(&prompt_lock);
    if ((s = slot_of(h, 0))) {
        report(s, &s->all, now - s->start, "ended after");
        memset(s, 0, sizeof *s);
    }
    pthread_mutex_unlock(&prompt_lock);
}

unsigned prompt_audio_sleep(unsigned long thread, unsigned us) {
    unsigned r = us; int i;
    if (us != PROMPT_STOCK_SLEEP_US) return us;
    pthread_mutex_lock(&prompt_lock);
    for (i = 0; i < SLOTS; i++)
        if (pslots[i].h && pslots[i].thread == thread && pslots[i].ms > 0) { r = PROMPT_FEED_SLEEP_US; break; }
    pthread_mutex_unlock(&prompt_lock);
    return r;
}

void prompt_audio_poll(int64_t now) {
    int i;
    pthread_mutex_lock(&prompt_lock);
    for (i = 0; i < SLOTS; i++) {
        struct pslot *s = &pslots[i];
        if (!s->h || !s->part.writes) continue;
        report(s, &s->part, now - s->from, "in the last");
        memset(&s->part, 0, sizeof s->part);
        s->from = now;
    }
    pthread_mutex_unlock(&prompt_lock);
}

void prompt_audio_radio(const char *what, int type, int arg) {
    static const char *const names[] = { "media", "1", "ring", "telephony", "Siri", "spoken audio", "prompts and alerts" };
    psay("prompt audio: the radio %s CarPlay audio type %d (%s), %d", what, type,
         type >= 0 && type < (int)(sizeof names / sizeof names[0]) ? names[type] : "?", arg);
}

int prompt_audio_active(void) {
    int i, n = 0;
    pthread_mutex_lock(&prompt_lock);
    for (i = 0; i < SLOTS; i++) n += pslots[i].h != NULL;
    pthread_mutex_unlock(&prompt_lock);
    return n;
}
