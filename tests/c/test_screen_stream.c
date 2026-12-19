/*
 * CarPlay's video stream (src/libwcp-carplay/screen_stream.c). Natively: the stream's state from the counts. On ARM
 * (tests/c/run-arm.sh, under QEMU, built once as ARM and once as Thumb code): the trampolines themselves. Every
 * argument (a 64-bit one and three on the stack), the caller's registers and the return value must reach the callee and
 * come back unchanged, and each call must be counted.
 */
#define _GNU_SOURCE /* before any header: screen_stream.c needs dladdr and RTLD_NEXT */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../src/libwcp-carplay/screen_stream.c"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#if defined(__arm__)
int ScreenStreamProcessData(void *, const void *, size_t, uint64_t, void *, void *, void *);
int ScreenStreamStart(void *);
int ScreenStreamStop(void *);

static struct { void *a, *e, *f, *g; const void *b; size_t c; uint64_t d; int calls; } got;
static int __attribute__((noinline)) fake_frame(void *a, const void *b, size_t c, uint64_t d, void *e, void *f, void *g) {
    got.a = a; got.b = b; got.c = c; got.d = d; got.e = e; got.f = f; got.g = g; got.calls++;
    return (int)c + 7;
}
static int __attribute__((noinline)) fake_start(void *s) { got.a = s; got.calls++; return 11; }
static int __attribute__((noinline)) fake_stop(void *s) { got.a = s; got.calls++; return 12; }

/* Values the compiler keeps in callee-saved registers across the calls: a trampoline that lost r4 or r5 (or moved the
 * stack) changes the sum. */
static uint32_t __attribute__((noinline)) busy_caller(int (*volatile frame)(void *, const void *, size_t, uint64_t, void *, void *, void *),
                                                      uint32_t seed) {
    uint32_t x1 = seed * 3 + 1, x2 = seed * 5 + 2, x3 = seed * 7 + 3, x4 = seed * 11 + 4, x5 = seed * 13 + 5,
             x6 = seed * 17 + 6, x7 = seed * 19 + 7, x8 = seed * 23 + 8;
    int r = 0, i;
    for (i = 0; i < 3; i++) {
        r += frame((void *)(uintptr_t)x1, (void *)(uintptr_t)x2, x3, ((uint64_t)x4 << 32) | x5, (void *)(uintptr_t)x6,
                   (void *)(uintptr_t)x7, (void *)(uintptr_t)x8);
        x1 ^= (uint32_t)r; x2 += x1; x3 ^= x2; x4 += x3; x5 ^= x4; x6 += x5; x7 ^= x6; x8 += x7;
    }
    return x1 + x2 + x3 + x4 + x5 + x6 + x7 + x8 + (uint32_t)r;
}
static int __attribute__((noinline)) direct(void *a, const void *b, size_t c, uint64_t d, void *e, void *f, void *g) {
    return fake_frame(a, b, c, d, e, f, g);
}
#endif

int main(void) {
    struct ss_watch w;
    uint32_t f;

    /* The state from the counts, once a second. */
    memset(&w, 0, sizeof w);
    CHECK(ss_update(&w, 0, 0, 0, &f) == 0 && !w.on && f == 0);
    CHECK(ss_update(&w, 1, 0, 30, &f) == 1 && w.on && f == 30);
    CHECK(ss_update(&w, 1, 0, 90, &f) == 0 && w.on && f == 60);
    CHECK(ss_update(&w, 1, 1, 95, &f) == -1 && !w.on && f == 5);
    CHECK(ss_update(&w, 2, 2, 95, &f) == 0 && !w.on);   /* a start and a stop within one second: still off */
    CHECK(ss_update(&w, 3, 2, 95, &f) == 1 && w.on);
    CHECK(ss_update(&w, 4, 3, 100, &f) == 0 && w.on);   /* stopped and started again within one second: still on */
    CHECK(ss_update(&w, 4, 5, 100, &f) == -1 && !w.on); /* two stops: off */
    CHECK(ss_update(&w, 4, 6, 100, &f) == 0 && !w.on);  /* another stop: nothing new */
    CHECK(ss_update(&w, 6, 6, 100, &f) == 1 && w.on);   /* two starts */
    w.frames = 0xfffffff0u;
    CHECK(ss_update(&w, 6, 6, 0x10, &f) == 0 && f == 0x20); /* the frame count wraps */

#if defined(__arm__)
    {
        int (*volatile frame)(void *, const void *, size_t, uint64_t, void *, void *, void *) = ScreenStreamProcessData;
        int (*volatile start)(void *) = ScreenStreamStart, (*volatile stop)(void *) = ScreenStreamStop;
        uint32_t n0 = ss_read(SS_FRAME), want, have;
        int r;
        ss_real[SS_FRAME] = (void *)fake_frame; ss_real[SS_START] = (void *)fake_start; ss_real[SS_STOP] = (void *)fake_stop;
        r = frame((void *)0x11, (void *)0x22, 0x33, 0x0123456789abcdefULL, (void *)0x55, (void *)0x66, (void *)0x77);
        CHECK(r == 0x33 + 7);
        CHECK(got.a == (void *)0x11 && got.b == (void *)0x22 && got.c == 0x33 && got.d == 0x0123456789abcdefULL);
        CHECK(got.e == (void *)0x55 && got.f == (void *)0x66 && got.g == (void *)0x77);
        CHECK(ss_read(SS_FRAME) == n0 + 1 && got.calls == 1);
        CHECK(start((void *)0xabc) == 11 && got.a == (void *)0xabc && ss_read(SS_START) == 1);
        CHECK(stop((void *)0xdef) == 12 && got.a == (void *)0xdef && ss_read(SS_STOP) == 1);
        /* The caller's registers: the same result through the trampoline as straight to the callee. */
        want = busy_caller(direct, 12345);
        have = busy_caller(frame, 12345);
        CHECK(want == have);
        CHECK(ss_read(SS_FRAME) == n0 + 4);
        /* The real function missing: the stubs' error, still counted. */
        ss_real[SS_START] = (void *)ss_missing;
        CHECK(start((void *)1) == -6735 && ss_read(SS_START) == 2);
        printf("trampolines checked in %s code\n",
#if defined(__thumb__)
               "Thumb"
#else
               "ARM"
#endif
        );
    }
#endif
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
