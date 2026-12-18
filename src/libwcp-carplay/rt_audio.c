/*
 * Realtime audio over Wi-Fi: CarPlay's main and alt audio streams (stream types 100 and 101), which carry navigation
 * prompts, Siri, calls and alerts as Opus during a wireless session. Music is buffered audio (102, AAC, seconds of
 * buffer) and does not go through here.
 *
 * libAirPlay 280.33's main/alt audio setup (AirPlayReceiverSessionSetup, libAirPlay 0x1bc80) sizes each stream's
 * jitter buffer from the request's audioLatencyMs, else from audioBufferMainAltWiredMs (DirectLink transport, default
 * 10 ms) or audioBufferMainAltWiFiMs (any other transport, default 80 ms). It reads those two from the iPhone's
 * request too, which never carries them, so a wireless session plays these streams 80 ms behind the iPhone. A Wi-Fi
 * or scheduling stall longer than that empties the buffer: RTPJitterBufferRead counts a re-buffer and plays silence
 * until 80 ms are buffered again, and packets that come after their time are dropped as late. Car, 14 December 2026
 * (two test images, the second with no card in the radio): navigation prompts "rattly", with short pauses, in
 * wireless sessions only, while music played cleanly.
 *
 * During a wireless session the buffer is raised to WCP_AUDIO_BUFFER_MS (default 250 ms). RTPJitterBufferInit sizes
 * its packet pool from it (two nodes per packet of buffer, at least 50), so a larger buffer needs nothing else.
 * Wired sessions keep the stock buffer. The counts RTPJitterBufferRead keeps (RT_JB_COUNTS) are logged by the stock
 * RTPJitterBufferFree only at a log level the radio does not print, and then cleared. Here they go to carplay.log when
 * a stream ends and, every minute, when they changed. Before any count is read, the context must hold the buffer just
 * given at RT_JB_MS. libAirPlay.so is the same file (md5 259f6025…) in every firmware 330 Air supports.
 */
#include "rt_audio.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define SLOTS 4 /* a session has one main and one alt stream */
static struct slot {
    void *ctx; uint32_t ms; int wireless; long start, last; uint32_t seen[4];
} slots[SLOTS];
static pthread_mutex_t rt_lock = PTHREAD_MUTEX_INITIALIZER;
static int buffer_ms = RT_AUDIO_DEFAULT_MS;
static void no_log(const char *fmt, ...) { (void)fmt; }
static rt_audio_log_fn say = no_log;

void rt_audio_set_log(rt_audio_log_fn log) { say = log ? log : no_log; }

int rt_audio_configure(const char *s) {
    char *e; long v;
    buffer_ms = RT_AUDIO_DEFAULT_MS;
    if (!s || !*s) return buffer_ms;
    v = strtol(s, &e, 10);
    if (*e || (v != 0 && (v < 10 || v > RT_AUDIO_MAX_MS)))
        say("WCP_AUDIO_BUFFER_MS=%s: not 0 or 10-%d; %d ms", s, RT_AUDIO_MAX_MS, RT_AUDIO_DEFAULT_MS);
    else buffer_ms = (int)v;
    return buffer_ms;
}

uint32_t rt_audio_buffer_ms(uint32_t asked, int wireless) {
    if (!wireless || buffer_ms <= 0 || asked >= (uint32_t)buffer_ms) return asked;
    return (uint32_t)buffer_ms;
}

static void read_counts(const void *ctx, uint32_t c[4]) { memcpy(c, (const char *)ctx + RT_JB_COUNTS, 4 * sizeof c[0]); }
static const char *name_of(const void *ctx) {
    const char *n;
    memcpy(&n, (const char *)ctx + RT_JB_NAME, sizeof n); /* set by the setup once RTPJitterBufferInit returned */
    return n && *n ? n : "stream";
}

int rt_audio_started(void *ctx, uint32_t asked, uint32_t ms, int wireless, long now) {
    uint32_t held; int i, pick = 0;
    if (ms != asked) say("realtime audio: buffer %u -> %u ms (wireless)", asked, ms);
    else say("realtime audio: buffer %u ms (%s)", ms, wireless ? "wireless" : "wired");
    memcpy(&held, (const char *)ctx + RT_JB_MS, sizeof held);
    if (held != ms) {
        say("realtime audio: jitter buffer layout not recognised (%u at +%d, not %u ms); not counted", held, RT_JB_MS, ms);
        return -1;
    }
    pthread_mutex_lock(&rt_lock);
    for (i = 0; i < SLOTS; i++) { /* the same stream again, else a free slot, else the oldest */
        if (slots[i].ctx == ctx) { pick = i; break; }
        if (slots[pick].ctx && (!slots[i].ctx || slots[i].start < slots[pick].start)) pick = i;
    }
    memset(&slots[pick], 0, sizeof slots[pick]);
    slots[pick].ctx = ctx; slots[pick].ms = ms; slots[pick].wireless = wireless;
    slots[pick].start = slots[pick].last = now;
    read_counts(ctx, slots[pick].seen);
    pthread_mutex_unlock(&rt_lock);
    return 0;
}

void rt_audio_ended(void *ctx, long now) {
    uint32_t c[4]; int i;
    pthread_mutex_lock(&rt_lock);
    for (i = 0; i < SLOTS; i++) {
        struct slot *s = &slots[i];
        if (!ctx || s->ctx != ctx) continue;
        read_counts(ctx, c);
        say("realtime audio %s ended (%s, %u ms buffer, %ld s): late %u, missing %u, gaps %u, re-buffers %u",
            name_of(ctx), s->wireless ? "wireless" : "wired", s->ms, now - s->start, c[0], c[1], c[2], c[3]);
        s->ctx = NULL;
    }
    pthread_mutex_unlock(&rt_lock);
}

void rt_audio_poll(long now, const char *extra) {
    uint32_t c[4]; int i;
    pthread_mutex_lock(&rt_lock);
    for (i = 0; i < SLOTS; i++) {
        struct slot *s = &slots[i];
        if (!s->ctx) continue;
        read_counts(s->ctx, c);
        if (!memcmp(c, s->seen, sizeof c)) continue;
        say("realtime audio %s (%s, %u ms buffer): late +%u, missing +%u, gaps +%u, re-buffers +%u in %ld s%s%s",
            name_of(s->ctx), s->wireless ? "wireless" : "wired", s->ms, c[0] - s->seen[0], c[1] - s->seen[1],
            c[2] - s->seen[2], c[3] - s->seen[3], now - s->last, extra && *extra ? "; " : "", extra ? extra : "");
        memcpy(s->seen, c, sizeof c); s->last = now;
    }
    pthread_mutex_unlock(&rt_lock);
}

int rt_audio_active(void) {
    int i, n = 0;
    pthread_mutex_lock(&rt_lock);
    for (i = 0; i < SLOTS; i++) n += slots[i].ctx != NULL;
    pthread_mutex_unlock(&rt_lock);
    return n;
}
