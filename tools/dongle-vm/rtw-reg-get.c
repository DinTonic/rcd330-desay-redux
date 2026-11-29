/*
 * rtw-reg-get: read registers of a Realtek USB Wi-Fi chip without its driver, in any USB mode.
 *
 * Sends the same vendor control request the 8821cu driver uses for rtw_read32 (bmRequestType 0xC0,
 * bRequest 0x05, wValue = address, wIndex 0, 4 bytes) straight to endpoint 0 through usbfs. A device-level
 * control request needs no claimed interface, so this works while usb-storage holds the virtual CD
 * (0bda:1a2b), if the chip answers there at all.
 *
 *   rtw-reg-get /sys/bus/usb/devices/<port> <first> <count>      (hex addresses, multiples of 4)
 *
 * Reads only: it can send no other request. One line per 16 bytes, each register as a 32-bit value;
 * "--------" where the chip did not answer. Exit status 1 if nothing could be read.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int read_line(const char *dir, const char *name, char *out, size_t n) {
    char p[512]; FILE *f; size_t l;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    if (!(f = fopen(p, "r"))) return -1;
    if (!fgets(out, (int)n, f)) { fclose(f); return -1; }
    fclose(f);
    l = strcspn(out, "\r\n"); out[l] = 0;
    return 0;
}

/* Open the usbfs node, creating one under /tmp if /dev/bus/usb has none (as wcp-eject does). */
static int open_usbfs(const char *dev) {
    char bus[16], num[16], mm[32], p[128]; unsigned ma, mi; int fd;
    if (read_line(dev, "busnum", bus, sizeof bus) || read_line(dev, "devnum", num, sizeof num)) return -1;
    snprintf(p, sizeof p, "/dev/bus/usb/%03d/%03d", atoi(bus), atoi(num));
    if ((fd = open(p, O_RDWR)) >= 0) return fd;
    if (read_line(dev, "dev", mm, sizeof mm) || sscanf(mm, "%u:%u", &ma, &mi) != 2) return -1;
    snprintf(p, sizeof p, "/tmp/rtw-reg-usbdev-%s-%s", bus, num);
    unlink(p);
    if (mknod(p, S_IFCHR | 0600, makedev(ma, mi))) return -1;
    fd = open(p, O_RDWR);
    unlink(p);
    return fd;
}

static int read32(int fd, unsigned addr, uint32_t *v) {
    unsigned char b[4];
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = 0xC0, .bRequest = 0x05, .wValue = (uint16_t)addr, .wIndex = 0,
        .wLength = 4, .timeout = 500, .data = b,
    };
    if (ioctl(fd, USBDEVFS_CONTROL, &c) != 4) return -1;
    *v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return 0;
}

int main(int argc, char **argv) {
    unsigned first, count, a, ok = 0, fails = 0; int fd;
    if (argc != 4) { fprintf(stderr, "usage: rtw-reg-get /sys/bus/usb/devices/<port> <first> <count>\n"); return 1; }
    first = (unsigned)strtoul(argv[2], NULL, 16) & ~3u;
    count = (unsigned)strtoul(argv[3], NULL, 16);
    if (first > 0xFFFF || count == 0 || first + count > 0x10000) { fprintf(stderr, "rtw-reg-get: bad range\n"); return 1; }
    if ((fd = open_usbfs(argv[1])) < 0) { fprintf(stderr, "rtw-reg-get: cannot open usbfs node: %s\n", strerror(errno)); return 1; }
    for (a = first; a < first + count; a += 4) {
        uint32_t v;
        if ((a - first) % 16 == 0) printf("0x%04X ", a);
        if (read32(fd, a, &v) == 0) { printf(" %08x", v); ok++; fails = 0; }
        else { printf(" --------"); fails++; }
        if ((a - first) % 16 == 12 || a + 4 >= first + count) printf("\n");
        /* A chip that stalls everything: stop after 8 lines of nothing rather than wait out every read. */
        if (!ok && fails >= 32) { printf("\nrtw-reg-get: no answer to 32 reads (%s); stopped\n", strerror(errno)); break; }
    }
    fflush(stdout);
    close(fd);
    return ok ? 0 : 1;
}
