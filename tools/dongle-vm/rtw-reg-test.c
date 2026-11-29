/*
 * rtw-reg-test: test whether USB register 0xFE54 bit 4 makes an RTL8821CU start as a virtual CD.
 *
 * 0xFE54 holds 0x31 at power-on, apparently copied from the eFuse (0x006, whose bit 4 was added late at the
 * factory; see docs/dongles.md). This tool can do only two things to the chip:
 *   - write register 0xFE54 (no other address; registers lose their value when the dongle loses power,
 *     and nothing here can reach the eFuse), with the same vendor request the 8821cu driver uses;
 *   - a USB port reset, after which the chip enumerates again.
 *
 *   rtw-reg-test /sys/bus/usb/devices/<port> show            print 0x070 and 0xFE54
 *   rtw-reg-test /sys/bus/usb/devices/<port> reset           USB reset only (the control run)
 *   rtw-reg-test /sys/bus/usb/devices/<port> clear-reset     clear 0xFE54 bit 4, read it back, USB reset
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

#define TEST_REG 0xFE54
#define TEST_BIT 0x10

static int read_line(const char *dir, const char *name, char *out, size_t n) {
    char p[512]; FILE *f; size_t l;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    if (!(f = fopen(p, "r"))) return -1;
    if (!fgets(out, (int)n, f)) { fclose(f); return -1; }
    fclose(f);
    l = strcspn(out, "\r\n"); out[l] = 0;
    return 0;
}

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

static int read8(int fd, unsigned addr, uint8_t *v) {
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = 0xC0, .bRequest = 0x05, .wValue = (uint16_t)addr, .wIndex = 0,
        .wLength = 1, .timeout = 500, .data = v,
    };
    return ioctl(fd, USBDEVFS_CONTROL, &c) == 1 ? 0 : -1;
}

/* The only write this tool has, and it is fixed to TEST_REG. */
static int write_test_reg(int fd, uint8_t v) {
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = 0x40, .bRequest = 0x05, .wValue = TEST_REG, .wIndex = 0,
        .wLength = 1, .timeout = 500, .data = &v,
    };
    return ioctl(fd, USBDEVFS_CONTROL, &c) == 1 ? 0 : -1;
}

static int show(int fd, const char *when) {
    uint8_t r70, r54;
    if (read8(fd, 0x070, &r70) || read8(fd, TEST_REG, &r54)) {
        printf("%s: register read failed: %s\n", when, strerror(errno)); return -1;
    }
    printf("%s: 0x070 = %02x (CD flag bit 1 = %d), 0xFE54 = %02x (bit 4 = %d)\n",
           when, r70, (r70 >> 1) & 1, r54, (r54 >> 4) & 1);
    return 0;
}

int main(int argc, char **argv) {
    int fd, clear;
    if (argc != 3 || (strcmp(argv[2], "show") && strcmp(argv[2], "reset") && strcmp(argv[2], "clear-reset"))) {
        fprintf(stderr, "usage: rtw-reg-test /sys/bus/usb/devices/<port> show|reset|clear-reset\n"); return 1;
    }
    if ((fd = open_usbfs(argv[1])) < 0) { fprintf(stderr, "rtw-reg-test: cannot open usbfs node: %s\n", strerror(errno)); return 1; }
    if (show(fd, "before")) { close(fd); return 1; }
    if (!strcmp(argv[2], "show")) { close(fd); return 0; }
    clear = !strcmp(argv[2], "clear-reset");
    if (clear) {
        uint8_t v;
        if (read8(fd, TEST_REG, &v) || write_test_reg(fd, v & (uint8_t)~TEST_BIT)) {
            printf("write 0xFE54 failed: %s\n", strerror(errno)); close(fd); return 1;
        }
        if (show(fd, "after clearing 0xFE54 bit 4")) { close(fd); return 1; }
    }
    printf("USB reset\n"); fflush(stdout);
    if (ioctl(fd, USBDEVFS_RESET, 0)) printf("USB reset returned: %s (expected if the device came back as another ID)\n", strerror(errno));
    else show(fd, "after reset, same device");
    close(fd);
    return 0;
}
