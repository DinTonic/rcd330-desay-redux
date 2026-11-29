/*
 * wcp-eject: switch a "driver-free" Wi-Fi dongle out of its virtual CD mode.
 *
 * Many RTL8821CU dongles first appear as a small USB CD (Realtek 0bda:1a2b) that holds Windows drivers,
 * and only show their Wi-Fi and Bluetooth ID after a SCSI eject. The radio has no CD driver (sr_mod)
 * and no usb_modeswitch, so this sends the same two commands as usb_modeswitch's StandardEject
 * (PREVENT ALLOW MEDIUM REMOVAL, then START STOP UNIT with LoEj) as USB mass-storage bulk-only
 * transfers through usbfs.
 *
 *   wcp-eject /sys/bus/usb/devices/<port>
 *
 * It touches only the device named on the command line. Exit status: 0 when the eject command was
 * sent, 1 on any error. The device normally disconnects and comes back with its new ID.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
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

/* Find the bulk IN and OUT endpoints of interface 0 from sysfs (<dev>/<port>:1.0/ep_XX). */
static int find_endpoints(const char *dev, unsigned *in, unsigned *out) {
    char ifdir[512], epdir[600], v[32]; const char *base = strrchr(dev, '/'); DIR *d; struct dirent *e;
    base = base ? base + 1 : dev;
    snprintf(ifdir, sizeof ifdir, "%s/%s:1.0", dev, base);
    if (!(d = opendir(ifdir))) return -1;
    *in = *out = 0;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "ep_", 3)) continue;
        snprintf(epdir, sizeof epdir, "%s/%s", ifdir, e->d_name);
        if (read_line(epdir, "type", v, sizeof v) || strcmp(v, "Bulk")) continue;
        if (read_line(epdir, "bEndpointAddress", v, sizeof v)) continue;
        if (strtoul(v, NULL, 16) & 0x80) *in = (unsigned)strtoul(v, NULL, 16);
        else *out = (unsigned)strtoul(v, NULL, 16);
    }
    closedir(d);
    return (*in && *out) ? 0 : -1;
}

/* Open the usbfs node, creating one under /tmp/run/wcp if /dev/bus/usb has none. */
static int open_usbfs(const char *dev) {
    char bus[16], num[16], mm[32], p[128]; unsigned ma, mi; int fd;
    if (read_line(dev, "busnum", bus, sizeof bus) || read_line(dev, "devnum", num, sizeof num)) return -1;
    snprintf(p, sizeof p, "/dev/bus/usb/%03d/%03d", atoi(bus), atoi(num));
    if ((fd = open(p, O_RDWR)) >= 0) return fd;
    if (read_line(dev, "dev", mm, sizeof mm) || sscanf(mm, "%u:%u", &ma, &mi) != 2) return -1;
    mkdir("/tmp/run", 0755); mkdir("/tmp/run/wcp", 0755);
    snprintf(p, sizeof p, "/tmp/run/wcp/usbdev-%s-%s", bus, num);
    unlink(p);
    if (mknod(p, S_IFCHR | 0600, makedev(ma, mi))) return -1;
    fd = open(p, O_RDWR);
    unlink(p);
    return fd;
}

static int bulk(int fd, unsigned ep, void *data, unsigned len) {
    struct usbdevfs_bulktransfer b = { .ep = ep, .len = len, .timeout = 2000, .data = data };
    return ioctl(fd, USBDEVFS_BULK, &b);
}

/* One bulk-only-transport command with no data stage, then its status (which may never come). */
static int command(int fd, unsigned in, unsigned out, unsigned tag, const unsigned char *cdb) {
    unsigned char cbw[31] = { 'U', 'S', 'B', 'C' }, csw[13];
    memcpy(cbw + 4, &tag, 4);    /* little-endian ARM; the device echoes it back */
    cbw[14] = 6;                 /* LUN 0, command block length 6 */
    memcpy(cbw + 15, cdb, 6);
    if (bulk(fd, out, cbw, sizeof cbw) != (int)sizeof cbw) return -1;
    bulk(fd, in, csw, sizeof csw);
    return 0;
}

int main(int argc, char **argv) {
    static const unsigned char allow[6] = { 0x1e, 0, 0, 0, 0, 0 };
    static const unsigned char eject[6] = { 0x1b, 0, 0, 0, 0x02, 0 };
    struct usbdevfs_ioctl disc = { .ifno = 0, .ioctl_code = USBDEVFS_DISCONNECT, .data = NULL };
    unsigned in, out, ifno = 0; int fd;
    if (argc != 2) { fprintf(stderr, "usage: wcp-eject /sys/bus/usb/devices/<port>\n"); return 1; }
    if (find_endpoints(argv[1], &in, &out)) { fprintf(stderr, "wcp-eject: no bulk endpoints on %s\n", argv[1]); return 1; }
    if ((fd = open_usbfs(argv[1])) < 0) { fprintf(stderr, "wcp-eject: cannot open usbfs node: %s\n", strerror(errno)); return 1; }
    ioctl(fd, USBDEVFS_IOCTL, &disc);   /* detach usb-storage if it is bound; fails harmlessly if not */
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifno)) {
        fprintf(stderr, "wcp-eject: claim interface: %s\n", strerror(errno)); close(fd); return 1;
    }
    command(fd, in, out, 0x12345678, allow);
    if (command(fd, in, out, 0x12345679, eject)) {
        fprintf(stderr, "wcp-eject: eject command failed: %s\n", strerror(errno));
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &ifno); close(fd); return 1;
    }
    ioctl(fd, USBDEVFS_RELEASEINTERFACE, &ifno);
    close(fd);
    return 0;
}
