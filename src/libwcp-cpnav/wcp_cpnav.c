/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * libwcp-cpnav.so: wired CarPlay's route guidance and now playing for the car's cluster, preloaded into the stock
 * ipodservice (SW0317) by the /svp/bin/ipodservice wrapper (src/boot/ipodservice; docs/how-it-works.md, "The car's
 * cluster"). Ported from the desay-aa add-on's libcpnav.so; wireless CarPlay's side is wcpd's (src/wcp/src/cluster.rs),
 * and both send the same datagrams.
 *
 * On this radio a cabled iPhone's iAP2 runs in ipodservice (libiAP2.so over /dev/ttyGS0), and its CarPlay profile never
 * declares route guidance or now playing, so the iPhone never sends them. This library adds them through functions
 * libiAP2 calls via its PLT (no binary patch). Every offset is SW0317's libiAP2.so.1.0.0 (BuildID 92c7dddf...):
 *   iAP2_OptionCpy (0x17008)          after the stock copy of a link's tables, on a CarPlay link (mode 1 at ctx+0x350)
 *                                     and while a program listens for the datagrams: sent += 5200 5203 (5000 5002),
 *                                     received += 5201 5202 5204 (5001) with our handler; the received callbacks of
 *                                     1D02 (identification accepted), 1D03 (rejected) and AA05 (authentication
 *                                     succeeded) wrapped. The identification lists the tables' IDs itself.
 *   link_PutPacketInSequence (0x18074) the identification (0x1D01) of such a link gets the RouteGuidanceDisplayComponent
 *                                     group (parameter 30) appended.
 *   Accessory_CancelIdentificationMessage (0x3db78)  a backstop: on a link still extended, the stock identification
 *                                     goes out again instead of a cancel.
 *   link_Close (0x171f8)              forgets the link.
 * Once the identification is accepted and authentication succeeded: StartRouteGuidanceUpdates (0x5200), then
 * StartNowPlayingUpdates (0x5000), built as the stock senders build theirs.
 *
 * A rejection (1D03) puts the link back to its stock tables before the stock handler sends the identification again,
 * so the phone gets exactly the stock one. When it lists parameter 6, 7 or 30, or nothing (as wcpd decides), it is put
 * on these features: /storage/data/wcp/cluster-np.rejected when now playing was declared (route guidance alone from
 * the next connection), else cluster-nav.rejected (nothing from then on; the wrapper then runs ipodservice stock).
 * wcpd keeps the same two files for wireless CarPlay. Delete one to try again.
 *
 * The iPhone's 0x5201, 0x5202, 0x5204 and 0x5001 go unparsed, as datagrams, to /tmp/run/wcp/cluster.sock, or to
 * /tmp/run/aa/cpnav.sock when nobody listens there (an image merged with the desay-aa add-on):
 *   [kind u8][link u8][data]   kind 1 an iAP2 message (data from its length field on: len16 id16 params)
 *                              2 identified with route guidance; 3 link down; 4 0x5200 sent; 5 rejected: route
 *                              guidance off from now on; 6 0x5000 sent; 7 rejected with now playing declared: route
 *                              guidance only, from the next connection
 * The link is libiAP2's link number, 1 to 16 (wcpd's is 64). Nothing is declared while nobody listens on either.
 *
 * Anything unexpected leaves it a pure pass-through: not ipodservice, not SW0317's libiAP2 (its BuildID, and code and
 * table bytes, checked in memory), a missing symbol, WCP_CLUSTER or WCP_CLUSTER_WIRED other than 1, or
 * cluster-nav.rejected. iPod links (modes 2-4) are never touched.
 * Settings (environment, from the wrapper): WCP_CLUSTER, WCP_CLUSTER_WIRED, WCP_CLUSTER_NOWPLAYING (each 1 by
 * default); WCP_CPNAV_CAPTURE (tests only: every packet written to that file instead of sent; tests/cpnav).
 * Log: /storage/data/wcp/cpnav.log (capped by wcp-init): the link's steps, the first three of each message in hex, and
 * at the link's end how many went to the cluster.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

/* SW0317 libiAP2 layout */
#define CTX_MODE 0x350
#define CTX_RECV 0x28
#define CTX_SENT 0x2c
#define CTX_CBS 0x30
#define MODE_CARPLAY 1
#define CAP_SENT 74 /* (300 - 2) / 4 */
#define CAP_RECV 39 /* (160 - 2) / 4 */
#define CAP_CBS 30  /* 120 / 4 */
#define PAYLOAD 9   /* packet_Payload */
#define MAX_LINKS 16
#define RG_ID 0x2C  /* the RouteGuidanceDisplayComponent's id, as wcpd's */
static const uint8_t libiap2_build_id[20] = {0x92, 0xc7, 0xdd, 0xdf, 0x7c, 0x18, 0x98, 0x4c, 0xdd, 0xfd,
                                             0x0e, 0xcc, 0xf2, 0x88, 0x0d, 0xfc, 0x8e, 0x35, 0x02, 0x21};

#define SOCK_PATH "/tmp/run/wcp/cluster.sock"
#define SOCK_ADDON "/tmp/run/aa/cpnav.sock"
#define LOG_PATH "/storage/data/wcp/cpnav.log"
#define NAV_REJECTED "/storage/data/wcp/cluster-nav.rejected"
#define NP_REJECTED "/storage/data/wcp/cluster-np.rejected"
#define LOG_MAX (512 * 1024) /* a backstop; wcp-init caps it at WCP_LOG_CAP_KB */

typedef void (*cb_t)(int link, uint8_t *msg);
typedef int (*optcpy_t)(uint8_t *ctx);
typedef int (*putpkt_t)(uint8_t *ctx, uint8_t *buf, int flags);
typedef int (*link_fn_t)(int link);
typedef int (*identinfo_t)(int link, int arg);
typedef uint8_t *(*getctx_t)(int link);
typedef uint8_t *(*getsendbuf_t)(uint8_t *ctx);

static optcpy_t real_optcpy;
static putpkt_t real_put;
static link_fn_t real_cancel, real_close;
static identinfo_t real_identinfo;
static getctx_t real_getctx;
static getsendbuf_t real_getsendbuf;
static void **sendbuf_lock; /* libiAP2's global SVPMutex*, for the capture mode's unlock */
static void (*mutex_unlock)(void *);

static int on;
static int np_on = 1;
static const char *capture;
static int sock_fd = -1;

struct link {
    uint8_t *ctx;
    int extended, stock, accepted, auth, rg_sent, np, np_sent;
    uint16_t ns0, nr0;
    cb_t o1d02, o1d03, oaa05;
    unsigned rg, maneuvers, lanes, nowplaying; /* messages passed on */
};
static struct link links[MAX_LINKS + 1];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER, log_mu = PTHREAD_MUTEX_INITIALIZER;

static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void wr16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t rd16be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void wr16be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static void logf_(const char *fmt, ...) {
    struct stat st;
    struct timespec ts;
    va_list ap;
    FILE *f;
    pthread_mutex_lock(&log_mu);
    if ((stat(LOG_PATH, &st) == 0 && st.st_size > LOG_MAX) || !(f = fopen(LOG_PATH, "a"))) {
        pthread_mutex_unlock(&log_mu);
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(f, "[%ld.%02ld] [cpnav] ", (long)ts.tv_sec, ts.tv_nsec / 10000000L);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
    pthread_mutex_unlock(&log_mu);
}

static void log_hex(const char *what, int link, const uint8_t *p, size_t n) {
    char line[2 * 512 + 1];
    size_t k = n > 512 ? 512 : n, i;
    for (i = 0; i < k; i++) snprintf(line + 2 * i, 3, "%02x", p[i]);
    line[2 * k] = 0;
    logf_("link %d: %s [%u] %s%s", link, what, (unsigned)n, line, k < n ? "..." : "");
}

/* ---- the datagrams --------------------------------------------------------------------------------------------- */
static struct sockaddr_un addr_of(const char *path) {
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path, sizeof a.sun_path - 1);
    return a;
}

/* Does a program listen on this datagram socket? A file left by one that has gone does not count (as wcpd's). */
static int listening(const char *path) {
    struct sockaddr_un a = addr_of(path);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0), ok;
    if (fd < 0) return 0;
    ok = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd);
    return ok;
}
static const char *listener(void) { return listening(SOCK_PATH) ? SOCK_PATH : listening(SOCK_ADDON) ? SOCK_ADDON : NULL; }

/* Fire and forget, never blocking iAP2: to cluster.sock, else the add-on's socket; nobody listening drops it. */
static void notify(int kind, int link, const uint8_t *data, size_t n) {
    uint8_t buf[2 + 8192];
    struct sockaddr_un a;
    if (sock_fd < 0) return;
    if (n > sizeof buf - 2) n = sizeof buf - 2;
    buf[0] = (uint8_t)kind;
    buf[1] = (uint8_t)link;
    if (n) memcpy(buf + 2, data, n);
    a = addr_of(SOCK_PATH);
    if (sendto(sock_fd, buf, n + 2, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&a, sizeof a) >= 0) return;
    if (errno != ENOENT && errno != ECONNREFUSED) return;
    a = addr_of(SOCK_ADDON);
    sendto(sock_fd, buf, n + 2, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&a, sizeof a);
}

static struct link *link_of(int id) { return id >= 1 && id <= MAX_LINKS ? &links[id] : NULL; }

/* A link's tables: u16 count, then 4-byte entries (id u16, 0). */
static int table_find(const uint8_t *t, uint16_t id) {
    uint16_t n = rd16le(t), k;
    for (k = 0; k < n; k++)
        if (rd16le(t + 2 + 4 * k) == id) return k;
    return -1;
}

static void table_add(uint8_t *t, uint16_t id) {
    uint16_t n = rd16le(t);
    wr16le(t + 2 + 4 * n, id);
    wr16le(t + 4 + 4 * n, 0);
    wr16le(t, n + 1);
}

/* ---- StartRouteGuidanceUpdates (0x5200) and StartNowPlayingUpdates (0x5000), as wcpd's ------------------------- */
static size_t put_param(uint8_t *p, uint16_t id, const uint8_t *data, size_t n) {
    wr16be(p, (uint16_t)(4 + n));
    wr16be(p + 2, id);
    if (n) memcpy(p + 4, data, n);
    return 4 + n;
}

/* The message's bytes from 40 40 on; returns its length. */
static size_t build_start_rg(uint8_t *p) {
    uint8_t id[2] = {RG_ID >> 8, RG_ID & 0xff};
    size_t n = 0;
    uint16_t f;
    p[n++] = 0x40;
    p[n++] = 0x40;
    n += put_param(p + n, 0x5200, NULL, 0); /* its length is overwritten below */
    n += put_param(p + n, 0, id, 2);        /* RouteGuidanceDisplayComponentIdentifier */
    for (f = 1; f <= 4; f++)                /* SourceName, SourceSupportsRouteGuidance, SupportsExitInfo, TZ offset */
        n += put_param(p + n, f, NULL, 0);
    wr16be(p + 2, (uint16_t)n);
    return n;
}

static size_t build_start_np(uint8_t *p) {
    static const uint16_t item[4] = {0, 1, 6, 12};
    size_t n = 0, g;
    int i;
    p[n++] = 0x40;
    p[n++] = 0x40;
    n += put_param(p + n, 0x5000, NULL, 0); /* its length is overwritten below */
    /* MediaItemAttributes (0): PersistentIdentifier 0, Title 1, AlbumTitle 6, Artist 12, each a flag */
    g = n;
    n += 4;
    for (i = 0; i < 4; i++) n += put_param(p + n, item[i], NULL, 0);
    wr16be(p + g, (uint16_t)(n - g));
    wr16be(p + g + 2, 0);
    /* PlaybackAttributes (1): PlaybackStatus 0, PlaybackAppName 7 */
    g = n;
    n += 4;
    n += put_param(p + n, 0, NULL, 0);
    n += put_param(p + n, 7, NULL, 0);
    wr16be(p + g, (uint16_t)(n - g));
    wr16be(p + g + 2, 1);
    wr16be(p + 2, (uint16_t)n);
    return n;
}

static void write_capture(const char *what, const uint8_t *p, size_t n) {
    FILE *f = fopen(capture, "a");
    size_t i;
    if (!f) return;
    fprintf(f, "%s ", what);
    for (i = 0; i < n; i++) fprintf(f, "%02x", p[i]);
    fputc('\n', f);
    fclose(f);
}

static void send_start(int link, size_t (*build)(uint8_t *), const char *what) {
    uint8_t *ctx = real_getctx(link), *buf;
    size_t n;
    if (!ctx) return;
    buf = real_getsendbuf(ctx); /* takes the send buffer's lock; link_PutPacketInSequence frees it */
    n = build(buf + PAYLOAD);
    log_hex(what, link, buf + PAYLOAD, n);
    if (capture) {
        write_capture(rd16be(buf + PAYLOAD + 4) == 0x5200 ? "5200" : "5000", buf + PAYLOAD, n);
        if (sendbuf_lock && *sendbuf_lock && mutex_unlock) mutex_unlock(*sendbuf_lock);
        return;
    }
    real_put(ctx, buf, 0x40);
}

/* ---- the RouteGuidanceDisplayComponent group (parameter 30), LIVI's values as wcpd's -------------------------- */
static size_t rg_group(uint8_t *p) {
    static const char name[] = "Volkswagen";
    static const uint16_t maxes[7] = {128, 128, 128, 128, 50, 128, 50};
    uint8_t v[2] = {RG_ID >> 8, RG_ID & 0xff};
    size_t n = 4; /* its own length and id first */
    int i;
    n += put_param(p + n, 0, v, 2);
    n += put_param(p + n, 1, (const uint8_t *)name, sizeof name); /* NUL-terminated, as iAP2 strings */
    for (i = 0; i < 7; i++) {
        uint8_t m[2] = {(uint8_t)(maxes[i] >> 8), (uint8_t)maxes[i]};
        n += put_param(p + n, (uint16_t)(2 + i), m, 2);
    }
    wr16be(p, (uint16_t)n);
    wr16be(p + 2, 30);
    return n;
}

/* ---- back to stock ----------------------------------------------------------------------------------------------- */
static void go_stock(struct link *l, int id, const char *why, int blame) {
    const char *flag;
    int fd;
    if (!l->extended || l->stock) return;
    l->stock = 1;
    if (l->ctx) {
        wr16le(*(uint8_t **)(l->ctx + CTX_SENT), l->ns0);
        wr16le(*(uint8_t **)(l->ctx + CTX_RECV), l->nr0);
    }
    if (!blame) {
        logf_("link %d: %s; back to the stock identification on this link (not put on route guidance)", id, why);
        return;
    }
    /* route guidance alone was accepted in the car: with now playing declared, now playing takes the blame */
    flag = l->np ? NP_REJECTED : NAV_REJECTED;
    if ((fd = open(flag, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) >= 0) {
        dprintf(fd, "wired: %s\n", why);
        fsync(fd);
        close(fd);
    }
    if (l->np)
        logf_("link %d: %s; back to the stock identification (route guidance without now playing from the next "
              "connection: %s)", id, why, NP_REJECTED);
    else
        logf_("link %d: %s; back to the stock identification (no more tries: %s)", id, why, NAV_REJECTED);
    notify(l->np ? 7 : 5, id, NULL, 0);
}

/* True when an IdentificationRejected (msg from its length field on) is put on these features: it lists parameter 6,
 * 7 or 30, or nothing (wcpd's rule, src/wcp/src/cluster.rs blames_features). */
static int blames_features(const uint8_t *msg) {
    size_t end = rd16be(msg), i = 4;
    int any = 0;
    end = end >= 6 ? end - 2 : 4;
    while (i + 4 <= end) {
        uint16_t pl = rd16be(msg + i), pid = rd16be(msg + i + 2);
        if (pl < 4 || i + pl > end) break;
        any = 1;
        if (pid == 6 || pid == 7 || pid == 30) return 1;
        i += pl;
    }
    return !any;
}

/* ---- received-message callbacks ---------------------------------------------------------------------------------- */
static void maybe_start(struct link *l, int id) {
    if (l->extended && !l->stock && l->accepted && l->auth && !l->rg_sent) {
        l->rg_sent = 1;
        send_start(id, build_start_rg, "sent 0x5200");
        notify(4, id, NULL, 0);
    }
    if (l->extended && !l->stock && l->rg_sent && l->np && !l->np_sent) {
        l->np_sent = 1;
        send_start(id, build_start_np, "sent 0x5000");
        notify(6, id, NULL, 0);
    }
}

static void w_1d02(int id, uint8_t *msg) {
    struct link *l = link_of(id);
    cb_t o = l ? l->o1d02 : NULL;
    if (o) o(id, msg);
    if (!l) return;
    pthread_mutex_lock(&mu);
    l->accepted = 1;
    if (l->extended && !l->stock) {
        logf_("link %d: identification accepted, with route guidance%s", id, l->np ? " and now playing" : "");
        notify(2, id, NULL, 0);
    }
    maybe_start(l, id);
    pthread_mutex_unlock(&mu);
}

static void w_aa05(int id, uint8_t *msg) {
    struct link *l = link_of(id);
    cb_t o = l ? l->oaa05 : NULL;
    if (o) o(id, msg);
    if (!l) return;
    pthread_mutex_lock(&mu);
    l->auth = 1;
    maybe_start(l, id);
    pthread_mutex_unlock(&mu);
}

static void w_1d03(int id, uint8_t *msg) {
    struct link *l = link_of(id);
    cb_t o;
    if (l) {
        pthread_mutex_lock(&mu);
        if (l->extended && !l->stock) {
            log_hex("identification rejected (1D03)", id, msg, rd16be(msg) >= 2 ? rd16be(msg) - 2u : 0u);
            go_stock(l, id, "the iPhone rejected the identification", blames_features(msg));
        }
        pthread_mutex_unlock(&mu);
    }
    o = l ? l->o1d03 : NULL;
    if (o) o(id, msg); /* the stock handler: it sends the identification again, now stock */
}

static void on_rg(int id, uint8_t *msg) {
    uint16_t len = rd16be(msg), mid; /* the whole message's, from 40 40 */
    struct link *l = link_of(id);
    unsigned seen = 0;
    size_t n;
    if (len < 6 || len > 8192 + 2) return;
    n = len - 2u;
    mid = rd16be(msg + 2);
    pthread_mutex_lock(&mu);
    if (l) seen = ++*(mid == 0x5201 ? &l->rg : mid == 0x5202 ? &l->maneuvers : mid == 0x5204 ? &l->lanes : &l->nowplaying);
    pthread_mutex_unlock(&mu);
    if (seen && seen <= 3) {
        char what[24];
        snprintf(what, sizeof what, "received 0x%04x", mid);
        log_hex(what, id, msg, n);
    }
    notify(1, id, msg, n);
}

/* ---- the hooks --------------------------------------------------------------------------------------------------- */
EXPORT int iAP2_OptionCpy(uint8_t *ctx) {
    static const uint16_t rx[3] = {0x5201, 0x5202, 0x5204};
    uint8_t *sent, *recv;
    cb_t *cbs;
    uint16_t ns, nr;
    int r, id, i1d02, i1d03, iaa05, np, k;
    struct link *l;
    const char *to;
    if (!real_optcpy) real_optcpy = (optcpy_t)dlsym(RTLD_NEXT, "iAP2_OptionCpy");
    r = real_optcpy(ctx);
    if (!on || !ctx || *(uint32_t *)(ctx + CTX_MODE) != MODE_CARPLAY) return r;
    id = ctx[0];
    if (!(l = link_of(id))) return r;
    if (access(NAV_REJECTED, F_OK) == 0) { /* an iPhone rejected it since this service started */
        logf_("link %d: CarPlay; %s, so its identification stays stock", id, NAV_REJECTED);
        return r;
    }
    if (!(to = listener())) {
        logf_("link %d: CarPlay; nobody listens on %s or %s, so its identification stays stock", id, SOCK_PATH, SOCK_ADDON);
        return r;
    }
    pthread_mutex_lock(&mu);
    memset(l, 0, sizeof *l);
    l->ctx = ctx;
    sent = *(uint8_t **)(ctx + CTX_SENT);
    recv = *(uint8_t **)(ctx + CTX_RECV);
    cbs = *(cb_t **)(ctx + CTX_CBS);
    ns = rd16le(sent);
    nr = rd16le(recv);
    i1d02 = table_find(recv, 0x1D02);
    i1d03 = table_find(recv, 0x1D03);
    iaa05 = table_find(recv, 0xAA05);
    /* now playing too, unless switched off, rejected once, or the stock tables already have it */
    np = np_on && access(NP_REJECTED, F_OK) != 0 && table_find(sent, 0x5000) < 0 && table_find(recv, 0x5001) < 0;
    if (np && (ns + 4 > CAP_SENT || nr + 4 > CAP_RECV || nr + 4 > CAP_CBS)) np = 0;
    if (ns + 2 > CAP_SENT || nr + 3 > CAP_RECV || nr + 3 > CAP_CBS || i1d02 < 0 || i1d03 < 0 || iaa05 < 0 ||
        table_find(sent, 0x5200) >= 0 || table_find(recv, 0x5201) >= 0) {
        logf_("link %d: tables not as expected (sent %u, received %u); left stock", id, ns, nr);
        pthread_mutex_unlock(&mu);
        return r;
    }
    l->ns0 = ns;
    l->nr0 = nr;
    table_add(sent, 0x5200);
    table_add(sent, 0x5203);
    for (k = 0; k < 3; k++) {
        cbs[nr + k] = on_rg;
        table_add(recv, rx[k]);
    }
    if (np) {
        table_add(sent, 0x5000);
        table_add(sent, 0x5002);
        cbs[nr + 3] = on_rg; /* passed on like route guidance */
        table_add(recv, 0x5001);
        l->np = 1;
    }
    l->o1d02 = cbs[i1d02];
    cbs[i1d02] = w_1d02;
    l->o1d03 = cbs[i1d03];
    cbs[i1d03] = w_1d03;
    l->oaa05 = cbs[iaa05];
    cbs[iaa05] = w_aa05;
    l->extended = 1;
    logf_("link %d: CarPlay tables extended with route guidance%s (sent %u -> %u, received %u -> %u); to %s", id,
          np ? " and now playing" : "", ns, rd16le(sent), nr, rd16le(recv), to);
    pthread_mutex_unlock(&mu);
    return r;
}

EXPORT int link_PutPacketInSequence(uint8_t *ctx, uint8_t *buf, int flags) {
    if (!real_put) real_put = (putpkt_t)dlsym(RTLD_NEXT, "link_PutPacketInSequence");
    if ((on || capture) && ctx && buf) {
        uint8_t *p = buf + PAYLOAD;
        if (on && p[0] == 0x40 && p[1] == 0x40 && rd16be(p + 4) == 0x1D01) {
            struct link *l = link_of(ctx[0]);
            uint16_t len = rd16be(p + 2);
            int add;
            pthread_mutex_lock(&mu);
            add = l && l->extended && !l->stock && l->ctx == ctx;
            pthread_mutex_unlock(&mu);
            if (add && len >= 6 && len < 0x8000) {
                size_t g = rg_group(p + len); /* the send buffer is 64 KiB */
                wr16be(p + 2, (uint16_t)(len + g));
                logf_("link %d: identification %u -> %u bytes (RouteGuidanceDisplayComponent %#x)", ctx[0], len,
                      (unsigned)(len + g), RG_ID);
            }
        }
        if (capture) { /* tests only: every packet to the file, none to a link that is not running */
            char what[8];
            snprintf(what, sizeof what, "%04x", rd16be(p + 4));
            write_capture(what, p, rd16be(p + 2));
            if (sendbuf_lock && *sendbuf_lock && mutex_unlock) mutex_unlock(*sendbuf_lock);
            return 0;
        }
    }
    return real_put(ctx, buf, flags);
}

EXPORT int Accessory_CancelIdentificationMessage(int id) {
    struct link *l = link_of(id);
    if (!real_cancel) real_cancel = (link_fn_t)dlsym(RTLD_NEXT, "Accessory_CancelIdentificationMessage");
    if (on && l) {
        int ours;
        pthread_mutex_lock(&mu);
        ours = l->extended && !l->stock;
        if (ours) go_stock(l, id, "identification cancelled", 1);
        pthread_mutex_unlock(&mu);
        if (ours && real_identinfo) return real_identinfo(id, 0);
    }
    return real_cancel(id);
}

EXPORT int link_Close(int id) {
    struct link *l = link_of(id);
    if (!real_close) real_close = (link_fn_t)dlsym(RTLD_NEXT, "link_Close");
    if (on && l) {
        pthread_mutex_lock(&mu);
        if (l->extended) {
            logf_("link %d: closed; to the cluster: %u route guidance updates, %u maneuvers, %u lane guidance, %u now "
                  "playing", id, l->rg, l->maneuvers, l->lanes, l->nowplaying);
            notify(3, id, NULL, 0);
        }
        memset(l, 0, sizeof *l);
        pthread_mutex_unlock(&mu);
    }
    return real_close(id);
}

/* ---- the checks -------------------------------------------------------------------------------------------------- */
struct build_id_check {
    uintptr_t base;
    int ok;
};

static int build_id_of(struct dl_phdr_info *info, size_t size, void *data) {
    struct build_id_check *c = data;
    int i;
    (void)size;
    if (info->dlpi_addr != c->base) return 0;
    for (i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        const uint8_t *p, *end;
        if (ph->p_type != PT_NOTE) continue;
        p = (const uint8_t *)(info->dlpi_addr + ph->p_vaddr);
        end = p + ph->p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *nh = (const ElfW(Nhdr) *)p;
            const uint8_t *name = p + sizeof *nh, *desc = name + ((nh->n_namesz + 3u) & ~3u);
            if (desc + nh->n_descsz > end) break;
            if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 && !memcmp(name, "GNU", 4) &&
                nh->n_descsz == sizeof libiap2_build_id && !memcmp(desc, libiap2_build_id, sizeof libiap2_build_id))
                c->ok = 1;
            p = desc + ((nh->n_descsz + 3u) & ~3u);
        }
    }
    return 1;
}

static int is_0317(void) {
    /* iAP2_OptionCpy's first instruction (ldr r2, [r0, #0x350]) and the stock CarPlay sent table at 0x44d28 (18
       entries, 1D01 first), which every offset here depends on, and the library's BuildID */
    static const uint8_t code[4] = {0x50, 0x23, 0x90, 0xe5};
    static const uint8_t table[6] = {0x12, 0x00, 0x01, 0x1d, 0x00, 0x00};
    struct build_id_check c;
    const uint8_t *base;
    Dl_info di;
    if (!dladdr((void *)real_optcpy, &di) || !di.dli_fbase) return 0;
    base = (const uint8_t *)di.dli_fbase;
    if ((const uint8_t *)real_optcpy != base + 0x17008 || memcmp(base + 0x17008, code, 4) ||
        memcmp(base + 0x44d28, table, 6))
        return 0;
    c.base = (uintptr_t)base;
    c.ok = 0;
    dl_iterate_phdr(build_id_of, &c);
    return c.ok;
}

/* A setting from the wrapper: on unless set to something other than 1, as the scripts' ${X:-1} = 1. */
static int setting_on(const char *name) {
    const char *v = getenv(name);
    return !v || !*v || !strcmp(v, "1");
}

__attribute__((constructor)) static void init(void) {
    char exe[256];
    const char *base;
    ssize_t n;
    capture = getenv("WCP_CPNAV_CAPTURE");
    if (capture && !*capture) capture = NULL;
    unsetenv("LD_PRELOAD"); /* ipodservice runs system(): its children must not get us */
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    base = strrchr(exe, '/');
    base = base ? base + 1 : exe;
    /* /svp/bin/ipodservice is our wrapper, which runs the stock program as /svp/wcp/stock/ipodservice */
    if (!capture && strcmp(base, "ipodservice") != 0) return;
    np_on = setting_on("WCP_CLUSTER_NOWPLAYING");
    real_optcpy = (optcpy_t)dlsym(RTLD_NEXT, "iAP2_OptionCpy");
    real_put = (putpkt_t)dlsym(RTLD_NEXT, "link_PutPacketInSequence");
    real_cancel = (link_fn_t)dlsym(RTLD_NEXT, "Accessory_CancelIdentificationMessage");
    real_close = (link_fn_t)dlsym(RTLD_NEXT, "link_Close");
    real_identinfo = (identinfo_t)dlsym(RTLD_NEXT, "Accessory_IdentificationInformationMessage");
    real_getctx = (getctx_t)dlsym(RTLD_NEXT, "link_GetContext");
    real_getsendbuf = (getsendbuf_t)dlsym(RTLD_NEXT, "link_GetSendBuf");
    sendbuf_lock = (void **)dlsym(RTLD_NEXT, "sendBuff_lock");
    mutex_unlock = (void (*)(void *))dlsym(RTLD_NEXT, "SVPMutex_Unlock"); /* what link_PutPacketInSequence calls */
    if (!setting_on("WCP_CLUSTER") || !setting_on("WCP_CLUSTER_WIRED")) {
        logf_("off (WCP_CLUSTER=%s, WCP_CLUSTER_WIRED=%s)", getenv("WCP_CLUSTER") ? getenv("WCP_CLUSTER") : "",
              getenv("WCP_CLUSTER_WIRED") ? getenv("WCP_CLUSTER_WIRED") : "");
        return;
    }
    if (access(NAV_REJECTED, F_OK) == 0) {
        logf_("off: %s (an iPhone rejected route guidance; delete it to try again)", NAV_REJECTED);
        return;
    }
    if (!real_optcpy || !real_put || !real_cancel || !real_close || !real_identinfo || !real_getctx ||
        !real_getsendbuf) {
        logf_("off: a libiAP2 symbol is missing");
        return;
    }
    if (!is_0317()) {
        logf_("off: not the SW0317 libiAP2 this was written for");
        return;
    }
    if ((sock_fd = socket(AF_UNIX, SOCK_DGRAM, 0)) >= 0) fcntl(sock_fd, F_SETFD, FD_CLOEXEC);
    on = 1;
    logf_("on in %s (pid %d): route guidance component %#x; now playing: %s; datagrams to %s, else %s", base,
          (int)getpid(), RG_ID,
          !np_on ? "off (WCP_CLUSTER_NOWPLAYING)" : access(NP_REJECTED, F_OK) == 0 ? "off (" NP_REJECTED ")" : "on",
          SOCK_PATH, SOCK_ADDON);
}
