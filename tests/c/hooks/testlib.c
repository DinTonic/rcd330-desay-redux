/* The hooks of src/libwcp-carplay/prompt_hooks.c as a preload, with a stand-in wcp_owned (TEST_WIRELESS) and wlog. */
#define _GNU_SOURCE /* before any header: RTLD_NEXT, RTLD_DEFAULT */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "prompt_audio.c"
static volatile int wcp_owned;
static void wlog(const char *fmt, ...) {
    char m[600]; va_list ap;
    va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    printf("[wcp-carplay] %s\n", m); fflush(stdout);
}
#include "prompt_hooks.c"
__attribute__((constructor)) static void init(void) {
    const char *w = getenv("TEST_WIRELESS");
    wcp_owned = w && *w == '1';
    prompt_audio_set_log(wlog);
    prompt_audio_configure(getenv("WCP_PROMPT_BUFFER_MS"));
    prompt_hooks_on = 1;
}
