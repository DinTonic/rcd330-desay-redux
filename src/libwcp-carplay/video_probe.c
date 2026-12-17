/*
 * CarPlay "video in car" probe (iOS 27 parked video). Included at the end of wcp_carplay.c, so it shares wlog(), sym()
 * and wcp_owned. Off unless WCP_VIDEO_PROBE is set in carplayservice's environment; then only during a wireless session.
 *
 *   WCP_VIDEO_PROBE=log  Records what the iPhone sends (/info reply, SETUP requests and replies, /command, TEARDOWN).
 *                        Changes nothing: every call goes to the stock receiver as before.
 *   WCP_VIDEO_PROBE=on   Also offers video: /info gets videoPlaybackInfo, SETUP echoes videoPlayback when the iPhone
 *                        proposes it, and the type-130 streams are answered here (the stock receiver handles only 100,
 *                        101, 102 and 110). Playback commands are recorded and answered with an empty 200. Nothing is
 *                        played: the aim is to capture a real insertPlayQueueItem and any setProxyParameters.
 *   WCP_VIDEO_PROBE=play As "on", and also plays: insertPlayQueueItem starts vp-player (src/video-player, WCP_VIDEO_PLAYER,
 *                        default /tmp/vp-player if there is one, else /svp/wcp/bin/vp-player) with the item's URL;
 *                        setRate, seek and stop control it; playbackInfo, seek and property requests are answered
 *                        upstream with X-Apple-StreamID, as DiPlay does.
 *   WCP_VIDEO_PROBE=proxy Play's receiver without playing or recording: the iPhone's proxy is kept in
 *                        /tmp/run/wcp/video-proxy, and every video is refused at once.
 *   WCP_VIDEO_BIT35=1    With "on", also sets AirPlay feature bit 35 in /info, which asks the iPhone to offer files
 *                        stored on it (as TLS-PSK https URLs that this probe cannot fetch, but records).
 *
 * Output: one folder per carplayservice start, /storage/data/wcp/video-probe/run-NN/, with probe.log (a readable dump
 * of each message) and NNNN-<what>.bplist (the exact binary plists; decode on a Mac with `plutil -p`). These hold
 * session keys and, if the iPhone sends one, the proxy key: keep them private.
 *
 * Protocol (DiPlay VideoInCar.kt / VideoSettingsChannel.kt / CarPlayMediaEngine.kt, revision 476e3115; MHI2Q
 * CARPLAY_VIDEO_PLAYBACK.md) and stock hook points (libAirPlay 280.33.12, SW0317, REA/Ghidra 2 December 2026):
 * - AirPlayCopyServerInfo, AirPlayReceiverSessionSetup, AirPlayReceiverSessionControl and AirPlayReceiverSessionTearDown
 *   are reached only through libAirPlay's PLT (their only references are the PLT stubs), so these definitions win.
 * - /command: the stock dispatcher parses {type, params} and calls AirPlayReceiverSessionControl(session, 1, type, 0,
 *   params, &reply). It drops X-Apple-StreamID, so messages are recorded without their stream ID.
 * - The settings data stream's keys: HKDF-SHA512 over the pair-verify secret, salt "DataStream-Salt<seed>" ("%s%llu",
 *   as the stock FUN_000281a8), via PairingSessionDeriveKey on the session's pairing session at session + 0x3b4.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <strings.h>

#define VP_DIR "/storage/data/wcp/video-probe"
#define VP_MAX_LOG (4L * 1024 * 1024)
#define VP_MAX_FILES 600
#define VP_SESSION_PAIRING 0x3b4 /* AirPlayReceiverSession: PairingSessionRef (FUN_000281a8) */
#define VP_SESSION_PEER 0x8c     /* sockaddr of the iPhone ("Setting up session %llu with %##a") */
#define VP_UTF8 0x08000100
#define VP_SINT64 4
#define VP_DOUBLE 13
#define VP_SETTINGS_UUID "BB493F61-A6B8-4769-8D74-80C23A9F71C4"
#define VP_VIDEO_UUID "A6B27562-B43A-4F2D-B75F-82391E250194"   /* video setup remote control */
#define VP_OVERLAY_UUID "E3DC3EA6-E6C3-4B30-847C-B7ACFEBEA654" /* overlay UI remote control */
#define VP_SETTINGS_STREAM_ID 2
#define VP_FIRST_RC_STREAM_ID 3
#define VP_UNTYPED "wcpUntypedMessage" /* placeholder type for typeless /command bodies */

static int vp_mode;  /* 0 off, 1 log, 2 on, 3 play (and proxy) */
/* WCP_VIDEO_PROBE=proxy: play's receiver, so the iPhone's proxy is known, but nothing
 * is recorded and every video is refused at once: there is no parked check yet. */
static int vp_noplay;
static int vp_bit35;
static FILE *vp_file;
static char vp_run[64]; /* this start's folder */
static long vp_written;
static int vp_files;
static pthread_mutex_t vp_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t vp_next_rc_id = VP_FIRST_RC_STREAM_ID;

/* CF Lite and CoreUtils, all exported by libCoreUtils.so (SW0317). */
static struct {
    int ok;
    unsigned long (*type_of)(const void *);
    unsigned long (*t_str)(void), (*t_num)(void), (*t_bool)(void), (*t_data)(void), (*t_dict)(void), (*t_arr)(void);
    void (*release)(const void *);
    void *(*str_new)(void *, const char *, uint32_t);
    int (*str_get)(const void *, char *, long, uint32_t);
    int (*num_get)(const void *, int, void *);
    int (*bool_get)(const void *);
    const uint8_t *(*data_ptr)(const void *);
    long (*data_len)(const void *);
    long (*dict_count)(const void *);
    void (*dict_kv)(const void *, const void **, const void **);
    const void *(*dict_get)(const void *, const void *);
    void (*dict_set)(void *, const void *, const void *);
    void *(*dict_new)(void *, long, const void *, const void *);
    void *(*dict_copy)(void *, long, const void *);
    void (*dict_remove)(void *, const void *);
    void (*dict_set_i64)(void *, const void *, int64_t);
    long (*arr_count)(const void *);
    const void *(*arr_at)(const void *, long);
    void *(*arr_new)(void *, long, const void *);
    void *(*arr_copy)(void *, long, const void *);
    void (*arr_append)(void *, const void *);
    void *(*plist_data)(void *, const void *, long, unsigned long, void *);
    void *(*plist_parse)(const void *, size_t, uint32_t, unsigned long, int *);
    const void *k_dict_keys, *k_dict_values, *k_arr, *cf_true, *cf_false;
    int (*derive)(void *, const void *, size_t, const void *, size_t, size_t, void *);
    void (*seal)(const uint8_t *, const uint8_t *, const void *, size_t, const void *, size_t, void *, uint8_t *);
    int (*open)(const uint8_t *, const uint8_t *, const void *, size_t, const void *, size_t, void *, const uint8_t *);
    uint64_t (*features)(void);
} cf;

static void vp_load(void) {
#define L(f, n) (cf.f = (__typeof__(cf.f))sym(n))
    L(type_of, "CFGetTypeID"); L(t_str, "CFStringGetTypeID"); L(t_num, "CFNumberGetTypeID");
    L(t_bool, "CFBooleanGetTypeID"); L(t_data, "CFDataGetTypeID"); L(t_dict, "CFDictionaryGetTypeID");
    L(t_arr, "CFArrayGetTypeID"); L(release, "CFRelease"); L(str_new, "CFStringCreateWithCString");
    L(str_get, "CFStringGetCString"); L(num_get, "CFNumberGetValue"); L(bool_get, "CFBooleanGetValue");
    L(data_ptr, "CFDataGetBytePtr"); L(data_len, "CFDataGetLength"); L(dict_count, "CFDictionaryGetCount");
    L(dict_kv, "CFDictionaryGetKeysAndValues"); L(dict_get, "CFDictionaryGetValue"); L(dict_set, "CFDictionarySetValue");
    L(dict_new, "CFDictionaryCreateMutable"); L(dict_copy, "CFDictionaryCreateMutableCopy");
    L(dict_remove, "CFDictionaryRemoveValue"); L(dict_set_i64, "CFDictionarySetInt64"); L(arr_count, "CFArrayGetCount");
    L(arr_at, "CFArrayGetValueAtIndex"); L(arr_new, "CFArrayCreateMutable"); L(arr_copy, "CFArrayCreateMutableCopy");
    L(arr_append, "CFArrayAppendValue"); L(plist_data, "CFPropertyListCreateData"); L(plist_parse, "CFCreateWithPlistBytes");
    L(k_dict_keys, "kCFLDictionaryKeyCallBacksCFLTypes"); L(k_dict_values, "kCFLDictionaryValueCallBacksCFLTypes");
    L(k_arr, "kCFLArrayCallBacksCFLTypes"); L(derive, "PairingSessionDeriveKey");
    L(seal, "chacha20_poly1305_encrypt_all_64x64"); L(open, "chacha20_poly1305_decrypt_all_64x64");
    L(features, "AirPlayGetFeatures");
#undef L
    {   /* kCFLBooleanTrue/False are CFBooleanRef variables */
        const void **t = (const void **)sym("kCFLBooleanTrue"), **f = (const void **)sym("kCFLBooleanFalse");
        cf.cf_true = t ? *t : NULL; cf.cf_false = f ? *f : NULL;
    }
    cf.ok = cf.type_of && cf.t_str && cf.t_num && cf.t_bool && cf.t_data && cf.t_dict && cf.t_arr && cf.release &&
            cf.str_new && cf.str_get && cf.num_get && cf.bool_get && cf.data_ptr && cf.data_len && cf.dict_count &&
            cf.dict_kv && cf.dict_get && cf.dict_set && cf.dict_new && cf.dict_copy && cf.dict_remove && cf.dict_set_i64 &&
            cf.arr_count && cf.arr_at && cf.arr_new && cf.arr_copy && cf.arr_append && cf.plist_data && cf.plist_parse &&
            cf.k_dict_keys && cf.k_dict_values && cf.k_arr && cf.cf_true && cf.cf_false && cf.derive && cf.seal &&
            cf.open && cf.features;
}

/* Active only with the probe on, the CF functions found, and a wireless session (never a wired iPhone's). */
static int vp_active(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (!vp_mode || !wcp_owned) return 0;
    pthread_once(&once, vp_load);
    return cf.ok;
}

static void vp_printf(const char *fmt, ...) {
    va_list ap; struct timespec t;
    if (!vp_file || vp_written > VP_MAX_LOG) return;
    clock_gettime(CLOCK_MONOTONIC, &t);
    vp_written += fprintf(vp_file, "[%ld.%02ld] ", (long)t.tv_sec, t.tv_nsec / 10000000L);
    va_start(ap, fmt); vp_written += vfprintf(vp_file, fmt, ap); va_end(ap);
    if (vp_written > VP_MAX_LOG) fputs("[probe log full; later messages are only in the .bplist files]\n", vp_file);
}

static void *vp_cfstr(const char *s) { return cf.str_new(NULL, s, VP_UTF8); }
static const void *vp_get(const void *d, const char *key) {
    void *k; const void *v;
    if (!d || cf.type_of(d) != cf.t_dict()) return NULL;
    if (!(k = vp_cfstr(key))) return NULL;
    v = cf.dict_get(d, k); cf.release(k);
    return v;
}
static void vp_set(void *d, const char *key, const void *v) {
    void *k = vp_cfstr(key);
    if (k && v) cf.dict_set(d, k, v);
    if (k) cf.release(k);
}
static void vp_set_i64(void *d, const char *key, int64_t v) {
    void *k = vp_cfstr(key);
    if (k) { cf.dict_set_i64(d, k, v); cf.release(k); }
}
static int vp_cstr(const void *s, char *b, long n) {
    b[0] = 0;
    return s && cf.type_of(s) == cf.t_str() && cf.str_get(s, b, n, VP_UTF8);
}
static int vp_i64(const void *n, int64_t *v) {
    return n && cf.type_of(n) == cf.t_num() && cf.num_get(n, VP_SINT64, v);
}

/* A readable dump. Data that is itself a binary plist (/command's params.data) is decoded and shown nested. */
static void vp_dump(const void *o, int depth) {
    unsigned long t; int pad = depth * 2;
    if (!o) { vp_written += fprintf(vp_file, "(null)\n"); return; }
    if (depth > 12) { vp_written += fprintf(vp_file, "...\n"); return; }
    t = cf.type_of(o);
    if (t == cf.t_str()) {
        char b[1024]; cf.str_get(o, b, sizeof b, VP_UTF8);
        vp_written += fprintf(vp_file, "\"%s\"\n", b);
    } else if (t == cf.t_num()) {
        int64_t i = 0; double d = 0; cf.num_get(o, VP_SINT64, &i); cf.num_get(o, VP_DOUBLE, &d);
        if ((double)i == d) vp_written += fprintf(vp_file, "%lld\n", (long long)i);
        else vp_written += fprintf(vp_file, "%g\n", d);
    } else if (t == cf.t_bool()) {
        vp_written += fprintf(vp_file, "%s\n", cf.bool_get(o) ? "true" : "false");
    } else if (t == cf.t_data()) {
        const uint8_t *p = cf.data_ptr(o); long n = cf.data_len(o), i;
        if (n >= 8 && p && !memcmp(p, "bplist", 6)) {
            int err = 0; void *inner = cf.plist_parse(p, (size_t)n, 0, 0, &err);
            vp_written += fprintf(vp_file, "<bplist %ld bytes>\n%*s", n, pad + 2, "");
            if (inner) { vp_dump(inner, depth + 1); cf.release(inner); }
            else vp_written += fprintf(vp_file, "(not decoded: %d)\n", err);
        } else {
            vp_written += fprintf(vp_file, "<data %ld bytes:", n);
            for (i = 0; p && i < n && i < 48; i++) vp_written += fprintf(vp_file, " %02x", p[i]);
            vp_written += fprintf(vp_file, "%s>\n", n > 48 ? " ..." : "");
        }
    } else if (t == cf.t_dict()) {
        long n = cf.dict_count(o), i; const void **k, **v;
        vp_written += fprintf(vp_file, "{\n");
        k = calloc((size_t)(n ? n : 1), sizeof *k); v = calloc((size_t)(n ? n : 1), sizeof *v);
        if (k && v) {
            cf.dict_kv(o, k, v);
            for (i = 0; i < n; i++) {
                char b[256]; vp_cstr(k[i], b, sizeof b);
                vp_written += fprintf(vp_file, "%*s%s = ", pad + 2, "", b);
                vp_dump(v[i], depth + 1);
            }
        }
        free(k); free(v);
        vp_written += fprintf(vp_file, "%*s}\n", pad, "");
    } else if (t == cf.t_arr()) {
        long n = cf.arr_count(o), i;
        vp_written += fprintf(vp_file, "[\n");
        for (i = 0; i < n; i++) { vp_written += fprintf(vp_file, "%*s", pad + 2, ""); vp_dump(cf.arr_at(o, i), depth + 1); }
        vp_written += fprintf(vp_file, "%*s]\n", pad, "");
    } else {
        vp_written += fprintf(vp_file, "<CF type %lu>\n", t);
    }
}

/* One message: a line in carplay.log, the readable dump in probe.log, and the exact plist as a numbered file. */
static void vp_record(const char *what, const void *o) {
    void *data; char path[160]; FILE *f;
    pthread_mutex_lock(&vp_lock);
    if (vp_file && vp_written <= VP_MAX_LOG) {
        vp_printf("%s: ", what);
        vp_dump(o, 0);
        fflush(vp_file);
    }
    if (o && vp_run[0] && vp_files < VP_MAX_FILES && (data = cf.plist_data(NULL, o, 200 /* binary */, 0, NULL))) {
        int i; char safe[48];
        snprintf(safe, sizeof safe, "%s", what);
        for (i = 0; safe[i]; i++) if (!((safe[i] >= 'a' && safe[i] <= 'z') || (safe[i] >= 'A' && safe[i] <= 'Z') ||
                                        (safe[i] >= '0' && safe[i] <= '9') || safe[i] == '-')) safe[i] = '_';
        snprintf(path, sizeof path, "%s/%04d-%s.bplist", vp_run, ++vp_files, safe);
        if ((f = fopen(path, "wb"))) { fwrite(cf.data_ptr(data), 1, (size_t)cf.data_len(data), f); fclose(f); }
        cf.release(data);
    }
    pthread_mutex_unlock(&vp_lock);
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void vp_base64(const uint8_t *p, size_t n, char *o) {
    size_t i;
    for (i = 0; i + 2 < n; i += 3) {
        *o++ = B64[p[i] >> 2]; *o++ = B64[(p[i] & 3) << 4 | p[i + 1] >> 4];
        *o++ = B64[(p[i + 1] & 15) << 2 | p[i + 2] >> 6]; *o++ = B64[p[i + 2] & 63];
    }
    if (n - i == 1) { *o++ = B64[p[i] >> 2]; *o++ = B64[(p[i] & 3) << 4]; *o++ = '='; *o++ = '='; }
    else if (n - i == 2) { *o++ = B64[p[i] >> 2]; *o++ = B64[(p[i] & 3) << 4 | p[i + 1] >> 4]; *o++ = B64[(p[i + 1] & 15) << 2]; *o++ = '='; }
    *o = 0;
}

/* ---- The settings data stream ("CarPlayVideo Settings App", type 130). The iPhone tears the session down if it is
 * refused (DiPlay). ChaCha20-Poly1305 frames with a 2-byte little-endian length as AAD and a 64-bit little-endian
 * counter as nonce; packages with a 32-byte header (big-endian size, 12-byte type, 4-byte command, 8-byte sequence);
 * every "sync" gets an empty "rply". */
#define VP_HDR 32
#define VP_TAG 16
#define VP_MAX_PKG (8 * 1024 * 1024)
struct vp_chan { int lfd, fd; uint8_t rkey[32], wkey[32]; uint64_t rn, wn; struct sockaddr_storage peer; };
static struct vp_chan *vp_settings;

static void vp_nonce(uint64_t n, uint8_t *o) { int i; for (i = 0; i < 8; i++) { o[i] = (uint8_t)n; n >>= 8; } }
static int vp_write_all(int fd, const void *b, size_t n) {
    const char *p = b;
    while (n) { ssize_t w = send(fd, p, n, MSG_NOSIGNAL); if (w <= 0) return -1; p += w; n -= (size_t)w; }
    return 0;
}
static int vp_reply(struct vp_chan *c, const uint8_t *seq) {
    uint8_t hdr[VP_HDR], frame[2 + VP_HDR + VP_TAG], nonce[8];
    memset(hdr, 0, sizeof hdr);
    hdr[3] = VP_HDR; memcpy(hdr + 4, "rply", 4); memcpy(hdr + 20, seq, 8);
    frame[0] = VP_HDR; frame[1] = 0;
    vp_nonce(c->wn++, nonce);
    cf.seal(c->wkey, nonce, frame, 2, hdr, VP_HDR, frame + 2, frame + 2 + VP_HDR);
    return vp_write_all(c->fd, frame, sizeof frame);
}
static void *vp_settings_thread(void *arg) {
    struct vp_chan *c = arg; uint8_t *ct = NULL, *pt = NULL; size_t clen = 0, plen = 0, ccap = 0, pcap = 0;
    struct sockaddr_storage from; socklen_t fl = sizeof from; unsigned long syncs = 0, pkgs = 0;
    {
        int fd = accept(c->lfd, (struct sockaddr *)&from, &fl);
        pthread_mutex_lock(&vp_lock); c->fd = fd; pthread_mutex_unlock(&vp_lock);
    }
    if (c->fd < 0) { vp_printf("settings stream: accept ended (%s)\n", strerror(errno)); goto out; }
    if ((c->peer.ss_family == AF_INET && from.ss_family == AF_INET &&
         ((struct sockaddr_in *)&from)->sin_addr.s_addr != ((struct sockaddr_in *)&c->peer)->sin_addr.s_addr) ||
        (c->peer.ss_family == AF_INET6 && from.ss_family == AF_INET6 &&
         memcmp(&((struct sockaddr_in6 *)&from)->sin6_addr, &((struct sockaddr_in6 *)&c->peer)->sin6_addr, 16))) {
        vp_printf("settings stream: connection from another address refused\n");
        goto out;
    }
    wlog("video probe: settings stream connected");
    for (;;) {
        uint8_t buf[16384]; ssize_t n = recv(c->fd, buf, sizeof buf, 0); size_t off = 0;
        if (n <= 0) { vp_printf("settings stream: closed by the iPhone after %lu packages (%lu sync)\n", pkgs, syncs); break; }
        if (clen + (size_t)n > ccap) { ccap = (clen + (size_t)n) * 2; ct = realloc(ct, ccap); if (!ct) goto out; }
        memcpy(ct + clen, buf, (size_t)n); clen += (size_t)n;
        while (clen - off >= 2) {
            size_t len = ct[off] | (size_t)ct[off + 1] << 8; uint8_t nonce[8];
            if (clen - off < 2 + len + VP_TAG) break;
            if (plen + len > pcap) { pcap = (plen + len) * 2 + 64; pt = realloc(pt, pcap); if (!pt) goto out; }
            vp_nonce(c->rn++, nonce);
            if (cf.open(c->rkey, nonce, ct + off, 2, ct + off + 2, len, pt + plen, ct + off + 2 + len)) {
                vp_printf("settings stream: frame %llu did not decrypt; wrong key, closing\n", (unsigned long long)c->rn - 1);
                wlog("video probe: settings stream did not decrypt (key derivation does not match)");
                goto out;
            }
            plen += len; off += 2 + len + VP_TAG;
        }
        memmove(ct, ct + off, clen - off); clen -= off;
        off = 0;
        while (plen - off >= VP_HDR) {
            uint32_t size = (uint32_t)pt[off] << 24 | (uint32_t)pt[off + 1] << 16 | (uint32_t)pt[off + 2] << 8 | pt[off + 3];
            char type[13];
            if (size < VP_HDR || size > VP_MAX_PKG) { vp_printf("settings stream: bad package size %u\n", size); goto out; }
            if (plen - off < size) break;
            memcpy(type, pt + off + 4, 12); type[12] = 0;
            pkgs++;
            if (!strcmp(type, "sync")) { syncs++; if (vp_reply(c, pt + off + 20)) goto out; }
            if (pkgs <= 20 || strcmp(type, "sync")) {   /* every non-sync package, and the first 20 */
                pthread_mutex_lock(&vp_lock);
                vp_printf("settings stream: package '%s' command %02x%02x%02x%02x, %u bytes\n", type, pt[off + 16],
                          pt[off + 17], pt[off + 18], pt[off + 19], size);
                if (vp_run[0] && vp_files < VP_MAX_FILES) {   /* the body as received, for later study */
                    char path[160]; FILE *f;
                    snprintf(path, sizeof path, "%s/%04d-settings-%s.bin", vp_run, ++vp_files, type);
                    if ((f = fopen(path, "wb"))) { fwrite(pt + off, 1, size, f); fclose(f); }
                }
                pthread_mutex_unlock(&vp_lock);
            }
            off += size;
        }
        memmove(pt, pt + off, plen - off); plen -= off;
    }
out:
    free(ct); free(pt);
    pthread_mutex_lock(&vp_lock);   /* sockets are closed only under the lock: vp_settings_close may be using them */
    if (vp_settings == c) vp_settings = NULL;
    if (c->fd >= 0) close(c->fd);
    close(c->lfd);
    pthread_mutex_unlock(&vp_lock);
    memset(c, 0, sizeof *c); free(c);
    return NULL;
}
static void vp_settings_close(const char *why) {
    pthread_mutex_lock(&vp_lock);
    if (vp_settings) {
        vp_printf("settings stream: closing (%s)\n", why);
        shutdown(vp_settings->lfd, SHUT_RDWR);  /* wakes accept(); the thread frees it */
        if (vp_settings->fd >= 0) shutdown(vp_settings->fd, SHUT_RDWR);
        vp_settings = NULL;
    }
    pthread_mutex_unlock(&vp_lock);
}
/* Returns the data port, or 0 if the stream cannot be served. */
static int vp_settings_open(void *session, const void *stream) {
    void *pairing = *(void **)((char *)session + VP_SESSION_PAIRING);
    char salt[64]; int64_t seed; struct vp_chan *c; struct sockaddr_storage a; socklen_t al = sizeof a; pthread_t t;
    int port = 0;
    static const char out_label[] = "DataStream-Output-Encryption-Key", in_label[] = "DataStream-Input-Encryption-Key";
    if (!pairing) { vp_printf("settings stream: session has no pairing session; refused\n"); return 0; }
    if (!vp_i64(vp_get(stream, "seed"), &seed)) { vp_printf("settings stream: no seed; refused\n"); return 0; }
    if (!(c = calloc(1, sizeof *c))) return 0;
    c->fd = -1;
    snprintf(salt, sizeof salt, "%s%llu", "DataStream-Salt", (unsigned long long)seed);
    /* The iPhone writes with what it calls the output key; the car reads with it (DiPlay, the stock FUN_000281a8). */
    if (cf.derive(pairing, salt, strlen(salt), out_label, strlen(out_label), 32, c->rkey) ||
        cf.derive(pairing, salt, strlen(salt), in_label, strlen(in_label), 32, c->wkey)) {
        vp_printf("settings stream: PairingSessionDeriveKey failed (not a verified pairing session); refused\n");
        free(c); return 0;
    }
    memcpy(&c->peer, (char *)session + VP_SESSION_PEER, sizeof(struct sockaddr_in6));
    /* The same address family as the iPhone's control connection (the stock receiver does this for its own ports). */
    memset(&a, 0, sizeof a);
    a.ss_family = c->peer.ss_family == AF_INET6 ? AF_INET6 : AF_INET;
    c->lfd = socket(a.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (c->lfd < 0 || bind(c->lfd, (struct sockaddr *)&a, a.ss_family == AF_INET6 ? sizeof(struct sockaddr_in6)
                                                                                 : sizeof(struct sockaddr_in)) ||
        listen(c->lfd, 1) || getsockname(c->lfd, (struct sockaddr *)&a, &al)) {
        vp_printf("settings stream: listen failed (%s)\n", strerror(errno));
        if (c->lfd >= 0) close(c->lfd);
        free(c); return 0;
    }
    port = ntohs(a.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&a)->sin6_port : ((struct sockaddr_in *)&a)->sin_port);
    vp_settings_close("replaced by a new one");
    pthread_mutex_lock(&vp_lock); vp_settings = c; pthread_mutex_unlock(&vp_lock);
    if (pthread_create(&t, NULL, vp_settings_thread, c)) {
        pthread_mutex_lock(&vp_lock); vp_settings = NULL; pthread_mutex_unlock(&vp_lock);
        close(c->lfd); free(c); return 0;
    }
    pthread_detach(t);
    vp_printf("settings stream: listening on port %d (%s), seed %llu\n", port, a.ss_family == AF_INET6 ? "IPv6" : "IPv4",
              (unsigned long long)seed);
    return port;
}

/* ---- /info */
void *AirPlayCopyServerInfo(void *session, void *props, const uint8_t *mac, int *err) {
    static void *(*real)(void *, void *, const uint8_t *, int *);
    void *r;
    if (!real) real = (void *(*)(void *, void *, const uint8_t *, int *))dlsym(RTLD_NEXT, "AirPlayCopyServerInfo");
    r = real ? real(session, props, mac, err) : NULL;
    if (!r || !vp_active()) return r;
    if (vp_mode >= 2) {
        void *info = cf.dict_new(NULL, 0, cf.k_dict_keys, cf.k_dict_values);
        void *caps = cf.dict_new(NULL, 0, cf.k_dict_keys, cf.k_dict_values);
        uint64_t legacy = cf.features(); uint8_t bits[9]; char b64[20]; int i, n = 9; void *s;
        static const char *off[] = { "supportsOfflineHLS", "supportsAirPlayVideoWithSharePlay", "supportsInterstitials",
                                     "supportsIntegratedTimeline", "supportsAVMetrics", "supportsFPSSecureStop" };
        if (vp_bit35) { legacy |= 1ULL << 35; vp_set_i64(r, "features", (int64_t)legacy); }
        /* featuresEx: the legacy bits plus 0 and 64, Base64 of the little-endian bit set (DiPlay, Apple's web app). */
        for (i = 0; i < 8; i++) bits[i] = (uint8_t)(legacy >> (8 * i));
        bits[0] |= 1; bits[8] = 1;
        while (n > 1 && !bits[n - 1]) n--;
        vp_base64(bits, (size_t)n, b64);
        if (info && caps) {
            for (i = 0; i < (int)(sizeof off / sizeof off[0]); i++) vp_set(caps, off[i], cf.cf_false);
            vp_set(caps, "supportsUIForAudioOnlyContent", cf.cf_true);
            vp_set(info, "videoPlaybackAllowed", cf.cf_true);
            if ((s = vp_cfstr(b64))) { vp_set(info, "featuresEx", s); cf.release(s); }
            vp_set(info, "playbackCapabilities", caps);
            vp_set(r, "videoPlaybackInfo", info);
        }
        if (info) cf.release(info);
        if (caps) cf.release(caps);
        wlog("video probe: /info offers videoPlaybackInfo (featuresEx %s%s)", b64, vp_bit35 ? ", bit 35" : "");
    }
    vp_record("info-reply", r);
    return r;
}

/* ---- SETUP */
static int vp_is(const void *s, const char *want) { char b[64]; return vp_cstr(s, b, sizeof b) && !strcasecmp(b, want); }

/* ---- The receiver (WCP_VIDEO_PROBE=play): plays the iPhone's queue item with vp-player and answers its requests.
 * Car runs, 2 December 2026: after the video remote-control stream (A6B27562-...) the iPhone sends insertPlayQueueItem,
 * setProperty (metadata, actionAtItemEnd, forward/reverseEndTime), setRate 1, then playbackInfo requests once a second,
 * each as /command {params: {data: <bplist>}} without a type. Answers go the other way the same way, on the event
 * channel, with X-Apple-StreamID naming the stream (DiPlay sendRemoteControlMessage). The stock sender
 * (AirPlayReceiverSessionSendCommand's worker FUN_000269fc) cannot add that header, so it is rebuilt here from the same
 * CoreUtils calls: HTTPMessageCreate, HTTPHeader_InitRequest(message + 0x10, "POST", "/command", "RTSP/1.0"),
 * HTTPMessageSetBody, HTTPClientSendMessage on the session's event client at session + 0x39c, on the session's queue
 * (session + 0x398). */
#include <spawn.h>
#include <sys/wait.h>
#define VP_SESSION_QUEUE 0x398
#define VP_SESSION_EVENTS 0x39c
#define VP_PROXY_FILE RUN_DIR "/video-proxy"
#define VP_ERR_NETWORK -17221          /* CoreMedia codes Apple's receiver reports (DiPlay VideoInCar) */
#define VP_ERR_INCOMPATIBLE -12927
extern char **environ;

static struct {
    pthread_mutex_t lock;
    void *session;          /* retained while the video stream is open */
    int64_t stream;         /* the video remote-control stream: where answers go */
    void *uuid;             /* the queue item's uuid (retained) */
    char url[2048]; long start_ms;
    int playing, prepared; long pos_ms, dur_ms;
    pid_t pid; int to_player;
    unsigned long polls;
} rx = { PTHREAD_MUTEX_INITIALIZER, NULL, -1, NULL, "", 0, 0, 0, 0, 0, 0, -1, 0 };

static struct {
    int ok;
    int (*msg_create)(void **);
    int (*init_request)(void *, const char *, const char *, const char *);
    int (*set_field)(void *, const char *, const char *, ...);
    int (*set_body)(void *, const char *, const void *, size_t);
    int (*send)(void *, void *);
    void (*async)(void *, void *, void (*)(void *));
    void *(*num_new)(void *, int, const void *);
    void *(*data_new)(void *, const void *, long);
    const void *(*retain)(const void *);
} up;
static void up_load(void) {
#define U(f, n) (up.f = (__typeof__(up.f))sym(n))
    U(msg_create, "HTTPMessageCreate"); U(init_request, "HTTPHeader_InitRequest"); U(set_field, "HTTPHeader_SetField");
    U(set_body, "HTTPMessageSetBody"); U(send, "HTTPClientSendMessage"); U(async, "dispatch_async_f");
    U(num_new, "CFNumberCreate"); U(data_new, "CFDataCreate"); U(retain, "CFRetain");
#undef U
    up.ok = up.msg_create && up.init_request && up.set_field && up.set_body && up.send && up.async && up.num_new &&
            up.data_new && up.retain;
    if (!up.ok) wlog("video receiver: CoreUtils HTTP functions not found; no answers can be sent");
}

/* playbackInfo requests come once a second: counted, not recorded. */
static int rx_is_poll(const void *data) {
    int r = 0, err = 0; void *m;
    if (!data || cf.type_of(data) != cf.t_data() || cf.data_len(data) < 8 || memcmp(cf.data_ptr(data), "bplist", 6)) return 0;
    if (!(m = cf.plist_parse(cf.data_ptr(data), (size_t)cf.data_len(data), 0, 0, &err))) return 0;
    r = vp_is(vp_get(m, "type"), "playbackInfo");
    cf.release(m);
    return r;
}

/* CF builders. Numbers are 64-bit integers; times are CMTime dictionaries in milliseconds, as Apple's web app sends. */
static void *rx_num(int64_t v) { return up.num_new(NULL, VP_SINT64, &v); }
static void *rx_dict(void) { return cf.dict_new(NULL, 0, cf.k_dict_keys, cf.k_dict_values); }
static void rx_put(void *d, const char *k, void *v) { if (v) { vp_set(d, k, v); cf.release(v); } }
static void rx_put_str(void *d, const char *k, const char *v) { rx_put(d, k, vp_cfstr(v)); }
static void *rx_time(long ms) {
    void *t = rx_dict();
    if (!t) return NULL;
    rx_put(t, "value", rx_num(ms)); rx_put(t, "timescale", rx_num(1000)); rx_put(t, "flags", rx_num(1)); rx_put(t, "epoch", rx_num(0));
    return t;
}
static void *rx_ranges(long start, long dur) {
    void *a = cf.arr_new(NULL, 0, cf.k_arr), *r = rx_dict();
    if (a && r) { rx_put(r, "start", rx_time(start)); rx_put(r, "duration", rx_time(dur)); cf.arr_append(a, r); }
    if (r) cf.release(r);
    return a;
}

struct rx_out { void *session; int64_t stream; void *body; };
static void rx_send_on_queue(void *arg) {   /* runs on the session's queue */
    struct rx_out *o = arg; void *m = NULL; void *client = *(void **)((char *)o->session + VP_SESSION_EVENTS); int r = -1;
    if (client && !up.msg_create(&m) && m &&
        !up.init_request((char *)m + 0x10, "POST", "/command", "RTSP/1.0") &&
        !up.set_field((char *)m + 0x10, "X-Apple-StreamID", "%u", (unsigned)o->stream) &&
        !up.set_body(m, "application/x-apple-binary-plist", cf.data_ptr(o->body), (size_t)cf.data_len(o->body)))
        r = up.send(client, m);
    if (r) vp_printf("receiver: answer not sent (%d%s)\n", r, client ? "" : ", no event connection");
    if (m) cf.release(m);
    cf.release(o->body); cf.release(o->session); free(o);
}
/* Sends msg to the iPhone on the video stream as {params: {data: bplist(msg)}}. */
static void rx_send(const void *msg) {
    void *inner, *wrap, *params, *outer; struct rx_out *o; void *session; int64_t stream;
    if (!up.ok) return;
    pthread_mutex_lock(&rx.lock);
    session = rx.session; stream = rx.stream;
    if (session) up.retain(session);
    pthread_mutex_unlock(&rx.lock);
    if (!session) return;
    inner = cf.plist_data(NULL, msg, 200, 0, NULL);
    wrap = rx_dict(); params = rx_dict();
    outer = NULL;
    if (inner && wrap && params) {
        vp_set(params, "data", inner); vp_set(wrap, "params", params);
        outer = cf.plist_data(NULL, wrap, 200, 0, NULL);
    }
    if (inner) cf.release(inner);
    if (wrap) cf.release(wrap);
    if (params) cf.release(params);
    if (!outer || !(o = calloc(1, sizeof *o))) { if (outer) cf.release(outer); cf.release(session); return; }
    o->session = session; o->stream = stream; o->body = outer;
    up.async(*(void **)((char *)session + VP_SESSION_QUEUE), o, rx_send_on_queue);
    if (!vp_is(vp_get(msg, "type"), "playbackInfo")) vp_record("answer", msg);
}

/* ---- answers, as Apple's AirPlay web app builds them (DiPlay VideoInCar.kt) */
static void rx_answer_playback_info(const void *id) {
    void *m = rx_dict(), *info = rx_dict(), *item = rx_dict(); int ready; long pos, dur; int playing;
    if (!m || !info || !item) goto out;
    pthread_mutex_lock(&rx.lock);
    ready = rx.prepared; pos = rx.pos_ms; dur = rx.dur_ms; playing = rx.playing && rx.pid > 0;
    if (rx.uuid) vp_set(item, "uuid", rx.uuid);
    pthread_mutex_unlock(&rx.lock);
    vp_set(info, "item", item);
    rx_put(info, "rate", rx_num(playing ? 1 : 0));
    vp_set(info, "readyToPlay", ready ? cf.cf_true : cf.cf_false);
    vp_set(info, "playbackLikelyToKeepUp", ready ? cf.cf_true : cf.cf_false);
    if (ready) {
        rx_put(info, "position", rx_time(pos));
        rx_put(info, "duration", rx_time(dur));
        rx_put(info, "seekableTimeRanges", rx_ranges(0, dur));
        rx_put(info, "loadedTimeRanges", rx_ranges(0, pos));
    }
    rx_put(info, "droppedVideoFrames", rx_num(0)); rx_put(info, "totalVideoFrames", rx_num(0));
    rx_put(info, "decodedFrameCount", rx_num(0));
    rx_put_str(info, "playbackState", !ready ? "loading" : playing ? "playing" : "paused");
    rx_put(info, "interstitialInfo", rx_dict());
    vp_set(m, "info", info);
    rx_put_str(m, "kind", "response"); rx_put_str(m, "type", "playbackInfo");
    if (id) vp_set(m, "messageID", id);
    rx_send(m);
out:
    if (m) cf.release(m);
    if (info) cf.release(info);
    if (item) cf.release(item);
}
static void rx_answer_simple(const char *type, const void *id, const void *key) {
    void *m = rx_dict();
    if (!m) return;
    rx_put_str(m, "type", type); rx_put_str(m, "kind", "response");
    if (id) vp_set(m, "messageID", id);
    if (key) {   /* property: only what this player can say has a value (plists have no null) */
        vp_set(m, "key", key);
        if (vp_is(key, "hasEnabledAudio")) vp_set(m, "value", cf.cf_true);
        else if (vp_is(key, "muted")) vp_set(m, "value", cf.cf_false);
    }
    rx_send(m);
    cf.release(m);
}
static void rx_notify(const char *what, int code) {   /* "ended", or "error" with a CoreMedia code */
    void *m = rx_dict(), *e;
    if (!m) return;
    if (!strcmp(what, "error")) {
        rx_put_str(m, "type", "error");
        if ((e = rx_dict())) { rx_put_str(e, "domain", ""); rx_put(e, "code", rx_num(code)); rx_put(m, "error", e); }
        pthread_mutex_lock(&rx.lock); if (rx.uuid) vp_set(m, "uuid", rx.uuid); pthread_mutex_unlock(&rx.lock);
    } else {
        rx_put_str(m, "type", "playbackState"); rx_put_str(m, "name", "stopped"); rx_put_str(m, "reason", "ended");
    }
    rx_send(m);
    cf.release(m);
}

/* ---- the player process */
static void *rx_reader(void *arg) {
    int fd = (int)(intptr_t)arg; pid_t pid; char buf[512]; size_t used = 0; FILE *f = fdopen(fd, "r");
    pthread_mutex_lock(&rx.lock); pid = rx.pid; pthread_mutex_unlock(&rx.lock);
    while (f && fgets(buf, sizeof buf, f)) {
        int prep = 0, play = 0; long pos = 0, dur = 0;
        buf[strcspn(buf, "\n")] = 0;
        if (sscanf(buf, "status prepared=%d playing=%d pos=%ld dur=%ld", &prep, &play, &pos, &dur) == 4) {
            pthread_mutex_lock(&rx.lock);
            if (rx.pid == pid) { rx.prepared = prep; rx.pos_ms = pos; rx.dur_ms = dur; }
            pthread_mutex_unlock(&rx.lock);
            continue;
        }
        vp_printf("player: %s\n", buf); wlog("video receiver: player says %s", buf);
        if (!strcmp(buf, "ended")) rx_notify("ended", 0);
        else if (!strncmp(buf, "error net", 9)) rx_notify("error", VP_ERR_NETWORK);
        else if (!strncmp(buf, "error", 5)) rx_notify("error", VP_ERR_INCOMPATIBLE);
    }
    (void)used;
    if (f) fclose(f); else close(fd);
    {
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFSIGNALED(st)) { vp_printf("player %d killed by signal %d\n", (int)pid, WTERMSIG(st)); wlog("video receiver: player killed by signal %d", WTERMSIG(st)); }
        else if (WIFEXITED(st) && WEXITSTATUS(st)) { vp_printf("player %d exit status %d\n", (int)pid, WEXITSTATUS(st)); wlog("video receiver: player exit status %d", WEXITSTATUS(st)); }
    }
    pthread_mutex_lock(&rx.lock);
    if (rx.pid == pid) { rx.pid = -1; if (rx.to_player >= 0) close(rx.to_player); rx.to_player = -1; rx.prepared = 0; }
    pthread_mutex_unlock(&rx.lock);
    vp_printf("player %d exited\n", (int)pid);
    return NULL;
}
static void rx_tell(const char *line) {
    pthread_mutex_lock(&rx.lock);
    if (rx.to_player >= 0 && write(rx.to_player, line, strlen(line)) < 0) {}
    pthread_mutex_unlock(&rx.lock);
}
static void rx_stop_player(const char *why) {
    pid_t pid; int fd;
    pthread_mutex_lock(&rx.lock);
    pid = rx.pid; fd = rx.to_player; rx.to_player = -1; rx.pid = -1; rx.prepared = 0;
    pthread_mutex_unlock(&rx.lock);
    if (pid <= 0) return;
    vp_printf("player %d: stopping (%s)\n", (int)pid, why);
    if (fd >= 0) { if (write(fd, "quit\n", 5) < 0) {} close(fd); }
    {   /* a player that does not quit within 3 s is killed; its reader thread reaps it */
        int i;
        for (i = 0; i < 30 && kill(pid, 0) == 0; i++) usleep(100000);
        if (kill(pid, 0) == 0) kill(pid, SIGKILL);
    }
}
static void rx_start_player(void) {
    const char *bin = getenv("WCP_VIDEO_PLAYER"); char start[24], *argv[6]; char **env; int in[2], out[2], log, n, k;
    posix_spawn_file_actions_t fa; pid_t pid; pthread_t t;
    /* A player copied to /tmp for a test wins over the image's. */
    if (!bin) bin = access("/tmp/vp-player", X_OK) == 0 ? "/tmp/vp-player" : "/svp/wcp/bin/vp-player";
    rx_stop_player("new item");
    pthread_mutex_lock(&rx.lock);
    snprintf(start, sizeof start, "%ld", rx.start_ms);
    argv[0] = (char *)bin; argv[1] = "play"; argv[2] = rx.url; argv[3] = start; argv[4] = NULL;
    if (pipe(in) || pipe(out)) { pthread_mutex_unlock(&rx.lock); wlog("video receiver: pipe failed"); return; }
    /* The player gets carplayservice's environment (the radio's GStreamer paths), without the preload. */
    for (n = 0; environ[n]; n++) {}
    env = calloc((size_t)n + 2, sizeof *env);
    for (n = k = 0; env && environ[n]; n++)
        if (strncmp(environ[n], "LD_PRELOAD=", 11) && strncmp(environ[n], "WCP_", 4)) env[k++] = environ[n];
    if (env) env[k++] = "VP_PROXY_FILE=" VP_PROXY_FILE;
    /* On /storage, so it survives the radio going off and wcp-init caps it and copies it to a card's wcp-logs (car
     * run, 3 December 2026: green picture on a first play, and the log in /tmp was gone). /tmp if /storage refuses. */
    log = open("/storage/data/wcp/vp-player.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (log < 0) log = open("/tmp/vp-player.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    /* Twice in the car (3 December 2026) the iPhone sent no setProxyParameters in a session, and the player could only
     * fail ("Bad Gateway"): say so plainly. A reconnect of CarPlay or a radio restart brought it. */
    if (access(VP_PROXY_FILE, R_OK))
        wlog("video receiver: the iPhone sent no proxy in this session, so the video cannot be fetched (reconnect CarPlay)");
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    if (log >= 0) posix_spawn_file_actions_adddup2(&fa, log, 2);
    posix_spawn_file_actions_addclose(&fa, in[1]);
    posix_spawn_file_actions_addclose(&fa, out[0]);
    if (posix_spawn(&pid, bin, &fa, NULL, argv, env ? env : environ)) {
        pthread_mutex_unlock(&rx.lock);
        wlog("video receiver: %s could not be started: %s", bin, strerror(errno));
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        rx_notify("error", VP_ERR_INCOMPATIBLE);
        goto out;
    }
    close(in[0]); close(out[1]);
    fcntl(in[1], F_SETFD, FD_CLOEXEC); fcntl(out[0], F_SETFD, FD_CLOEXEC);
    rx.pid = pid; rx.to_player = in[1]; rx.prepared = 0; rx.pos_ms = rx.start_ms; rx.dur_ms = 0;
    pthread_mutex_unlock(&rx.lock);
    wlog("video receiver: player %d started", (int)pid);
    vp_printf("player %d started for the queue item (start %s ms)\n", (int)pid, start);
    if (pthread_create(&t, NULL, rx_reader, (void *)(intptr_t)out[0])) close(out[0]); else pthread_detach(t);
    if (!rx.playing) rx_tell("rate 0\n");
out:
    posix_spawn_file_actions_destroy(&fa);
    if (log >= 0) close(log);
    free(env);
}

/* ---- the iPhone's proxy (setProxyParameters), for vp-player: written for "on" too, so it can be tested by hand */
static void rx_hex(FILE *f, const char *k, const void *d) {
    long i, n; const uint8_t *p;
    if (!d || cf.type_of(d) != cf.t_data()) return;
    n = cf.data_len(d); p = cf.data_ptr(d);
    fprintf(f, "%s=", k);
    for (i = 0; i < n; i++) fprintf(f, "%02x", p[i]);
    fputc('\n', f);
}
static void rx_proxy(void *session, const void *params) {
    char url[200], host[100] = "", auth[400]; int64_t port = 0; const char *a, *b; FILE *f; int fd;
    struct sockaddr_in6 peer;
    memcpy(&peer, (char *)session + VP_SESSION_PEER, sizeof peer);
    vp_cstr(vp_get(params, "proxyUrl"), url, sizeof url);
    vp_i64(vp_get(params, "proxyPort"), &port);
    vp_cstr(vp_get(params, "proxyAuthorization"), auth, sizeof auth);
    if ((a = strchr(url, '[')) && (b = strchr(a, ']'))) snprintf(host, sizeof host, "%.*s", (int)(b - a - 1), a + 1);
    else if ((a = strstr(url, "://"))) snprintf(host, sizeof host, "%.*s", (int)strcspn(a + 3, ":/"), a + 3);
    fd = open(VP_PROXY_FILE ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0 || !(f = fdopen(fd, "w"))) { if (fd >= 0) close(fd); wlog("video receiver: proxy file not written"); return; }
    fprintf(f, "host=%s\nport=%lld\nscope=%u\n", host, (long long)port,
            peer.sin6_family == AF_INET6 ? (unsigned)peer.sin6_scope_id : 0);
    rx_hex(f, "psk", vp_get(params, "proxyPsk"));
    rx_hex(f, "identity", vp_get(params, "proxyPskIdentity"));
    if (auth[0]) fprintf(f, "auth=%s\n", auth);
    fclose(f);
    rename(VP_PROXY_FILE ".tmp", VP_PROXY_FILE);
    wlog("video receiver: proxy [%s]:%lld written to %s", host, (long long)port, VP_PROXY_FILE);
}

/* ---- streams */
static void rx_stream_opened(void *session, int64_t id) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, up_load);
    if (!up.ok) return;
    pthread_mutex_lock(&rx.lock);
    if (rx.session != session) { if (rx.session) cf.release(rx.session); up.retain(session); rx.session = session; }
    rx.stream = id;
    pthread_mutex_unlock(&rx.lock);
}
static void rx_stream_closed(int64_t id) {   /* id -1: the whole session */
    int ours;
    pthread_mutex_lock(&rx.lock);
    ours = rx.session && (id < 0 || id == rx.stream);
    pthread_mutex_unlock(&rx.lock);
    if (!ours) return;
    rx_stop_player(id < 0 ? "session ended" : "video stream closed");
    pthread_mutex_lock(&rx.lock);
    if (rx.session) cf.release(rx.session);
    rx.session = NULL; rx.stream = -1;
    if (rx.uuid) cf.release(rx.uuid);
    rx.uuid = NULL; rx.playing = 0;
    pthread_mutex_unlock(&rx.lock);
}

/* ---- one playback message from the iPhone */
static long rx_ms(const void *t) {   /* CMTime dictionary or seconds */
    int64_t v = 0, ts = 0; double d = 0;
    if (t && cf.type_of(t) == cf.t_num()) { cf.num_get(t, VP_DOUBLE, &d); return (long)(d * 1000); }
    if (!vp_i64(vp_get(t, "value"), &v) || !vp_i64(vp_get(t, "timescale"), &ts) || ts <= 0) return 0;
    return (long)(v * 1000 / ts);
}
static void rx_message(const void *data) {
    int err = 0; void *m; const void *id; char type[64];
    if (vp_mode != 3 || !up.ok) return;
    if (!(m = cf.plist_parse(cf.data_ptr(data), (size_t)cf.data_len(data), 0, 0, &err))) return;
    vp_cstr(vp_get(m, "type"), type, sizeof type);
    id = vp_get(m, "messageID");
    if (!strcmp(type, "insertPlayQueueItem") && vp_noplay) {
        wlog("video receiver: video refused (proxy mode: playback off)");
        rx_notify("error", VP_ERR_INCOMPATIBLE);
    } else if (!strcmp(type, "insertPlayQueueItem")) {
        const void *item = vp_get(m, "item"), *u = vp_get(item, "uuid"); char url[2048];
        if (vp_cstr(vp_get(item, "Content-Location"), url, sizeof url) && (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8))) {
            pthread_mutex_lock(&rx.lock);
            snprintf(rx.url, sizeof rx.url, "%s", url);
            rx.start_ms = vp_get(item, "Start-Position-Seconds") ? rx_ms(vp_get(item, "Start-Position-Seconds"))
                                                                 : rx_ms(vp_get(item, "Start-Position"));
            if (rx.uuid) cf.release(rx.uuid);
            rx.uuid = u ? (void *)up.retain(u) : NULL;
            pthread_mutex_unlock(&rx.lock);
            rx_start_player();
        } else {
            wlog("video receiver: queue item without an http(s) URL; not playable here");
            rx_notify("error", VP_ERR_INCOMPATIBLE);
        }
    } else if (!strcmp(type, "setRate")) {
        double rate = 0; const void *r = vp_get(m, "rate"); int64_t i = 0;
        if (r && !cf.num_get(r, VP_DOUBLE, &rate) && vp_i64(r, &i)) rate = (double)i;
        pthread_mutex_lock(&rx.lock); rx.playing = rate > 0; pthread_mutex_unlock(&rx.lock);
        rx_tell(rate > 0 ? "rate 1\n" : "rate 0\n");
        vp_printf("receiver: rate %g\n", rate);
    } else if (!strcmp(type, "seek")) {
        char line[40]; long ms = rx_ms(vp_get(m, "time"));
        snprintf(line, sizeof line, "seek %ld\n", ms); rx_tell(line);
        pthread_mutex_lock(&rx.lock); rx.pos_ms = ms; pthread_mutex_unlock(&rx.lock);
        if (vp_is(vp_get(m, "kind"), "request")) rx_answer_simple("seek", id, NULL);
    } else if (!strcmp(type, "playbackInfo")) {
        if (vp_is(vp_get(m, "kind"), "request")) { rx.polls++; rx_answer_playback_info(id); }
    } else if (!strcmp(type, "property")) {
        if (vp_is(vp_get(m, "kind"), "request")) rx_answer_simple("property", id, vp_get(m, "property"));
    } else if (!strcmp(type, "stop") || !strcmp(type, "removePlayQueueItem")) {
        rx_stop_player(type);
    } else if (!strcmp(type, "streamingKey") || !strcmp(type, "authorizeItem")) {
        /* FairPlay: never possible here; fail at once instead of after the iPhone's 8 s wait (MHI2Q). */
        rx_notify("error", VP_ERR_INCOMPATIBLE);
    }
    cf.release(m);
}


/* Our reply for one type-130 stream, or NULL to leave it unanswered. */
static void *vp_stream_reply(void *session, const void *stream) {
    const void *uuid = vp_get(stream, "clientTypeUUID"); int64_t ctl = -1, id; void *r; char u[64];
    vp_cstr(uuid, u, sizeof u);
    vp_i64(vp_get(stream, "controlType"), &ctl);
    if ((vp_is(uuid, VP_VIDEO_UUID) || vp_is(uuid, VP_OVERLAY_UUID)) && ctl == 1) {
        pthread_mutex_lock(&vp_lock); id = vp_next_rc_id++; pthread_mutex_unlock(&vp_lock);
        if (!(r = cf.dict_new(NULL, 0, cf.k_dict_keys, cf.k_dict_values))) return NULL;
        vp_set_i64(r, "type", 130); vp_set_i64(r, "streamID", id);
        if (vp_is(uuid, VP_VIDEO_UUID)) rx_stream_opened(session, id);
        wlog("video probe: remote-control stream %s accepted as streamID %lld", u, (long long)id);
        return r;
    }
    if (vp_is(uuid, VP_SETTINGS_UUID)) {
        int port = vp_settings_open(session, stream);
        if (!port || !(r = cf.dict_new(NULL, 0, cf.k_dict_keys, cf.k_dict_values))) return NULL;
        vp_set_i64(r, "type", 130); vp_set_i64(r, "streamID", VP_SETTINGS_STREAM_ID); vp_set_i64(r, "dataPort", port);
        vp_set(r, "streamConnectionID", vp_get(stream, "streamConnectionID"));
        wlog("video probe: settings stream accepted on port %d", port);
        return r;
    }
    wlog("video probe: type-130 stream %s (controlType %lld) not answered", u[0] ? u : "?", (long long)ctl);
    return NULL;
}

int AirPlayReceiverSessionSetup(void *session, void *req, void **out) {
    static int (*real)(void *, void *, void **);
    const void *streams, *proposed; void *ours = NULL, *use = req, *copy = NULL, *kept = NULL;
    long i, n = 0, n130 = 0; int r, video_proposed = 0, called = 1;
    if (!real) real = (int (*)(void *, void *, void **))dlsym(RTLD_NEXT, "AirPlayReceiverSessionSetup");
    if (!real) return -6735;
    if (!vp_active()) return real(session, req, out);
    vp_record("setup-request", req);
    proposed = vp_get(req, "features");
    if (proposed && cf.type_of(proposed) == cf.t_arr())
        for (i = 0; i < cf.arr_count(proposed); i++) if (vp_is(cf.arr_at(proposed, i), "videoPlayback")) video_proposed = 1;
    if (proposed) wlog("video probe: SETUP features proposed, videoPlayback %s", video_proposed ? "among them" : "not among them");
    streams = vp_get(req, "streams");
    if (streams && cf.type_of(streams) == cf.t_arr()) n = cf.arr_count(streams);
    for (i = 0; i < n; i++) { int64_t t = 0; vp_i64(vp_get(cf.arr_at(streams, i), "type"), &t); if (t == 130) n130++; }
    if (vp_mode >= 2 && n130) {
        /* Answer the type-130 streams here; the stock receiver gets the request without them. */
        ours = cf.arr_new(NULL, 0, cf.k_arr);
        kept = cf.arr_new(NULL, 0, cf.k_arr);
        for (i = 0; ours && kept && i < n; i++) {
            const void *s = cf.arr_at(streams, i); int64_t t = 0; void *reply;
            vp_i64(vp_get(s, "type"), &t);
            if (t != 130) { cf.arr_append(kept, s); continue; }
            if ((reply = vp_stream_reply(session, s))) { cf.arr_append(ours, reply); cf.release(reply); }
        }
        if (ours && kept && n130 == n) {
            called = 0;   /* only type-130 streams: the stock receiver would only log them as unsupported */
        } else if (ours && kept && (copy = cf.dict_copy(NULL, 0, req))) {
            vp_set(copy, "streams", kept);
            use = copy;
        }
    }
    if (called) r = real(session, use, out);
    else { r = 0; *out = cf.dict_new(NULL, 0, cf.k_dict_keys, cf.k_dict_values); if (!*out) r = -6728; }
    if (r == 0 && out && *out && vp_mode >= 2) {
        if (ours && cf.arr_count(ours)) {
            const void *had = vp_get(*out, "streams"); void *all;
            all = had && cf.type_of(had) == cf.t_arr() ? cf.arr_copy(NULL, 0, had) : cf.arr_new(NULL, 0, cf.k_arr);
            if (all) {
                for (i = 0; i < cf.arr_count(ours); i++) cf.arr_append(all, cf.arr_at(ours, i));
                vp_set(*out, "streams", all); cf.release(all);
            }
        }
        if (video_proposed) {   /* echo only when proposed: echoing it unproposed fails Activate with -6735 (MHI2Q) */
            void *list = cf.arr_new(NULL, 0, cf.k_arr), *v = vp_cfstr("videoPlayback");
            if (list && v) { cf.arr_append(list, v); vp_set(*out, "enabledFeatures", list); }
            if (v) cf.release(v);
            if (list) cf.release(list);
            wlog("video probe: SETUP enables videoPlayback");
        }
    }
    vp_printf("setup: stock receiver %s, result %d, %ld stream(s), %ld of type 130\n", called ? "called" : "not called",
              r, n, n130);
    if (r == 0 && out && *out) vp_record("setup-reply", *out);
    if (copy) cf.release(copy);
    if (kept) cf.release(kept);
    if (ours) cf.release(ours);
    return r;
}

/* ---- /command */
int AirPlayReceiverSessionControl(void *session, uint32_t flags, void *command, void *qualifier, void *params,
                                  void **out) {
    static int (*real)(void *, uint32_t, void *, void *, void *, void **);
    char name[96]; const void *data; int r;
    if (!real) real = (int (*)(void *, uint32_t, void *, void *, void *, void **))dlsym(RTLD_NEXT, "AirPlayReceiverSessionControl");
    if (!real) return -6735;
    if (!vp_active() || !vp_cstr(command, name, sizeof name)) return real(session, flags, command, qualifier, params, out);
    /* Frequent and well known: not recorded. */
    if (!strcmp(name, "feedback") || !strcmp(name, "updateFeedback") || !strcmp(name, "hidSendReport")) return real(session, flags, command, qualifier, params, out);
    data = vp_get(params, "data");
    if (!strcmp(name, "setProxyParameters")) wlog("video probe: setProxyParameters received");
    if (!(data && rx_is_poll(data))) {
        char what[120]; snprintf(what, sizeof what, "command-%s", name);
        vp_record(what, params);
    }
    /* Playback messages (params.data holding a binary plist) and the proxy offer are ours with the probe on: the stock
     * receiver knows neither. iAPSendMessage also carries params.data, raw iAP2 bytes, and must always reach the stock
     * receiver: swallowing it (first car run, 2 December 2026) left the iPhone resending its iAP2 link sync every second,
     * carplayservice at 100% CPU, and the session ending after 20 s. */
    if (vp_mode >= 2 && strcmp(name, "iAPSendMessage") &&
        (!strcmp(name, VP_UNTYPED) || !strcmp(name, "setProxyParameters") ||
         (data && cf.type_of(data) == cf.t_data() && cf.data_len(data) >= 8 && !memcmp(cf.data_ptr(data), "bplist", 6)))) {
        if (out) *out = NULL;
        if (!strcmp(name, "setProxyParameters")) rx_proxy(session, params);
        else if (data && cf.type_of(data) == cf.t_data()) rx_message(data);
        if (!(data && rx_is_poll(data))) wlog("video probe: command %s recorded and answered with 200", name);
        return 0;
    }
    r = real(session, flags, command, qualifier, params, out);
    vp_printf("command %s: stock receiver returned %d\n", name, r);
    return r;
}

/* ---- Messages without a type. The stock /command handler takes {type, params} and answers 451 without calling
 * AirPlayReceiverSessionControl when "type" is missing. Second car run (2 December 2026): the iPhone opened the video
 * remote-control stream and tore it down 30 ms later with no command seen, which fits a typeless first message being
 * refused. libAirPlay parses every request body with CFCreateWithPlistBytes (from libCoreUtils, through its PLT), so a
 * dictionary from libAirPlay with "params" and no "type" is recorded here and given a placeholder type, so that it
 * reaches AirPlayReceiverSessionControl above. SETUP and TEARDOWN bodies have no "params" and are left alone. */
void *CFCreateWithPlistBytes(const void *p, size_t n, uint32_t flags, unsigned long type, int *err) {
    static void *(*real)(const void *, size_t, uint32_t, unsigned long, int *);
    void *r, *copy, *t; Dl_info di;
    if (!real) real = (void *(*)(const void *, size_t, uint32_t, unsigned long, int *))dlsym(RTLD_NEXT, "CFCreateWithPlistBytes");
    if (!real) { if (err) *err = -6735; return NULL; }
    r = real(p, n, flags, type, err);
    if (vp_mode < 2 || !r || !vp_active() || cf.type_of(r) != cf.t_dict() || vp_get(r, "type") || !vp_get(r, "params"))
        return r;
    if (!dladdr(__builtin_return_address(0), &di) || !di.dli_fname || !strstr(di.dli_fname, "libAirPlay.so")) return r;
    if (!rx_is_poll(vp_get(vp_get(r, "params"), "data"))) vp_record("untyped-request", r);
    if (!(copy = cf.dict_copy(NULL, 0, r)) || !(t = vp_cfstr(VP_UNTYPED))) { if (copy) cf.release(copy); return r; }
    vp_set(copy, "type", t); cf.release(t);
    cf.release(r);
    return copy;
}

/* ---- TEARDOWN */
void AirPlayReceiverSessionTearDown(void *session, void *req, int reason, char *is_final) {
    static void (*real)(void *, void *, int, char *);
    const void *streams; long i, n = 0, n130 = 0; int ours = 0;
    if (!real) real = (void (*)(void *, void *, int, char *))dlsym(RTLD_NEXT, "AirPlayReceiverSessionTearDown");
    if (!real) return;
    if (!vp_active()) { real(session, req, reason, is_final); return; }
    vp_record("teardown-request", req);
    streams = vp_get(req, "streams");
    if (streams && cf.type_of(streams) == cf.t_arr()) n = cf.arr_count(streams);
    for (i = 0; i < n; i++) {
        const void *s = cf.arr_at(streams, i); int64_t t = 0, id = 0;
        vp_i64(vp_get(s, "type"), &t); vp_i64(vp_get(s, "streamID"), &id);
        if (t == 130) { n130++; if (id == VP_SETTINGS_STREAM_ID) ours = 1; rx_stream_closed(id); }
    }
    if (!n) {   /* the whole session */
        vp_settings_close("session torn down");
        rx_stream_closed(-1);
        pthread_mutex_lock(&vp_lock); vp_next_rc_id = VP_FIRST_RC_STREAM_ID; pthread_mutex_unlock(&vp_lock);
    } else if (ours) {
        vp_settings_close("stream torn down");
    }
    if (vp_mode >= 2 && n && n130 == n) {
        /* Only our streams: the stock receiver would treat the session as changed without any of its streams going. */
        vp_printf("teardown: %ld type-130 stream(s) only; stock receiver not called\n", n130);
        if (is_final) *is_final = 0;
        return;
    }
    if (vp_mode >= 2 && n130) {
        void *copy = cf.dict_copy(NULL, 0, req), *kept = cf.arr_new(NULL, 0, cf.k_arr);
        if (copy && kept) {
            for (i = 0; i < n; i++) {
                const void *s = cf.arr_at(streams, i); int64_t t = 0;
                vp_i64(vp_get(s, "type"), &t);
                if (t != 130) cf.arr_append(kept, s);
            }
            vp_set(copy, "streams", kept);
            real(session, copy, reason, is_final);
        } else {
            real(session, req, reason, is_final);
        }
        if (copy) cf.release(copy);
        if (kept) cf.release(kept);
        return;
    }
    real(session, req, reason, is_final);
}

/* ---- the radio's audio source for the video's sound (play mode)
 * ALSA "default" is heard only while the source manager has CarPlay media (SID_CAR_PLAY_MEDIA, 25) active; otherwise
 * FM stays on (car run, 2 December 2026: the video's sound was not heard). carplayservice switches when libcarplayserver
 * calls back CarPlayService_Audio_StatusChange_Excute: SVPCarPlay_Server::Audio_StatusChange(type, status), type 0
 * media, status 0 request (SVPSourceStub_CarPlay::RequestSource(this + 0x6a8, 25): SVPSource::Request, then Confirm),
 * 1 release, 2 confirm (SW0317, REA). vp-player writes "on" to this FIFO when its file has sound and "off" when it
 * stops; the source is released only if it was taken here. Works for players started by hand too. */
#define VP_AUDIO_FIFO RUN_DIR "/video-audio"
static void vp_audio_source(int on, int *took) {
    int (*change)(void *, int, int) = (int (*)(void *, int, int))
        sym("_ZN17SVPCarPlay_Server18Audio_StatusChangeE25CARPLAY_AUDIO_SOURCE_TYPE20CARPLAY_AUDIO_STATUS");
    int (*active)(int) = (int (*)(int))sym("_ZN9SVPSource9IsActivedEi");
    void *self = instance(); int was, r;
    if (!change || !active || !self) { wlog("video audio: Audio_StatusChange, IsActived or the server missing"); return; }
    was = active(0x19);
    if (on) {
        if (was) { wlog("video audio: CarPlay media is already the source"); vp_printf("audio source: already CarPlay media\n"); return; }
        r = change(self, 0, 0);
        *took = 1;
        wlog("video audio: requested CarPlay media: %d, now %s", r, active(0x19) ? "active" : "NOT active");
        vp_printf("audio source: requested CarPlay media (%d), now %s\n", r, active(0x19) ? "active" : "not active");
    } else if (*took) {
        *took = 0;
        if (!was) return;
        r = change(self, 0, 1);
        wlog("video audio: released CarPlay media: %d", r);
        vp_printf("audio source: released CarPlay media (%d)\n", r);
    }
}
static void *vp_audio_thread(void *arg) {
    int fd, took = 0; char buf[64]; size_t used = 0; struct pollfd p;
    (void)arg;
    unlink(VP_AUDIO_FIFO);
    if (mkfifo(VP_AUDIO_FIFO, 0600) || (fd = open(VP_AUDIO_FIFO, O_RDWR | O_CLOEXEC)) < 0) {   /* RDWR: never EOF */
        wlog("video audio: %s: %s", VP_AUDIO_FIFO, strerror(errno));
        return NULL;
    }
    p.fd = fd; p.events = POLLIN;
    for (;;) {
        ssize_t n; char *nl;
        if (poll(&p, 1, 1000) <= 0) {
            /* Something else took the source (the driver pressed FM, a call): stop claiming it. */
            int (*active)(int) = (int (*)(int))sym("_ZN9SVPSource9IsActivedEi");
            if (took && active && !active(0x19)) {
                took = 0; wlog("video audio: CarPlay media is no longer the source");
                vp_printf("audio source: lost to another source\n");
            }
            continue;
        }
        if ((n = read(fd, buf + used, sizeof buf - 1 - used)) <= 0) continue;
        used += (size_t)n; buf[used] = 0;
        while ((nl = strchr(buf, '\n'))) {
            *nl = 0;
            if (!strcmp(buf, "on")) vp_audio_source(1, &took);
            else if (!strcmp(buf, "off")) vp_audio_source(0, &took);
            used -= (size_t)(nl + 1 - buf); memmove(buf, nl + 1, used + 1);
        }
        if (used == sizeof buf - 1) used = 0;
    }
    return NULL;
}

__attribute__((constructor)) static void vp_init(void) {
    const char *p = getenv("WCP_VIDEO_PROBE"), *e = getenv("WCP_ENABLED");
    char exe[128]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1); int fd, record;
    if (!e || strcmp(e, "1") || n <= 0 || !p) return;
    exe[n] = 0;
    if (!strstr(exe, "carplayservice")) return;
    if (!strcmp(p, "log")) vp_mode = 1;
    else if (!strcmp(p, "on")) vp_mode = 2;
    else if (!strcmp(p, "play")) vp_mode = 3;
    else if (!strcmp(p, "proxy")) vp_mode = 3, vp_noplay = 1;
    else return;
    vp_bit35 = (p = getenv("WCP_VIDEO_BIT35")) && !strcmp(p, "1");
    mkdir(RUN_DIR, 0755);
    /* log and on exist to record. play records only when asked (WCP_VIDEO_RECORD=1, as scripts/video_probe_radio.sh
     * does): installed, it would leave a folder with session keys on flash at every start. proxy never records. */
    record = vp_mode < 3 || (!vp_noplay && (p = getenv("WCP_VIDEO_RECORD")) && !strcmp(p, "1"));
    if (record) {
        mkdir(VP_DIR, 0700);
        for (n = 1; n < 100; n++) {   /* a new folder for each start, so a restart never overwrites a capture */
            snprintf(vp_run, sizeof vp_run, VP_DIR "/run-%02d", (int)n);
            if (!mkdir(vp_run, 0700)) break;
            if (errno != EEXIST) { n = 100; break; }
        }
        if (n >= 100) { vp_mode = 0; wlog("video probe: no folder under %s; probe off", VP_DIR); return; }
        {
            char path[96]; snprintf(path, sizeof path, "%s/probe.log", vp_run);
            fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
        }
        if (fd >= 0 && !(vp_file = fdopen(fd, "a"))) close(fd);
        if (vp_file) setvbuf(vp_file, NULL, _IOLBF, 0);
        wlog("video probe %s: recording to %s", vp_mode == 3 ? "play" : vp_mode == 2 ? "on" : "log only", vp_run);
        vp_printf("---- carplayservice started, video probe %s%s\n", vp_mode == 3 ? "play" : vp_mode == 2 ? "on" : "log only",
                  vp_bit35 ? ", bit 35" : "");
    } else if (vp_noplay) {
        wlog("video probe proxy: the iPhone's proxy is kept in %s; videos are refused", VP_PROXY_FILE);
    } else {
        wlog("video probe play: videos from the iPhone are played (nothing recorded)");
    }
    if (vp_mode == 3 && !vp_noplay) {   /* the radio's audio source for the video's sound */
        pthread_t t;
        if (!pthread_create(&t, NULL, vp_audio_thread, NULL)) pthread_detach(t);
    }
}
