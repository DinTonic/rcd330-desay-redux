/* SPDX-License-Identifier: GPL-3.0-or-later
 * Runs the radio's own SW0317 libiAP2 (no iPhone, no link) far enough to check libwcp-cpnav.so: a CarPlay link's
 * tables and identification, StartRouteGuidanceUpdates and StartNowPlayingUpdates once the identification is accepted
 * and authentication succeeded, route guidance and now playing passed on as datagrams, the rejection path, and an iPod
 * link left alone. tests/cpnav/run.sh runs it with the firmware's own loader and libraries. Prints lines for
 * tests/cpnav/check.py. Tests only; never in the image.
 *
 *   harness all SOCKET     SOCKET: the datagram socket to listen on, or "none"
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

extern void *link_BindDevice(int idx, void *opt);
extern int Accessory_IdentificationInformationMessage(int link, int x);
extern int MsgTab_IndexOfCbk(void *table, unsigned short id);
extern void *sendBuff_lock, *putInSeq_lock, *IOwrite_lock, *R1_lock_1;
extern void *SVPMutex_Create(void);
extern void link_InitContextArray(void);

typedef void (*cb_t)(int link, uint8_t *msg);

/* What ipodservice gives libiAP2 (it imports these). Strings as ipod_config.xml has them; a made-up serial. */
void SVP_iAP_GetIpodInfo(char *info) {
    strcpy(info, "Volkswagen");
    strcpy(info + 200, "TR8257/71");
    strcpy(info + 400, "Desay SV Automotive");
    strcpy(info + 600, "TEST00000000");
    strcpy(info + 800, "1.0.0");
    strcpy(info + 1000, "1.0.0");
    strcpy(info + 1400, "en");
}
int SVP_iAP_ConnectCB(int a, int b, int c, int d) { (void)a; (void)b; (void)c; (void)d; return 0; }
int phone_cb(void *p) __asm__("_Z19SVP_iAP_PhonecallCBP15iPodPhoneCall_t");
int phone_cb(void *p) { (void)p; return 0; }
int comm_cb(void *p) __asm__("_Z23SVP_iAP_CommunicationCBP19iPodCommunication_t");
int comm_cb(void *p) { (void)p; return 0; }

static void mark(const char *step) {
    FILE *f = fopen(getenv("WCP_CPNAV_CAPTURE"), "a");
    if (f) {
        fprintf(f, "step %s\n", step);
        fclose(f);
    }
    printf("step %s\n", step);
}

static uint8_t *bind_link(int idx, int mode) {
    uint8_t *opt = calloc(1, 0x524);
    *(uint32_t *)(opt + 0x318) = (uint32_t)mode;
    uint8_t *ctx = link_BindDevice(idx, opt);
    free(opt);
    return ctx;
}

static void dump_table(const char *what, int link, const uint8_t *t) {
    unsigned n = (unsigned)(t[0] | t[1] << 8);
    printf("%s %d", what, link);
    for (unsigned k = 0; k < n; k++) printf(" %04x", (unsigned)(t[2 + 4 * k] | t[3 + 4 * k] << 8));
    printf("\n");
}

static void deliver(uint8_t *ctx, uint16_t id, const uint8_t *params, size_t n) {
    uint8_t msg[256];
    size_t len = 6 + n;
    msg[0] = 0x40; msg[1] = 0x40; msg[2] = (uint8_t)(len >> 8); msg[3] = (uint8_t)len;
    msg[4] = (uint8_t)(id >> 8); msg[5] = (uint8_t)id;
    memcpy(msg + 6, params, n);
    uint8_t *recv = *(uint8_t **)(ctx + 0x28);
    cb_t *cbs = *(cb_t **)(ctx + 0x30);
    int i = MsgTab_IndexOfCbk(recv, id);
    printf("deliver %04x index %d\n", id, i);
    fflush(stdout);
    if (i >= 0) cbs[i](ctx[0], msg + 2);
}

static void drain(int s) {
    uint8_t d[512];
    for (int k = 0; s >= 0 && k < 8; k++) {
        ssize_t n = recv(s, d, sizeof d, 0);
        if (n <= 0) break;
        printf("datagram kind %d link %d [%d]", d[0], d[1], (int)n - 2);
        for (ssize_t i = 2; i < n; i++) printf("%s%02x", i == 2 ? " " : "", d[i]);
        printf("\n");
    }
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "all", *sock = argc > 2 ? argv[2] : "/tmp/run/wcp/cluster.sock";
    int s = -1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* what link_Connect does first (0x17614): the context array and the module's four mutexes */
    link_InitContextArray();
    void **locks[4] = {&sendBuff_lock, &putInSeq_lock, &IOwrite_lock, &R1_lock_1};
    for (int i = 0; i < 4; i++)
        if (!*locks[i]) *locks[i] = SVPMutex_Create();
    if (strcmp(sock, "none")) {
        struct sockaddr_un a = {.sun_family = AF_UNIX};
        struct timeval tv = {.tv_sec = 0, .tv_usec = 300000};
        s = socket(AF_UNIX, SOCK_DGRAM, 0);
        snprintf(a.sun_path, sizeof a.sun_path, "%s", sock);
        unlink(a.sun_path);
        printf("socket %s %s\n", sock, bind(s, (struct sockaddr *)&a, sizeof a) == 0 ? "bound" : "failed");
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    } else printf("socket none\n");

    /* link 1: CarPlay */
    uint8_t *c1 = bind_link(0, 1);
    dump_table("sent", 1, *(uint8_t **)(c1 + 0x2c));
    dump_table("recv", 1, *(uint8_t **)(c1 + 0x28));
    mark("identification 1");
    Accessory_IdentificationInformationMessage(1, 0);
    if (!strcmp(what, "all")) {
        mark("accepted 1");
        deliver(c1, 0x1D02, NULL, 0); /* identification accepted */
        mark("authenticated 1");
        deliver(c1, 0xAA05, NULL, 0); /* authentication succeeded */
        /* RouteGuidanceUpdate: state 1 (route set), distance remaining 12300 m */
        static const uint8_t rgu[] = {0x00, 0x05, 0x00, 0x01, 0x01, 0x00, 0x08, 0x00, 0x07, 0x00, 0x00, 0x30, 0x0C};
        deliver(c1, 0x5201, rgu, sizeof rgu);
        /* NowPlayingUpdate: MediaItemAttributes { Title "Song" } */
        static const uint8_t npu[] = {0x00, 0x0d, 0x00, 0x00, 0x00, 0x09, 0x00, 0x01, 'S', 'o', 'n', 'g', 0x00};
        deliver(c1, 0x5001, npu, sizeof npu);
        drain(s);
        /* link 2: CarPlay, and the iPhone rejects the identification, naming parameter 30 */
        uint8_t *c2 = bind_link(1, 1);
        mark("identification 2");
        Accessory_IdentificationInformationMessage(2, 0);
        static const uint8_t rej[] = {0x00, 0x04, 0x00, 0x1E};
        mark("rejected 2");
        deliver(c2, 0x1D03, rej, sizeof rej);
        dump_table("sent", 2, *(uint8_t **)(c2 + 0x2c));
        /* link 3: iPod only */
        uint8_t *c3 = bind_link(2, 2);
        dump_table("sent", 3, *(uint8_t **)(c3 + 0x2c));
        mark("identification 3");
        Accessory_IdentificationInformationMessage(3, 0);
        /* link 4: CarPlay again, after link 2's rejection */
        uint8_t *c4 = bind_link(3, 1);
        dump_table("sent", 4, *(uint8_t **)(c4 + 0x2c));
        dump_table("recv", 4, *(uint8_t **)(c4 + 0x28));
        mark("identification 4");
        Accessory_IdentificationInformationMessage(4, 0);
        /* link 5: CarPlay, rejected for a parameter of its own (16, not 6, 7 or 30): not put on route guidance */
        uint8_t *c5 = bind_link(4, 1);
        mark("identification 5");
        Accessory_IdentificationInformationMessage(5, 0);
        static const uint8_t rej5[] = {0x00, 0x04, 0x00, 0x10};
        mark("rejected 5");
        deliver(c5, 0x1D03, rej5, sizeof rej5);
        dump_table("sent", 5, *(uint8_t **)(c5 + 0x2c));
        drain(s);
    }
    printf("done\n");
    return 0;
}
