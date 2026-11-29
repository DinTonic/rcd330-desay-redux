/*
 * rtk-btfw - load Realtek RTL8821C Bluetooth firmware through a raw HCI socket.
 * Kernel 3.14 btusb has no Realtek loader. The firmware-selection and download sequence follows
 * Linux drivers/bluetooth/btrtl.c, adapted to userspace.
 * Usage: rtk-btfw hci0 rtl8821c_fw.bin [rtl8821c_config.bin]
 */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define SOL_HCI 0
#define HCI_FILTER 2
#define HCIDEVUP _IOW('H', 201, int)
#define HCI_COMMAND_PKT 1
#define HCI_EVENT_PKT 4
#define EVT_CMD_COMPLETE 0x0e
#define EVT_CMD_STATUS 0x0f
#define FRAG_LEN 252
struct hci_addr { uint16_t family, dev, channel; };
struct hci_filter { uint32_t type_mask; uint32_t event_mask[2]; uint16_t opcode; };
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint8_t *load(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb"); long sz; uint8_t *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); sz = ftell(f); rewind(f);
    b = sz > 0 ? malloc((size_t)sz) : NULL;
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f); *n = (size_t)sz; return b;
}
static int cmd(int s, uint16_t op, const void *data, uint8_t len, uint8_t *rsp, int max) {
    uint8_t b[260], r[260]; struct pollfd pf = { s, POLLIN, 0 }; int tries;
    b[0] = HCI_COMMAND_PKT; b[1] = (uint8_t)op; b[2] = (uint8_t)(op >> 8); b[3] = len;
    if (len) memcpy(b + 4, data, len);
    if (write(s, b, (size_t)len + 4) != (ssize_t)len + 4) return -1;
    for (tries = 0; tries < 30; tries++) {
        ssize_t n; if (poll(&pf, 1, 2000) <= 0) return -2;
        n = read(s, r, sizeof r);
        if (n < 3 || r[0] != HCI_EVENT_PKT) continue;
        if (r[1] == EVT_CMD_COMPLETE && n >= 6 && le16(r + 4) == op) {
            int c = (int)n - 6; if (c > max) c = max; if (rsp && c > 0) memcpy(rsp, r + 6, (size_t)c); return (int)n - 6;
        }
        if (r[1] == EVT_CMD_STATUS && n >= 7 && le16(r + 5) == op && r[3]) return -3;
    }
    return -4;
}
int main(int argc, char **argv) {
    struct hci_addr a; struct hci_filter f; uint8_t v[16], rom[4]; uint8_t *fw, *cfg = NULL, *out; size_t fwn, cfgn = 0, outn;
    int s, dev, r, i, project = -1, frags; uint16_t hci_rev, lmp, patches, plen = 0; uint32_t poff = 0; const uint8_t *q;
    static const uint8_t sig[4] = { 0x51, 0x04, 0xfd, 0x77 };
    if (argc < 3 || sscanf(argv[1], "hci%d", &dev) != 1) { fprintf(stderr, "usage: rtk-btfw hciN firmware [config]\n"); return 2; }
    if (!(fw = load(argv[2], &fwn))) { perror("firmware"); return 3; }
    if (argc > 3) cfg = load(argv[3], &cfgn);
    s = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (s < 0) { perror("socket"); return 4; }
    if (ioctl(s, HCIDEVUP, dev) < 0 && errno != EALREADY) { perror("hci up"); return 4; }
    memset(&a, 0, sizeof a); a.family = AF_BLUETOOTH; a.dev = (uint16_t)dev;
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 4; }
    memset(&f, 0, sizeof f); f.type_mask = 1u << HCI_EVENT_PKT; f.event_mask[0] = (1u << EVT_CMD_COMPLETE) | (1u << EVT_CMD_STATUS);
    setsockopt(s, SOL_HCI, HCI_FILTER, &f, sizeof f);
    r = cmd(s, 0x1001, NULL, 0, v, sizeof v);
    if (r < 9 || v[0]) { fprintf(stderr, "read version failed %d\n", r); return 5; }
    hci_rev = le16(v + 2); lmp = le16(v + 7);
    printf("hci_rev=%04x lmp_subver=%04x\n", hci_rev, lmp);
    if (lmp != 0x8821 || hci_rev != 0x000c) { printf("not an unpatched RTL8821C; nothing to do\n"); return 0; }
    r = cmd(s, 0xfc6d, NULL, 0, rom, sizeof rom);
    if (r < 2 || rom[0]) { fprintf(stderr, "read ROM version failed %d\n", r); return 5; }
    if (fwn < 18 || memcmp(fw, "Realtech", 8) || memcmp(fw + fwn - 4, sig, 4)) { fprintf(stderr, "bad firmware\n"); return 6; }
    q = fw + fwn - 4;
    while (q >= fw + 17) {
        uint8_t op = *--q, l = *--q, d = *--q;
        if (op == 0xff) break;
        if (!l) return 6;
        if (op == 0 && l == 1) { project = d; break; }
        q -= l;
    }
    if (project != 10) { fprintf(stderr, "unexpected project id %d\n", project); return 6; }
    patches = le16(fw + 12);
    if (fwn < 14u + 8u * patches) return 6;
    for (i = 0; i < patches; i++)
        if (le16(fw + 14 + 2 * i) == (uint16_t)(rom[1] + 1)) { plen = le16(fw + 14 + 2 * patches + 2 * i); poff = le32(fw + 14 + 4 * patches + 4 * i); break; }
    if (!poff || plen < 4 || poff + plen > fwn) { fprintf(stderr, "no patch for ROM %u\n", rom[1]); return 6; }
    outn = plen + cfgn; out = malloc(outn); if (!out) return 7;
    memcpy(out, fw + poff, plen - 4u); memcpy(out + plen - 4, fw + 8, 4); if (cfgn) memcpy(out + plen, cfg, cfgn);
    frags = (int)(outn / FRAG_LEN) + 1;
    for (i = 0; i < frags; i++) {
        uint8_t d[FRAG_LEN + 1], rsp[4]; size_t n = i == frags - 1 ? outn % FRAG_LEN : FRAG_LEN;
        d[0] = (uint8_t)(i > 0x7f ? (i & 0x7f) + 1 : i); if (i == frags - 1) d[0] |= 0x80;
        memcpy(d + 1, out + (size_t)i * FRAG_LEN, n);
        r = cmd(s, 0xfc20, d, (uint8_t)(n + 1), rsp, sizeof rsp);
        if (r < 1 || rsp[0]) { fprintf(stderr, "download failed at %d: %d\n", i, r); return 8; }
    }
    r = cmd(s, 0x1001, NULL, 0, v, sizeof v);
    if (r < 9 || v[0]) return 9;
    printf("firmware loaded; hci_rev=%04x lmp_subver=%04x\n", le16(v + 2), le16(v + 7));
    return 0;
}
