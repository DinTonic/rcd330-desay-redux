/*
 * vp-player: plays a CarPlay "video in car" item on the RCD330 (iOS 27 URL playback). Started by libwcp-carplay's video
 * receiver (src/libwcp-carplay/video_probe.c, WCP_VIDEO_PROBE=play), or by hand over SSH for tests.
 *
 *   vp-player fetch <url> [bytes]   Download the start of <url> through the iPhone's proxy and report what came back.
 *   vp-player play <url> [start-ms] Play <url>. Commands on stdin, one per line: "rate 0|1", "seek <ms>", "quit",
 *                                   "zoom" (as a double tap on the picture: fill the screen, or back).
 *                                   Status on stdout: "status prepared=0|1 playing=0|1 pos=<ms> dur=<ms>", "ended",
 *                                   "error net|media <text>". Diagnostics on stderr.
 *   vp-player mirror <fd>           Show a live H.264 stream (Annex B) read from <fd>: AirPlay screen mirroring, from
 *                                   wcp-mirror (src/mirror/wcp_mirror.c). Commands and status as for play; it ends
 *                                   ("ended") when the stream does. No network, no sound; the speed lock as for play.
 *
 * Network. The radio has no internet of its own; the iPhone offers an HTTPS CONNECT proxy through itself
 * (setProxyParameters, recorded on the car 2 December 2026): proxyUrl https://[<iPhone link-local IPv6>], proxyPort,
 * proxyPsk (32 bytes), proxyPskIdentity (16 bytes) and proxyAuthorization ("Basic ..."). The receiver writes these to
 * VP_PROXY_FILE (default /tmp/run/wcp/video-proxy). The proxy connection is TLS with that pre-shared key (mbedTLS, TLS 1.2 or 1.3,
 * whichever the iPhone picks), "CONNECT host:port" with the Proxy-Authorization header, then, for https media, a second
 * TLS session to the origin inside it, checked against VP_CA_FILE (default /tmp/vp-ca.pem; without it the origin's
 * certificate is not checked, and a warning is printed). Without a proxy file the origin is reached directly.
 * GStreamer gets the media from a relay on 127.0.0.1 (souphttpsrc), which forwards each request, Range included, and
 * follows redirects itself.
 *
 * Video. GStreamer 1.2.4 from the radio, loaded with dlopen (no headers needed): by default
 *   souphttpsrc ! qtdemux ! h264parse ! ducatih264dec (IVA-HD) ! vpe ! waylandsink (Desay's, which makes its own ILM
 *   surface; ilm.conf puts video surfaces, id 20000000 + pid, on layer 2000 with CarPlay's video). An HLS playlist
 *   (.m3u8) is read here and its segments relayed as one stream, into tsdemux or qtdemux (see "HLS" below).
 * Speed lock: no video while the car moves (see "speed lock" below; -DVP_SPEED_LOCK=0 leaves it out).
 * VP_PIPELINE overrides it (%s is the media URL), so it can be changed on the radio without a rebuild. Once playing,
 * the surface is moved to the top of its layer (VP_RAISE=0 turns that off). Sound goes to ALSA "default", and the
 * radio is switched to the CarPlay media source through carplayservice (audio_source).
 */
#include <arpa/inet.h>
#include <dlfcn.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <math.h>
#include <ucontext.h>
#include <unistd.h>
#include <spawn.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/debug.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

/* ------------------------------------------------------------------ logging */
static struct timespec t0;
static void say(const char *fmt, ...) {
    struct timespec t; va_list ap; char b[600];
    static int quiet = -1;
    if (quiet < 0) quiet = getenv("VP_QUIET") && strcmp(getenv("VP_QUIET"), "0");
    if (quiet) return;
    clock_gettime(CLOCK_MONOTONIC, &t);
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    fprintf(stderr, "[vp %ld.%03ld] %s\n", (long)(t.tv_sec - t0.tv_sec) - (t.tv_nsec < t0.tv_nsec),
            ((t.tv_nsec - t0.tv_nsec + 1000000000L) % 1000000000L) / 1000000L, b);
}
#define NOTE_WHO "vp"
/* A few key lines also go to VP_INFO_FILE (default /tmp/vp-info.log, RAM, appended): the player's log on /storage is
 * capped, and a run's first lines were lost under its TLS lines (car, 15 December 2026). */
static void note(const char *fmt, ...) {
    va_list ap; FILE *f; const char *path = getenv("VP_INFO_FILE");
    if (!(f = fopen(path && *path ? path : "/tmp/vp-info.log", "a"))) return;
    fprintf(f, "[%s %ld] ", NOTE_WHO, (long)time(NULL));
    va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}
static const char *tls_err(int r) { static __thread char b[160]; mbedtls_strerror(r, b, sizeof b); return b; }

/* ------------------------------------------------------------------ proxy settings */
static struct {
    int on; char host[80]; int port; unsigned scope; unsigned char psk[64], id[64]; size_t psk_len, id_len; char auth[400];
} proxy;

static int unhex(const char *s, unsigned char *o, size_t max) {
    size_t n = 0; unsigned v;
    while (s[0] && s[1] && n < max) { if (sscanf(s, "%2x", &v) != 1) return -1; o[n++] = (unsigned char)v; s += 2; }
    return (int)n;
}
static int load_proxy_quiet;   /* set while proxy_renewed() polls the file */
static void load_proxy(void) {
    const char *path = getenv("VP_PROXY_FILE"); FILE *f; char line[512];
    if (!path) path = "/tmp/run/wcp/video-proxy";
    if (!(f = fopen(path, "r"))) { if (!load_proxy_quiet) say("no proxy file %s: connecting directly", path); return; }
    while (fgets(line, sizeof line, f)) {
        char *v = strchr(line, '='); int n;
        if (!v) continue;
        *v++ = 0; v[strcspn(v, "\r\n")] = 0;
        if (!strcmp(line, "host")) snprintf(proxy.host, sizeof proxy.host, "%s", v);
        else if (!strcmp(line, "port")) proxy.port = atoi(v);
        else if (!strcmp(line, "scope")) proxy.scope = (unsigned)strtoul(v, NULL, 10) ? (unsigned)strtoul(v, NULL, 10) : if_nametoindex(v);
        else if (!strcmp(line, "psk") && (n = unhex(v, proxy.psk, sizeof proxy.psk)) > 0) proxy.psk_len = (size_t)n;
        else if (!strcmp(line, "identity") && (n = unhex(v, proxy.id, sizeof proxy.id)) > 0) proxy.id_len = (size_t)n;
        else if (!strcmp(line, "auth")) snprintf(proxy.auth, sizeof proxy.auth, "%s", v);
    }
    fclose(f);
    proxy.on = proxy.host[0] && proxy.port > 0 && proxy.psk_len && proxy.id_len;
    if (!load_proxy_quiet) say(proxy.on ? "proxy [%s%%%u]:%d, key %u bytes, identity %u bytes%s" : "proxy file incomplete; connecting directly",
        proxy.host, proxy.scope, proxy.port, (unsigned)proxy.psk_len, (unsigned)proxy.id_len, proxy.auth[0] ? ", with login" : "");
}

/* After a refused connection: waits up to VP_PROXY_WAIT_MS (default 20000) for the receiver to write different proxy
 * details (a new CarPlay session) and loads them. 1 if they changed. One thread at a time; the others then see the
 * new port at once. */
static int proxy_renewed(int failed_port) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    const char *w = getenv("VP_PROXY_WAIT_MS"); long wait_ms = w ? atol(w) : 20000, t; int port, changed = 0;
    unsigned char psk[sizeof proxy.psk];
    pthread_mutex_lock(&lock);
    if (proxy.port != failed_port) { pthread_mutex_unlock(&lock); return 1; }   /* another thread already renewed it */
    port = proxy.port; memcpy(psk, proxy.psk, sizeof psk);
    say("proxy: waiting up to %ld ms for new details from the iPhone", wait_ms);
    for (t = 0; t <= wait_ms && !changed; t += 250) {
        load_proxy_quiet = 1; load_proxy(); load_proxy_quiet = 0;
        changed = proxy.on && (proxy.port != port || memcmp(psk, proxy.psk, sizeof psk));
        if (!changed) usleep(250000);
    }
    if (changed) say("proxy: new details after %ld ms: [%s%%%u]:%d", t, proxy.host, proxy.scope, proxy.port);
    else say("proxy: no new details");
    pthread_mutex_unlock(&lock);
    return changed;
}

/* ------------------------------------------------------------------ TLS */
static mbedtls_ctr_drbg_context drbg;

/* Randomness from /dev/urandom (mbedtls_user_config.h says why). It never blocks. */
static int urandom_fd = -1;
static int urandom(void *ctx, unsigned char *out, size_t n) {
    (void)ctx;
    if (urandom_fd < 0 && (urandom_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC)) < 0) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    while (n) {
        ssize_t r = read(urandom_fd, out, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        out += r; n -= (size_t)r;
    }
    return 0;
}
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *ctx, uint8_t *out, size_t size,
                                             size_t *len) {
    (void)ctx;
    if (urandom(NULL, out, size)) return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *len = size;
    return PSA_SUCCESS;
}
static mbedtls_ssl_config web_conf;
extern psa_algorithm_t vp_external_psk_hash;   /* scripts/build_video_player.sh patches mbedTLS to read this */
/* The iPhone's proxy. Car runs, 2 December 2026: TLS 1.2 is refused (alert 70, protocol_version); TLS 1.3 with the raw
 * key and SHA-256 is refused at the ClientHello (alert 51, decrypt_error: the PSK binder does not verify). So the key is
 * used another way. Tried in turn, each on a new connection, until one works:
 *   0 RFC 9258 imported PSK, SHA-256  1 raw key, SHA-384  2 imported PSK, SHA-384  3 raw key, SHA-256  4 TLS 1.2 suites */
static const struct { const char *name; int imported, sha384, tls12; } psk_variants[] = {
    { "TLS 1.3, imported PSK (RFC 9258), SHA-256", 1, 0, 0 }, { "TLS 1.3, raw key, SHA-384", 0, 1, 0 },
    { "TLS 1.3, imported PSK (RFC 9258), SHA-384", 1, 1, 0 }, { "TLS 1.3, raw key, SHA-256", 0, 0, 0 },
    { "TLS 1.2, PSK suites", 0, 0, 1 } };
#define PSK_VARIANTS ((int)(sizeof psk_variants / sizeof psk_variants[0]))
static int psk_good = -1;   /* the variant that worked */
/* Car run, 2 December 2026: variant 1 worked (TLS_AES_256_GCM_SHA384, CONNECT answered 200), so it goes first. */
static const int psk_order[PSK_VARIANTS] = { 1, 0, 2, 3, 4 };
static const int tls13_sha256_suites[] = { MBEDTLS_TLS1_3_AES_128_GCM_SHA256, MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256, 0 };
static const int tls13_sha384_suites[] = { MBEDTLS_TLS1_3_AES_256_GCM_SHA384, 0 };
/* First car run: the iPhone answered the default ClientHello (TLS 1.2 and 1.3, every suite) with a fatal alert. The PSK
 * suites the iPhone's own servers use include 0x00AE, TLS_PSK_WITH_AES_128_CBC_SHA256 (MHI2Q, iOS 26.1 decompile). */
static const int psk12_suites[] = {
    MBEDTLS_TLS_PSK_WITH_AES_128_GCM_SHA256, MBEDTLS_TLS_PSK_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_PSK_WITH_AES_128_CBC_SHA256, MBEDTLS_TLS_PSK_WITH_AES_256_CBC_SHA384,
    MBEDTLS_TLS_PSK_WITH_CHACHA20_POLY1305_SHA256, MBEDTLS_TLS_PSK_WITH_AES_128_CBC_SHA,
    MBEDTLS_TLS_PSK_WITH_AES_256_CBC_SHA, 0 };
/* mbedTLS's own account of the handshake (level 2): alerts, versions and suites; VP_TLS_DEBUG=<1-4> prints everything. */
static int tls_debug_all;
static void tls_dbg(void *ctx, int level, const char *file, int line, const char *str) {
    (void)ctx; (void)file; (void)line;
    if (tls_debug_all || strstr(str, "alert") || strstr(str, "ciphersuite") || strstr(str, "version") ||
        strstr(str, "psk") || strstr(str, "PSK") || strstr(str, "selected") || strstr(str, "bad"))
        say("tls(%d): %.*s", level, (int)strcspn(str, "\n"), str);
}
/* RFC 9258: ImportedIdentity {external_identity<1..2^16-1>, context<0..2^16-1>, target_protocol, target_kdf};
 * ipskx = HKDF-Expand-Label(HKDF-Extract(0, epsk), "derived psk", Hash(ImportedIdentity), L). The identity sent is the
 * serialised ImportedIdentity. */
static int psk_import(int sha384, unsigned char *key, size_t *key_len, unsigned char *ident, size_t *ident_len) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(sha384 ? MBEDTLS_MD_SHA384 : MBEDTLS_MD_SHA256);
    size_t L = sha384 ? 48 : 32, n = 0; unsigned char h[64], prk[64], info[2 + 1 + 64 + 1 + 64];
    static const char label[] = "tls13 derived psk";
    if (!md) return -1;
    ident[n++] = (unsigned char)(proxy.id_len >> 8); ident[n++] = (unsigned char)proxy.id_len;
    memcpy(ident + n, proxy.id, proxy.id_len); n += proxy.id_len;
    ident[n++] = 0; ident[n++] = 0;               /* context: empty */
    ident[n++] = 0x03; ident[n++] = 0x04;         /* target_protocol: TLS 1.3 */
    ident[n++] = 0x00; ident[n++] = sha384 ? 0x02 : 0x01;   /* target_kdf: HKDF_SHA256 or HKDF_SHA384 */
    *ident_len = n;
    if (mbedtls_md(md, ident, n, h)) return -1;
    if (mbedtls_hkdf_extract(md, NULL, 0, proxy.psk, proxy.psk_len, prk)) return -1;
    n = 0;
    info[n++] = (unsigned char)(L >> 8); info[n++] = (unsigned char)L;
    info[n++] = (unsigned char)(sizeof label - 1); memcpy(info + n, label, sizeof label - 1); n += sizeof label - 1;
    info[n++] = (unsigned char)L; memcpy(info + n, h, L); n += L;
    if (mbedtls_hkdf_expand(md, prk, L, info, n, key, L)) return -1;
    *key_len = L;
    return 0;
}
/* A TLS configuration for one way of using the iPhone's key; NULL on failure. */
static mbedtls_ssl_config *psk_conf_new(int v) {
    mbedtls_ssl_config *c = calloc(1, sizeof *c); unsigned char key[64], ident[80]; size_t kl = proxy.psk_len, il = proxy.id_len;
    const unsigned char *k = proxy.psk, *id = proxy.id; int r;
    if (!c) return NULL;
    mbedtls_ssl_config_init(c);
    mbedtls_ssl_config_defaults(c, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_rng(c, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_conf_authmode(c, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_dbg(c, tls_dbg, NULL);
    if (psk_variants[v].tls12) {
        mbedtls_ssl_conf_min_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_max_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_ciphersuites(c, psk12_suites);
    } else {
        mbedtls_ssl_conf_min_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);
        mbedtls_ssl_conf_max_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);
        mbedtls_ssl_conf_tls13_key_exchange_modes(c, MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_PSK_ALL);
        mbedtls_ssl_conf_ciphersuites(c, psk_variants[v].sha384 ? tls13_sha384_suites : tls13_sha256_suites);
    }
    if (psk_variants[v].imported) {
        if (psk_import(psk_variants[v].sha384, key, &kl, ident, &il)) { say("proxy: key import failed"); goto fail; }
        k = key; id = ident;
    }
    if ((r = mbedtls_ssl_conf_psk(c, k, kl, id, il))) { say("proxy: key not accepted by mbedTLS: %s", tls_err(r)); goto fail; }
    memset(key, 0, sizeof key);
    return c;
fail:
    mbedtls_ssl_config_free(c); free(c);
    return NULL;
}
static mbedtls_x509_crt cas;
static int tls_ready;

/* The radio's clock is not set (it read 1 January 2017 on the car), so certificate dates cannot be judged: only the
 * time checks are dropped. The chain to a trusted CA, the signatures and the host name are still verified. */
static int verify_cb(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    (void)ctx; (void)crt;
    if (*flags & (MBEDTLS_X509_BADCERT_FUTURE | MBEDTLS_X509_BADCERT_EXPIRED)) {
        static int told;
        if (!told++) say("TLS: certificate dates not checked (the radio's clock is not set)");
        *flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_FUTURE | MBEDTLS_X509_BADCERT_EXPIRED |
                              MBEDTLS_X509_BADCRL_FUTURE | MBEDTLS_X509_BADCRL_EXPIRED);
    }
    if (*flags) {
        char b[256]; mbedtls_x509_crt_verify_info(b, sizeof b, "", *flags);
        say("TLS: certificate %d not trusted: %s", depth, b);
    }
    return 0;
}
static int tls_init(void) {
    const char *ca = getenv("VP_CA_FILE"); int r;
    /* A bundle copied to /tmp for a test wins over the image's (scripts/package.py). */
    if (!ca) ca = access("/tmp/vp-ca.pem", R_OK) == 0 ? "/tmp/vp-ca.pem" : "/svp/wcp/ca.pem";
    say("TLS: starting the crypto library");
    if ((r = (int)psa_crypto_init()) != 0) { say("psa_crypto_init failed (%d)", r); return -1; }
    say("TLS: seeding the random generator");
    mbedtls_ctr_drbg_init(&drbg);
    if ((r = mbedtls_ctr_drbg_seed(&drbg, urandom, NULL, (const unsigned char *)"vp-player", 9))) {
        say("random seed failed: %s", tls_err(r)); return -1;
    }
    /* The iPhone's proxy: pre-shared key only, no certificates. */
    tls_debug_all = getenv("VP_TLS_DEBUG") != NULL;
    mbedtls_debug_set_threshold(tls_debug_all ? atoi(getenv("VP_TLS_DEBUG")) : 2);

    /* Web servers: certificates checked against the CA bundle when there is one. */
    mbedtls_ssl_config_init(&web_conf);
    mbedtls_ssl_config_defaults(&web_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_rng(&web_conf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_x509_crt_init(&cas);
    say("TLS: reading the CA bundle %s", ca);
    if ((r = mbedtls_x509_crt_parse_file(&cas, ca)) < 0) {
        say("WARNING: no CA bundle at %s (%s): web certificates are NOT checked", ca, tls_err(r));
        mbedtls_ssl_conf_authmode(&web_conf, MBEDTLS_SSL_VERIFY_NONE);
    } else {
        say("TLS: CA bundle read (%d certificate(s) skipped)", r);
        mbedtls_ssl_conf_ca_chain(&web_conf, &cas, NULL);
        mbedtls_ssl_conf_verify(&web_conf, verify_cb, NULL);
        mbedtls_ssl_conf_authmode(&web_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    }
    tls_ready = 1;
    return 0;
}

/* ------------------------------------------------------------------ connections: TCP, proxy TLS, CONNECT, web TLS */
typedef struct {
    int fd;
    int outer_on, inner_on;
    mbedtls_ssl_config *pconf;          /* the outer TLS's configuration (one per attempt) */
    mbedtls_ssl_context outer, inner;   /* outer: TLS-PSK to the iPhone; inner: TLS to the web server */
    unsigned char pend[4096]; size_t pend_off, pend_len;   /* bytes that came with the proxy's CONNECT answer */
} conn;

static int fd_send(void *c, const unsigned char *b, size_t n) {
    ssize_t w = send(((conn *)c)->fd, b, n, MSG_NOSIGNAL);
    return w >= 0 ? (int)w : (errno == EINTR ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED);
}
static int fd_recv(void *c, unsigned char *b, size_t n) {
    ssize_t r = recv(((conn *)c)->fd, b, n, 0);
    return r >= 0 ? (int)r : (errno == EINTR ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED);
}
static int ssl_read_retry(mbedtls_ssl_context *s, unsigned char *b, size_t n) {
    for (;;) {
        int r = mbedtls_ssl_read(s, b, n);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
        if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;   /* TLS 1.3 tickets after the handshake */
#endif
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        return r;
    }
}
static int ssl_write_all(mbedtls_ssl_context *s, const unsigned char *b, size_t n) {
    while (n) {
        int w = mbedtls_ssl_write(s, b, n);
        if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (w < 0) return w;
        b += w; n -= (size_t)w;
    }
    return 0;
}
static int outer_send(void *c, const unsigned char *b, size_t n) {
    int w = mbedtls_ssl_write(&((conn *)c)->outer, b, n);
    return w;
}
/* The connection's bytes: first any that arrived with the CONNECT answer (a server may speak first). */
static int outer_read(conn *c, unsigned char *b, size_t n) {
    if (c->pend_off < c->pend_len) {
        size_t k = c->pend_len - c->pend_off < n ? c->pend_len - c->pend_off : n;
        memcpy(b, c->pend + c->pend_off, k); c->pend_off += k;
        return (int)k;
    }
    return ssl_read_retry(&c->outer, b, n);
}
static int outer_recv(void *c, unsigned char *b, size_t n) { return outer_read((conn *)c, b, n); }

/* Reads and writes at the innermost layer. */
static int c_read(conn *c, void *b, size_t n) {
    if (c->inner_on) return ssl_read_retry(&c->inner, b, n);
    if (c->outer_on) return outer_read(c, b, n);
    { ssize_t r = recv(c->fd, b, n, 0); return r < 0 ? -1 : (int)r; }
}
static int c_write(conn *c, const void *b, size_t n) {
    if (c->inner_on) return ssl_write_all(&c->inner, b, n);
    if (c->outer_on) return ssl_write_all(&c->outer, b, n);
    while (n) { ssize_t w = send(c->fd, b, n, MSG_NOSIGNAL); if (w <= 0) return -1; b = (const char *)b + w; n -= (size_t)w; }
    return 0;
}
static void c_close(conn *c) {
    if (c->inner_on) { mbedtls_ssl_close_notify(&c->inner); mbedtls_ssl_free(&c->inner); }
    if (c->outer_on) { mbedtls_ssl_close_notify(&c->outer); mbedtls_ssl_free(&c->outer); }
    if (c->fd >= 0) close(c->fd);
    if (c->pconf) { mbedtls_ssl_config_free(c->pconf); free(c->pconf); }
    free(c);
}
static int handshake(mbedtls_ssl_context *s, const char *what) {
    int r;
    while ((r = mbedtls_ssl_handshake(s)) != 0) {
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        say("%s: TLS handshake failed: %s (-0x%04x)", what, tls_err(r), -r);
        return -1;
    }
    say("%s: %s, %s", what, mbedtls_ssl_get_version(s), mbedtls_ssl_get_ciphersuite(s));
    return 0;
}
/* connect() with a 10 s limit (the iPhone or a server that does not answer would otherwise take minutes). */
static int connect_within(int fd, const struct sockaddr *a, socklen_t al) {
    int fl = fcntl(fd, F_GETFL), r, err = 0; socklen_t el = sizeof err; struct pollfd p = { fd, POLLOUT, 0 };
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    r = connect(fd, a, al);
    if (r && errno == EINPROGRESS) {
        r = poll(&p, 1, 10000);
        if (r == 0) { errno = ETIMEDOUT; r = -1; }
        else if (r > 0) { getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el); r = err ? -1 : 0; if (err) errno = err; }
        else r = -1;
    }
    fcntl(fd, F_SETFL, fl);
    return r;
}
static int tcp_connect(const char *host, int port, unsigned scope) {
    struct sockaddr_in6 a6; struct sockaddr_in a4; int fd = -1, one = 1;
    struct timeval tv = { 20, 0 };
    memset(&a6, 0, sizeof a6); memset(&a4, 0, sizeof a4);
    if (inet_pton(AF_INET6, host, &a6.sin6_addr) == 1) {
        a6.sin6_family = AF_INET6; a6.sin6_port = htons((uint16_t)port); a6.sin6_scope_id = scope;
        fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            if (connect_within(fd, (struct sockaddr *)&a6, sizeof a6)) { close(fd); fd = -1; }
        }
    } else if (inet_pton(AF_INET, host, &a4.sin_addr) == 1) {
        a4.sin_family = AF_INET; a4.sin_port = htons((uint16_t)port);
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            if (connect_within(fd, (struct sockaddr *)&a4, sizeof a4)) { close(fd); fd = -1; }
        }
    } else {
        struct addrinfo hints, *res = NULL, *ai; char ps[8];
        memset(&hints, 0, sizeof hints); hints.ai_socktype = SOCK_STREAM; snprintf(ps, sizeof ps, "%d", port);
        if (getaddrinfo(host, ps, &hints, &res)) return -1;
        for (ai = res; ai; ai = ai->ai_next) {
            fd = socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) continue;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            if (!connect_within(fd, ai->ai_addr, ai->ai_addrlen)) break;
            close(fd); fd = -1;
        }
        freeaddrinfo(res);
    }
    if (fd >= 0) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}
/* Reads an HTTP header block (up to the blank line) into b; returns its length, or -1. Extra bytes go to *extra. */
static int read_head(conn *c, char *b, size_t max, size_t *got) {
    size_t n = 0;
    while (n < max - 1) {
        int r = c_read(c, b + n, max - 1 - n); char *e;
        if (r <= 0) return -1;
        n += (size_t)r; b[n] = 0;
        if ((e = strstr(b, "\r\n\r\n"))) { *got = n; return (int)(e + 4 - b); }
    }
    return -1;
}
/* Opens a connection that delivers bytes from host:port (https if tls). */
static conn *open_origin(const char *host, int port, int tls) {
    conn *c = calloc(1, sizeof *c); int r;
    if (!c) return NULL;
    c->fd = -1;
    if (proxy.on) {
        char req[700], head[4096]; size_t got; int hl, v, ok = 0; const char *want = getenv("VP_PROXY_TLS");
        int only = psk_good >= 0 ? psk_good : want ? atoi(want) : -1, i;
        if (only >= PSK_VARIANTS) only = -1;
        for (i = 0; i < (only >= 0 ? 1 : PSK_VARIANTS) && !ok; i++) {
            v = only >= 0 ? only : psk_order[i];
            if (c->outer_on) { mbedtls_ssl_free(&c->outer); c->outer_on = 0; }
            if (c->pconf) { mbedtls_ssl_config_free(c->pconf); free(c->pconf); c->pconf = NULL; }
            if (c->fd >= 0) { close(c->fd); c->fd = -1; }
            if (!(c->pconf = psk_conf_new(v))) continue;
            say("proxy: connecting to [%s%%%u]:%d", proxy.host, proxy.scope, proxy.port);
            if ((c->fd = tcp_connect(proxy.host, proxy.port, proxy.scope)) < 0) {
                int failed = proxy.port;
                say("proxy: connect failed: %s", strerror(errno));
                /* The iPhone restarts CarPlay, and with it the proxy on a new port, when an app picks another AirPlay
                 * receiver (car, 15 December 2026: Plex to wcp-mirror). Wait for the new details and try them. */
                if (!proxy_renewed(failed) || (c->fd = tcp_connect(proxy.host, proxy.port, proxy.scope)) < 0) goto fail;
            }
            say("proxy: trying %d: %s", v, psk_variants[v].name);
            vp_external_psk_hash = psk_variants[v].sha384 ? PSA_ALG_SHA_384 : PSA_ALG_SHA_256;
            mbedtls_ssl_init(&c->outer); c->outer_on = 1;
            if ((r = mbedtls_ssl_setup(&c->outer, c->pconf))) { say("proxy: TLS setup: %s", tls_err(r)); continue; }
            mbedtls_ssl_set_bio(&c->outer, c, fd_send, fd_recv, NULL);
            if (!handshake(&c->outer, "proxy")) { ok = 1; psk_good = v; say("proxy: variant %d works: %s", v, psk_variants[v].name); }
        }
        if (!ok) goto fail;
        snprintf(req, sizeof req, "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\n%s%s%sProxy-Connection: keep-alive\r\n\r\n",
                 host, port, host, port, proxy.auth[0] ? "Proxy-Authorization: " : "", proxy.auth, proxy.auth[0] ? "\r\n" : "");
        say("proxy: CONNECT %s:%d", host, port);
        if (ssl_write_all(&c->outer, (const unsigned char *)req, strlen(req))) { say("proxy: CONNECT not sent"); goto fail; }
        if ((hl = read_head(c, head, sizeof head, &got)) < 0) { say("proxy: no answer to CONNECT"); goto fail; }
        head[strcspn(head, "\r\n")] = 0;
        if (!strstr(head, " 200")) { say("proxy: CONNECT %s:%d refused: %s", host, port, head); goto fail; }
        if ((size_t)hl != got) {   /* kept for the first reads */
            c->pend_len = got - (size_t)hl < sizeof c->pend ? got - (size_t)hl : sizeof c->pend;
            memcpy(c->pend, head + hl, c->pend_len); c->pend_off = 0;
        }
        say("proxy: connection to %s:%d open (%s)", host, port, head);
    } else {
        if ((c->fd = tcp_connect(host, port, 0)) < 0) { say("connect %s:%d failed", host, port); goto fail; }
    }
    if (tls) {
        mbedtls_ssl_init(&c->inner);
        if ((r = mbedtls_ssl_setup(&c->inner, &web_conf))) { say("web TLS setup: %s", tls_err(r)); goto fail; }
        c->inner_on = 1;
        mbedtls_ssl_set_hostname(&c->inner, host);
        if (c->outer_on) mbedtls_ssl_set_bio(&c->inner, c, outer_send, outer_recv, NULL);
        else mbedtls_ssl_set_bio(&c->inner, c, fd_send, fd_recv, NULL);
        if (handshake(&c->inner, host)) goto fail;
    }
    return c;
fail:
    c_close(c);
    return NULL;
}

/* ------------------------------------------------------------------ URLs and the HTTP request */
typedef struct { int tls; char host[256]; int port; char path[2048]; } url_t;
static int parse_url(const char *u, url_t *o) {
    const char *p, *h, *slash; size_t n;
    memset(o, 0, sizeof *o);
    if (!strncasecmp(u, "https://", 8)) { o->tls = 1; o->port = 443; p = u + 8; }
    else if (!strncasecmp(u, "http://", 7)) { o->port = 80; p = u + 7; }
    else return -1;
    slash = strchr(p, '/');
    n = slash ? (size_t)(slash - p) : strlen(p);
    if (*p == '[') {   /* [IPv6]:port */
        h = memchr(p, ']', n); if (!h) return -1;
        snprintf(o->host, sizeof o->host, "%.*s", (int)(h - p - 1), p + 1);
        if (h[1] == ':') o->port = atoi(h + 2);
    } else {
        h = memchr(p, ':', n);
        snprintf(o->host, sizeof o->host, "%.*s", (int)((h ? h : p + n) - p), p);
        if (h) o->port = atoi(h + 1);
    }
    snprintf(o->path, sizeof o->path, "%s", slash ? slash : "/");
    return o->host[0] ? 0 : -1;
}
/* Sends GET for url with an optional Range header; follows up to 5 redirects. Returns the connection with the
 * response head in head/head_len (and any body bytes already read after it), or NULL. */
static conn *http_get(const char *url, const char *range, char *head, size_t max, size_t *head_len, size_t *got,
                      int *status) {
    char cur[2300]; int hop;
    snprintf(cur, sizeof cur, "%s", url);
    for (hop = 0; hop < 6; hop++) {
        url_t u; conn *c; char req[3000]; char *loc; int hl;
        if (parse_url(cur, &u)) { say("unsupported URL"); return NULL; }
        if (!(c = open_origin(u.host, u.port, u.tls))) return NULL;
        snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: AppleCoreMedia/1.0.0 (CarPlay; RCD330)\r\n"
                 "Accept: */*\r\n%s%s%sConnection: close\r\n\r\n", u.path, u.host, range ? "Range: " : "", range ? range : "",
                 range ? "\r\n" : "");
        if (c_write(c, req, strlen(req))) { say("request not sent"); c_close(c); return NULL; }
        if ((hl = read_head(c, head, max, got)) < 0) { say("%s: no response head", u.host); c_close(c); return NULL; }
        *head_len = (size_t)hl;
        *status = 0; sscanf(head, "HTTP/%*s %d", status);
        if (*status >= 300 && *status < 400 && (loc = strcasestr(head, "\r\nLocation:"))) {
            char next[2300]; size_t n;
            loc += 11; while (*loc == ' ') loc++;
            n = strcspn(loc, "\r\n");
            if (!strncasecmp(loc, "http", 4)) snprintf(next, sizeof next, "%.*s", (int)n, loc);
            else snprintf(next, sizeof next, "%s://%s:%d%.*s", u.tls ? "https" : "http", u.host, u.port, (int)n, loc);
            say("redirect %d", *status);
            snprintf(cur, sizeof cur, "%s", next);
            c_close(c);
            continue;
        }
        return c;
    }
    say("too many redirects");
    return NULL;
}

/* ------------------------------------------------------------------ fetch: the network test */
static int cmd_fetch(const char *url, long want) {
    char head[16384], range[64]; size_t hl, got; int status; conn *c; long total; struct timespec a, b; double s;
    unsigned char buf[16384];
    snprintf(range, sizeof range, "bytes=0-%ld", want - 1);
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (!(c = http_get(url, range, head, sizeof head, &hl, &got, &status))) { printf("FAILED (see messages above)\n"); return 1; }
    printf("HTTP %d\n%.*s", status, (int)hl, head);
    total = (long)(got - hl);
    while (total < want) { int r = c_read(c, buf, sizeof buf); if (r <= 0) break; total += r; }
    clock_gettime(CLOCK_MONOTONIC, &b);
    s = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
    printf("%ld bytes of body in %.2f s (%.0f kB/s)\n", total, s, s > 0 ? (double)total / 1024 / s : 0);
    c_close(c);
    return status >= 200 && status < 300 ? 0 : 1;
}

/* ------------------------------------------------------------------ the relay GStreamer reads from */
static const char *media_url;
static int mirror_fd = -1;   /* mirror mode: the stream's fd (cmd_play) */
static volatile int relay_errors;

/* Index-at-end MP4s are served index first (vp_mp4.c). The first request probes the file; VP_FASTSTART=0 skips it. */
#include "vp_mp4.c"
static mp4_layout lay;
static int lay_done;
static pthread_mutex_t lay_lock = PTHREAD_MUTEX_INITIALIZER;
static int send_all(int fd, const void *b, size_t n) {
    const char *p = b;
    while (n) { ssize_t k = send(fd, p, n, MSG_NOSIGNAL); if (k <= 0) return -1; p += k; n -= (size_t)k; }
    return 0;
}
/* GET of [off, off + len) from the origin; the connection is positioned after any body bytes already in head. */
static conn *origin_range(uint64_t off, uint64_t len, char *head, size_t max, size_t *hl, size_t *got) {
    char range[64]; int status; conn *c;
    snprintf(range, sizeof range, "bytes=%llu-%llu", (unsigned long long)off, (unsigned long long)(off + len - 1));
    if (!(c = http_get(media_url, range, head, max, hl, got, &status))) return NULL;
    if (status != 206) { say("relay: origin answered %d to %s", status, range); c_close(c); return NULL; }
    return c;
}
static long origin_read(void *ctx, uint64_t off, uint64_t len, unsigned char *out) {
    char head[16384]; size_t hl, got; uint64_t n; conn *c = origin_range(off, len, head, sizeof head, &hl, &got);
    (void)ctx;
    if (!c) return -1;
    n = got - hl < len ? got - hl : len;
    memcpy(out, head + hl, (size_t)n);
    while (n < len) {
        int k = c_read(c, out + n, len - n < 65536 ? (size_t)(len - n) : 65536);
        if (k <= 0) break;
        n += (uint64_t)k;
    }
    c_close(c);
    return (long)n;
}
static void layout_once(void) {
    static unsigned char first[16384];
    char head[16384], *cr; size_t hl, got, fl; unsigned long long total = 0; const char *why = "?"; int r; conn *c;
    const char *e = getenv("VP_FASTSTART");
    pthread_mutex_lock(&lay_lock);
    if (lay_done) { pthread_mutex_unlock(&lay_lock); return; }
    lay_done = 1;
    if (e && !strcmp(e, "0")) { pthread_mutex_unlock(&lay_lock); return; }
    if (!(c = origin_range(0, sizeof first, head, sizeof head, &hl, &got))) {
        say("relay: no ranged answer; served as is");
        pthread_mutex_unlock(&lay_lock); return;
    }
    if ((cr = strcasestr(head, "\r\nContent-Range:")) && (cr = memchr(cr, '/', (size_t)(head + hl - cr)))) total = strtoull(cr + 1, NULL, 10);
    fl = got - hl < sizeof first ? got - hl : sizeof first;
    memcpy(first, head + hl, fl);
    while (fl < sizeof first) { int k = c_read(c, first + fl, sizeof first - fl); if (k <= 0) break; fl += (size_t)k; }
    c_close(c);
    if (!total) { say("relay: size unknown; served as is"); pthread_mutex_unlock(&lay_lock); return; }
    r = mp4_probe(origin_read, NULL, total, first, fl, &lay, &why);
    say("relay: %llu bytes, %s%s", total, why, r > 0 ? "" : "; served as is");
    pthread_mutex_unlock(&lay_lock);
}
/* Answers one GStreamer request from the virtual (index-first) file. */
static void relay_virtual(int fd, const char *range) {
    unsigned long long a = 0, b = lay.total - 1, sent = 0; int i, n = 0; char head[16384]; const char *why = "done";
    if (range[0]) n = sscanf(range, "bytes=%llu-%llu", &a, &b);
    if (n == 1) b = lay.total - 1;
    if (b >= lay.total) b = lay.total - 1;
    if (a > b) {
        snprintf(head, sizeof head, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
                 "Content-Length: 0\r\nConnection: close\r\n\r\n", (unsigned long long)lay.total);
        send_all(fd, head, strlen(head)); return;
    }
    if (n >= 1)
        snprintf(head, sizeof head, "HTTP/1.1 206 Partial Content\r\nContent-Type: video/mp4\r\nAccept-Ranges: bytes\r\n"
                 "Content-Length: %llu\r\nContent-Range: bytes %llu-%llu/%llu\r\nConnection: close\r\n\r\n",
                 b - a + 1, a, b, (unsigned long long)lay.total);
    else
        snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nAccept-Ranges: bytes\r\n"
                 "Content-Length: %llu\r\nConnection: close\r\n\r\n", (unsigned long long)lay.total);
    if (send_all(fd, head, strlen(head))) return;
    for (i = 0; i < lay.nseg; i++) {
        const mp4_seg *s = &lay.seg[i];
        uint64_t lo = a > s->voff ? a : s->voff, hi = b + 1 < s->voff + s->len ? b + 1 : s->voff + s->len;
        if (lo >= hi) continue;
        if (s->mem) {
            if (send_all(fd, s->mem + (lo - s->voff), (size_t)(hi - lo))) { why = "GStreamer closed"; break; }
            sent += hi - lo;
        } else {
            size_t hl, got; uint64_t want = hi - lo, k;
            unsigned char buf[32768]; conn *c = origin_range(s->ooff + (lo - s->voff), want, head, sizeof head, &hl, &got);
            if (!c) { relay_errors++; why = "origin failed"; break; }
            k = got - hl < want ? got - hl : want;
            if (send_all(fd, head + hl, (size_t)k)) { c_close(c); why = "GStreamer closed"; break; }
            sent += k; want -= k;
            while (want) {
                int r = c_read(c, buf, want < sizeof buf ? (size_t)want : sizeof buf);
                if (r <= 0) { why = "origin closed early"; break; }
                if (send_all(fd, buf, (size_t)r)) { why = "GStreamer closed"; break; }
                sent += (unsigned)r; want -= (unsigned)r;
            }
            c_close(c);
            if (want) break;
        }
    }
    say("relay: %s done (index-first view): %llu bytes, %s", range[0] ? range : "GET", sent, why);
}

/* ------------------------------------------------------------------ HLS (.m3u8, live or on demand)
 * Screen-casting apps serve an HLS playlist from their own server on the iPhone, reached through its proxy (car run,
 * 9 December 2026: qtdemux got "#EXTM3U ..." and stopped with "atom M3U has bogus size"). The radio's GStreamer 1.2.4 has
 * no hlsdemux, but it has tsdemux and qtdemux, which reads fragmented MP4. So the playlist is read here, and the relay
 * serves GStreamer one continuous stream: the init segment (EXT-X-MAP), if any, then each segment in order, the playlist
 * read again while it is live. The playlists are written to the log. VP_HLS=0 turns this off; VP_HLS_MAX_BW (bits/s,
 * default 8000000) caps the variant taken from a master playlist. Encrypted segments (EXT-X-KEY) are not supported. */
struct rd { conn *c; const unsigned char *pre; size_t pn, po; };
static int rd_read(struct rd *r, unsigned char *b, size_t n) {
    if (r->po < r->pn) {
        size_t k = r->pn - r->po < n ? r->pn - r->po : n;
        memcpy(b, r->pre + r->po, k); r->po += k; return (int)k;
    }
    return c_read(r->c, b, n);
}
static int rd_line(struct rd *r, char *b, size_t max) {
    size_t n = 0; unsigned char ch;
    while (n < max - 1) {
        if (rd_read(r, &ch, 1) != 1) return -1;
        if (ch == '\n') { b[n] = 0; if (n && b[n - 1] == '\r') b[--n] = 0; return (int)n; }
        b[n++] = (char)ch;
    }
    b[n] = 0;
    return (int)n;
}
typedef int (*body_fn)(void *ctx, const unsigned char *b, size_t n);   /* non-zero: stop */
/* Passes an HTTP response's body (after http_get) to fn: Content-Length, chunked, or up to the close. Returns 0 at its
 * end, 1 if fn stopped it, -1 when the connection broke off first. */
static int body_pump(conn *c, const char *head, size_t hl, size_t got, body_fn fn, void *ctx) {
    char h[16384]; const char *te, *cl; long long clen = -1, n = 0; unsigned char buf[32768]; int chunked;
    struct rd r = { c, (const unsigned char *)head + hl, got - hl, 0 };
    snprintf(h, sizeof h, "%.*s", (int)hl, head);
    chunked = (te = strcasestr(h, "\r\nTransfer-Encoding:")) && strcasestr(te, "chunked");
    if ((cl = strcasestr(h, "\r\nContent-Length:"))) clen = atoll(cl + 17);
    if (!chunked) {
        for (;;) {
            size_t want = sizeof buf; int k;
            if (clen >= 0) { if (n >= clen) return 0; if ((long long)want > clen - n) want = (size_t)(clen - n); }
            if ((k = rd_read(&r, buf, want)) <= 0) return clen >= 0 ? -1 : 0;
            n += k;
            if (fn(ctx, buf, (size_t)k)) return 1;
        }
    }
    for (;;) {
        char line[80]; unsigned long sz;
        if (rd_line(&r, line, sizeof line) < 0) return -1;
        if (!(sz = strtoul(line, NULL, 16))) return 0;
        while (sz) {
            int k = rd_read(&r, buf, sz < sizeof buf ? sz : sizeof buf);
            if (k <= 0) return -1;
            sz -= (unsigned long)k;
            if (fn(ctx, buf, (size_t)k)) return 1;
        }
        if (rd_line(&r, line, sizeof line) < 0) return -1;
    }
}
struct membuf { char *b; size_t n, max; };
static int mem_fn(void *ctx, const unsigned char *b, size_t n) {
    struct membuf *m = ctx;
    if (n > m->max - 1 - m->n) n = m->max - 1 - m->n;
    memcpy(m->b + m->n, b, n); m->n += n; m->b[m->n] = 0;
    return m->n >= m->max - 1;
}
/* GETs url (from its start up to max - 1 bytes) into out; returns the length, or -1. */
static int fetch_mem(const char *url, const char *range, char *out, size_t max) {
    char head[16384]; size_t hl, got; int status; conn *c; struct membuf m = { out, 0, max };
    out[0] = 0;
    if (!(c = http_get(url, range, head, sizeof head, &hl, &got, &status))) return -1;
    if (status != 200 && status != 206) { say("hls: answer %d for %.*s", status, (int)strcspn(url, "?"), url); c_close(c); return -1; }
    body_pump(c, head, hl, got, mem_fn, &m);
    c_close(c);
    return (int)m.n;
}
/* ref relative to base, as a browser would resolve it. */
static void url_join(const char *base, const char *ref, char *out, size_t max) {
    url_t u; char hp[300]; const char *q; size_t n;
    if (!strncasecmp(ref, "http://", 7) || !strncasecmp(ref, "https://", 8) || parse_url(base, &u)) {
        snprintf(out, max, "%s", ref); return;
    }
    snprintf(hp, sizeof hp, strchr(u.host, ':') ? "[%s]:%d" : "%s:%d", u.host, u.port);
    if (ref[0] == '/') { snprintf(out, max, "%s://%s%s", u.tls ? "https" : "http", hp, ref); return; }
    n = strcspn(u.path, "?"); q = u.path + n;
    while (q > u.path && q[-1] != '/') q--;
    snprintf(out, max, "%s://%s%.*s%s", u.tls ? "https" : "http", hp, (int)(q - u.path), u.path, ref);
}
#define HLS_MAX_SEG 64
static struct {
    int on, ts, mkv, opus, endlist, width, height, reorder;
    long total_ms, off_ms;   /* on demand: the whole length, and where the first segment played starts (#EXTINF) */ double target; long first, last;   /* reorder: -1 not known */   /* first: sequence number of seg[0]; last: of the list's last */
    int nseg; char media[2300], init[2300], seg[HLS_MAX_SEG][1200];
} hls;
static char hls_text[262144];
static int opus_head(const unsigned char *h, int n);   /* Opus sound, below */
static void hls_log(const char *what, const char *t) {
    int lines = 0;
    while (*t && lines < 40) { size_t l = strcspn(t, "\r\n"); if (l) { say("hls %s: %.*s", what, (int)(l > 300 ? 300 : l), t); lines++; }
                               t += l; while (*t == '\r' || *t == '\n') t++; }
    if (*t) say("hls %s: ...", what);
}
/* Reads a media playlist; keeps the segments from sequence number `from` on (from < 0: where playback should start). */
static int hls_parse(const char *text, long from) {
    const char *p = text; char line[2300]; long seq0 = 0, total = 0; int n = 0;
    hls.endlist = 0; hls.target = 6; hls.init[0] = 0;
    for (; *p; ) {   /* first pass: the tags, and how many segments there are */
        size_t l = strcspn(p, "\r\n");
        snprintf(line, sizeof line, "%.*s", (int)l, p);
        p += l; while (*p == '\r' || *p == '\n') p++;
        if (!strncmp(line, "#EXT-X-TARGETDURATION:", 22)) hls.target = atof(line + 22);
        else if (!strncmp(line, "#EXT-X-MEDIA-SEQUENCE:", 22)) seq0 = atol(line + 22);
        else if (!strncmp(line, "#EXT-X-ENDLIST", 14)) hls.endlist = 1;
        else if (!strncmp(line, "#EXT-X-MAP:", 11)) {
            char *u = strstr(line, "URI=\"");
            if (u) { u += 5; u[strcspn(u, "\"")] = 0; url_join(hls.media, u, hls.init, sizeof hls.init); }
        } else if (!strncmp(line, "#EXT-X-KEY:", 11) && !strstr(line, "METHOD=NONE")) {
            say("hls: encrypted segments are not supported (%.120s)", line); return -1;
        } else if (line[0] && line[0] != '#') total++;
    }
    hls.last = seq0 + total - 1;
    /* Live: from the newest segment. A screen mirror (LL-HLS, 1 s segments) keeps only a few, briefly. */
    if (from < 0) from = hls.endlist ? seq0 : hls.last;
    if (from < seq0) from = seq0;
    hls.first = from;
    for (p = text, total = 0; *p && n < HLS_MAX_SEG; ) {
        size_t l = strcspn(p, "\r\n");
        snprintf(line, sizeof line, "%.*s", (int)l, p);
        p += l; while (*p == '\r' || *p == '\n') p++;
        if (!line[0] || line[0] == '#') continue;
        if (seq0 + total++ >= from) url_join(hls.media, line, hls.seg[n++], sizeof hls.seg[0]);
    }
    hls.nseg = n;
    return 0;
}
/* Low-Latency HLS parts (EXT-X-PART). Car run, 9 December 2026: CarTV serves 1 s segments, each also as five 0.2 s
 * parts listed while it is being made. Whole segments put about 1-1.5 s of delay on top of the phone's own; the parts
 * are relayed instead, in order, from the newest independent one (a keyframe), the playlist read again every
 * VP_HLS_POLL_MS (default 150). The part being made (EXT-X-PRELOAD-HINT) is asked for at once: the phone holds the
 * request and answers the moment it exists, so a part goes out as soon as it is made rather than at the next poll
 * (VP_HLS_HINTS=0: polling only; five failed hints turn them off). Blocking playlist requests (_HLS_msn/_HLS_part) are
 * not used: a wrong guess at a segment's end would hold the stream for seconds. VP_HLS_PARTS=0: whole segments only. */
#define HLS_MAX_PART 128
static struct { long msn; int idx, indep, hint; char uri[600], map[600]; } hpart[HLS_MAX_PART];
/* A new init segment (EXT-X-MAP) mid-stream: the picture changed. Car run, 9 December 2026: turning the phone made
 * CarTV start init_1.mp4 (1280x592 for 592x1280, DISCONTINUITY-SEQUENCE 1), and its frames fed to the pipeline set
 * up for the old one came out as a garbled picture in the top left corner. The relay stops there and sets this; the
 * player then starts itself again (cmd_play), which reads the new init and sizes the pipeline for it. */
static volatile int hls_switch;
static char **g_argv;   /* main's, for starting again in place */
static char hls_used_map[600];
static int n_hpart;
static void hls_parse_parts(const char *text) {
    const char *p = text; char line[2300], map[600] = ""; long msn = 0; int idx = 0, n = 0;
    while (*p) {
        size_t l = strcspn(p, "\r\n");
        snprintf(line, sizeof line, "%.*s", (int)l, p);
        p += l; while (*p == '\r' || *p == '\n') p++;
        if (!strncmp(line, "#EXT-X-MEDIA-SEQUENCE:", 22)) msn = atol(line + 22);
        else if (!strncmp(line, "#EXT-X-MAP:", 11)) {
            char *u = strstr(line, "URI=\"");
            if (u) { u += 5; u[strcspn(u, "\"")] = 0; url_join(hls.media, u, map, sizeof map); }
        } else if (!strncmp(line, "#EXT-X-PART:", 12)) {
            char *u = strstr(line, "URI=\""); int indep = strstr(line, "INDEPENDENT=YES") != NULL;   /* before the cut */
            if (!u) continue;
            u += 5; u[strcspn(u, "\"")] = 0;
            if (n == HLS_MAX_PART) { memmove(hpart, hpart + 1, sizeof hpart[0] * (HLS_MAX_PART - 1)); n--; }
            hpart[n].msn = msn; hpart[n].idx = idx++; hpart[n].indep = indep;
            snprintf(hpart[n].map, sizeof hpart[n].map, "%s", map);
            url_join(hls.media, u, hpart[n].uri, sizeof hpart[n].uri);
            n++;
        } else if (!strncmp(line, "#EXT-X-PRELOAD-HINT:", 20) && strstr(line, "TYPE=PART") && n < HLS_MAX_PART) {
            /* The part being made: asked for now, the phone answers as soon as it exists. Always last. */
            char *u = strstr(line, "URI=\"");
            if (!u) continue;
            u += 5; u[strcspn(u, "\"")] = 0;
            hpart[n].msn = msn; hpart[n].idx = idx; hpart[n].indep = 0; hpart[n].hint = 1;
            url_join(hls.media, u, hpart[n].uri, sizeof hpart[n].uri);
            snprintf(hpart[n].map, sizeof hpart[n].map, "%s", map);
            n++;
            continue;
        } else if (line[0] && line[0] != '#') { msn++; idx = 0; }
        if (n && !strncmp(line, "#EXT-X-PART:", 12)) hpart[n - 1].hint = 0;
    }
    n_hpart = n;
}
/* Whether a fragmented MP4 piece reorders frames: its trun boxes give each frame's composition offset (flag 0x800);
 * none, or all 0, means frames come in display order, so the decoder need not hold any back. 1 yes, 0 no, -1 unknown. */
static int fmp4_reorders(const unsigned char *d, long n) {
    long i; int seen = 0;
    for (i = 4; i + 12 <= n; i++) {
        unsigned flags, count, k; long q;
        if (memcmp(d + i, "trun", 4)) continue;
        flags = (unsigned)d[i + 5] << 16 | (unsigned)d[i + 6] << 8 | d[i + 7];
        count = (unsigned)d[i + 8] << 24 | (unsigned)d[i + 9] << 16 | (unsigned)d[i + 10] << 8 | d[i + 11];
        q = i + 12 + (flags & 1 ? 4 : 0) + (flags & 4 ? 4 : 0);
        seen = 1;
        if (!(flags & 0x800)) continue;
        for (k = 0; k < count; k++) {
            q += (flags & 0x100 ? 4 : 0) + (flags & 0x200 ? 4 : 0) + (flags & 0x400 ? 4 : 0);
            if (q + 4 > n) break;
            if (d[q] | d[q + 1] | d[q + 2] | d[q + 3]) return 1;
            q += 4;
        }
    }
    return seen ? 0 : -1;
}
/* fetch_mem, tried again every second for up to VP_HLS_RETRY_S seconds (default 20) while it fails: the iPhone's
 * proxy restarting with CarPlay (car 15 December 2026: the first fetch of Plex's playlist failed in the handshakes,
 * and the playlist was then taken for a file and given to qtdemux). */
static int fetch_mem_retry(const char *url, const char *range, char *out, size_t max) {
    const char *e = getenv("VP_HLS_RETRY_S"); int n, tries = 0, lim = e ? atoi(e) : 20;
    while ((n = fetch_mem(url, range, out, max)) < 0 && ++tries <= lim) {
        if (tries == 1) say("hls: fetch failed; trying again every second for up to %d s", lim);
        sleep(1);
    }
    if (tries && n >= 0) say("hls: fetched after %d tries", tries);
    return n;
}
/* Is url an HLS playlist? If so, picks the variant, reads its playlist and tells TS from fragmented MP4. 1 yes, 0 no. */
static int hls_probe(const char *url, long start_ms) {
    int n;
    if (getenv("VP_HLS") && !strcmp(getenv("VP_HLS"), "0")) return 0;
    if (fetch_mem_retry(url, "bytes=0-16383", hls_text, 16384) < 7 || strncmp(hls_text + strspn(hls_text, "\xef\xbb\xbf \r\n"), "#EXTM3U", 7))
        return 0;
    if ((n = fetch_mem_retry(url, NULL, hls_text, sizeof hls_text)) < 0) return 0;
    say("hls: %.*s is an HLS playlist (%d bytes)", (int)strcspn(url, "?"), url, n);
    hls_log("playlist", hls_text);
    snprintf(hls.media, sizeof hls.media, "%s", url);
    if (strstr(hls_text, "#EXT-X-STREAM-INF")) {   /* a master playlist: the best variant under the cap, not HEVC */
        const char *e = getenv("VP_HLS_MAX_BW"), *p = hls_text; long cap = e ? atol(e) : 8000000, best = -1, low = -1;
        char line[2300], best_uri[2300] = "", low_uri[2300] = "", inf[2300] = "";
        while (*p) {
            size_t l = strcspn(p, "\r\n");
            snprintf(line, sizeof line, "%.*s", (int)l, p);
            p += l; while (*p == '\r' || *p == '\n') p++;
            if (!strncmp(line, "#EXT-X-STREAM-INF:", 18)) snprintf(inf, sizeof inf, "%s", line);
            else if (line[0] && line[0] != '#' && inf[0]) {
                char *b = strstr(inf, "BANDWIDTH="); long bw = b ? atol(b + 10) : 0;
                int hevc = strstr(inf, "hvc1") || strstr(inf, "hev1");
                if (!hevc && bw <= cap && bw > best) { best = bw; snprintf(best_uri, sizeof best_uri, "%s", line); }
                if (!hevc && (low < 0 || bw < low)) { low = bw; snprintf(low_uri, sizeof low_uri, "%s", line); }
                inf[0] = 0;
            }
        }
        if (!best_uri[0] && !low_uri[0]) { say("hls: no H.264 variant (HEVC cannot be decoded here)"); return 0; }
        url_join(url, best_uri[0] ? best_uri : low_uri, hls.media, sizeof hls.media);
        say("hls: variant %ld bit/s: %.*s", best_uri[0] ? best : low, (int)strcspn(hls.media, "?"), hls.media);
        if ((n = fetch_mem_retry(hls.media, NULL, hls_text, sizeof hls_text)) < 0) return 0;
        hls_log("variant", hls_text);
    }
    if (hls_parse(hls_text, -1) || !hls.nseg) { say("hls: no segments"); return 0; }
    /* The container: an init segment means fragmented MP4; else the first segment's first byte (0x47: MPEG-TS). */
    if (hls.init[0]) {
        /* The picture size, from the video track's tkhd (its last 8 bytes: width and height in 16.16): a frame
         * taller than vpe takes goes the direct way (cmd_play). */
        static char init[65536]; int n = fetch_mem_retry(hls.init, NULL, init, sizeof init), i;
        /* Matroska (EBML magic): Plex's transcoder serves HLS with a Matroska header and clusters as segments (car,
         * 15 December 2026, Plex for iOS over AirPlay); matroskademux reads that as one stream. */
        hls.mkv = n >= 4 && !memcmp(init, "\x1a\x45\xdf\xa3", 4);
        if (hls.mkv) hls.reorder = -1;   /* not known: the decoder keeps its own frame reordering */
        if (hls.mkv) {   /* the tracks' codec IDs (EBML element 0x86, an ASCII string such as V_MPEG4/ISO/AVC or A_AAC) */
            char ids[200] = ""; int k;
            for (k = 0; k + 3 < n; k++) {
                unsigned char sz = (unsigned char)init[k + 1]; int len = sz & 0x80 ? sz & 0x7f : 0, j, ok = len >= 3;
                if ((unsigned char)init[k] != 0x86 || !ok || k + 2 + len > n) continue;
                for (j = 0; j < len && ok; j++) ok = init[k + 2 + j] >= 32 && init[k + 2 + j] < 127;
                if (ok && (init[k + 2] == 'A' || init[k + 2] == 'V' || init[k + 2] == 'S') && init[k + 3] == '_')
                    snprintf(ids + strlen(ids), sizeof ids - strlen(ids), "%s%.*s", ids[0] ? ", " : "", len, init + k + 2);
            }
            say("hls: Matroska tracks: %s", ids[0] ? ids : "(codec IDs not found)");
            if (strstr(ids, "A_OPUS")) {   /* its OpusHead (the track's CodecPrivate) sets up the decoder */
                for (k = 0; k + 19 <= n; k++) if (!memcmp(init + k, "OpusHead", 8)) break;
                if (k + 19 <= n) { hls.opus = opus_head((const unsigned char *)init + k, n - k); }
                else say("hls: Opus track without an OpusHead: no sound");
            }
            note("Matroska tracks: %s", ids[0] ? ids : "(codec IDs not found)");
        }
        for (i = 4; !hls.mkv && i + 4 <= n; i++) {
            const unsigned char *b = (const unsigned char *)init + i - 4; unsigned sz;
            if (memcmp(init + i, "tkhd", 4)) continue;
            sz = (unsigned)b[0] << 24 | (unsigned)b[1] << 16 | (unsigned)b[2] << 8 | b[3];
            if (sz < 92 || i - 4 + (int)sz > n) continue;
            b += sz - 8;
            if (b[0] | b[1]) { hls.width = b[0] << 8 | b[1]; hls.height = b[4] << 8 | b[5]; break; }
        }
        if (hls.height) say("hls: picture %dx%d (init segment)", hls.width, hls.height);
        hls.ts = 0;
        if (!hls.mkv) {   /* Frame reordering, from the newest independent part (or the last segment). */
            static unsigned char piece[1 << 20]; const char *u = hls.nseg ? hls.seg[hls.nseg - 1] : NULL; int k, m;
            if (strstr(hls_text, "#EXT-X-PART:")) {
                hls_parse_parts(hls_text);
                for (k = n_hpart - 1; k >= 0; k--) if (hpart[k].indep && !hpart[k].hint) { u = hpart[k].uri; break; }
            }
            hls.reorder = -1;
            if (u && (m = fetch_mem(u, NULL, (char *)piece, sizeof piece)) > 0) hls.reorder = fmp4_reorders(piece, m);
            say("hls: frame reordering %s (%s)", hls.reorder < 0 ? "not known" : hls.reorder ? "yes" : "no", u ? u : "-");
        }
    }
    else {
        char b[16];
        hls.ts = fetch_mem(hls.seg[0], "bytes=0-7", b, sizeof b) > 0 ? (unsigned char)b[0] == 0x47 : strstr(hls.seg[0], ".ts") != NULL;
    }
    /* On demand with a start position (the iPhone's Start-Position): from the segment that holds it, counted from the
     * playlist's durations (#EXTINF), not from the first. */
    if (hls.endlist) {
        const char *q = hls_text; double t = 0, t_from = 0; long seq = hls.first, from = -1;
        while (*q) {
            size_t l = strcspn(q, "\r\n");
            if (!strncmp(q, "#EXTINF:", 8)) {
                double d = atof(q + 8);
                if (start_ms > 0 && from < 0 && (t + d) * 1000.0 > (double)start_ms) { from = seq; t_from = t; }
                t += d; seq++;
            }
            q += l; while (*q == '\r' || *q == '\n') q++;
        }
        hls.total_ms = (long)(t * 1000.0);
        if (from > hls.first && !hls_parse(hls_text, from) && hls.nseg) {
            hls.off_ms = (long)(t_from * 1000.0);
            say("hls: from segment %ld (%ld ms), for the start position %ld ms", from, hls.off_ms, start_ms);
        }
        say("hls: %ld ms in all", hls.total_ms);
    }
    say("hls: %s, %s, last segment %ld, up to %.1f s each, starting at %ld%s%.*s",
        hls.mkv ? "Matroska" : hls.ts ? "MPEG-TS" : "fragmented MP4",
        hls.endlist ? "on demand" : "live", hls.last, hls.target, hls.first, hls.init[0] ? ", init " : "",
        (int)strcspn(hls.init, "?"), hls.init);
    return hls.on = 1;
}
static int send_fn(void *ctx, const unsigned char *b, size_t n) { return send_all(*(int *)ctx, b, n) ? 1 : 0; }

/* The box layout of the first few HLS objects relayed (init segment, first segments), for finding what the radio's
 * qtdemux (GStreamer 1.2.4) rejects: Plex's fragmented MP4 failed with "This file is invalid" (car, 15 December 2026)
 * where CarTV's played. Two levels deep (moov, trak, mdia, minf, stbl, mvex, moof, traf), with the version of full
 * boxes. Logged for the first VP_HLS_BOXES objects (default 3). */
struct box_tap { int fd; unsigned char b[65536]; size_t n; };
static int tap_fn(void *ctx, const unsigned char *b, size_t n) {
    struct box_tap *t = ctx; size_t k = n < sizeof t->b - t->n ? n : sizeof t->b - t->n;
    memcpy(t->b + t->n, b, k); t->n += k;
    return send_all(t->fd, b, n) ? 1 : 0;
}
static void log_boxes_in(const unsigned char *b, size_t n, int depth, char *out, size_t max) {
    size_t i = 0;
    while (i + 8 <= n && strlen(out) + 40 < max) {
        unsigned long sz = (unsigned long)b[i] << 24 | (unsigned long)b[i + 1] << 16 | (unsigned long)b[i + 2] << 8 | b[i + 3];
        char ty[5]; int j, full;
        for (j = 0; j < 4; j++) ty[j] = (b[i + 4 + j] >= 32 && b[i + 4 + j] < 127) ? (char)b[i + 4 + j] : '?';
        ty[4] = 0;
        if (sz == 1 && i + 16 <= n) sz = (unsigned long)b[i + 12] << 24 | (unsigned long)b[i + 13] << 16 | (unsigned long)b[i + 14] << 8 | b[i + 15];
        full = !strcmp(ty, "mvhd") || !strcmp(ty, "tkhd") || !strcmp(ty, "mdhd") || !strcmp(ty, "elst") ||
               !strcmp(ty, "tfhd") || !strcmp(ty, "tfdt") || !strcmp(ty, "trun") || !strcmp(ty, "trex") ||
               !strcmp(ty, "sidx") || !strcmp(ty, "ctts") || !strcmp(ty, "stsd") || !strcmp(ty, "mehd") || !strcmp(ty, "emsg");
        snprintf(out + strlen(out), max - strlen(out), "%s%s(%lu", depth ? " " : " | ", ty, sz);
        if (full && i + 12 <= n) snprintf(out + strlen(out), max - strlen(out), " v%u f%06x", b[i + 8],
                                          (unsigned)b[i + 9] << 16 | (unsigned)b[i + 10] << 8 | b[i + 11]);
        if (!strcmp(ty, "stsd") && i + 24 <= n)   /* the sample entry: avc1, hvc1, mp4a, ... */
            snprintf(out + strlen(out), max - strlen(out), " %.4s", (const char *)b + i + 20);
        snprintf(out + strlen(out), max - strlen(out), ")");
        if (depth < 5 && sz > 8 && (!strcmp(ty, "moov") || !strcmp(ty, "trak") || !strcmp(ty, "mdia") ||
            !strcmp(ty, "minf") || !strcmp(ty, "stbl") || !strcmp(ty, "mvex") || !strcmp(ty, "moof") ||
            !strcmp(ty, "traf") || !strcmp(ty, "edts"))) {
            snprintf(out + strlen(out), max - strlen(out), "[");
            log_boxes_in(b + i + 8, (i + sz <= n ? sz : n - i) - 8, depth + 1, out, max);
            snprintf(out + strlen(out), max - strlen(out), "]");
        }
        if (sz < 8) { snprintf(out + strlen(out), max - strlen(out), " (bad size)"); break; }
        if (!strcmp(ty, "mdat")) break;   /* the media: nothing more to see */
        i += sz;
    }
}
static void log_boxes(const char *what, const unsigned char *b, size_t n) {
    static char out[8192]; size_t i;
    out[0] = 0; log_boxes_in(b, n, 0, out, sizeof out);
    for (i = 0; i < strlen(out); i += 400) say("hls boxes %s%s: %.400s", what, i ? " (more)" : "", out + i);
}
/* Streams one URL into GStreamer's connection: 0 done, 1 GStreamer closed, -1 the origin failed. */
static int hls_stream(int fd, const char *url) {
    char head[16384]; size_t hl, got; int status, r, tries = 0; conn *c;
    /* No connection (the iPhone's proxy restarting with CarPlay, car 15 December 2026: refused, then a few failed
     * handshakes before the new one answers): tried again for up to VP_HLS_RETRY_S seconds (default 20) before the
     * segment is skipped, since nothing of it went to GStreamer yet. */
    const char *e = getenv("VP_HLS_RETRY_S"); int max = e ? atoi(e) : 20;
    while (!(c = http_get(url, NULL, head, sizeof head, &hl, &got, &status))) {
        if (++tries > max) return -1;
        if (tries == 1) say("hls: no connection for a segment; trying again every second for up to %d s", max);
        sleep(1);
    }
    if (tries) say("hls: connected again after %d tries", tries);
    {   /* the first few objects: their box layout logged (see log_boxes) */
        static int tapped; const char *e2 = getenv("VP_HLS_BOXES");
        if (tapped < (e2 ? atoi(e2) : 3)) {
            static struct box_tap t; char what[32];
            if (status != 200) { say("hls: answer %d for %.*s", status, (int)strcspn(url, "?"), url); c_close(c); return -1; }
            t.fd = fd; t.n = 0;
            r = body_pump(c, head, hl, got, tap_fn, &t);
            c_close(c);
            snprintf(what, sizeof what, "#%d (%zu bytes seen)", ++tapped, t.n);
            log_boxes(what, t.b, t.n);
            return r;
        }
    }
    if (status != 200) { say("hls: answer %d for %.*s", status, (int)strcspn(url, "?"), url); c_close(c); return -1; }
    r = body_pump(c, head, hl, got, send_fn, &fd);
    c_close(c);
    return r;
}
static int hls_ll_on(void) {
    const char *e = getenv("VP_HLS_PARTS");
    return !hls.endlist && strstr(hls_text, "#EXT-X-PART:") && !(e && !strcmp(e, "0"));
}
static void hls_serve_parts(int fd) {
    const char *e = getenv("VP_HLS_POLL_MS"), *ph = getenv("VP_HLS_HINTS"); long poll_us = (e ? atol(e) : 150) * 1000, nmsn = -1;
    int npart = 0, i, r, served = 0, idle = 0, hints = !(ph && !strcmp(ph, "0")), hint_fails = 0;
    hls_parse_parts(hls_text);
    for (i = n_hpart - 1; i >= 0; i--) if (hpart[i].indep && !hpart[i].hint) { nmsn = hpart[i].msn; npart = hpart[i].idx; break; }
    if (nmsn < 0 && n_hpart) { nmsn = hpart[0].msn; npart = hpart[0].idx; }
    say("hls: low-latency parts, from segment %ld part %d, playlist every %ld ms, preload hints %s", nmsn, npart,
        poll_us / 1000, hints ? "on" : "off");
    for (;;) {
        int got = 0;
        for (i = 0; i < n_hpart; i++) {
            if (hpart[i].msn < nmsn || (hpart[i].msn == nmsn && hpart[i].idx < npart)) continue;
            if (hpart[i].hint && !hints) continue;
            if (hpart[i].map[0] && hls_used_map[0] && strcmp(hpart[i].map, hls_used_map)) {
                say("hls: new init segment %s at part %ld.%d: the picture changed", hpart[i].map, hpart[i].msn, hpart[i].idx);
                hls_switch = 1; return;
            }
            r = hls_stream(fd, hpart[i].uri);
            if (r > 0) { say("hls: GStreamer closed after %d part(s)", served); return; }
            if (r < 0 && hpart[i].hint) {   /* not offered after all: back to reading the playlist */
                if (!hint_fails++) say("hls: a preload hint failed (%s); polling instead", hpart[i].uri);
                if (hint_fails >= 5) { hints = 0; say("hls: preload hints off"); }
                break;
            }
            if (r < 0) { say("hls: part %ld.%d failed; skipped", hpart[i].msn, hpart[i].idx); relay_errors++; }
            else if (!served++ || served % 100 == 0) say("hls: part %ld.%d served (%d so far)", hpart[i].msn, hpart[i].idx, served);
            nmsn = hpart[i].msn; npart = hpart[i].idx + 1; got = 1;
        }
        if (got) idle = 0;
        else if (++idle > (int)(10000000 / (poll_us ? poll_us : 1))) { say("hls: no new parts for 10 s; stream ended"); return; }
        if (!got) usleep((useconds_t)poll_us);   /* after parts (a hint among them): read the playlist at once */
        if (fetch_mem(hls.media, NULL, hls_text, sizeof hls_text) < 0) { say("hls: playlist could not be read again"); relay_errors++; return; }
        hls_parse_parts(hls_text);
        /* A finished segment's parts are listed under it; a new segment starts at part 0. */
        if (n_hpart && hpart[n_hpart - 1].msn > nmsn && npart > 0) {
            for (i = 0; i < n_hpart; i++) if (hpart[i].msn == nmsn && hpart[i].idx >= npart) break;
            if (i == n_hpart) { nmsn++; npart = 0; }
        }
    }
}
static void hls_serve(int fd) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    char head[200]; long next; int idle = 0, i, r, served = 0;
    pthread_mutex_lock(&one);
    snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nConnection: close\r\n\r\n",
             hls.mkv ? "video/x-matroska" : hls.ts ? "video/mp2t" : "video/mp4");
    if (send_all(fd, head, strlen(head))) goto out;
    if (hls.init[0] && (r = hls_stream(fd, hls.init))) { say("hls: init segment %s", r > 0 ? "not taken" : "failed"); relay_errors += r < 0; goto out; }
    snprintf(hls_used_map, sizeof hls_used_map, "%s", hls.init);
    if (hls_ll_on()) { hls_serve_parts(fd); goto out; }
    next = hls.first;
    for (;;) {
        int got_new = 0;
        for (i = 0; i < hls.nseg; i++) {
            long seq = hls.first + i;
            if (seq < next) continue;
            r = hls_stream(fd, hls.seg[i]);
            if (r > 0) { say("hls: GStreamer closed after %d segment(s)", served); goto out; }
            if (r < 0) { say("hls: segment %ld failed; skipped", seq); relay_errors++; }
            else if (!served++ || served % 20 == 0) say("hls: segment %ld served (%d so far)", seq, served);
            next = seq + 1; got_new = 1;
        }
        if (hls.endlist && next > hls.last) { say("hls: all %d segment(s) served", served); goto out; }
        if (!got_new) {
            if (++idle > 20) { say("hls: the playlist stopped growing; stream ended"); goto out; }
            usleep((useconds_t)(hls.target > 1 ? hls.target / 2 * 1000000 : 500000));
        } else idle = 0;
        if (fetch_mem(hls.media, NULL, hls_text, sizeof hls_text) < 0 || hls_parse(hls_text, next)) {
            say("hls: playlist could not be read again"); relay_errors++;
            if (++idle > 20) goto out;
            usleep(1000000);
            hls.nseg = 0;
        } else if (hls.init[0] && hls_used_map[0] && strcmp(hls.init, hls_used_map)) {
            say("hls: new init segment %s: the picture changed", hls.init);
            hls_switch = 1; goto out;
        }
    }
out:
    pthread_mutex_unlock(&one);
}
/* Each of our threads gets a name and its own signal stack, so a crash in it (even a stack overflow) is reported. */
static void thread_setup(const char *name) {
    stack_t st; size_t n = 65536;
    pthread_setname_np(pthread_self(), name);
    if ((st.ss_sp = malloc(n))) { st.ss_size = n; st.ss_flags = 0; sigaltstack(&st, NULL); }
}
static void *relay_client(void *arg) {
    int fd = (int)(intptr_t)arg; char req[8192], head[16384], range[200] = ""; ssize_t n = 0; size_t hl, got; int status;
    conn *c; char *r; unsigned char buf[32768];
    thread_setup("vp-relay");
    while (n < (ssize_t)sizeof req - 1) {   /* GStreamer's request: only the Range header matters */
        ssize_t k = recv(fd, req + n, sizeof req - 1 - (size_t)n, 0);
        if (k <= 0) { close(fd); return NULL; }
        n += k; req[n] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    if ((r = strcasestr(req, "\r\nRange:"))) { r += 8; while (*r == ' ') r++; snprintf(range, sizeof range, "%.*s", (int)strcspn(r, "\r\n"), r); }
    say("relay: GET%s%s", range[0] ? " " : "", range);
    if (hls.on) { hls_serve(fd); close(fd); return NULL; }
    layout_once();
    if (lay.active) { relay_virtual(fd, range); close(fd); return NULL; }
    if (!(c = http_get(media_url, range[0] ? range : NULL, head, sizeof head, &hl, &got, &status))) {
        static const char e[] = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        relay_errors++;
        if (send(fd, e, sizeof e - 1, MSG_NOSIGNAL) < 0) {}
        close(fd); return NULL;
    }
    say("relay: origin answered %d", status);
    {   /* how each request ends, for files whose index (moov) is at the end: qtdemux reads it, then must come back */
        unsigned long long sent = got > hl ? got - hl : 0; const char *why = "origin closed";
        if (send(fd, head, got, MSG_NOSIGNAL) < 0) why = "GStreamer closed";   /* the head, and any body bytes after it */
        else for (;;) {
            int k = c_read(c, buf, sizeof buf);
            if (k <= 0) { if (k < 0) why = "origin read error"; break; }
            if (send(fd, buf, (size_t)k, MSG_NOSIGNAL) != k) { why = "GStreamer closed"; break; }   /* a seek, or the end */
            sent += (unsigned)k;
        }
        say("relay: %s done: %llu body bytes, %s", range[0] ? range : "GET", sent, why);
    }
    c_close(c); close(fd);
    return NULL;
}
static void *relay_thread(void *arg) {
    int s = (int)(intptr_t)arg;
    thread_setup("vp-accept");
    for (;;) {
        int fd = accept(s, NULL, NULL); pthread_t t;
        if (fd < 0) { if (errno == EINTR) continue; return NULL; }
        if (pthread_create(&t, NULL, relay_client, (void *)(intptr_t)fd)) close(fd); else pthread_detach(t);
    }
}
static int relay_start(void) {
    struct sockaddr_in a; socklen_t al = sizeof a; int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); pthread_t t;
    memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 4) || getsockname(s, (struct sockaddr *)&a, &al)) return -1;
    if (pthread_create(&t, NULL, relay_thread, (void *)(intptr_t)s)) return -1;
    pthread_detach(t);
    return ntohs(a.sin_port);
}

/* ------------------------------------------------------------------ GStreamer through dlopen */
#define GST_FORMAT_TIME 3
#define GST_STATE_NULL 1
#define GST_STATE_PAUSED 3
#define GST_STATE_PLAYING 4
#define GST_SEEK_FLAG_FLUSH 1
#define GST_SEEK_FLAG_KEY_UNIT 4
#define GST_MESSAGE_EOS 1
#define GST_MESSAGE_ERROR 2
typedef struct { uint32_t domain; int code; char *message; } gerror;
static struct {
    void (*init)(int *, char ***);
    void *(*parse_launch)(const char *, gerror **);
    int (*set_state)(void *, int);
    int (*query_position)(void *, int, int64_t *);
    int (*query_duration)(void *, int, int64_t *);
    int (*seek_simple)(void *, int, int, int64_t);
    void *(*get_bus)(void *);
    void *(*pop_filtered)(void *, uint64_t, int);
    void (*parse_error)(void *, gerror **, char **);
    void (*unref_message)(void *);
    void *(*bin_get)(void *, const char *);
    void (*obj_get)(void *, const char *, ...);
    void *(*static_pad)(void *, const char *);
    void *(*current_caps)(void *);
    void *(*caps_structure)(void *, unsigned);
    int (*structure_int)(void *, const char *, int *);
    int (*pad_is_linked)(void *);
    int (*pad_send_event)(void *, void *);
    void *(*event_new_eos)(void);
    void (*obj_unref)(void *);
    unsigned long (*add_probe)(void *, int, int (*)(void *, void *, void *), void *, void (*)(void *));
    void (*remove_probe)(void *, unsigned long);
    void *(*mini_ref)(void *);
} gst;
/* Weston's socket: /etc/init.d/weston uses XDG_RUNTIME_DIR=/tmp/weston/${UID}-runtime-dir. An SSH shell has no
 * XDG_RUNTIME_DIR ("Could not create Wayland display", car run 2 December 2026), so look for wayland-0 there. */
static void find_wayland(void) {
    static const char *dirs[] = { "/tmp/weston/0-runtime-dir", "/tmp/weston/-runtime-dir", "/run/user/0", "/tmp" };
    char path[128]; unsigned i;
    if (getenv("XDG_RUNTIME_DIR")) return;
    for (i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        snprintf(path, sizeof path, "%s/wayland-0", dirs[i]);
        if (!access(path, F_OK)) { setenv("XDG_RUNTIME_DIR", dirs[i], 1); say("Wayland display: %s", path); return; }
    }
    say("no Wayland socket found; set XDG_RUNTIME_DIR");
}

/* ------------------------------------------------------------------ on-screen controls (vp_overlay.c)
 * A tap on the picture shows them; the overlay process draws them, this process handles the touches (touch_thread)
 * and acts in cmd_play's loop. Two helper processes, both started from this program ("vp-player overlay|audio 3",
 * the pipe's read end on fd 3), outlive a seek, for which this process starts itself again in place (execv, same
 * pid): their pipes' write ends stay open across it (VP_OVERLAY_FD, VP_AUDIO_FD), and they end when the last player
 * process does (end of file). */
#include "vp_overlay.c"
extern char **environ;
static int audio_fd = -1;                         /* the audio process's pipe (Opus sound, 48 kHz stereo S16) */
static volatile int ov_enabled, ov_vis, ov_press, ov_dragging, pause_req, ov_parent_ready, ov_stop, ov_done;
static volatile long ov_drag_ms = -1, ov_dur_ms, ov_pos_ms, ov_shown_at, seek_req = -1, seek_rel_req;
static struct ov_state ov_cur;   /* what the controls show, set by cmd_play's loop, drawn by ov_thread */
static struct ov_geom ov_g;      /* where the picture is (raise_surface), so that the controls do not zoom with it */
static pthread_mutex_t ov_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t spawn_helper(const char *mode, int *wfd) {
    int pp[2], r; pid_t pid = 0; posix_spawn_file_actions_t fa; char *argv[4];
    if (pipe(pp)) return 0;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pp[0], 3);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);   /* never the receiver's pipes */
    argv[0] = (char *)"vp-player"; argv[1] = (char *)mode; argv[2] = (char *)"3"; argv[3] = NULL;
    r = posix_spawn(&pid, "/proc/self/exe", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pp[0]);
    if (r) { say("%s: not started: %s", mode, strerror(r)); close(pp[1]); return 0; }
    *wfd = pp[1];
    return pid;
}
/* An fd number from the environment that is still open (a helper's pipe, from before an execv), or -1. */
static int env_fd(const char *name) {
    const char *e = getenv(name); int fd = e ? atoi(e) : -1;
    return fd > 2 && fcntl(fd, F_GETFD) >= 0 ? fd : -1;
}
static void ov_set(int vis, int playing, long pos, long dur, long drag, int press) {
    pthread_mutex_lock(&ov_lock);
    ov_cur.visible = vis; ov_cur.playing = playing; ov_cur.loading = 0; ov_cur.pos_ms = pos; ov_cur.dur_ms = dur;
    ov_cur.drag_ms = drag; ov_cur.press = press;
    pthread_mutex_unlock(&ov_lock);
}
/* Draws the controls whenever what they show changes, on a subsurface of the sink's own surface (vp_overlay.c),
 * once the picture is up (ov_parent_ready). The sink's display is its "wayland-display" property (first word: the
 * wl_display); its wl_surface is window->surface, the window at offset 500 of Desay's GstWaylandSink and the surface
 * at 0xc of it (libgstwaylandsink.so gst_wayland_sink_render, REA 16 December 2026: the frames are attached there). */
static void *ov_thread(void *pipeline) {
    struct ov_state shown; struct ov_geom gshown; void *sink, *ds = NULL, *win, *parent; int dirty = 1;
    thread_setup("vp-controls");
    while (!ov_stop && !ov_parent_ready) usleep(100000);
    if (ov_stop) goto out;
    if (!(sink = gst.bin_get(pipeline, "vpsink"))) { say("controls: no sink"); goto out; }
    gst.obj_get(sink, "wayland-display", &ds, NULL);
    win = *(void **)((char *)sink + 500);
    parent = win ? *(void **)((char *)win + 0xc) : NULL;
    if (!ds || !*(void **)ds || !parent) { say("controls: the sink's display or surface not found"); goto out; }
    if (ov_attach(*(void **)ds, parent)) { say("controls: not shown"); ov_detach(); goto out; }
    memset(&shown, -1, sizeof shown); memset(&gshown, 0, sizeof gshown);
    while (!ov_stop) {
        struct ov_state st; struct ov_geom g;
        pthread_mutex_lock(&ov_lock); st = ov_cur; g = ov_g; pthread_mutex_unlock(&ov_lock);
        if (st.visible != shown.visible || st.playing != shown.playing || st.press != shown.press || st.drag_ms != shown.drag_ms ||
            st.dur_ms != shown.dur_ms || (st.pos_ms + 500) / 1000 != (shown.pos_ms + 500) / 1000 || memcmp(&g, &gshown, sizeof g))
            dirty = 1;
        if (dirty && ov_present(&st, &g, 0)) { dirty = 0; shown = st; gshown = g; }
        usleep(100000);
    }
    ov_detach();
out:
    ov_done = 1;
    return NULL;
}
static void audio_start(void) {
    char b[24]; pid_t pid;
    if ((audio_fd = env_fd("VP_AUDIO_FD")) >= 0) return;
    if (!(pid = spawn_helper("audio", &audio_fd))) return;
    snprintf(b, sizeof b, "%d", audio_fd); setenv("VP_AUDIO_FD", b, 1);
    say("audio: process %d holds the sound output", (int)pid);
}

static int gst_load(void) {
    static const char *libs[] = { "/svp/lib/gstreamer/libs/libgstreamer-1.0.so.0", "libgstreamer-1.0.so.0" };
    void *h = NULL; unsigned i;
    /* The radio's /svp GStreamer (1.2.4, with Desay's TI and Wayland elements), as the media service uses it. */
    find_wayland();
    setenv("GST_PLUGIN_SYSTEM_PATH_1_0", "/svp/lib/gstreamer/libs/gstreamer-1.0", 0);
    setenv("GST_PLUGIN_SCANNER", "/svp/lib/gstreamer/libs/gstreamer1.2/gstreamer-1.0/gst-plugin-scanner", 0);
    setenv("GST_REGISTRY", "/tmp/vp-gst-registry-2.bin", 0);   /* -2: the first one cached the failed plugins */
    for (i = 0; i < sizeof libs / sizeof libs[0] && !h; i++) h = dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL);
    if (!h) { say("GStreamer not loaded: %s", dlerror()); return -1; }
#define G(f, n) if (!(gst.f = (__typeof__(gst.f))dlsym(h, n))) { say("GStreamer lacks %s", n); return -1; }
    G(init, "gst_init"); G(parse_launch, "gst_parse_launch"); G(set_state, "gst_element_set_state");
    G(query_position, "gst_element_query_position"); G(query_duration, "gst_element_query_duration");
    G(seek_simple, "gst_element_seek_simple"); G(get_bus, "gst_element_get_bus");
    G(pop_filtered, "gst_bus_timed_pop_filtered"); G(parse_error, "gst_message_parse_error");
    G(unref_message, "gst_mini_object_unref"); G(bin_get, "gst_bin_get_by_name");
#undef G
    /* For the video size (crop below); optional. */
    gst.static_pad = (__typeof__(gst.static_pad))dlsym(h, "gst_element_get_static_pad");
    gst.current_caps = (__typeof__(gst.current_caps))dlsym(h, "gst_pad_get_current_caps");
    gst.caps_structure = (__typeof__(gst.caps_structure))dlsym(h, "gst_caps_get_structure");
    gst.structure_int = (__typeof__(gst.structure_int))dlsym(h, "gst_structure_get_int");
    gst.pad_is_linked = (__typeof__(gst.pad_is_linked))dlsym(h, "gst_pad_is_linked");
    gst.pad_send_event = (__typeof__(gst.pad_send_event))dlsym(h, "gst_pad_send_event");
    gst.event_new_eos = (__typeof__(gst.event_new_eos))dlsym(h, "gst_event_new_eos");
    gst.obj_unref = (__typeof__(gst.obj_unref))dlsym(h, "gst_object_unref");
    gst.add_probe = (__typeof__(gst.add_probe))dlsym(h, "gst_pad_add_probe");
    gst.remove_probe = (__typeof__(gst.remove_probe))dlsym(h, "gst_pad_remove_probe");
    gst.mini_ref = (__typeof__(gst.mini_ref))dlsym(h, "gst_mini_object_ref");
    if (!(gst.obj_get = (__typeof__(gst.obj_get))dlsym(RTLD_DEFAULT, "g_object_get"))) { say("GObject lacks g_object_get"); return -1; }
    gst.init(NULL, NULL);
    return 0;
}

/* Whether a flushing seek is safe yet. Desay's ducatih264decvpe (libgsttivpe.so, gst_vpe_event) walks its input buffer
 * pool on FLUSH_STOP without checking it exists, and the pool is only made once the stream's first buffers reach it
 * (gst_vpe_init_input_buffers). Car run, 2 December 2026: Safari resumed a video part-way, the start seek came 4 ms after
 * the duration was known, and the player died there (signal 11, fault address 0x78, pc libgsttivpe.so+0x99da). So every
 * seek waits until the video sink has caps: by then the decoder has made output, and its pool. */
static int video_w;   /* defined with video_h below */
static int video_flowing(void *p) {
    static int yes;
    void *sink, *pad, *caps;
    if (yes) return 1;
    if (!gst.static_pad || !gst.current_caps) return yes = video_w > 0;   /* cannot tell: as before the fix, nearly */
    if (!(sink = gst.bin_get(p, "vpsink"))) return yes = video_w > 0;     /* a VP_PIPELINE without the name */
    pad = gst.static_pad(sink, "sink"); caps = pad ? gst.current_caps(pad) : NULL;
    if (caps) { yes = 1; gst.unref_message(caps); }   /* gst_mini_object_unref: caps are mini objects */
    if (gst.obj_unref) { if (pad) gst.obj_unref(pad); gst.obj_unref(sink); }
    return yes;
}

/* ------------------------------------------------------------------ ILM: show the video above CarPlay's own */
/* Car run, 2 December 2026: CarPlay's own video surface is 20000000 + carplayservice's pid (20002414), but Desay's
 * sink did not use 20000000 + our pid, and adding that id to the layer added a surface that does not exist. So every
 * surface is listed first, and only a surface that exists is moved. VP_SURFACE names it when the guess is wrong. */
static int quiet_ilm;   /* repeats: no listing */
/* The decoded picture's size (decoder input caps; 0 until known). Car run, 2 December 2026: without vpe, ducatih264dec's
 * padded frames reach the screen whole: streaks above and a green band below the picture. gst-ducati pads H.264 by 32
 * columns left and 24 rows top (PADX, PADY), plus alignment right and 3 x 24 rows below. The surface's source rectangle
 * is set to the picture; VP_CROP=x,y,w,h overrides it (the picture's shape is kept either way). */
static int video_w, video_h, told_crop;
/* Zoom: a double tap on the picture (touch_thread) fills the screen from the middle, trimming just enough of the
 * picture's sides (or top and bottom) to lose the black bands, as VP_FILL does; the next double tap goes back. A new
 * picture (HLS restart) starts unzoomed. */
static volatile int zoom_on, zoom_req;
/* A long press on the picture (VP_STOP_PRESS_MS, default 1500, without moving) stops the video: the only way to stop
 * one the iPhone no longer controls (wcp-mirror's detached video). */
static volatile int stop_req;
#define VP_ZOOM_EXTRA 30   /* the double-tap zoom goes this many percent past fill */
static int via_vpe;   /* the pipeline scales with vpe: the buffer is the whole picture, already scaled */
static int direct;    /* the decoder straight into the sink, no vpe (tall HLS, cmd_play) */
/* Black bands: the picture is letterboxed (VP_FILL=1 fills and trims instead), and the other surfaces on our layer
 * (CarPlay's own) are hidden while we play, so the bands are black (car run, 2 December 2026: CarPlay's surface at
 * opacity 0 left black bands). Their opacity is put back on quit, SIGTERM, SIGINT or SIGHUP; VP_HIDE_OTHERS=0 keeps
 * them. A SIGKILL leaves them hidden until their owner shows them again. */
#define MAX_HIDDEN 16
static struct { unsigned id; double op; } hidden[MAX_HIDDEN];
static int n_hidden;
static int (*ilm_opacity)(unsigned, double);
static int (*ilm_commit)(void);
static int ilm_ready;   /* ilm_init done (raise_surface or restore_others) */
static void restore_others(void) {
    int i;
    if (!n_hidden) return;
    if (!ilm_opacity || !ilm_commit) {   /* a run started again for a seek may end before it raised its picture */
        void *h = dlopen("libilmControl.so.1.9.1", RTLD_NOW | RTLD_GLOBAL); int (*init)(void);
        init = h ? (int (*)(void))dlsym(h, "ilm_init") : NULL;
        if (init && (ilm_ready || !init())) {
            ilm_ready = 1;
            ilm_opacity = (int (*)(unsigned, double))dlsym(h, "ilm_surfaceSetOpacity");
            ilm_commit = (int (*)(void))dlsym(h, "ilm_commitChanges");
        }
        if (!ilm_opacity || !ilm_commit) { say("ILM: not loaded: %d surface(s) left hidden", n_hidden); return; }
    }
    for (i = 0; i < n_hidden; i++) ilm_opacity(hidden[i].id, hidden[i].op);
    ilm_commit();
    say("ILM: %d other surface(s) shown again", n_hidden);
    n_hidden = 0;
}
/* The radio plays ALSA "default" only while CarPlay media is its audio source. carplayservice's preload (play mode)
 * switches to it on "on" and back on "off" (src/libwcp-carplay/video_probe.c, vp_audio_thread). VP_AUDIO_SOURCE=0
 * leaves the radio's source alone. */
static int audio_source_on;
static void audio_source(int on) {
    const char *e = getenv("VP_AUDIO_SOURCE"); int fd;
    if (on == audio_source_on || (e && !strcmp(e, "0"))) return;
    fd = open("/tmp/run/wcp/video-audio", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { if (on) say("audio: no source switch (carplayservice not in play mode?): %s", strerror(errno)); return; }
    if (write(fd, on ? "on\n" : "off\n", on ? 3 : 4) < 0) {}
    close(fd);
    audio_source_on = on;
    if (on) say("audio: asked carplayservice for the CarPlay media source");
}
static void quit_signal(int sig) { say("signal %d: quitting", sig); restore_others(); audio_source(0); _exit(128 + sig); }
/* Best effort: where it happened (thread, fault address, pc and lr with the library and symbol each falls in, and the
 * stack limit), then the screen and the radio's source are put back. */
static void crash_where(const char *what, uintptr_t a) {
    Dl_info d;
    if (a && dladdr((void *)a, &d) && d.dli_fname)
        say("CRASH:   %s 0x%08lx = %s+0x%lx (%s+0x%lx)", what, (unsigned long)a, d.dli_fname,
            (unsigned long)(a - (uintptr_t)d.dli_fbase), d.dli_sname ? d.dli_sname : "?",
            (unsigned long)(d.dli_saddr ? a - (uintptr_t)d.dli_saddr : 0));
    else say("CRASH:   %s 0x%08lx", what, (unsigned long)a);
}
static void crash_signal(int sig, siginfo_t *si, void *uc_) {
    char name[20] = "?"; struct rlimit rl; pthread_attr_t at; size_t ss = 0;
    pthread_getname_np(pthread_self(), name, sizeof name);
    if (!pthread_getattr_np(pthread_self(), &at)) { pthread_attr_getstacksize(&at, &ss); pthread_attr_destroy(&at); }
    getrlimit(RLIMIT_STACK, &rl);
    say("CRASH: signal %d, fault address %p, thread %ld '%s'%s, stack %lu KB (limit %ld KB)", sig, si ? si->si_addr : NULL,
        (long)syscall(SYS_gettid), name, (long)syscall(SYS_gettid) == (long)getpid() ? " (main)" : "",
        (unsigned long)(ss / 1024), rl.rlim_cur == RLIM_INFINITY ? -1L : (long)(rl.rlim_cur / 1024));
#ifdef __arm__
    if (uc_) {
        ucontext_t *uc = uc_;
        crash_where("pc", uc->uc_mcontext.arm_pc);
        crash_where("lr", uc->uc_mcontext.arm_lr);
        say("CRASH:   sp 0x%08lx", (unsigned long)uc->uc_mcontext.arm_sp);
    }
#endif
    restore_others(); audio_source(0); signal(sig, SIG_DFL); raise(sig);
}
static int raise_surface(void) {
    typedef unsigned t_s;
    int (*ilm_init)(void); int (*all)(int *, t_s **); int (*on_layer)(unsigned, int *, t_s **);
    int (*set_order)(unsigned, t_s *, int); int (*visible)(t_s, int); int (*opacity)(t_s, double); int (*commit)(void);
    int (*add)(unsigned, t_s); int (*dest)(t_s, unsigned, unsigned, unsigned, unsigned);
    int (*src)(t_s, unsigned, unsigned, unsigned, unsigned); int (*props)(t_s, void *);
    unsigned cx = 0, cy = 0, cw = 0, ch = 0;
    void *h = dlopen("libilmControl.so.1.9.1", RTLD_NOW | RTLD_GLOBAL);
    unsigned rx = 0, ry = 0, rw = 800, rh = 480;
    static int told_rect;
    const char *e = getenv("VP_RAISE"); unsigned layer = 2000; t_s me = 20000000u + (unsigned)getpid(), *ids = NULL, *lids = NULL, *order;
    int n = 0, ln = 0, i, k = 0, exists = 0, on = 0;
    if (e && !strcmp(e, "0")) return 1;
    if (getenv("VP_SURFACE")) me = (t_s)strtoul(getenv("VP_SURFACE"), NULL, 10);
    if (getenv("VP_LAYER")) layer = (unsigned)strtoul(getenv("VP_LAYER"), NULL, 10);
    if (!h) { say("ILM control not loaded: %s", dlerror()); return 1; }
    ilm_init = (int (*)(void))dlsym(RTLD_DEFAULT, "ilm_init");
    all = (int (*)(int *, t_s **))dlsym(RTLD_DEFAULT, "ilm_getSurfaceIDs");
    on_layer = (int (*)(unsigned, int *, t_s **))dlsym(RTLD_DEFAULT, "ilm_getSurfaceIDsOnLayer");
    set_order = (int (*)(unsigned, t_s *, int))dlsym(RTLD_DEFAULT, "ilm_layerSetRenderOrder");
    visible = (int (*)(t_s, int))dlsym(RTLD_DEFAULT, "ilm_surfaceSetVisibility");
    /* t_ilm_float is double in this ILM build: libilmControl.so.1.9.1 reads d0 (vmov.f64 d8, d0; REA, 2 December 2026).
     * Declared as float, 1.0f went in s0 only and the library read about 0, so the refresh below hid the surface. */
    opacity = (int (*)(t_s, double))dlsym(RTLD_DEFAULT, "ilm_surfaceSetOpacity");
    commit = (int (*)(void))dlsym(RTLD_DEFAULT, "ilm_commitChanges");
    ilm_opacity = opacity; ilm_commit = commit;
    add = (int (*)(unsigned, t_s))dlsym(RTLD_DEFAULT, "ilm_layerAddSurface");
    dest = (int (*)(t_s, unsigned, unsigned, unsigned, unsigned))dlsym(RTLD_DEFAULT, "ilm_surfaceSetDestinationRectangle");
    src = (int (*)(t_s, unsigned, unsigned, unsigned, unsigned))dlsym(RTLD_DEFAULT, "ilm_surfaceSetSourceRectangle");
    props = (int (*)(t_s, void *))dlsym(RTLD_DEFAULT, "ilm_getPropertiesOfSurface");
    if (getenv("VP_RECT")) sscanf(getenv("VP_RECT"), "%u,%u,%u,%u", &rx, &ry, &rw, &rh);
    if (!ilm_init || !all || !on_layer || !set_order || !visible || !opacity || !commit || !add) { say("ILM functions missing"); return 1; }
    if (!ilm_ready) { if (ilm_init()) { say("ilm_init failed"); return 0; } ilm_ready = 1; }
    if (!all(&n, &ids) && n > 0) {
        char line[600]; size_t used = 0;
        for (i = 0; i < n && used < sizeof line - 16; i++) {
            used += (size_t)snprintf(line + used, sizeof line - used, " %u", ids[i]);
            if (ids[i] == me) exists = 1;
        }
        if (!quiet_ilm) say("ILM: surfaces:%s", line);
    }
    if (!on_layer(layer, &ln, &lids) && ln > 0)
        for (i = 0; i < ln; i++) { if (!quiet_ilm) say("ILM: layer %u has surface %u", layer, lids[i]); if (lids[i] == me) on = 1; }
    if (!exists) {
        say("ILM: no surface %u yet", me);
        free(ids); free(lids); return 0;
    }
    {
        /* What the surface has now. ilmSurfaceProperties in this build (ilmservice's surface callback reads the buffer
         * size at 0x18): double opacity; source x, y, w, h; buffer w, h; destination x, y, w, h; orientation; visibility. */
        unsigned char pr[512]; unsigned u[12]; double op = -1;
        int top = on && ln > 0 && lids[ln - 1] == me, same;
        memset(pr, 0, sizeof pr); memset(u, 0, sizeof u);
        if (props && !props(me, pr)) { memcpy(&op, pr, 8); memcpy(u, pr + 8, sizeof u); }
        /* u: 0-3 source, 4-5 buffer, 6-9 destination, 10 orientation, 11 visibility */
        if (video_w > 0 && video_h > 0 && u[4] && u[5] &&
                 (via_vpe || (u[4] >= (unsigned)video_w && u[5] >= (unsigned)video_h))) {   /* vpe scales: 1080p comes as 800x480 */
            /* The picture inside the buffer, and its true shape (aw:ah). Car runs, 2 December 2026:
             * - decoder straight to the sink: buffer 640x464 for 640x360. The sink shows the padded frame from its
             *   corner at the picture's width, so the 32 padding columns are on the left inside it and the picture's
             *   last 32 columns are outside: the picture is x 32 to the buffer's edge, y 24 to 24 + height.
             * - through vpe (the default): buffer 800x480, the whole picture scaled to the screen's size. */
            unsigned aw = (unsigned)video_w, ah = (unsigned)video_h;
            if (via_vpe) { cx = 0; cy = 0; cw = u[4]; ch = u[5]; }
            else if (direct) {
                /* Car runs, 9 December 2026 (HLS screen cast, buffer 592x1376 for 592x1280): x 32 cut a sliver off
                 * the left, x 0 one off the right; x 16, 576 wide, showed it whole. The rows above are padding. */
                cx = 16; cy = u[5] - ah >= 48 ? 24 : 0;
                cw = aw - 16 < u[4] - cx ? aw - 16 : u[4] - cx; ch = ah;
                aw = cw;
            } else {
                cx = u[5] - ah >= 48 ? 32 : 0; cy = u[5] - ah >= 48 ? 24 : 0;
                cw = aw < u[4] - cx ? aw : u[4] - cx; ch = ah;
                aw = cw;   /* square pixels: the shape is what is left */
            }
            /* VP_CROP=x,y,w,h: the picture's rectangle in the buffer, by hand; the shape still fits the screen. */
            if (getenv("VP_CROP") && sscanf(getenv("VP_CROP"), "%u,%u,%u,%u", &cx, &cy, &cw, &ch) == 4 && cw && ch) {
                aw = cw; ah = ch;
            }
            /* Fill the destination (car run: letterboxing let CarPlay show above and below): trim the picture's sides
             * or top and bottom to the destination's shape, so nothing is stretched. The default fits it inside. */
            if (getenv("VP_FILL") || zoom_on) {
                if ((unsigned long)aw * rh > (unsigned long)ah * rw) { unsigned nw = (unsigned)((unsigned long long)cw * rw * ah / ((unsigned long long)rh * aw)); cx += (cw - nw) / 2; cw = nw; }
                else { unsigned nh = (unsigned)((unsigned long long)ch * rh * aw / ((unsigned long long)rw * ah)); cy += (ch - nh) / 2; ch = nh; }
                if (zoom_on) {   /* a little past fill: VP_ZOOM_EXTRA percent more, still centred */
                    unsigned nw = cw * 100 / (100 + VP_ZOOM_EXTRA), nh = ch * 100 / (100 + VP_ZOOM_EXTRA);
                    cx += (cw - nw) / 2; cw = nw; cy += (ch - nh) / 2; ch = nh;
                }
            } else {
                if ((unsigned long)aw * rh > (unsigned long)ah * rw) { unsigned nh = rw * ah / aw; ry += (rh - nh) / 2; rh = nh; }
                else { unsigned nw = rh * aw / ah; rx += (rw - nw) / 2; rw = nw; }
            }
            if (!told_crop) say("ILM: buffer %ux%u, video %dx%d", u[4], u[5], video_w, video_h);
        }
        /* Hide the others on our layer, remembering their opacity once; checked on every pass, since their owner may
         * show them again. */
        if (ilm_opacity && props && !(getenv("VP_HIDE_OTHERS") && !strcmp(getenv("VP_HIDE_OTHERS"), "0"))) {
            int hid = 0;
            for (i = 0; i < ln; i++) {
                unsigned char q[512]; double o = 0; int j, known = 0;
                if (lids[i] == me || props(lids[i], q)) continue;
                memcpy(&o, q, 8);
                if (o < 0.01) continue;
                for (j = 0; j < n_hidden; j++) if (hidden[j].id == lids[i]) known = 1;
                if (!known && n_hidden < MAX_HIDDEN) { hidden[n_hidden].id = lids[i]; hidden[n_hidden].op = o; n_hidden++; }
                ilm_opacity(lids[i], 0.0); hid++;
                say("ILM: surface %u hidden (opacity was %.2f)", lids[i], o);
            }
            if (hid) ilm_commit();
        }
        if (u[4] && u[5]) {   /* for the controls (vp_overlay.c): the picture's buffer, the part shown, and where */
            pthread_mutex_lock(&ov_lock);
            ov_g.pw = u[4]; ov_g.ph = u[5]; ov_g.cx = cx; ov_g.cy = cy; ov_g.cw = cw; ov_g.ch = ch;
            ov_g.rx = rx; ov_g.ry = ry; ov_g.rw = rw; ov_g.rh = rh;
            pthread_mutex_unlock(&ov_lock);
        }
        same = top && op > 0.99 && u[11] && u[6] == rx && u[7] == ry && u[8] == rw && u[9] == rh &&
               (!cw || (u[0] == cx && u[1] == cy && u[2] == cw && u[3] == ch));
        if (same) { free(ids); free(lids); return 1; }
        /* Car run, 2 December 2026: the picture flashed. ilmservice's ilm_surface_config (opacity 0, full-buffer
         * rectangles) runs on every "configured" notification, not once: log whatever was changed behind our back. */
        if (quiet_ilm) {
            static unsigned long fixes;
            if (++fixes <= 50 || fixes % 50 == 0)
                say("ILM: put back (#%lu): %s opacity %.2f vis %u src %u,%u %ux%u buf %ux%u dst %u,%u %ux%u", fixes,
                    !on ? "off layer," : !top ? "not on top," : "", op, u[11], u[0], u[1], u[2], u[3], u[4], u[5],
                    u[6], u[7], u[8], u[9]);
        }
        if (!on) { say("ILM: surface %u is not on layer %u; adding it", me, layer); add(layer, me); }
        if (!top) {
            order = calloc((size_t)ln + 1, sizeof *order);
            if (order) {
                for (i = 0; i < ln; i++) if (lids[i] != me) order[k++] = lids[i];
                order[k++] = me;
                set_order(layer, order, k);
                free(order);
            }
        }
        if (!u[11]) visible(me, 1);
        if (!(op > 0.99)) opacity(me, 1.0);
        if (src && cw && ch) {
            src(me, cx, cy, cw, ch);
            if (!told_crop++) say("ILM: source rectangle %u,%u %ux%u", cx, cy, cw, ch);
        }
        if (dest) dest(me, rx, ry, rw, rh);
    }
    {
        int c = commit();
        if (!told_rect++) say("ILM: surface %u on top of layer %u at %u,%u %ux%u (commit %d)", me, layer, rx, ry, rw, rh, c);
    }
    free(ids); free(lids);
    return 1;
}

/* ------------------------------------------------------------------ touches on the picture: double tap zooms
 * REA/Ghidra of SW0317, 9 December 2026: carplayservice reads the touch screen itself (libinput on the maXTouch,
 * /dev/input/event0; SVPCarPlay_TouchEvent::HandleEvent) and posts each touch to the iPhone as a HID report
 * (carplayserver_SingleTouchReport). weston and devicemgr read it too. While our picture is up (CarPlay's surfaces
 * hidden) the device is taken here with EVIOCGRAB, so the iPhone does not get taps on a CarPlay screen nobody can
 * see; it is let go when the picture goes, and the kernel lets go when this process ends or crashes (and on the
 * execv of an HLS restart: the descriptor is close-on-exec). The grab is taken and let go only with no finger down,
 * so carplayservice never sees half a touch. If the grab fails, double taps still work, but the iPhone gets them. */
#define VP_TAP_MS 300        /* a tap: down to up within this, */
#define VP_TAP_MOVE 30       /* moving at most this many screen pixels; */
#define VP_DOUBLE_MS 400     /* a double tap: the second tap's down within this of the first's up, */
#define VP_DOUBLE_MOVE 60    /* and this near it */
static volatile int touch_shown;   /* the picture is up and CarPlay's surfaces hidden (the main loop sets it) */
static long now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void *touch_thread(void *unused) {
    struct input_absinfo ax, ay; struct pollfd pf; struct input_event ev[32];
    int fd, grabbed = 0, refused = 0, btn = 0, was = 0, x = 0, y = 0, dx = 0, dy = 0, tx = 0, ty = 0, moved = 0, hit = OV_NONE;
    long dt = 0, tap_up = 0, press_ms = getenv("VP_STOP_PRESS_MS") ? atol(getenv("VP_STOP_PRESS_MS")) : 1500;
    (void)unused;
    thread_setup("vp-touch");
    fd = open("/dev/input/touchscreen0", O_RDONLY | O_CLOEXEC);
    if (fd < 0) fd = open("/dev/input/event0", O_RDONLY | O_CLOEXEC);
    if (fd < 0) { say("touch: no touch screen (%s): no double-tap zoom", strerror(errno)); return NULL; }
    if (ioctl(fd, EVIOCGABS(ABS_X), &ax) || ioctl(fd, EVIOCGABS(ABS_Y), &ay) || ax.maximum <= ax.minimum || ay.maximum <= ay.minimum) {
        say("touch: no X/Y range: no double-tap zoom"); close(fd); return NULL;
    }
    pf.fd = fd; pf.events = POLLIN;
    for (;;) {
        int want = touch_shown, r, i, n;
        if (want != grabbed && !btn && !(want && refused)) {
            if (!ioctl(fd, EVIOCGRAB, want ? 1 : 0)) { grabbed = want; say("touch: %s", want ? "taken (taps no longer reach the iPhone)" : "given back"); }
            else if (want) { refused = 1; say("touch: could not take it (%s): taps reach the iPhone too", strerror(errno)); }
        }
        if (!want) refused = 0;
        /* A single tap shows the controls, once no second tap (zoom) came. */
        if (ov_enabled && tap_up && !btn && now_ms() - tap_up > VP_DOUBLE_MS) {
            tap_up = 0;
            if (touch_shown) { ov_vis = 1; ov_shown_at = now_ms(); }
        }
        if ((r = poll(&pf, 1, 100)) <= 0) { if (r < 0 && errno != EINTR) break; continue; }
        if ((n = (int)read(fd, ev, sizeof ev)) <= 0) { if (n < 0 && errno == EINTR) continue; break; }
        for (i = 0; i < n / (int)sizeof ev[0]; i++) {
            if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH) btn = ev[i].value != 0;
            else if (ev[i].type == EV_ABS && ev[i].code == ABS_X) x = (int)((long)(ev[i].value - ax.minimum) * 800 / (ax.maximum - ax.minimum + 1));
            else if (ev[i].type == EV_ABS && ev[i].code == ABS_Y) y = (int)((long)(ev[i].value - ay.minimum) * 480 / (ay.maximum - ay.minimum + 1));
            else if (ev[i].type == EV_SYN && ev[i].code == SYN_REPORT) {
                long now = now_ms();
                if (btn && !was) {   /* down */
                    dx = x; dy = y; dt = now; moved = 0; hit = OV_NONE;
                    if (ov_vis && touch_shown) {
                        hit = ov_hit(x, y); ov_shown_at = now;
                        if (hit == OV_BAR && ov_dur_ms > 0) { ov_dragging = 1; ov_drag_ms = ov_bar_ms(x, ov_dur_ms); }
                        else ov_press = hit == OV_BAR ? OV_NONE : hit;
                    }
                } else if (btn) {    /* moving */
                    if (abs(x - dx) > VP_TAP_MOVE || abs(y - dy) > VP_TAP_MOVE) moved = 1;
                    if (ov_dragging) { ov_drag_ms = ov_bar_ms(x, ov_dur_ms); ov_shown_at = now; }
                    else if (moved && ov_press) ov_press = OV_NONE;
                }
                if (btn && !moved && touch_shown && !stop_req && !ov_vis && now - dt >= press_ms) {
                    stop_req = 1; say("touch: long press on the picture: stopping");
                } else if (was && !btn) {   /* up */
                    if (ov_dragging) {   /* let go on the bar: there */
                        seek_req = ov_drag_ms; ov_dragging = 0; ov_drag_ms = -1; ov_shown_at = now;
                    } else if (ov_vis && touch_shown) {
                        int act = moved ? OV_NONE : ov_press;
                        ov_press = OV_NONE; ov_shown_at = now; tap_up = 0;
                        if (hit == OV_NONE && !moved && now - dt <= VP_TAP_MS) ov_vis = 0;   /* a tap beside them hides them */
                        else if (act == OV_CLOSE) { stop_req = 1; say("touch: close"); }
                        else if (act == OV_PLAY) pause_req = 1;
                        else if (act == OV_BACK) seek_rel_req = -OV_SKIP_MS;
                        else if (act == OV_FWD) seek_rel_req = OV_SKIP_MS;
                    } else if (!touch_shown || moved || now - dt > VP_TAP_MS) tap_up = 0;
                    else if (tap_up && dt - tap_up <= VP_DOUBLE_MS && abs(dx - tx) <= VP_DOUBLE_MOVE && abs(dy - ty) <= VP_DOUBLE_MOVE) {
                        zoom_req = 1; tap_up = 0;
                    } else { tap_up = now; tx = dx; ty = dy; }
                }
                was = btn;
            }
        }
    }
    say("touch: read failed (%s): no more double-tap zoom", strerror(errno));
    close(fd);
    return NULL;
}

/* ------------------------------------------------------------------ waking Desay's sink
 * Desay's waylandsink (libgstwaylandsink.so, REA/Ghidra 2 December 2026) attaches and commits the first frame, then
 * blocks in wl_display_dispatch() before it creates its ILM surface (ilm_surfaceCreate, id 20000000 + pid). A surface
 * without an ILM id is never shown, so no frame callback comes and the pipeline stops at position 0 (car run). The
 * stock player supplies its own display. Here a wl_display.sync request is sent on the sink's own connection (property
 * "wayland-display" = its display struct, whose first word is the wl_display) every 20 ms until the surface is up;
 * the compositor's answer makes the blocked dispatch return. */
static volatile int kick_stop;
static void *kick_thread(void *pipeline) {
    thread_setup("vp-kick");
    /* GStreamer loads plugins privately, so the sink's libwayland-client is not visible to RTLD_DEFAULT (car run):
     * open it by name; it is the same library the sink uses. */
    void *wl = dlopen("libwayland-client.so.0", RTLD_NOW);
    void *(*marshal)(void *, uint32_t, const void *, ...) = wl ? (void *(*)(void *, uint32_t, const void *, ...))dlsym(wl, "wl_proxy_marshal_constructor") : NULL;
    int (*flush)(void *) = wl ? (int (*)(void *))dlsym(wl, "wl_display_flush") : NULL;
    const void *cb_iface = wl ? dlsym(wl, "wl_callback_interface") : NULL;
    void *sink = NULL, *ds = NULL; unsigned long kicks = 0;
    if (!marshal || !flush || !cb_iface) { say("wayland client functions missing (%s); sink not woken", wl ? "symbols" : dlerror()); return NULL; }
    int (*get_error)(void *) = wl ? (int (*)(void *))dlsym(wl, "wl_display_get_error") : NULL;
    const char *km = getenv("VP_KICK_MAX_MS"); long max_kicks = (km ? atol(km) : 30000) / 20;
    while (!kick_stop) {
        if (!sink) sink = gst.bin_get(pipeline, "vpsink");
        if (sink && !ds) gst.obj_get(sink, "wayland-display", &ds, NULL);
        /* Car, 15 December 2026: kicked for 20 s with no frame (input held), the connection broke and libwayland aborted
         * the whole player in the next request ("Error sending request: Broken pipe"). So: never on a connection with
         * an error, and at most VP_KICK_MAX_MS (default 30000). */
        if (ds && *(void **)ds && get_error && get_error(*(void **)ds)) { say("sink's Wayland connection failed: no more waking"); break; }
        if (kicks >= (unsigned long)max_kicks) { say("sink not shown after %ld ms of waking; given up", max_kicks * 20); break; }
        if (ds && *(void **)ds) {
            marshal(*(void **)ds, 0 /* wl_display.sync */, cb_iface, NULL);
            flush(*(void **)ds);
            if (++kicks == 1) say("waking the sink's Wayland connection");
        }
        usleep(20000);
    }
    say("sink woken %lu times", kicks);
    return NULL;
}

/* ------------------------------------------------------------------ play */
/* ------------------------------------------------------------------ sound
 * The radio's own CarPlay media audio (libcarplayserver PlaybackPcmInit, REA, 2 December 2026) goes to ALSA "default",
 * which asound.conf makes hw:MIB2HiFi, the main channel, once sourcemgr has made the CarPlay media source (25) active.
 * Phone, Siri and prompts go through PulseAudio (streams sv-as-carplay-*) to hw:MIB2AuxSound instead. So the video's
 * sound goes to "default" too, and is heard while CarPlay media is the radio's source. hw:MIB2HiFi is a plain hw
 * device, not dmix: if carplayservice has it open (the iPhone's own media stream), it is busy. Started from Safari
 * (car run, 2 December 2026) the iPhone sets up its music stream (102) just before the video and tears it down about
 * 0.2 s after insertPlayQueueItem: the player found the device busy 10 ms before it was freed. So a busy device is
 * waited for (VP_AUDIO_WAIT_MS, default 5000). PulseAudio is no fallback: the radio's pulsesink is built against
 * another GStreamer ("GstPulseRingBuffer is smaller than the parent type", then CRITICALs, and the pipeline never
 * starts). Still busy: the video plays without sound (fakesink). There is no faad on the radio: AAC is decoded by Cidana's plugin (libgstciaudec.so), whose
 * elements are named ci_<codec>dec from its table (REA): ci_aacdec. Car run: "ciaudec" is not an element. VP_AUDIO=0 plays no sound;
 * VP_AUDIO_SINK sets the whole sink, properties included ("alsasink device=... provide-clock=false"). */
static int audio_silent;   /* no sound device: the radio's source is left alone */
static const char *audio_sink(void) {
    static char sink[200];
    const char *e = getenv("VP_AUDIO_SINK"), *dev = getenv("VP_ALSA_DEVICE");
    void *a; int (*open_)(void **, const char *, int, int); int (*close_)(void *); const char *(*strerr)(int); void *pcm = NULL; int r;
    if (e) return e;
    if (!dev) dev = "default";
    snprintf(sink, sizeof sink, "alsasink device=%s provide-clock=false", dev);
    if (!(a = dlopen("libasound.so.2", RTLD_NOW))) { say("audio: libasound not loaded; trying %s anyway", sink); return sink; }
    open_ = (int (*)(void **, const char *, int, int))dlsym(a, "snd_pcm_open");
    close_ = (int (*)(void *))dlsym(a, "snd_pcm_close");
    strerr = (const char *(*)(int))dlsym(a, "snd_strerror");
    if (!open_ || !close_) return sink;
    {
        /* HLS: a live stream's old segments are gone within seconds (car run, 9 December 2026: 5 s waited, the first
         * three segments answered 404), and a screen mirror has no sound anyway, so the wait is short. */
        const char *w = getenv("VP_AUDIO_WAIT_MS"); long wait_ms = w ? atol(w) : hls.on ? 500 : 5000, waited = 0;
        while ((r = open_(&pcm, dev, 0 /* playback */, 1 /* SND_PCM_NONBLOCK */)) < 0 && waited < wait_ms) {
            if (!waited) say("audio: ALSA %s busy (%s); waiting up to %ld ms", dev, strerr ? strerr(r) : "?", wait_ms);
            usleep(100000); waited += 100;
        }
        if (r < 0) {
            say("audio: ALSA %s still cannot be opened (%s): no sound", dev, strerr ? strerr(r) : "?");
            audio_silent = 1;
            return "fakesink sync=true";
        }
        close_(pcm);
        say("audio: ALSA %s is free%s", dev, waited ? " now" : "");
        if (waited) say("audio: waited %ld ms", waited);
    }
    return sink;
}

/* ------------------------------------------------------------------ Opus sound (Plex's Matroska HLS)
 * Plex for iOS (its "next" player) has its server send Opus in Matroska (car, 15 December 2026: tracks
 * V_MPEG4/ISO/AVC, A_OPUS). The radio's GStreamer has no Opus decoder, Desay's ci_ decoders have none either, and its
 * matroskademux (1.2) does not know Opus: the audio pad comes with no caps. So the pad is linked by name to an appsink,
 * which hands each Opus packet over at its presentation time (sync), and a thread of ours decodes it with the radio's
 * libopus (/svp/lib, 1.1.3, the one carplayservice uses for CarPlay's own Opus) and writes it to ALSA, mixed to stereo
 * 16-bit at 48 kHz. The decoder's set-up comes from the track's OpusHead (RFC 7845): channels, pre-skip, output gain,
 * and the channel mapping (family 0: mono or stereo; family 1: up to 8, Vorbis order). */
static struct {
    int channels, preskip, family, streams, coupled; double gain; unsigned char map[8];
    volatile int stop, done;
} op;
/* Reads an OpusHead (at h, n bytes). 1 if it can be decoded here. */
static int opus_head(const unsigned char *h, int n) {
    int i;
    if (n < 19 || memcmp(h, "OpusHead", 8)) return 0;
    op.channels = h[9]; op.preskip = h[10] | h[11] << 8;
    op.gain = pow(10.0, (double)(int16_t)(h[16] | h[17] << 8) / 256.0 / 20.0); op.family = h[18];
    if (op.channels < 1 || op.channels > 8) { say("hls: Opus with %d channels: no sound", op.channels); return 0; }
    if (op.family == 0) {
        if (op.channels > 2) return 0;
        op.streams = 1; op.coupled = op.channels - 1; op.map[0] = 0; op.map[1] = 1;
    } else {
        if (n < 21 + op.channels) return 0;
        op.streams = h[19]; op.coupled = h[20];
        for (i = 0; i < op.channels; i++) op.map[i] = h[21 + i];
    }
    say("hls: Opus, %d channel(s), mapping family %d (%d stream(s), %d coupled), pre-skip %d, gain %.2f",
        op.channels, op.family, op.streams, op.coupled, op.preskip, op.gain);
    return 1;
}
/* Left and right weights of each channel, by count, in Vorbis order (RFC 7845 5.1.1.2). */
static void opus_weights(int ch, float *wl, float *wr) {
    static const float c = 0.7071f; int i;
    for (i = 0; i < 8; i++) wl[i] = wr[i] = 0;
    switch (ch) {
    case 1: wl[0] = wr[0] = 1; break;
    case 2: wl[0] = 1; wr[1] = 1; break;
    case 3: wl[0] = 1; wl[1] = wr[1] = c; wr[2] = 1; break;                                    /* L C R */
    case 4: wl[0] = 1; wr[1] = 1; wl[2] = c; wr[3] = c; break;                                 /* FL FR RL RR */
    case 5: wl[0] = 1; wl[1] = wr[1] = c; wr[2] = 1; wl[3] = c; wr[4] = c; break;               /* FL C FR RL RR */
    case 6: wl[0] = 1; wl[1] = wr[1] = c; wr[2] = 1; wl[3] = c; wr[4] = c; wl[5] = wr[5] = c; break;   /* + LFE */
    case 7: wl[0] = 1; wl[1] = wr[1] = c; wr[2] = 1; wl[3] = c; wr[4] = c; wl[5] = wr[5] = c * c; wl[6] = wr[6] = c; break;
    default: wl[0] = 1; wl[1] = wr[1] = c; wr[2] = 1; wl[3] = c; wr[4] = c; wl[5] = c; wr[6] = c; wl[7] = wr[7] = c; break;
    }
    {   /* no clipping at full scale: each side's weights sum to at most 1 */
        float sl = 0, sr = 0;
        for (i = 0; i < ch; i++) { sl += wl[i]; sr += wr[i]; }
        for (i = 0; i < ch; i++) { if (sl > 1) wl[i] /= sl; if (sr > 1) wr[i] /= sr; }
    }
}
/* The sound output, in a process of its own ("vp-player audio 3"), claimed early and held until the video ends.
 * carplayservice opens ALSA "default" (hw:MIB2HiFi) in blocking mode (libcarplayserver PlaybackPcmInit,
 * snd_pcm_open(..., 0, 0), REA 16 December 2026): while it is held, CarPlay's open waits, and its sound comes back by
 * itself when it is let go. Handing the video to wcp-mirror ends the CarPlay session, which releases the device for a
 * few seconds before CarPlay reconnects; this takes it in that gap (tried every 50 ms), so the iPhone's own playback of
 * the same video (Plex goes on playing on the phone) is not heard over ours (car, 15 December 2026). A process of its
 * own so that it holds on through a seek, for which the player starts itself again: its pipe (fd 3, 48 kHz stereo
 * S16) stays open across that, and at its end (the last player gone) the device is let go. */
static int cmd_audio(int fd) {
    void *asd = dlopen("libasound.so.2", RTLD_NOW), *pcm = NULL; long tries = 0, frames = 0; int r, carry = 0;
    const char *dev = getenv("VP_ALSA_DEVICE");
    int (*a_open)(void **, const char *, int, int); int (*a_params)(void *, int, int, unsigned, unsigned, int, unsigned);
    int (*a_nonblock)(void *, int); long (*a_write)(void *, const void *, unsigned long); int (*a_recover)(void *, int, int);
    int (*a_close)(void *); const char *(*a_err)(int);
    static unsigned char buf[16384];
    if (!dev) dev = "default";
    if (!asd) { say("audio: libasound not loaded: no sound"); return 1; }
    a_open = (int (*)(void **, const char *, int, int))dlsym(asd, "snd_pcm_open");
    a_params = (int (*)(void *, int, int, unsigned, unsigned, int, unsigned))dlsym(asd, "snd_pcm_set_params");
    a_nonblock = (int (*)(void *, int))dlsym(asd, "snd_pcm_nonblock");
    a_write = (long (*)(void *, const void *, unsigned long))dlsym(asd, "snd_pcm_writei");
    a_recover = (int (*)(void *, int, int))dlsym(asd, "snd_pcm_recover");
    a_close = (int (*)(void *))dlsym(asd, "snd_pcm_close");
    a_err = (const char *(*)(int))dlsym(asd, "snd_strerror");
    if (!a_open || !a_params || !a_nonblock || !a_write || !a_recover || !a_close || !a_err) { say("audio: libasound lacks a function"); return 1; }
    for (;;) {
        struct pollfd pf = { fd, POLLIN, 0 }; ssize_t n;
        if (!pcm) {   /* not yet ours: tried every 50 ms; the sound meanwhile is read and dropped */
            if ((r = a_open(&pcm, dev, 0 /* playback */, 1 /* SND_PCM_NONBLOCK */)) < 0) {
                pcm = NULL;
                if (!tries++) say("audio: ALSA %s busy (CarPlay's sound); taking it as soon as it is free", dev);
            } else {
                a_nonblock(pcm, 0);
                /* S16_LE (2), RW_INTERLEAVED (3), stereo, 48 kHz, resampling allowed, 0.1 s of buffer */
                if ((r = a_params(pcm, 2, 3, 2, 48000, 1, 100000)) < 0) { say("audio: ALSA set-up failed (%s)", a_err(r)); a_close(pcm); return 1; }
                say("audio: ALSA %s taken after %ld ms; CarPlay's sound waits until the video ends", dev, tries * 50);
                note("audio: output taken after %ld ms (CarPlay's sound held off)", tries * 50);
            }
        }
        if (poll(&pf, 1, pcm ? 1000 : 50) <= 0) continue;
        if ((n = read(fd, buf + carry, sizeof buf - (size_t)carry)) <= 0) break;   /* every player gone */
        n += carry;
        if (pcm) {
            unsigned long fr = (unsigned long)n / 4; const unsigned char *q = buf;
            while (fr > 0) {
                long w = a_write(pcm, q, fr);
                if (w < 0) { if (a_recover(pcm, (int)w, 1) < 0) { say("audio: ALSA write failed (%s)", a_err((int)w)); break; } continue; }
                q += w * 4; fr -= (unsigned long)w; frames += w;
            }
        }
        carry = (int)(n % 4);
        if (carry) memmove(buf, buf + n - carry, (size_t)carry);
    }
    if (pcm) a_close(pcm);
    say("audio: %ld ms played; ALSA given back (CarPlay's sound comes back)", frames / 48);
    return 0;
}
static void *opus_thread(void *pipeline) {
    void *app = NULL, *lib = NULL, *sink = NULL, *dec = NULL;
    void *(*pull)(void *) = NULL; void *(*get_buffer)(void *) = NULL; size_t (*buf_size)(void *) = NULL;
    size_t (*extract)(void *, size_t, void *, size_t) = NULL;
    void *(*create)(int, int, int, int, const unsigned char *, int *) = NULL;
    int (*decode)(void *, const unsigned char *, int, float *, int, int) = NULL; void (*destroy)(void *) = NULL;
    static unsigned char pkt[65536]; static float pcmf[5760 * 8]; static int16_t out[5760 * 2];
    float wl[8], wr[8]; int err = 0, skip = op.preskip; long packets = 0, frames = 0, dropped = 0;
    thread_setup("vp-opus");
    app = dlopen("/svp/lib/gstreamer/libs/libgstapp-1.0.so.0", RTLD_NOW);
    if (!app) app = dlopen("libgstapp-1.0.so.0", RTLD_NOW);
    lib = dlopen("/svp/lib/libopus.so.0", RTLD_NOW);
    if (!lib) lib = dlopen("libopus.so.0", RTLD_NOW);
    if (!app || !lib) { say("opus: %s not loaded: no sound", !app ? "libgstapp" : "libopus"); goto out; }
    pull = (void *(*)(void *))dlsym(app, "gst_app_sink_pull_sample");
    get_buffer = (void *(*)(void *))dlsym(RTLD_DEFAULT, "gst_sample_get_buffer");
    buf_size = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "gst_buffer_get_size");
    extract = (size_t (*)(void *, size_t, void *, size_t))dlsym(RTLD_DEFAULT, "gst_buffer_extract");
    create = (void *(*)(int, int, int, int, const unsigned char *, int *))dlsym(lib, "opus_multistream_decoder_create");
    decode = (int (*)(void *, const unsigned char *, int, float *, int, int))dlsym(lib, "opus_multistream_decode_float");
    destroy = (void (*)(void *))dlsym(lib, "opus_multistream_decoder_destroy");
    if (!pull || !get_buffer || !buf_size || !extract || !create || !decode || !destroy) { say("opus: a function is missing: no sound"); goto out; }
    if (!(sink = gst.bin_get(pipeline, "vpaudio"))) { say("opus: no appsink: no sound"); goto out; }
    if (!(dec = create(48000, op.channels, op.streams, op.coupled, op.map, &err)) || err) {
        say("opus: decoder not made (error %d): no sound", err); dec = NULL; goto out;
    }
    opus_weights(op.channels, wl, wr);
    while (!op.stop) {
        void *smp = pull(sink), *buf; size_t n; int k, i;
        if (!smp) break;   /* end of stream, or the pipeline stopping */
        buf = get_buffer(smp);
        n = buf ? buf_size(buf) : 0;
        if (n > sizeof pkt) n = sizeof pkt;
        if (n) n = extract(buf, 0, pkt, n);
        gst.unref_message(smp);
        if (!n) continue;
        if ((k = decode(dec, pkt, (int)n, pcmf, 5760, 0)) <= 0) { if (packets++ < 3) say("opus: packet not decoded (%d)", k); continue; }
        packets++;
        {   /* pre-skip (the encoder's delay) at the stream's start, then to stereo 16-bit */
            int first = skip < k ? skip : k, m = 0;
            skip -= first;
            for (i = first; i < k; i++, m++) {
                float l = 0, r = 0; const float *f = pcmf + (size_t)i * op.channels; int c;
                for (c = 0; c < op.channels; c++) { l += f[c] * wl[c]; r += f[c] * wr[c]; }
                l *= (float)op.gain * 32767.0f; r *= (float)op.gain * 32767.0f;
                out[m * 2] = l > 32767 ? 32767 : l < -32768 ? -32768 : (int16_t)lrintf(l);
                out[m * 2 + 1] = r > 32767 ? 32767 : r < -32768 ? -32768 : (int16_t)lrintf(r);
            }
            if (!m) continue;
            if (audio_fd < 0) { dropped += m; continue; }
            if (!frames) note("audio: Opus decoded (%d channel(s)), to the audio process", op.channels);
            {   /* to the audio process (cmd_audio), which holds the output */
                const char *q = (const char *)out; size_t left = (size_t)m * 4;
                while (left > 0) {
                    ssize_t w = write(audio_fd, q, left);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) { say("opus: the audio process is gone (%s)", strerror(errno)); audio_fd = -1; break; }
                    q += w; left -= (size_t)w;
                }
                frames += m;
            }
        }
    }
    say("opus: stopped after %ld packet(s), %ld ms of sound (%ld ms dropped)", packets, frames / 48, dropped / 48);
out:
    if (dec && destroy) destroy(dec);
    op.done = 1;
    return NULL;
}

/* The decoder's gate, until it has made its first output. Desay's ducatih264decvpe must see no flush around its set-up:
 * before its input buffers exist a FLUSH_STOP crashes it (video_flowing above), and one just after its first output
 * leaves vpe scaling the decoder's padded frame (car run, 3 December 2026: "start position 8143 ms" 0.3 s after the
 * first output, and the picture had green bands right and below; the play from 0, without a seek, was clean). So a probe
 * on its input drops every flush event until it has made output, and any seek in that time (the start position, as
 * Safari resumes where the video was left, or the iPhone's own) holds the buffers too: they are dropped from before the
 * seek until its FLUSH_STOP, so the decoder next gets the keyframe at the new position, with no flush in between.
 * GStreamer 1.2 (gstpad.c probe_hook_marshal): a probe is first matched on its data types, where a flush event counts as
 * EVENT_DOWNSTREAM; EVENT_FLUSH only adds flush events to a probe that takes those (car run, 3 December 2026: with
 * BUFFER | EVENT_FLUSH alone the flushes went past and it crashed as before). Values: probe types BUFFER 0x10,
 * BUFFER_LIST 0x20, EVENT_DOWNSTREAM 0x40, EVENT_FLUSH 0x100; returns DROP 0, OK 1; GstPadProbeInfo {type, id, data};
 * GstEvent's type at 0x24 (gst_vpe_event reads it there): FLUSH_START 0xa03, FLUSH_STOP 0x1407. */
#define VP_PROBE_GATE (0x10 | 0x20 | 0x40 | 0x100)
static volatile int gate_hold;   /* buffers dropped: from a seek until its FLUSH_STOP */
static volatile int gate_flushes; /* flush events dropped, for the log */
static int gate_cb(void *pad, void *info, void *user) {
    unsigned type = *(unsigned *)info; void *data = ((void **)info)[2];
    (void)pad; (void)user;
    if (type & 0x30) return gate_hold ? 0 : 1;
    if (data) {
        int et = *(int *)((char *)data + 0x24);
        if (et == 0x1407) { gate_hold = 0; gate_flushes++; return 0; }
        if (et == 0xa03) { gate_flushes++; return 0; }
    }
    return 1;   /* caps, segment and the other events */
}
/* Returns the probe's id (and its pad in *padp), or 0 when it cannot be set (a VP_PIPELINE without vpdec). */
static unsigned long gate_add(void *p, void **padp) {
    void *dec, *pad; unsigned long id = 0;
    *padp = NULL;
    if (!gst.add_probe || !gst.remove_probe || !gst.static_pad || !(dec = gst.bin_get(p, "vpdec"))) return 0;
    if ((pad = gst.static_pad(dec, "sink"))) id = gst.add_probe(pad, VP_PROBE_GATE, gate_cb, NULL, NULL);
    if (gst.obj_unref) gst.obj_unref(dec);
    if (id) *padp = pad; else if (pad && gst.obj_unref) gst.obj_unref(pad);
    return id;
}

/* ------------------------------------------------------------------ speed lock
 * Video in the car is for a parked car (Apple's rules for CarPlay video). Moving at VP_SPEED_LIMIT km/h or more
 * (default 5) for 0.6 s stops the video, and a video asked for while moving is refused at once; both are reported to
 * the receiver as "ended", the clean end the iPhone gets when a video finishes (rx_notify: playbackState stopped), not
 * as an error (an error made the iPhone restart the CarPlay session, and the iPhone's proxy with it). Compiled in unless built with -DVP_SPEED_LOCK=0, and there is deliberately no run-time switch:
 * turning it off, or changing the limit (-DVP_SPEED_LIMIT_KMH=, default 5), takes a rebuild.
 *
 * The speed comes from canservice, as the radio's own apps get it: libcan's client subscribes to canservice
 * (SVPCanService_Client::InitListener, publisher 127.0.0.1:30706), which pushes OnCanVehicleSpeedChanged (0.01 km/h;
 * MCU message 7342, checked against the speedometer on 9 December 2026) to every ISVPCanListener added with
 * ISVPListener<ISVPCanListener>::AddListener (the client's base at +4). Ours is a C object whose vtable is a copy of
 * ISVPCanListener's own (25 methods that do nothing) with the speed slot, 0x10, replaced. The MCU sends the speed
 * about 10 times a second while it changes and nothing while it does not, so no value within 1 s of subscribing is
 * taken as standing still. If canservice cannot be reached the video is refused. */
#ifndef VP_SPEED_LOCK
#define VP_SPEED_LOCK 1
#endif
#ifndef VP_SPEED_LIMIT_KMH
#define VP_SPEED_LIMIT_KMH 5
#endif
#if VP_SPEED_LOCK
static volatile int speed_now = -1;   /* 0.01 km/h; -1: none received */
static volatile int speed_updates;
static void speed_cb(void *self, unsigned short v) { (void)self; speed_now = v; speed_updates++; }
static void *speed_vtbl[25];
static struct { void **vt; } speed_listener = { speed_vtbl };
static int speed_limit(void) { return VP_SPEED_LIMIT_KMH * 100; }
/* Subscribes to canservice's speed; 0 when it is coming. */
static int speed_start(void) {
    void *lib, **base, *client; int i;
    void (*rcf_init)(void *); void *(*get)(void); int (*init)(void *); void (*listen)(void *);
    void (*add)(void *, void *); void (*ask)(void *);
    if (!(lib = dlopen("libcan.so.1.0.0", RTLD_NOW | RTLD_GLOBAL))) { say("speed lock: %s", dlerror()); return -1; }
    rcf_init = (void (*)(void *))dlsym(RTLD_DEFAULT, "_ZN3RCF4initEPNS_32RcfConfigurationDetectMismatchesILi0ELi0ELi0ELi0EEE");
    get = (void *(*)(void))dlsym(lib, "_ZN12SVPSingletonI20SVPCanService_ClientE11GetInstanceEv");
    init = (int (*)(void *))dlsym(lib, "_ZN20SVPCanService_Client12InitInstanceEv");
    listen = (void (*)(void *))dlsym(lib, "_ZN20SVPCanService_Client12InitListenerEv");
    add = (void (*)(void *, void *))dlsym(lib, "_ZN12ISVPListenerI15ISVPCanListenerE11AddListenerEPS0_");
    ask = (void (*)(void *))dlsym(lib, "_ZN20SVPCanService_Client18GetCanVehicleSpeedEv");
    base = (void **)dlsym(lib, "_ZTV15ISVPCanListener");
    if (!rcf_init || !get || !init || !listen || !add || !base) { say("speed lock: libcan lacks the calls it needs"); return -1; }
    for (i = 0; i < 25; i++) speed_vtbl[i] = base[2 + i];   /* past offset-to-top and the type info */
    speed_vtbl[0x10 / 4] = (void *)speed_cb;
    rcf_init(NULL);
    if (!(client = get()) || !init(client)) { say("speed lock: canservice (svp.svc.can) not reachable"); return -1; }
    listen(client);
    add((char *)client + 4, &speed_listener);
    if (ask) ask(client);   /* canservice may push the current value in answer */
    return 0;
}
#endif

/* Frame hold, for the direct path (decoder straight into the sink, no vpe). Car run, 9 December 2026: that way a
 * 592x1280 screen cast showed whole but flickered: the sink shows the decoder's own buffers, which go back to its pool
 * and are written again while still on screen. A probe on the sink's input keeps a reference to the last VP_HOLD
 * buffers (default 6), so none is reused until that many newer frames have come. */
static void *held[16]; static int n_hold = 6, hold_i;   /* 3 still flickered at times (car run) */
static int hold_cb(void *pad, void *info, void *user) {
    void *buf = ((void **)info)[2];
    (void)pad; (void)user;
    if (buf && gst.mini_ref) {
        if (held[hold_i]) gst.unref_message(held[hold_i]);   /* gst_mini_object_unref */
        held[hold_i] = gst.mini_ref(buf);
        hold_i = (hold_i + 1) % n_hold;
    }
    return 1;
}
static void hold_release(void) {
    int i;
    for (i = 0; i < 16; i++) if (held[i]) { gst.unref_message(held[i]); held[i] = NULL; }
}
static char video_tail[600];
static long long queue_ns = 3000000000LL;
static int cmd_play(const char *url, long start_ms) {
    char pipeline[3000], local[64], full[1600]; const char *tpl = getenv("VP_PIPELINE"); void *p, *bus; gerror *err = NULL;
    int audio_checked = 0;
    int port, playing = 1, prepared = 0, raised = 0, raise_tries = 0, seeked = start_ms <= 0; int64_t pos = 0, dur = 0;
    long held_seek = -1;   /* a seek from the receiver that came before the decoder was ready (video_flowing) */
    unsigned long gate_id = 0; void *gate_pad = NULL; long hold_since = 0;   /* the decoder's gate (gate_cb) */
    int64_t end_pos = -1; int end_still = 0;   /* the end without an EOS */
    struct pollfd in = { 0, POLLIN, 0 }; char line[200]; size_t ll = 0; long ticks = 0;
    long restart_ms = -1;   /* a seek on the screen in HLS: start again from there (the hls_switch path) */
#if VP_SPEED_LOCK
    int lock = 1, speed_over = 0;
    {   /* refused while moving, or when the speed cannot be known */
        int i;
        if (speed_start()) { say("speed lock: no speed: video refused"); printf("ended\n"); return 0; }
        for (i = 0; i < 10 && speed_now < 0; i++) usleep(100000);
        if (speed_now < 0) say("speed lock: no speed within 1 s: standing still (limit %d km/h)", speed_limit() / 100);
        else say("speed lock: %d.%02d km/h (limit %d km/h)", speed_now / 100, speed_now % 100, speed_limit() / 100);
        if (speed_now >= speed_limit()) {
            say("speed lock: moving: video refused");
            printf("ended\n"); return 0;
        }
    }
#else
    say("speed lock: not built in (VP_SPEED_LOCK=0)");
#endif
    media_url = url;
    if (mirror_fd >= 0) { start_ms = 0; seeked = 1; }   /* live: no seek, no probe */
    else if (hls_probe(url, start_ms)) { start_ms = 0; seeked = 1; }   /* HLS: from the live edge (or the start), no seek */
    {   /* The video branch's end. The picture's height picks the path (car runs, 9 December 2026, a CarTV screen cast):
         * vpe takes at most about 1080 lines of input, so 592x1280 through it lost its bottom, looked narrow and was
         * garbled; straight into the sink (direct) it was whole. So HLS taller than 1080 goes direct, with the frame
         * hold; everything else, landscape casts and files included, keeps Desay's decoder with vpe. Settings:
         * VP_DIRECT=1|0 forces the path, VP_HOLD the frames held (direct), VP_DEC_PROPS adds properties to the
         * decoder (direct: ducatih264dec's; else the bin and its children, vpe::width= / vpe::height=, default
         * 800x480, a width that is a multiple of 16), VP_SINK_SYNC=0|1 shows frames as decoded or by the clock (live
         * HLS 0, else 1), VP_QUEUE_MS the video queue (live HLS 1000, else 3000). */
        const char *sync = getenv("VP_SINK_SYNC"), *q = getenv("VP_QUEUE_MS");
        const char *props = getenv("VP_DEC_PROPS"), *d = getenv("VP_DIRECT"), *h = getenv("VP_HOLD");
        int live = (hls.on && !hls.endlist) || mirror_fd >= 0;
        direct = d ? !strcmp(d, "1") : hls.on && hls.height > 1080;
        if (h) n_hold = atoi(h) < 0 ? 0 : atoi(h) > 16 ? 16 : atoi(h);
        /* Frames in display order (hls_probe): the decoder need hold none back. Without that in the stream (CarTV's SPS
         * has no VUI) it holds up to max-reorder-frames (16, about 0.5 s at 30 fps) before showing anything.
         * VP_REORDER_AUTO=0 leaves it. */
        const char *ra = getenv("VP_REORDER_AUTO");
        /* Screen mirroring from an iPhone: frames in display order (no B-frames), as a live encoder sends them. */
        int noreorder = ((hls.on && hls.reorder == 0) || mirror_fd >= 0) && !(ra && !strcmp(ra, "0"));
        snprintf(video_tail, sizeof video_tail, "%s name=vpdec%s%s%s ! waylandsink name=vpsink%s",
                 direct ? "ducatih264dec" : "ducatih264decvpe",
                 noreorder ? (direct ? " max-reorder-frames=0" : " decoder::max-reorder-frames=0") : "",
                 props ? " " : "", props ? props : "", (sync ? !strcmp(sync, "0") : live) ? " sync=false" : "");
        if (direct) say("video: direct (no vpe), holding %d frame(s)", n_hold);
        queue_ns = (q ? atol(q) : mirror_fd >= 0 ? 500 : live ? 1000 : 3000) * 1000000LL;
        say("video: %s, queue %lld ms", video_tail, queue_ns / 1000000);
    }
    if (mirror_fd >= 0) {
        /* The stream as it comes: no relay. A VP_PIPELINE gets the fd's number for %s ("fdsrc fd=%s ! ..."). */
        snprintf(local, sizeof local, "%d", mirror_fd);
        if (!tpl) {
            snprintf(full, sizeof full, "fdsrc fd=%%s ! video/x-h264,stream-format=byte-stream ! h264parse ! "
                     "queue max-size-buffers=0 max-size-bytes=0 max-size-time=%lld ! %s", queue_ns, video_tail);
            tpl = full;
        }
    } else {
        if ((port = relay_start()) < 0) { printf("error net relay\n"); return 1; }
        snprintf(local, sizeof local, "http://127.0.0.1:%d/media", port);
    }
    /* Desay's decoder with vpe built in, as the stock media code uses it (libcidana_sdk.so). Car runs, 2 December 2026:
     * the decoder straight into the sink flashed and jumped (the sink shows the decoder's own buffers); this one is clean.
     * vpe stalled after two frames only while our surface was hidden (no frame callbacks). */
    if (!tpl && hls.on && hls.mkv) {
        /* HLS in Matroska (Plex): matroskademux's pads are linked by their caps, as tsdemux's below. Only AAC sound is
         * decoded here; another codec leaves that pad unlinked and the video plays without sound. */
        int n = snprintf(full, sizeof full, "souphttpsrc location=%%s ! matroskademux name=d "
                         "d.video_0 ! h264parse ! queue max-size-buffers=0 max-size-bytes=0 max-size-time=%lld ! %s", queue_ns, video_tail);
        if (hls.opus && !(getenv("VP_AUDIO") && !strcmp(getenv("VP_AUDIO"), "0")))   /* see opus_thread */
            snprintf(full + n, sizeof full - (size_t)n, " d.audio_0 ! queue name=vpaq max-size-buffers=0 max-size-bytes=0 "
                     "max-size-time=3000000000 ! appsink name=vpaudio sync=true async=false emit-signals=false");
        else if (!(getenv("VP_AUDIO") && !strcmp(getenv("VP_AUDIO"), "0")))
            snprintf(full + n, sizeof full - (size_t)n, " d. ! aacparse name=vpaq ! queue max-size-buffers=0 max-size-bytes=0 "
                     "max-size-time=3000000000 ! ci_aacdec ! audioconvert ! audioresample ! "
                     "audio/x-raw,format=S16LE,rate=48000,channels=2 ! %s name=vpaudio async=false", audio_sink());
        tpl = full;
    }
    if (!tpl && hls.on && hls.ts) {
        /* HLS in MPEG-TS: tsdemux's pads are linked by their caps (h264parse, aacparse take only their own). The
         * audio branch's first element is vpaq, whose sink tells below whether the stream has sound. */
        int n = snprintf(full, sizeof full, "souphttpsrc location=%%s ! tsdemux name=d "
                         "d. ! h264parse ! queue max-size-buffers=0 max-size-bytes=0 max-size-time=%lld ! %s", queue_ns, video_tail);
        if (!(getenv("VP_AUDIO") && !strcmp(getenv("VP_AUDIO"), "0")))
            snprintf(full + n, sizeof full - (size_t)n, " d. ! aacparse name=vpaq ! queue max-size-buffers=0 max-size-bytes=0 "
                     "max-size-time=3000000000 ! ci_aacdec ! audioconvert ! audioresample ! "
                     "audio/x-raw,format=S16LE,rate=48000,channels=2 ! %s name=vpaudio async=false", audio_sink());
        tpl = full;
    }
    if (!tpl) {
        /* Queues by time (3 s), not buffer count: with audio, a file's interleaving can otherwise stall one branch.
         * HLS in fragmented MP4 uses this one too: qtdemux reads moof fragments from a stream. */
        int n = snprintf(full, sizeof full, "souphttpsrc location=%%s ! qtdemux name=d "
                         "d.video_0 ! queue max-size-buffers=0 max-size-bytes=0 max-size-time=%lld ! h264parse ! %s", queue_ns, video_tail);
        if (!(getenv("VP_AUDIO") && !strcmp(getenv("VP_AUDIO"), "0")))
            /* provide-clock=false and async=false: a file without sound leaves this branch empty (it gets an EOS
             * below); the sink must neither hold the pipeline's start nor give it a clock that never runs. */
            snprintf(full + n, sizeof full - (size_t)n, " d.audio_0 ! queue name=vpaq max-size-buffers=0 max-size-bytes=0 "
                     "max-size-time=3000000000 ! aacparse ! ci_aacdec ! audioconvert ! audioresample ! "
                     "audio/x-raw,format=S16LE,rate=48000,channels=2 ! %s name=vpaudio async=false",
                     audio_sink());
        tpl = full;
    }
    via_vpe = strstr(tpl, "vpe ") != NULL || strstr(tpl, "decvpe") != NULL;
    /* The file is probed before GStreamer asks: through the iPhone it took 9 s or more (car run from Safari,
     * 2 December 2026), and souphttpsrc gives up on an answer after 15 s. */
    if (strstr(tpl, "souphttpsrc") && !hls.on) layout_once();
    snprintf(pipeline, sizeof pipeline, tpl, local);
    if (gst_load()) { printf("error media gstreamer\n"); return 1; }
    say("pipeline: %s", pipeline);
    if (!(p = gst.parse_launch(pipeline, &err)) || err) {
        say("pipeline not built: %s", err && err->message ? err->message : "?");
        printf("error media pipeline\n");
        if (!p) return 1;
    }
    bus = gst.get_bus(p);
    if (n_hold > 0 && (direct || getenv("VP_HOLD")) && gst.add_probe && gst.static_pad && gst.mini_ref) {
        void *sk = gst.bin_get(p, "vpsink"), *sp = sk ? gst.static_pad(sk, "sink") : NULL;
        if (sp && gst.add_probe(sp, 0x10 /* BUFFER */, hold_cb, NULL, NULL)) say("frame hold on the sink's input: %d", n_hold);
        if (gst.obj_unref) { if (sp) gst.obj_unref(sp); if (sk) gst.obj_unref(sk); }
    }
    if ((gate_id = gate_add(p, &gate_pad))) {
        gate_hold = start_ms > 0;
        if (gate_hold) say("start position %ld ms: the decoder's input is held until the seek", start_ms);
    }
    /* The on-screen controls (vp_overlay.c): for every video, not for screen mirroring; VP_CONTROLS=0 leaves them out. */
    ov_enabled = mirror_fd < 0 && !(getenv("VP_CONTROLS") && !strcmp(getenv("VP_CONTROLS"), "0"));
    if (getenv("VP_HIDDEN")) {   /* started again for a seek: the surfaces the last run hid, and their opacity */
        const char *h = getenv("VP_HIDDEN"); unsigned id; double o; int used;
        while (n_hidden < MAX_HIDDEN && sscanf(h, "%u:%lf%n", &id, &o, &used) == 2) {
            hidden[n_hidden].id = id; hidden[n_hidden].op = o; n_hidden++;
            h += used; if (*h == ',') h++;
        }
        unsetenv("VP_HIDDEN");
        say("ILM: %d surface(s) hidden by the run before", n_hidden);
    }
    {   /* see kick_thread */
        pthread_t kt;
        if (!pthread_create(&kt, NULL, kick_thread, p)) pthread_detach(kt);
        if (!pthread_create(&kt, NULL, touch_thread, NULL)) pthread_detach(kt);
        if (ov_enabled && !pthread_create(&kt, NULL, ov_thread, p)) pthread_detach(kt); else ov_done = 1;
        if (hls.opus && !(getenv("VP_AUDIO") && !strcmp(getenv("VP_AUDIO"), "0"))) {
            audio_start();
            if (!pthread_create(&kt, NULL, opus_thread, p)) pthread_detach(kt);
        }
    }
    gst.set_state(p, GST_STATE_PLAYING);
    for (;;) {
        void *m; int k;
        /* Commands from the receiver. */
        while ((k = poll(&in, 1, 200)) > 0 && (in.revents & (POLLIN | POLLHUP))) {
            ssize_t r = read(0, line + ll, sizeof line - 1 - ll);
            char *nl;
            if (r <= 0) { say("receiver gone; stopping"); goto quit; }
            ll += (size_t)r; line[ll] = 0;
            while ((nl = strchr(line, '\n'))) {
                *nl = 0;
                if (!strncmp(line, "rate ", 5)) {
                    playing = atof(line + 5) > 0;
                    gst.set_state(p, playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
                    say("rate -> %s", playing ? "playing" : "paused");
                } else if (!strncmp(line, "seek ", 5)) {
                    long ms = atol(line + 5);
                    if (hls.on) {   /* one relayed stream from the chosen segment: it cannot seek (car, 15 December 2026:
                                     * a seek before the first frame held the decoder's input for good) */
                        say("seek %ld ms ignored: HLS plays on from where it started", ms);
                    } else if (gate_id && !prepared) {   /* too soon to seek: it becomes the start position */
                        start_ms = ms; seeked = 0; gate_hold = 1;
                        say("seek %ld ms: the new start position, the decoder's input held", ms);
                    } else if (gate_id) {   /* before the decoder's first output: through the gate */
                        int ok;
                        gate_hold = 1; seeked = 1;
                        ok = gst.seek_simple(p, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, (int64_t)ms * 1000000);
                        say("seek %ld ms (decoder's input held until it)%s", ms, ok ? "" : ": refused");
                        if (!ok) gate_hold = 0;
                        hold_since = ticks;
                    } else if (!video_flowing(p)) {   /* no gate (a VP_PIPELINE without vpdec) */
                        held_seek = ms; seeked = 1;
                        say("seek %ld ms held until the decoder is ready", ms);
                    } else {
                        gst.seek_simple(p, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, (int64_t)ms * 1000000);
                        say("seek %ld ms", ms);
                    }
                } else if (!strcmp(line, "zoom")) zoom_req = 1;
                else if (!strcmp(line, "quit")) goto quit;
                ll -= (size_t)(nl + 1 - line); memmove(line, nl + 1, ll + 1);
            }
            if (ll == sizeof line - 1) ll = 0;
            in.revents = 0;
        }
        /* The stream's picture changed (hls_switch): start again in place. The same process, so the receiver's pipes
         * and the iPhone's session go on; the new run reads the new init segment and sizes the pipeline for it. */
        if (hls_switch || restart_ms >= 0) {
            char start[24], *nargv[5];
            ov_stop = 1;
            { int w; for (w = 0; w < 20 && !ov_done; w++) usleep(50000); }   /* the controls' subsurface taken away */
            if (restart_ms >= 0) {   /* a seek: CarPlay's surfaces stay hidden, the next run is told their opacity */
                char hb[600]; size_t used = 0; int j;
                say("hls: starting again from %ld ms (seek)", restart_ms);
                hb[0] = 0;
                for (j = 0; j < n_hidden && used < sizeof hb - 40; j++)
                    used += (size_t)snprintf(hb + used, sizeof hb - used, "%s%u:%.3f", j ? "," : "", hidden[j].id, hidden[j].op);
                if (n_hidden) setenv("VP_HIDDEN", hb, 1);
                kick_stop = 1; usleep(60000);
            } else {
                say("hls: the picture changed: starting again for it");
                kick_stop = 1; usleep(60000);
                restore_others();   /* the new run hides them again; it must not remember them hidden */
            }
            op.stop = 1;
            gst.set_state(p, GST_STATE_NULL);
            { int w; for (w = 0; w < 20 && hls.opus && !op.done; w++) usleep(50000); }
            hold_release();
            fflush(stdout); fflush(stderr);
            if (restart_ms >= 0 && g_argv && g_argv[0] && g_argv[1] && g_argv[2]) {
                snprintf(start, sizeof start, "%ld", restart_ms);
                nargv[0] = g_argv[0]; nargv[1] = g_argv[1]; nargv[2] = g_argv[2]; nargv[3] = start; nargv[4] = NULL;
                execv("/proc/self/exe", nargv);
            } else if (g_argv) execv("/proc/self/exe", g_argv);
            say("hls: starting again failed (%s)", strerror(errno));
            unsetenv("VP_HIDDEN"); restore_others();
            printf("error media restart\n"); goto quit;
        }
        /* The pipeline. */
        if ((m = gst.pop_filtered(bus, 0, GST_MESSAGE_ERROR))) {
            gerror *e = NULL; char *dbg = NULL;
            gst.parse_error(m, &e, &dbg);
            say("GStreamer error: %s (%s)", e && e->message ? e->message : "?", dbg ? dbg : "");
            printf("error %s %s\n", relay_errors ? "net" : "media", e && e->message ? e->message : "?");
            gst.unref_message(m);
            goto quit;
        }
        if ((m = gst.pop_filtered(bus, 0, GST_MESSAGE_EOS))) { gst.unref_message(m); printf("ended\n"); say("end of stream"); goto quit; }
#if VP_SPEED_LOCK
        if (lock) {   /* every 0.2 s: 3 in a row at or over the limit stop it */
            int v = speed_now;
            speed_over = v >= speed_limit() ? speed_over + 1 : 0;
            if (speed_over >= 3) {
                say("speed lock: %d.%02d km/h: video stopped", v / 100, v % 100);
                printf("ended\n"); goto quit;
            }
        }
#endif
        if (!gst.query_position(p, GST_FORMAT_TIME, &pos)) pos = 0;
        if (!gst.query_duration(p, GST_FORMAT_TIME, &dur)) dur = 0;
        /* The end without an EOS. Car run, 3 December 2026 (Sintel from Safari, audio and video): the relay served the
         * file's last bytes and the position stopped at the end, but the pipeline never posted EOS (Desay's decoder
         * passes EOS on; one of the sinks or the audio branch does not finish), so the video stayed on screen. Playing,
         * within 1 s of the end and the position unchanged for 1.6 s: ended, as for an EOS. */
        if (playing && prepared && dur > 0 && pos > 0 && pos >= dur - 1000000000LL && pos == end_pos) {
            if (++end_still >= 8) {
                say("end: position stopped at %lld of %lld ms with no end of stream from GStreamer",
                    (long long)(pos / 1000000), (long long)(dur / 1000000));
                printf("ended\n"); say("end of stream"); goto quit;
            }
        } else end_still = 0;
        end_pos = pos;
        if (!prepared && dur > 0) { prepared = 1; say("prepared: duration %lld ms", (long long)(dur / 1000000)); }
        if (!prepared && (hls.on || mirror_fd >= 0) && video_flowing(p)) {
            prepared = 1; say("prepared: %s, video flowing (no duration)", mirror_fd >= 0 ? "mirroring" : "HLS");
        }
        if (prepared && !video_w && gst.static_pad && gst.current_caps && gst.caps_structure && gst.structure_int) {
            void *dec = gst.bin_get(p, "vpdec"), *pad = dec ? gst.static_pad(dec, "sink") : NULL, *caps = pad ? gst.current_caps(pad) : NULL;
            if (caps) {
                void *st = gst.caps_structure(caps, 0); int w = 0, h = 0;
                if (st && gst.structure_int(st, "width", &w) && gst.structure_int(st, "height", &h) && w > 0 && h > 0) {
                    video_w = w; video_h = h; say("video %dx%d", w, h);
                    told_crop = 0;
                }
            }
        }
        if (video_w && !audio_checked && gst.pad_is_linked && gst.pad_send_event && gst.event_new_eos) {
            /* The demuxer has made its pads by now. No sound in the file: end the empty branch, or the pipeline
             * never reports its own end. */
            /* The EOS goes to the sink itself: sent into the branch, aacparse reports "No valid frames found before end
             * of stream" as an error and the pipeline stops (car run, 2 December 2026). */
            void *aq = gst.bin_get(p, "vpaq"), *ap = aq ? gst.static_pad(aq, "sink") : NULL;
            void *as = gst.bin_get(p, "vpaudio"), *asp = as ? gst.static_pad(as, "sink") : NULL;
            audio_checked = 1;
            if (ap && !gst.pad_is_linked(ap)) {
                if (asp) gst.pad_send_event(asp, gst.event_new_eos());
                say("audio: the file has no sound");
                note("audio: no sound branch linked (no AAC track)");
            }
            else if (ap && audio_silent) say("audio: the file has sound, but no device for it");
            else if (ap) { say("audio: playing the file's sound"); note("audio: playing the file's sound"); audio_source(1); }
        }
        if (held_seek >= 0 && video_flowing(p)) {
            gst.seek_simple(p, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, (int64_t)held_seek * 1000000);
            say("seek %ld ms (held)", held_seek);
            held_seek = -1;
        }
        if (prepared && !seeked && (gate_id || video_flowing(p))) {
            int ok;
            seeked = 1;
            ok = gst.seek_simple(p, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, (int64_t)start_ms * 1000000);
            say("start position %ld ms%s", start_ms, ok ? "" : ": seek refused");
            if (gate_id && !ok && gate_hold) { say("start position: the decoder's input is let through"); gate_hold = 0; }
            hold_since = ticks;
        }
        /* The flush normally passes inside seek_simple (souphttpsrc's seek, on this thread). If none has come 2 s later,
         * open the gate rather than hold the video for ever: the decoder may then start between keyframes. */
        if (gate_id && gate_hold && seeked && ticks - hold_since >= 10) {
            say("seek: no FLUSH_STOP seen; the decoder's input is let through");
            gate_hold = 0;
        }
        /* Once the decoder has made output, flushes are safe again (scrubbing while playing was fine): gate removed. */
        if (gate_id && !gate_hold && video_flowing(p)) {
            gst.remove_probe(gate_pad, gate_id);
            say("decoder ready: gate removed (%d flush event(s) kept from it)", gate_flushes);
            if (gst.obj_unref) gst.obj_unref(gate_pad);
            gate_id = 0; gate_pad = NULL;
        }
        /* The surface is made visible as soon as the pipeline is ready, not after the first frame: car run, 2 December
         * 2026, prepared with the duration known but the position stuck at 0, which fits a Wayland sink waiting for
         * frame callbacks that a hidden surface never gets. */
        if (!raised && prepared && ticks % 3 == 0) {   /* until the sink's surface exists: every 0.6 s, 15 tries */
            if (raise_surface() || ++raise_tries >= 15) { raised = 1; kick_stop = 1; }
        } else if (raised && raise_tries < 15) {   /* every 0.2 s; it only acts when something changed */
            /* ilmservice hides a new surface (opacity 0) after its first frame (car run, 2 December 2026: our surface
             * on top of layer 2000 but at opacity 0): the settings are checked every 0.2 s while playing and put back. */
            quiet_ilm = 1; raise_surface(); quiet_ilm = 0;
        }
        touch_shown = raised && n_hidden > 0;
        if (stop_req) { printf("ended\n"); fflush(stdout); goto quit; }   /* a long press, or close: as the video's end */
        if (ov_enabled) {   /* the on-screen controls */
            long now = now_ms(), rel = (long)(pos / 1000000), ui_dur, ui_pos;
            /* HLS from a later segment: the position may count from that segment's start (matroskademux in push mode)
             * or from the film's; taken as the film's when it is near or past where the first segment starts. */
            ui_dur = hls.on ? hls.total_ms : (long)(dur / 1000000);
            ui_pos = hls.on && hls.off_ms > 0 && rel + 3000 < hls.off_ms ? hls.off_ms + rel : rel;
            ov_dur_ms = ui_dur; ov_pos_ms = ui_pos;
            if (pause_req) {
                pause_req = 0; playing = !playing; ov_shown_at = now;
                gst.set_state(p, playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
                say("rate -> %s (on the screen)", playing ? "playing" : "paused");
            }
            if (!touch_shown) ov_vis = 0;
            if (ov_vis && playing && !ov_dragging && !ov_press && now - ov_shown_at > 4000) ov_vis = 0;   /* iOS: hidden after a while, not while paused */
            if (seek_rel_req) { long t = ui_pos + seek_rel_req; seek_rel_req = 0; seek_req = t < 0 ? 0 : t; }
            if (seek_req >= 0) {
                long t = seek_req; seek_req = -1;
                if (ui_dur > 0 && t > ui_dur - 2000) t = ui_dur - 2000;
                if (t < 0) t = 0;
                say("seek to %ld ms (on the screen)", t);
                if (hls.on) restart_ms = t;
                else if (video_flowing(p))
                    gst.seek_simple(p, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, (int64_t)t * 1000000);
            }
            if (raised) ov_parent_ready = 1;
            ov_set(ov_vis && touch_shown, playing, ui_pos, ui_dur, ov_dragging ? ov_drag_ms : -1, ov_press);
        }
        if (zoom_req) {
            zoom_req = 0; zoom_on = !zoom_on;
            say("zoom %s", zoom_on ? "in: the picture fills the screen" : "out: the whole picture");
            if (raised) { quiet_ilm = 1; raise_surface(); quiet_ilm = 0; }
        }
        if (++ticks % 2 == 0)
            printf("status prepared=%d playing=%d pos=%lld dur=%lld\n", prepared, playing, (long long)(pos / 1000000),
                   (long long)(dur / 1000000));
    }
quit:
    /* The sink-waking thread stops only once the surface was shown; a video that ends before that (car run,
     * 9 December 2026: a pipeline error 10 s in) left it poking the sink's Wayland display while the pipeline below
     * freed it: "CRASH ... thread 'vp-kick' ... wl_proxy_marshal_constructor", reported as killed by signal 11. */
    kick_stop = 1; usleep(60000);   /* it checks every 20 ms */
    restore_others();   /* first: stopping the pipeline can hang, and the receiver kills us after 3 s */
    audio_source(0);
    ov_stop = 1;
    { int w; for (w = 0; w < 20 && !ov_done; w++) usleep(50000); }   /* the controls' subsurface, before the sink goes */
    op.stop = 1;
    gst.set_state(p, GST_STATE_NULL);
    { int w; for (w = 0; w < 20 && hls.opus && !op.done; w++) usleep(50000); }   /* the Opus thread has stopped */
    hold_release();
    say("stopped");
    return 0;
}

/* Desay's GStreamer plugins (tiducati, tivpe, waylandsink) need /svp/lib/gstreamer/libs/libgstallocators-1.0.so.0;
 * /usr/lib has an older one without gst_buffer_get_dma_buf_meta (car run, 2 December 2026: "undefined symbol" for all
 * three when started from an SSH shell). The radio's services get the path from env_setup.sh. The loader reads
 * LD_LIBRARY_PATH only at start, so without it the program starts itself again with it. */
static void ensure_library_path(char **argv) {
    const char *want = "/svp/lib/gstreamer/libs", *old = getenv("LD_LIBRARY_PATH");
    char *p; size_t n;
    if (old && strstr(old, want)) return;
    if (getenv("VP_REEXEC")) return;   /* once only */
    n = strlen(want) + strlen("/svp/lib") + (old ? strlen(old) : 0) + 4;
    if (!(p = malloc(n))) return;
    snprintf(p, n, "%s:/svp/lib%s%s", want, old && *old ? ":" : "", old && *old ? old : "");
    setenv("LD_LIBRARY_PATH", p, 1); setenv("VP_REEXEC", "1", 1);
    execv("/proc/self/exe", argv);
    free(p);   /* exec failed: carry on as we are */
}
#ifdef VP_EXTRA   /* a local build's own additions (scripts/build_vp_player.sh); vp_extra_main returns -1 to pass */
#include VP_EXTRA
#endif

int main(int argc, char **argv) {
    g_argv = argv;
    ensure_library_path(argv);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, quit_signal); signal(SIGINT, quit_signal); signal(SIGHUP, quit_signal);
    {   /* on its own stack, so a stack overflow is reported too */
        static char alt[65536]; stack_t st; struct sigaction sa; int i; static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL };
        st.ss_sp = alt; st.ss_size = sizeof alt; st.ss_flags = 0; sigaltstack(&st, NULL);
        memset(&sa, 0, sizeof sa); sa.sa_sigaction = crash_signal; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        for (i = 0; i < 5; i++) sigaction(sigs[i], &sa, NULL);
    }
    if (argc >= 3 && !strcmp(argv[1], "audio")) {
        /* vp-player's own helpers (spawn_helper): only their pipe (fd 3) and stderr (the log) kept, so that no other
         * process's pipe end (the receiver's, the other helper's) is held open by them. */
        int fd = atoi(argv[2]), i;
        for (i = 3; i < 1024; i++) if (i != fd) close(i);
        return cmd_audio(fd);
    }
#ifdef VP_EXTRA
    { int r = vp_extra_main(argc, argv); if (r >= 0) return r; }
#endif
    if (argc < 3 || (strcmp(argv[1], "fetch") && strcmp(argv[1], "play") && strcmp(argv[1], "mirror"))) {
        fprintf(stderr, "usage: vp-player fetch <url> [bytes] | vp-player play <url> [start-ms] | vp-player mirror <fd>\n");
        return 2;
    }
    if (!strcmp(argv[1], "mirror")) {   /* no network: no proxy, no TLS */
        if ((mirror_fd = atoi(argv[2])) < 0 || fcntl(mirror_fd, F_GETFD) < 0) { printf("error media fd\n"); return 2; }
        say("mirror: stream on fd %d", mirror_fd);
        return cmd_play("mirror", 0);
    }
    load_proxy();
    if (tls_init()) { printf("error net tls\n"); return 1; }
    say("TLS ready");
    if (!strcmp(argv[1], "fetch")) return cmd_fetch(argv[2], argc > 3 ? atol(argv[3]) : 1048576);
    return cmd_play(argv[2], argc > 3 ? atol(argv[3]) : 0);
}
