/*
 * A stand-in for the radio's libpulse-simple (and the few libpulse calls the hook makes), for tests/c/run-hooks.sh:
 * a server that plays the stream in real time, waits for prebuf before it starts and after it ran dry, makes
 * pa_simple_write wait while the buffer is full, and calls the underflow callback each time it runs dry. Also a
 * stand-in carplayserver_pauseaudio. The pa_simple keeps PulseAudio 5.0's first fields: mainloop, context, stream,
 * direction.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct spec { int format; uint32_t rate; uint8_t channels; };
struct attr { uint32_t maxlength, tlength, prebuf, minreq, fragsize; };
struct fstream { void *context; void (*underflow)(void *, void *); void *userdata; };
struct simple {
    void *mainloop, *context; struct fstream *stream; int direction;
    pthread_mutex_t m; pthread_t player; int stop, playing;
    int64_t buffered, tlength, prebuf, bytes_per_s, owed; /* bytes; owed: bytes x 1e6 not yet played */
};
static int ml_dummy, ctx_dummy;
int fake_underflows, fake_tlength_us, fake_pauses;

static int64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }

static void *player(void *arg) {
    struct simple *s = arg; int64_t last = now_us();
    while (1) {
        struct timespec t = { 0, 500000 }; int64_t n, dt; void (*cb)(void *, void *) = NULL; void *ud = NULL;
        nanosleep(&t, NULL);
        n = now_us(); dt = n - last; last = n;
        pthread_mutex_lock(&s->m);
        if (s->stop) { pthread_mutex_unlock(&s->m); break; }
        if (s->playing) {
            int64_t b;
            s->owed += dt * s->bytes_per_s;
            b = s->owed / 1000000; s->owed -= b * 1000000;
            s->buffered -= b;
            if (s->buffered <= 0) { s->buffered = 0; s->owed = 0; s->playing = 0; fake_underflows++; cb = s->stream->underflow; ud = s->stream->userdata; }
        }
        pthread_mutex_unlock(&s->m);
        if (cb) cb(s->stream, ud);
    }
    return NULL;
}

void *pa_simple_new(const char *server, const char *name, int dir, const char *dev, const char *stream_name,
                    const struct spec *ss, const void *map, const struct attr *a, int *error) {
    struct simple *s = calloc(1, sizeof *s);
    uint32_t frame = 2u * ss->channels, tl = a && a->tlength != (uint32_t)-1 ? a->tlength : ss->rate * frame / 10;
    (void)server; (void)name; (void)dev; (void)stream_name; (void)map; (void)error;
    s->mainloop = &ml_dummy; s->context = &ctx_dummy; s->direction = dir;
    s->stream = calloc(1, sizeof *s->stream); s->stream->context = &ctx_dummy;
    pthread_mutex_init(&s->m, NULL);
    s->tlength = tl;
    s->prebuf = a && a->prebuf != (uint32_t)-1 ? a->prebuf : tl;
    s->bytes_per_s = (int64_t)ss->rate * frame;
    fake_tlength_us = (int)((int64_t)tl * 1000000 / s->bytes_per_s);
    pthread_create(&s->player, NULL, player, s);
    return s;
}
int pa_simple_write(void *p, const void *data, size_t bytes, int *error) {
    struct simple *s = p; int64_t chunk = (int64_t)bytes;
    (void)data; (void)error;
    pthread_mutex_lock(&s->m);
    if (!s->playing && s->buffered + chunk > s->tlength) s->playing = 1; /* full before prebuf: start, as the server does */
    while (s->buffered + chunk > s->tlength) { /* full: wait for room, as pa_simple_write does */
        struct timespec t = { 0, 200000 };
        pthread_mutex_unlock(&s->m); nanosleep(&t, NULL); pthread_mutex_lock(&s->m);
    }
    s->buffered += chunk;
    if (!s->playing && s->buffered >= s->prebuf) s->playing = 1;
    pthread_mutex_unlock(&s->m);
    return 0;
}
int pa_simple_drain(void *p, int *error) { /* plays out what is buffered; the server then runs dry, as PulseAudio does */
    struct simple *s = p;
    (void)error;
    pthread_mutex_lock(&s->m);
    if (!s->playing && s->buffered) s->playing = 1;
    while (s->buffered > 0 && s->playing) {
        struct timespec t = { 0, 1000000 };
        pthread_mutex_unlock(&s->m); nanosleep(&t, NULL); pthread_mutex_lock(&s->m);
    }
    pthread_mutex_unlock(&s->m);
    return 0;
}
void pa_simple_free(void *p) {
    struct simple *s = p;
    pthread_mutex_lock(&s->m); s->stop = 1; pthread_mutex_unlock(&s->m);
    pthread_join(s->player, NULL);
    free(s->stream); free(s);
}
void pa_threaded_mainloop_lock(void *m) { (void)m; }
void pa_threaded_mainloop_unlock(void *m) { (void)m; }
void *pa_stream_get_context(void *st) { return ((struct fstream *)st)->context; }
void pa_stream_set_underflow_callback(void *st, void (*cb)(void *, void *), void *ud) {
    ((struct fstream *)st)->underflow = cb; ((struct fstream *)st)->userdata = ud;
}
void carplayserver_pauseaudio(int type, int arg) { (void)type; (void)arg; fake_pauses++; }
