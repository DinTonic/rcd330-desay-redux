/*
 * rtw-efuse-get: send one read-only eFuse command to a Realtek out-of-tree driver built with factory test
 * mode (CONFIG_MP_INCLUDED), the way Realtek's rtwpriv does: the command text goes in through
 * SIOCDEVPRIVATE and the driver writes its answer back into the same buffer (at most 4096 bytes).
 * Standard iwpriv cannot reach these commands.
 *
 *   rtw-efuse-get wlan0 realmap      ->  "efuse_get realmap"
 *
 * Only efuse_get is ever sent; there is deliberately no way to send efuse_set (eFuse writes are permanent).
 */
#include <linux/sockios.h>
#include <linux/wireless.h> /* brings linux/if.h (struct ifreq); net/if.h would clash with it */
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv) {
    static char buf[4096];
    struct iw_point p; struct ifreq ifr; int fd, i;
    if (argc != 3 || strchr(argv[2], ' ')) {
        fprintf(stderr, "usage: rtw-efuse-get IFACE ARG   (sends \"efuse_get ARG\"; ARG has no spaces)\n");
        return 2;
    }
    snprintf(buf, sizeof buf, "efuse_get %s", argv[2]);
    memset(&p, 0, sizeof p); p.pointer = buf; p.length = (unsigned short)(strlen(buf) + 1);
    memset(&ifr, 0, sizeof ifr); snprintf(ifr.ifr_name, IFNAMSIZ, "%s", argv[1]); ifr.ifr_data = (void *)&p;
    if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) { perror("socket"); return 1; }
    if (ioctl(fd, SIOCDEVPRIVATE, &ifr) < 0) { perror("ioctl SIOCDEVPRIVATE"); close(fd); return 1; }
    close(fd);
    buf[sizeof buf - 1] = 0;
    for (i = 0; buf[i]; i++) if (buf[i] != '\r') putchar(buf[i]);
    if (i && buf[i - 1] != '\n') putchar('\n');
    return 0;
}
