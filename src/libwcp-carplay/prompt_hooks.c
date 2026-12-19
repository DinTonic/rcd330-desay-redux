/*
 * The hooks behind prompt_audio.c, in carplayservice. Every process the preload is in gets these definitions; until
 * init sets prompt_hooks_on (carplayservice only) each one goes straight on to the real function.
 *  - pa_simple_new, pa_simple_write, pa_simple_drain, pa_simple_free: libcarplayserver imports them from
 *    libpulse-simple through its PLT. The prompt and ring streams get their buffer here, in wired and wireless
 *    sessions alike, and are counted; running out after the drain that ends each stream is its end, not counted.
 *  - usleep: libcarplayserver's audio_thread sleeps 4800 us after each 5 ms it writes; on the thread that feeds a
 *    stream whose buffer is ours, 2000 us instead.
 *  - carplayserver_pauseaudio, carplayserver_playaudio: carplayservice imports them from libcarplayserver. Pausing
 *    type 6 makes the prompt thread close its stream and end, mid-prompt if one is playing; logged.
 * PulseAudio's underflows are counted through the pa_simple's stream (PulseAudio 5.0, src/pulse/simple.c, as the
 * radio's libpulse-simple uses it: mainloop at +0, context +4, stream +8, direction +12).
 * The file that includes this one gives wcp_owned (a wireless session of ours runs), for the log lines.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* RTLD_NEXT, RTLD_DEFAULT; the including file defines it before any header */
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include "prompt_audio.h"

static volatile int prompt_hooks_on; /* set by init, in carplayservice only */

static int64_t prompt_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

struct pa_simple_head { void *mainloop, *context, *stream; int direction; };
typedef void (*pa_stream_notify_cb)(void *stream, void *userdata);

static void prompt_underflow_cb(void *stream, void *userdata) { (void)stream; prompt_audio_underflow(userdata); }

/* PulseAudio's underflow callback on the stream of <h>, if <h> looks as pa_simple does. */
static void prompt_count_underflows(void *h) {
    struct pa_simple_head *p = (struct pa_simple_head *)h;
    void (*lock)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "pa_threaded_mainloop_lock");
    void (*unlock)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "pa_threaded_mainloop_unlock");
    void *(*context_of)(void *) = (void *(*)(void *))dlsym(RTLD_DEFAULT, "pa_stream_get_context");
    void (*set_cb)(void *, pa_stream_notify_cb, void *) =
        (void (*)(void *, pa_stream_notify_cb, void *))dlsym(RTLD_DEFAULT, "pa_stream_set_underflow_callback");
    if (!lock || !unlock || !context_of || !set_cb || !p->mainloop || !p->context || !p->stream || p->direction != 1)
        return;
    lock(p->mainloop);
    if (context_of(p->stream) == p->context) {
        set_cb(p->stream, prompt_underflow_cb, h);
        prompt_audio_counting(h, 1);
    }
    unlock(p->mainloop);
}

void *pa_simple_new(const char *server, const char *name, int dir, const char *dev, const char *stream_name,
                    const struct prompt_spec *ss, const void *map, const struct prompt_attr *attr, int *error) {
    static void *(*real)(const char *, const char *, int, const char *, const char *, const struct prompt_spec *,
                         const void *, const struct prompt_attr *, int *);
    struct prompt_attr ours;
    int wireless = wcp_owned, mine = 0;
    void *h;
    if (!real) real = (void *(*)(const char *, const char *, int, const char *, const char *, const struct prompt_spec *,
                                 const void *, const struct prompt_attr *, int *))dlsym(RTLD_NEXT, "pa_simple_new");
    if (!real) { if (error) *error = 1; return NULL; }
    if (!prompt_hooks_on || dir != 1 /* PA_STREAM_PLAYBACK */ || !prompt_audio_stream(stream_name))
        return real(server, name, dir, dev, stream_name, ss, map, attr, error);
    mine = prompt_audio_attr(ss, attr, &ours);
    h = real(server, name, dir, dev, stream_name, ss, map, mine ? &ours : attr, error);
    if (!h && mine) { /* never worse than stock: the stream as it was asked for */
        wlog("prompt audio %s: PulseAudio refused a %d ms buffer; the stock one", stream_name, prompt_audio_ms());
        mine = 0;
        h = real(server, name, dir, dev, stream_name, ss, map, attr, error);
    }
    if (h) {
        prompt_audio_opened(h, (unsigned long)pthread_self(), stream_name, ss, attr ? attr->tlength : (uint32_t)-1,
                            mine ? prompt_audio_ms() : 0, wireless, prompt_now_us());
        prompt_count_underflows(h);
    }
    return h;
}

int pa_simple_write(void *p, const void *data, size_t bytes, int *error) {
    static int (*real)(void *, const void *, size_t, int *);
    int64_t t0;
    int r;
    if (!real) real = (int (*)(void *, const void *, size_t, int *))dlsym(RTLD_NEXT, "pa_simple_write");
    if (!real) { if (error) *error = 1; return -1; }
    if (!prompt_hooks_on) return real(p, data, bytes, error);
    t0 = prompt_now_us();
    r = real(p, data, bytes, error);
    prompt_audio_wrote(p, bytes, prompt_now_us() - t0, r < 0, t0);
    return r;
}

int pa_simple_drain(void *p, int *error) {
    static int (*real)(void *, int *);
    if (!real) real = (int (*)(void *, int *))dlsym(RTLD_NEXT, "pa_simple_drain");
    if (!real) { if (error) *error = 1; return -1; }
    if (prompt_hooks_on) prompt_audio_draining(p);
    return real(p, error);
}

void pa_simple_free(void *p) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "pa_simple_free");
    if (prompt_hooks_on) prompt_audio_closed(p, prompt_now_us());
    if (real) real(p);
}

int usleep(useconds_t us) {
    static int (*real)(useconds_t);
    struct timespec t;
    if (prompt_hooks_on && us == PROMPT_STOCK_SLEEP_US) us = prompt_audio_sleep((unsigned long)pthread_self(), us);
    if (!real) real = (int (*)(useconds_t))dlsym(RTLD_NEXT, "usleep");
    if (real) return real(us);
    t.tv_sec = us / 1000000; t.tv_nsec = (long)(us % 1000000) * 1000;
    return nanosleep(&t, NULL);
}

void carplayserver_pauseaudio(int type, int arg) {
    static void (*real)(int, int);
    if (!real) real = (void (*)(int, int))dlsym(RTLD_NEXT, "carplayserver_pauseaudio");
    if (prompt_hooks_on) prompt_audio_radio("pauses", type, arg);
    if (real) real(type, arg);
}

void carplayserver_playaudio(int type) {
    static void (*real)(int);
    if (!real) real = (void (*)(int))dlsym(RTLD_NEXT, "carplayserver_playaudio");
    if (prompt_hooks_on && type == 6) prompt_audio_radio("plays", type, 1);
    if (real) real(type);
}
