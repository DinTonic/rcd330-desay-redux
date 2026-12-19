/*
 * Realtime audio over Wi-Fi (rt_audio.c): the jitter buffer of CarPlay's main and alt audio streams, and its counts.
 * No AirPlay calls in here, so it is built and tested natively (tests/c/test_rt_audio.c).
 */
#ifndef RT_AUDIO_H
#define RT_AUDIO_H
#include <stdint.h>

#define RT_AUDIO_DEFAULT_MS 250 /* WCP_AUDIO_BUFFER_MS unset */
#define RT_AUDIO_MAX_MS 1000
/* libAirPlay 280.33's RTPJitterBuffer context (RTPJitterBufferInit, libAirPlay 0x21640): the buffer in ms, then the
 * counts RTPJitterBufferRead keeps (Late, Missing, Gaps, Rebuffers, one 32-bit word each) and the stream's name
 * ("Main" or "Alt", a C string). */
#define RT_JB_MS 236
#define RT_JB_COUNTS 260
#define RT_JB_NAME 276
#define RT_JB_SIZE 280

typedef void (*rt_audio_log_fn)(const char *fmt, ...);
void rt_audio_set_log(rt_audio_log_fn log);
/* WCP_AUDIO_BUFFER_MS: NULL or "" keeps the default; 0 leaves the stock buffer; 10-1000 ms. Returns the value used. */
int rt_audio_configure(const char *setting);
/* The buffer to pass to RTPJitterBufferInit for a stream that asked for <asked> ms. */
uint32_t rt_audio_buffer_ms(uint32_t asked, int wireless);
/* After RTPJitterBufferInit returned 0 for <ctx> with <ms>; <now> in seconds. Returns 0 if the counts can be read. */
int rt_audio_started(void *ctx, uint32_t asked, uint32_t ms, int wireless, long now);
/* Before RTPJitterBufferFree(<ctx>), which clears the counts: the stream's totals. */
void rt_audio_ended(void *ctx, long now);
/* Every minute: the counts that changed since the last report, with <extra> (e.g. the CPU load) appended. */
void rt_audio_poll(long now, const char *extra);
/* Streams being counted (for tests). */
int rt_audio_active(void);

#endif
