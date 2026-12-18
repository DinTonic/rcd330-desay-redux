/*
 * CarPlay's video stream as libAirPlay drives it (screen_stream.h). libAirPlay 280.33 imports ScreenStreamStart,
 * ScreenStreamStop and ScreenStreamProcessData, one call per H.264 frame, and calls them through its PLT. They are
 * defined in libcarplayserver (Desay's decoder path) and, as stubs, in libCoreUtils, later in carplayservice's load
 * order, so the definition that wins is libcarplayserver's. This preload comes first, so its definitions are reached.
 *
 * Their prototypes are not published for this 2014 plug-in, so the definitions here are not C. Each is a few ARM
 * instructions that add one to a count and jump on to the real function with every argument register, the stack and
 * the return address untouched. The callee then returns straight to libAirPlay. Nothing depends on the prototype.
 * wcp_carplay.c's stats thread reads the counts once a second:
 *  - the stream's start and stop mark a phone projecting for the scripts (/tmp/run/wcp/projecting);
 *  - the frames give the video's frames per second in carplay.log.
 * Tests: tests/c/test_screen_stream.c, run as ARM code under QEMU by tests/c/run-arm.sh, with a callee of seven
 * arguments (a 64-bit one and three on the stack) in both ARM and Thumb code.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* dladdr, RTLD_NEXT; wcp_carplay.c defines it before any header */
#endif
#include <dlfcn.h>
#include <stdint.h>
#include "screen_stream.h"

volatile uint32_t ss_count[SS_CALLS] __attribute__((visibility("hidden"), used));
void *ss_real[SS_CALLS] __attribute__((visibility("hidden"), used));

/* What a trampoline goes on to when the real function is missing (not in this process): an error, as from
 * libCoreUtils's stubs. */
static int ss_missing(void) { return -6735; /* kUnsupportedErr */ }

int ss_bind(const char **lib) {
    static const char *const names[SS_CALLS] = { "ScreenStreamStart", "ScreenStreamStop", "ScreenStreamProcessData" };
    Dl_info info;
    int i, found = 0;
    *lib = "";
    for (i = 0; i < SS_CALLS; i++) {
        void *p = dlsym(RTLD_NEXT, names[i]);
        ss_real[i] = p ? p : (void *)ss_missing;
        if (p) found++;
        if (i == SS_FRAME && p && dladdr(p, &info) && info.dli_fname) *lib = info.dli_fname;
    }
    return found;
}

int ss_update(struct ss_watch *w, uint32_t starts, uint32_t stops, uint32_t frames_now, uint32_t *frames) {
    uint32_t s1 = starts - w->starts, s0 = stops - w->stops;
    int was = w->on;
    *frames = frames_now - w->frames;
    w->starts = starts; w->stops = stops; w->frames = frames_now;
    /* Both within a second: the one seen more often wins; as many of each (a stop and a start again) leave it as it was. */
    if (s1 != s0) w->on = s1 > s0;
    return w->on == was ? 0 : w->on ? 1 : -1;
}

#if defined(__arm__)
/* One trampoline: count, then on to ss_real[idx]. r4 and r5 are saved and restored, so the callee sees the caller's
 * registers and stack exactly; ip (r12) is the scratch register the AAPCS leaves to veneers like this one. The two
 * words are PC-relative offsets to this library's own hidden data, resolved at link time. */
#define SS_TRAMPOLINE(name, idx)                                                                                       \
    "  .global " #name "\n"                                                                                            \
    "  .type " #name ", %function\n"                                                                                   \
    "  .align 2\n" #name ":\n"                                                                                         \
    "  push {r4, r5}\n"                                                                                                \
    "  ldr r4, .L" #name "_count\n"                                                                                    \
    ".L" #name "_p0:\n"                                                                                                \
    "  add r4, pc, r4\n"                                                                                               \
    "  ldr r5, [r4, #" #idx " * 4]\n"                                                                                  \
    "  add r5, r5, #1\n"                                                                                               \
    "  str r5, [r4, #" #idx " * 4]\n"                                                                                  \
    "  ldr r4, .L" #name "_real\n"                                                                                     \
    ".L" #name "_p1:\n"                                                                                                \
    "  add r4, pc, r4\n"                                                                                               \
    "  ldr ip, [r4, #" #idx " * 4]\n"                                                                                  \
    "  pop {r4, r5}\n"                                                                                                 \
    "  bx ip\n"                                                                                                        \
    ".L" #name "_count:\n"                                                                                             \
    "  .word ss_count - (.L" #name "_p0 + 8)\n"                                                                        \
    ".L" #name "_real:\n"                                                                                              \
    "  .word ss_real - (.L" #name "_p1 + 8)\n"                                                                         \
    "  .size " #name ", . - " #name "\n"
#if defined(__thumb__)
#define SS_MODE_BACK "  .thumb\n"
#else
#define SS_MODE_BACK "  .arm\n"
#endif
__asm__("  .text\n"
        "  .arm\n"
        SS_TRAMPOLINE(ScreenStreamStart, 0)
        SS_TRAMPOLINE(ScreenStreamStop, 1)
        SS_TRAMPOLINE(ScreenStreamProcessData, 2)
        SS_MODE_BACK);
#endif
