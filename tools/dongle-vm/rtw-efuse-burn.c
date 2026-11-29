/*
 * rtw-efuse-burn: set the W69 dongle's three late-patched eFuse bytes back to their factory values, or back
 * again. PERMANENT: every burn uses up eFuse space and cannot be erased. See docs/dongles.md.
 *
 *   rtw-efuse-burn IFACE factory   [--burn]   0x006 31->21, 0x008 6F->6E, 0x00C 12->10
 *   rtw-efuse-burn IFACE restore   [--burn]   0x006 21->31, 0x008 6E->6F, 0x00C 10->12
 *
 * Without --burn it is a dry run: it stages the change in the driver's fake map and shows it, and burns
 * nothing. It uses Realtek's documented flow through the 8821cu driver's factory test mode (the same text
 * commands as rtwpriv, sent with SIOCDEVPRIVATE):
 *   mp_start; efuse_set wldumpfake; efuse_set wlwfake,<addr>,<byte> x3; efuse_get wlrfkmap; efuse_set wlfk2map
 * The driver burns only 2-byte words that differ from the chip and that Realtek's MP mask allows, so the
 * expected burn is two entries, 8 bytes: "07 21 00" and "1A 6E 04 10 00" (for factory).
 *
 * It stops, burning nothing, unless all of these hold:
 *   - the MAC in the eFuse is this dongle's (54:C9:E0:00:2A:4D);
 *   - bytes 0x000-0x00F are exactly the expected "before" block for the chosen direction;
 *   - at least 16 bytes of eFuse are free;
 *   - after staging, the fake map differs from the chip's map in exactly 0x006, 0x008 and 0x00C, with the
 *     target values.
 */
#include <linux/sockios.h>
#include <linux/wireless.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAPLEN 512

static const unsigned char MAC[6] = { 0x54, 0xC9, 0xE0, 0x00, 0x2A, 0x4D };
static const unsigned char BLK_PATCHED[16] = { 0x29, 0x81, 0x00, 0xBC, 0x09, 0x00, 0x31, 0x00,
                                               0x6F, 0x04, 0xA4, 0x34, 0x12, 0x00, 0x30, 0x0B };
static const unsigned char BLK_FACTORY[16] = { 0x29, 0x81, 0x00, 0xBC, 0x09, 0x00, 0x21, 0x00,
                                               0x6E, 0x04, 0xA4, 0x34, 0x10, 0x00, 0x30, 0x0B };
static const unsigned ADDRS[3] = { 0x006, 0x008, 0x00C };

static const char *ifname;
static char buf[4096];

/* Send one text command; the driver's answer replaces it in buf. */
static int cmd(const char *text) {
    struct iw_point p; struct ifreq ifr; int fd, r;
    snprintf(buf, sizeof buf, "%s", text);
    memset(&p, 0, sizeof p); p.pointer = buf; p.length = (unsigned short)(strlen(buf) + 1);
    memset(&ifr, 0, sizeof ifr); snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname); ifr.ifr_data = (void *)&p;
    if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) { perror("socket"); return -1; }
    r = ioctl(fd, SIOCDEVPRIVATE, &ifr);
    close(fd);
    buf[sizeof buf - 1] = 0;
    if (r < 0) { fprintf(stderr, "'%s': ", text); perror("ioctl"); return -1; }
    return 0;
}

/* Parse "0xNN<tab>XX XX ..." lines (16 bytes each) into map. Returns the number of bytes filled. */
static int parse_map(const char *text, unsigned char *map) {
    const char *l = text; int filled = 0;
    memset(map, 0xFF, MAPLEN);
    while (l && *l) {
        const char *nl = strchr(l, '\n'); unsigned off; char line[256]; size_t n = nl ? (size_t)(nl - l) : strlen(l);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, l, n); line[n] = 0;
        if (sscanf(line, " 0x%x", &off) == 1 && off < MAPLEN) {
            char *t = strpbrk(line, " \t"); int i = 0;
            while (t && i < 16) {
                unsigned v; char *e;
                while (*t == ' ' || *t == '\t') t++;
                if (!*t) break;
                v = (unsigned)strtoul(t, &e, 16);
                if (e == t) break;
                if (off + i < MAPLEN) { map[off + i] = (unsigned char)v; filled++; }
                i++; t = e;
            }
        }
        l = nl ? nl + 1 : NULL;
    }
    return filled;
}

static int get_map(const char *what, unsigned char *map) {
    char c[64];
    snprintf(c, sizeof c, "efuse_get %s", what);
    if (cmd(c)) return -1;
    if (parse_map(buf, map) < MAPLEN) { fprintf(stderr, "could not parse %s:\n%s\n", what, buf); return -1; }
    return 0;
}

static void show_blk(const char *label, const unsigned char *m) {
    int i; printf("%-28s", label);
    for (i = 0; i < 16; i++) printf("%02X%s", m[i], i == 7 ? "  " : " ");
    printf("\n");
}

static void stop(void) { cmd("mp_stop"); }

int main(int argc, char **argv) {
    static unsigned char real[MAPLEN], fake[MAPLEN], after[MAPLEN];
    const unsigned char *from, *to; int burn = 0, i, ndiff = 0, ok = 1; unsigned avail = 0; char c[64]; char *p;
    if (argc < 3 || argc > 4 || (strcmp(argv[2], "factory") && strcmp(argv[2], "restore")) ||
        (argc == 4 && strcmp(argv[3], "--burn"))) {
        fprintf(stderr, "usage: rtw-efuse-burn IFACE factory|restore [--burn]\n"); return 2;
    }
    ifname = argv[1]; burn = argc == 4;
    from = strcmp(argv[2], "factory") ? BLK_FACTORY : BLK_PATCHED;
    to = strcmp(argv[2], "factory") ? BLK_PATCHED : BLK_FACTORY;
    printf("== rtw-efuse-burn %s (%s)\n", argv[2], burn ? "BURN" : "dry run, nothing is burned");

    if (cmd("mp_start")) return 1;
    printf("mp_start: %s", buf);

    if (get_map("realmap", real)) { stop(); return 1; }
    if (memcmp(real + 0x107, MAC, 6)) { printf("STOP: MAC in eFuse is not 54:C9:E0:00:2A:4D; wrong dongle\n"); stop(); return 1; }
    show_blk("chip now (0x000-0x00F):", real);
    if (!memcmp(real, to, 16)) { printf("Already at the target values; nothing to do.\n"); stop(); return 0; }
    if (memcmp(real, from, 16)) { printf("STOP: block 0x000-0x00F is not the expected 'before' value\n"); show_blk("expected:", from); stop(); return 1; }

    if (cmd("efuse_get ableraw")) { stop(); return 1; }
    if ((p = strstr(buf, "="))) avail = (unsigned)strtoul(p + 1, NULL, 10);
    printf("free eFuse: %u bytes\n", avail);
    if (avail < 16) { printf("STOP: less than 16 bytes free\n"); stop(); return 1; }

    if (cmd("efuse_set wldumpfake")) { stop(); return 1; }
    if (get_map("wlrfkmap", fake)) { stop(); return 1; }
    if (memcmp(fake, real, MAPLEN)) { printf("STOP: fake map after wldumpfake differs from realmap\n"); stop(); return 1; }

    for (i = 0; i < 3; i++) {
        snprintf(c, sizeof c, "efuse_set wlwfake,%x,%02X", ADDRS[i], to[ADDRS[i]]);
        if (cmd(c)) { stop(); return 1; }
        printf("%s: %s", c, buf);
    }
    if (get_map("wlrfkmap", fake)) { stop(); return 1; }
    for (i = 0; i < MAPLEN; i++) {
        if (fake[i] == real[i]) continue;
        ndiff++;
        printf("staged 0x%03X: %02X -> %02X\n", i, real[i], fake[i]);
        if (!((i == 0x006 || i == 0x008 || i == 0x00C) && fake[i] == to[i])) ok = 0;
    }
    if (!ok || ndiff != 3) { printf("STOP: staged change is not exactly the three expected bytes\n"); stop(); return 1; }
    show_blk("staged (0x000-0x00F):", fake);

    if (!burn) { printf("Dry run OK. Nothing was burned. Run again with --burn to write it.\n"); stop(); return 0; }

    printf("Burning...\n"); fflush(stdout);
    if (cmd("efuse_set wlfk2map")) { stop(); return 1; }
    printf("wlfk2map: %s", buf);
    if (get_map("realmap", after)) { stop(); return 1; }
    show_blk("chip after (0x000-0x00F):", after);
    if (cmd("efuse_get ableraw") == 0 && (p = strstr(buf, "="))) printf("free eFuse now: %lu bytes\n", strtoul(p + 1, NULL, 10));
    stop();
    if (memcmp(after, to, 16)) { printf("RESULT: block 0x000-0x00F does NOT read back as the target. Keep the dongle plugged in and send this output.\n"); return 1; }
    printf("RESULT: burned and read back OK. Unplug the dongle, plug it in again, and check which ID it comes up as.\n");
    return 0;
}
