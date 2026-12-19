/*
 * CarPlay's prompt audio (prompt_audio.c): the PulseAudio stream that plays navigation prompts and alerts, its buffer,
 * how it is fed, and its counts. No libpulse or AirPlay calls in here, so it is built and tested natively
 * (tests/c/test_prompt_audio.c); the hooks that use it are prompt_hooks.c.
 */
#ifndef PROMPT_AUDIO_H
#define PROMPT_AUDIO_H
#include <stddef.h>
#include <stdint.h>

#define PROMPT_DEFAULT_MS 100      /* WCP_PROMPT_BUFFER_MS unset */
#define PROMPT_MIN_MS 20
#define PROMPT_MAX_MS 500
#define PROMPT_STOCK_SLEEP_US 4800 /* libcarplayserver's audio_thread after each 5 ms written (0x12d2c) */
#define PROMPT_FEED_SLEEP_US 2000  /* instead, so the thread runs ahead and PulseAudio's full buffer paces it */
#define PROMPT_WAITED_US 1000      /* a write that took longer waited for room */

/* libpulse's own types (pulse/sample.h, pulse/def.h; PulseAudio 5.0 on the radio). */
struct prompt_spec { int format; uint32_t rate; uint8_t channels; };
struct prompt_attr { uint32_t maxlength, tlength, prebuf, minreq, fragsize; };
#define PROMPT_S16LE 3

typedef void (*prompt_log_fn)(const char *fmt, ...);
void prompt_audio_set_log(prompt_log_fn log);
/* WCP_PROMPT_BUFFER_MS: NULL or "" keeps the default; 0 leaves the stream as stock; 20-500 ms. Returns the value used. */
int prompt_audio_configure(const char *setting);
int prompt_audio_ms(void);
/* Whether a playback stream of this name is one of carplayservice's PulseAudio streams. */
int prompt_audio_stream(const char *name);
/* The buffer for such a stream, wired or wireless: 1 with *out filled when it is changed, 0 to keep the caller's. */
int prompt_audio_attr(const struct prompt_spec *ss, const struct prompt_attr *in, struct prompt_attr *out);

/* The streams, by their pa_simple handle. <thread> is the feeding thread (the one that opened the stream). */
void prompt_audio_opened(const void *handle, unsigned long thread, const char *name, const struct prompt_spec *ss,
                         uint32_t stock_tlength, int ms, int wireless, int64_t now_us);
/* After each write of <bytes>: how long the write took (a write that waited found PulseAudio's buffer full) and
 * whether it failed. */
void prompt_audio_wrote(const void *handle, size_t bytes, int64_t write_us, int failed, int64_t now_us);
/* PulseAudio ran out of the stream's audio (its underflow callback). Not counted once the stream drains. */
void prompt_audio_underflow(const void *handle);
/* pa_simple_drain(<handle>): the stream plays out and ends; running out from here on is its end, not a break. */
void prompt_audio_draining(const void *handle);
/* Whether the underflows of <handle> are being counted (set once its callback is in). */
void prompt_audio_counting(const void *handle, int on);
/* Before pa_simple_free(<handle>): the stream's totals. */
void prompt_audio_closed(const void *handle, int64_t now_us);
/* usleep(<us>) on <thread>: what to sleep instead (<us> itself unless it is the feeder's sleep and the buffer ours). */
unsigned prompt_audio_sleep(unsigned long thread, unsigned us);
/* Every minute: open streams that wrote since the last report. */
void prompt_audio_poll(int64_t now_us);
/* The radio pausing or playing a CarPlay audio type (carplayserver_pauseaudio / _playaudio). */
void prompt_audio_radio(const char *what, int type, int arg);
/* Streams being counted (for tests). */
int prompt_audio_active(void);

#endif
