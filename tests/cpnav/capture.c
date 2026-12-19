/* SPDX-License-Identifier: GPL-3.0-or-later
 * The baseline for tests/cpnav/run.sh: every packet the stock libiAP2 sends goes to $WCP_CPNAV_CAPTURE instead of a
 * link, with nothing changed (what libwcp-cpnav.so's capture mode does, without libwcp-cpnav.so). Tests only. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

__attribute__((visibility("default"))) int link_PutPacketInSequence(uint8_t *ctx, uint8_t *buf, int flags) {
    uint8_t *p = buf + 9;
    unsigned n = (unsigned)(p[2] << 8 | p[3]), i;
    FILE *f = fopen(getenv("WCP_CPNAV_CAPTURE"), "a");
    void **lock = (void **)dlsym(RTLD_DEFAULT, "sendBuff_lock");
    void (*unlock)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "SVPMutex_Unlock");
    (void)ctx;
    (void)flags;
    if (f) {
        fprintf(f, "%02x%02x ", p[4], p[5]);
        for (i = 0; i < n; i++) fprintf(f, "%02x", p[i]);
        fputc('\n', f);
        fclose(f);
    }
    if (lock && *lock && unlock) unlock(*lock);
    return 0;
}
