/*
 * CarPlay's video stream, wired or wireless, as libAirPlay drives it: ScreenStreamStart, ScreenStreamStop and
 * ScreenStreamProcessData (one call per H.264 frame). See screen_stream.c.
 */
#ifndef SCREEN_STREAM_H
#define SCREEN_STREAM_H
#include <stdint.h>

enum { SS_START, SS_STOP, SS_FRAME, SS_CALLS };

/* Calls so far of each, counted by the ARM trampolines; read them with ss_read. */
extern volatile uint32_t ss_count[SS_CALLS] __attribute__((visibility("hidden")));
/* The functions the trampolines go on to: the next definition after this preload (ss_bind), or ss_missing. */
extern void *ss_real[SS_CALLS] __attribute__((visibility("hidden")));

/* Binds the three to the definitions libAirPlay would have called (dlsym RTLD_NEXT). Returns how many were found;
 * *lib is the file the frame function comes from, or "" when it is missing. */
int ss_bind(const char **lib);
static inline uint32_t ss_read(int which) { return __atomic_load_n(&ss_count[which], __ATOMIC_RELAXED); }

/* The stream's state from the counts, once a second (stats thread). Pure, natively tested. */
struct ss_watch {
    uint32_t starts, stops, frames; /* the counts at the last look */
    int on;                         /* the stream runs */
};
/* Takes the counts now; returns 1 when the stream started since the last look, -1 when it stopped, else 0. *frames
 * gets the frames since the last look. */
int ss_update(struct ss_watch *w, uint32_t starts, uint32_t stops, uint32_t frames_now, uint32_t *frames);

#endif
