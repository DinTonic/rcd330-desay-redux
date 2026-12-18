/*
 * libcarplayserver's prompt thread as it runs (audio_thread, SW0317): the stream opened with a 20 ms buffer, then
 * rounds of 5 ms pulled (here: <work_us> of busy work, as a loaded core adds), written, and usleep(4800); at the end
 * drained and freed.
 * usage: feeder ROUNDS WORK_US. Prints the stand-in server's counts; another thread checks its own usleep(4800).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

struct spec { int format; uint32_t rate; uint8_t channels; };
struct attr { uint32_t maxlength, tlength, prebuf, minreq, fragsize; };
void *pa_simple_new(const char *, const char *, int, const char *, const char *, const struct spec *, const void *,
                    const struct attr *, int *);
int pa_simple_write(void *, const void *, size_t, int *);
int pa_simple_drain(void *, int *);
void pa_simple_free(void *);
void carplayserver_pauseaudio(int, int) __attribute__((weak));
/* The stand-in server's counts; absent with the radio's own libpulse-simple (emulator/prompt-test.sh). */
extern int fake_underflows __attribute__((weak)), fake_tlength_us __attribute__((weak)), fake_pauses __attribute__((weak));

static int64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
static volatile int64_t other_min = 1 << 30;
static volatile int done;
static void *other(void *arg) { /* another thread's usleep(4800) must stay 4800 */
    (void)arg;
    while (!done) { int64_t t = now_us(); usleep(4800); t = now_us() - t; if (t < other_min) other_min = t; }
    return NULL;
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 400, work = argc > 2 ? atoi(argv[2]) : 400, i, err = 0;
    struct spec ss = { 3, 48000, 1 };
    struct attr a = { (uint32_t)-1, 1920 /* 20 ms */, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1 };
    static short pcm[240];
    pthread_t t; void *p; int64_t start; double secs;
    pthread_create(&t, NULL, other, NULL);
    p = pa_simple_new(NULL, "carplayservice", 1, NULL, "sv-as-carplay-prompt", &ss, NULL, &a, &err);
    start = now_us();
    for (i = 0; i < rounds; i++) {
        int64_t until = now_us() + work;
        while (now_us() < until) ;
        pa_simple_write(p, pcm, sizeof pcm, &err);
        usleep(4800);
    }
    secs = (double)(now_us() - start) / 1e6;
    if (&fake_pauses) carplayserver_pauseaudio(6, 1); /* the stand-in library has it */
    pa_simple_drain(p, &err); /* as libcarplayserver ends a stream: drain, then free */
    if (&fake_underflows) /* the server's count, the drain's own end included */
        printf("feeder: %d rounds in %.2f s, server buffer %d ms, ran dry %d times\n", rounds, secs,
               fake_tlength_us / 1000, fake_underflows);
    else printf("feeder: %d rounds in %.2f s\n", rounds, secs);
    pa_simple_free(p);
    done = 1; pthread_join(t, NULL);
    printf("other thread: shortest usleep(4800) %.1f ms", (double)other_min / 1000);
    if (&fake_pauses) printf("; pauses reached the library %d", fake_pauses);
    printf("\n");
    return 0;
}
