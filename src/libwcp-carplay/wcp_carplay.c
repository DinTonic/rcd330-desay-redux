/*
 * libwcp-carplay.so - LD_PRELOAD helper for the stock SW0317 carplayservice.
 *
 * It connects the stock AirPlay receiver to wcpd without replacing Apple's or Desay's
 * libraries. Control socket: /tmp/run/wcp/carplay.sock, one line per request (the contract is the "carplay.sock"
 * section of src/wcp/fixtures/README.md).
 *   ping | info | start | stop [<gen>] | mfi-cert | mfi-sign <40 hex chars>
 * "start" answers "ok <gen>": the number of the wireless session now ours. "stop <gen>" stops that session only, so a
 * late stop cannot end a newer one; a plain "stop" stops whatever wireless session runs.
 * Events sent to the connected client: "event iap 0|1 <gen>" (the Wi-Fi iAP session of session <gen> is down / up) and
 * "event power 0|1" (standby / on). A client that connects gets "event power N" at once when the state is known, then
 * "event iap 1 <gen>" while the Wi-Fi iAP session is up. A wireless session never outlives its client: when wcpd
 * goes, or AirPlay ends with no wcpd connected, the preload stops the session itself.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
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
/* One file for the build scripts; tests/c builds each of these alone. */
#include "rt_audio.c"
#include "sysload.c"
#include "screen_stream.c"
#include "card_conf.c"
#include "prompt_audio.c"

#define RUN_DIR "/tmp/run/wcp"
#define SOCK_PATH RUN_DIR "/carplay.sock"
#define BTADDR_PATH RUN_DIR "/btaddr"
#define LOG_PATH "/storage/data/wcp/carplay.log" /* capped and rotated by wcp-init */
#define ATTACH_OFFSET 0x6e4 /* SVPCarPlay_Server::m_bIsAttach in SW0317 (also SW0318) */
#define SOURCES_OFFSET 0x724 /* SVPCarPlay_Server's SVPSourceStub_CarPlay in SW0317 (0x714 in SW0318) */
#define SERVER_THREAD_OFFSET 0x904 /* SharedControlVar<int>, set once StartCarplaySession made _carplayThread
                                   * (SW0317; 0x8f4 in SW0318: four new fields after +0x718) */

typedef void (*iap_cb_t)(int);
/* client_fd, iap_live, iap_gen, power_on and the advertised details. Every line to the client is sent under it, so the
 * events reach wcpd in the order they happened. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int client_fd = -1;
static int iap_live; /* the stock Wi-Fi iAP session is up: StartWifiCarplayIap(1) came, (0) not yet */
static unsigned iap_gen; /* session_gen when iap_live was set: the session that AirPlay belongs to */
static int power_on = -1; /* the radio's power from OnPowerStateChanged: 1 on, 0 standby, -1 not seen yet */
static char adv_name[128], adv_deviceid[64], adv_pk[160], adv_srcvers[40], adv_features[64];
static unsigned adv_port;
static volatile int wcp_owned; /* set while the session attach flag is ours, not a wired iPhone's */
/* wcp_owned and the AirPlay config change together under session_lock, so the hooks that put the wireless config in
 * place (server created, advertising) never see one without the other. control_lock keeps starts and stops one at a
 * time and is held across the stock calls; session_lock never is, since those calls create the AirPlay server, whose
 * hooks take it. Order: control_lock, then session_lock; lock is never held with either. */
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t control_lock = PTHREAD_MUTEX_INITIALIZER;
/* Counts starts, so a late stop meant for an ended session leaves a new one alone. It is the session's number on
 * carplay.sock ("ok <gen>", "stop <gen>", "event iap N <gen>"); 0 names no session. Written only with control_lock and
 * session_lock both held, so either lock is enough to read it. */
static unsigned session_gen;

static FILE *log_file;
/* Messages go to the service's own output, as before, and to carplay.log with seconds since boot. */
static void wlog(const char *fmt, ...) {
    char m[600]; va_list ap; struct timespec t;
    va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    fprintf(stderr, "[wcp-carplay] %s\n", m);
    if (log_file) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        fprintf(log_file, "[%ld.%02ld] [wcp-carplay] %s\n", (long)t.tv_sec, t.tv_nsec / 10000000L, m);
    }
}
static void open_log(void) {
    int fd = open(LOG_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644); /* append: capping can empty it */
    if (fd < 0) return;
    log_file = fdopen(fd, "a");
    if (!log_file) { close(fd); return; }
    setvbuf(log_file, NULL, _IOLBF, 0);
}
/* The prompt stream's buffer and counts (prompt_audio.c); its hooks need wcp_owned and wlog above. */
#include "prompt_hooks.c"

static void send_line(int fd, const char *s) {
    size_t n = strlen(s);
    while (n) {
        ssize_t w = send(fd, s, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        s += w; n -= (size_t)w;
    }
}
static void *orphan_stop(void *arg);
static void event_iap(int on) {
    char b[48]; int orphan; unsigned gen;
    /* The session this AirPlay belongs to, read first: session_lock is never held with lock. A late callback from a
     * session already stopped then carries that session's number, which wcpd no longer credits. */
    pthread_mutex_lock(&session_lock); gen = session_gen; pthread_mutex_unlock(&session_lock);
    snprintf(b, sizeof b, "event iap %d %u\n", on ? 1 : 0, gen);
    wlog("Wi-Fi iAP %s by the AirPlay server (session %u)", on ? "requested" : "released", gen);
    pthread_mutex_lock(&lock);
    iap_live = on ? 1 : 0;
    if (on) iap_gen = gen;
    orphan = !on && client_fd < 0;
    if (client_fd >= 0) send_line(client_fd, b);
    pthread_mutex_unlock(&lock);
    if (orphan && wcp_owned) {
        /* AirPlay ended and no wcpd is there to send stop (it died, or the dongle was pulled): without this the
         * session stayed ours, and wired CarPlay failed until the next boot. On a thread of its own, as wcpd's stop
         * arrives on the control thread: this callback comes from inside the AirPlay server that the stop ends. */
        pthread_t t;
        if (pthread_create(&t, NULL, orphan_stop, (void *)(uintptr_t)gen)) wlog("AirPlay ended with no wcpd connected; stop thread failed");
        else pthread_detach(t);
    }
}
static void *sym(const char *n) { return dlsym(RTLD_DEFAULT, n); }
static void *instance(void) {
    void *(*get)(void) = (void *(*)(void))sym("_ZN12SVPSingletonI17SVPCarPlay_ServerE11GetInstanceEv");
    return get ? get() : NULL;
}

/* Keep the stock service behaviour, but register the Wi-Fi iAP callback before it can be used. */
int carplayserver_start(const char *addr, unsigned len) {
    static int (*real)(const char *, unsigned);
    void (*reg)(iap_cb_t);
    char bt[32]; FILE *f;
    if (!real) real = (int (*)(const char *, unsigned))dlsym(RTLD_NEXT, "carplayserver_start");
    reg = (void (*)(iap_cb_t))dlsym(RTLD_NEXT, "carplayserver_register_StartWifiCarplayIap");
    if (reg) reg(event_iap); else wlog("StartWifiCarplayIap registration missing");
    f = fopen(BTADDR_PATH, "r");
    if (f) {
        if (fgets(bt, sizeof bt, f)) {
            bt[strcspn(bt, "\r\n")] = 0;
            if (strlen(bt) == 17) { addr = bt; len = 17; }
        }
        fclose(f);
    }
    {
        int r = real ? real(addr, len) : -1;
        wlog("carplayserver_start with %s address -> %d", addr == bt ? "dongle" : "stock", r);
        return r;
    }
}

static void load_public_key(void);
static void wireless_config(int on, const char *when);

/* SW0317 (like SW0318) leaves pk out of its TXT record. During a wireless session, return a copy that includes it. */
static void *txt_with_pk(const void *txt, uint16_t len, uint16_t *new_len) {
    const unsigned char *p = txt, *e = p + len; unsigned char *out; size_t pk_len;
    if (!wcp_owned || !txt) return NULL;
    while (p < e) {
        unsigned n = *p++;
        if (n > (unsigned)(e - p)) return NULL;
        if (n >= 3 && !memcmp(p, "pk=", 3)) return NULL;
        p += n;
    }
    pthread_mutex_lock(&lock);
    load_public_key();
    pk_len = strlen(adv_pk);
    if (pk_len != 64 || (out = malloc((size_t)len + 68)) == NULL) { pthread_mutex_unlock(&lock); return NULL; }
    memcpy(out, txt, len);
    out[len] = 67;
    memcpy(out + len + 1, "pk=", 3);
    memcpy(out + len + 4, adv_pk, 64);
    pthread_mutex_unlock(&lock);
    *new_len = (uint16_t)(len + 68);
    return out;
}

int DNSServiceUpdateRecord(void *sd, void *rec, uint32_t flags, uint16_t len, const void *data, uint32_t ttl) {
    static int (*real)(void *, void *, uint32_t, uint16_t, const void *, uint32_t);
    uint16_t n = len; void *copy = rec ? NULL : txt_with_pk(data, len, &n); int r;
    if (!real) real = (int (*)(void *, void *, uint32_t, uint16_t, const void *, uint32_t))dlsym(RTLD_NEXT, "DNSServiceUpdateRecord");
    r = real ? real(sd, rec, flags, n, copy ? copy : data, ttl) : -1;
    free(copy);
    return r;
}

/* Capture the receiver details needed by iAP2 CarPlayStartSession. */
int DNSServiceRegister(void *sd, uint32_t flags, uint32_t iface, const char *name, const char *type,
                       const char *domain, const char *host, uint16_t port, uint16_t txt_len,
                       const void *txt, void *cb, void *ctx) {
    static int (*real)(void *, uint32_t, uint32_t, const char *, const char *, const char *, const char *,
                       uint16_t, uint16_t, const void *, void *, void *);
    if (!real) real = dlsym(RTLD_NEXT, "DNSServiceRegister");
    wlog("DNSServiceRegister type=%s iface=%u port=%u txt=%u", type ? type : "?", iface,
         ((port & 0xff) << 8) | (port >> 8), txt_len);
    if (type && strstr(type, "_airplay._tcp")) {
        const unsigned char *p = txt, *e = p + txt_len;
        pthread_mutex_lock(&lock);
        snprintf(adv_name, sizeof adv_name, "%s", name ? name : "");
        adv_port = ((port & 0xff) << 8) | (port >> 8);
        while (p && p < e) {
            unsigned n = *p++; char kv[220]; char *eq;
            if (n > (unsigned)(e - p)) break;
            if (n < sizeof kv) {
                memcpy(kv, p, n); kv[n] = 0; eq = strchr(kv, '=');
                if (eq) {
                    *eq++ = 0;
                    if (!strcmp(kv, "deviceid")) snprintf(adv_deviceid, sizeof adv_deviceid, "%s", eq);
                    else if (!strcmp(kv, "srcvers")) snprintf(adv_srcvers, sizeof adv_srcvers, "%s", eq);
                    else if (!strcmp(kv, "features")) snprintf(adv_features, sizeof adv_features, "%s", eq);
                }
            }
            p += n;
        }
        pthread_mutex_unlock(&lock);
    }
    if (type && strstr(type, "_airplay._tcp")) {
        uint16_t n = txt_len; void *copy = txt_with_pk(txt, txt_len, &n); int r;
        pthread_mutex_lock(&session_lock);
        if (wcp_owned) wireless_config(1, "advertising");
        pthread_mutex_unlock(&session_lock);
        wlog("TXT %s pk", copy ? "extended with" : "left without added");
        r = real ? real(sd, flags, iface, name, type, domain, host, port, n, copy ? copy : txt, cb, ctx) : -1;
        free(copy);
        return r;
    }
    return real ? real(sd, flags, iface, name, type, domain, host, port, txt_len, txt, cb, ctx) : -1;
}


/*
 * connectionservice answers these three calls through its "current USB device" iterator, which is
 * invalid when no cable is attached, and crashes. During a wireless session they stay in this process.
 * libconnection.so reaches them through ABS32 vtable relocations, so these definitions take effect.
 * Last mode 0/0 is the state SetInitModeForR12 already handles as "nothing remembered". If the stock function cannot
 * be found, the answers are the same as during a wireless session, rather than a call through a null pointer.
 */
int _ZN27SVPConnectionService_Client20Get_Carplay_LastModeERhS0_(void *self, unsigned char *screen, unsigned char *audio) {
    static int (*real)(void *, unsigned char *, unsigned char *);
    if (!real) real = (int (*)(void *, unsigned char *, unsigned char *))dlsym(RTLD_NEXT, "_ZN27SVPConnectionService_Client20Get_Carplay_LastModeERhS0_");
    if (wcp_owned || !real) {
        if (screen) *screen = 0;
        if (audio) *audio = 0;
        return 0;
    }
    return real(self, screen, audio);
}
int _ZN27SVPConnectionService_Client20Set_Carplay_LastModeEhh(void *self, unsigned char screen, unsigned char audio) {
    static int (*real)(void *, unsigned char, unsigned char);
    if (wcp_owned) return 0;
    if (!real) real = (int (*)(void *, unsigned char, unsigned char))dlsym(RTLD_NEXT, "_ZN27SVPConnectionService_Client20Set_Carplay_LastModeEhh");
    return real ? real(self, screen, audio) : 0;
}
int _ZN27SVPConnectionService_Client17Choose_TechnologyE15CONNECTION_TYPE(void *self, int type) {
    static int (*real)(void *, int);
    if (wcp_owned) return 0;
    if (!real) real = (int (*)(void *, int))dlsym(RTLD_NEXT, "_ZN27SVPConnectionService_Client17Choose_TechnologyE15CONNECTION_TYPE");
    return real ? real(self, type) : 0;
}
/* The radio's power state, for wcp-init (/tmp/run/wcp/power: "on" or "off"). Turning the car off does not power
 * the radio down: it goes to PS_USER_OFF (4) and keeps the USB port powered, so the dongle's access point and
 * Bluetooth stayed up, the phone stayed attached as the driver walked away, and the battery was used for it (car,
 * 25 November 2026). powerservice tells carplayservice through SVPPowerService_Client::OnPowerStateChanged
 * (libpower.so, bound by symbol); PS_USER_ON is 3. wcp-init then stops the access point, DHCP, wcpd and Bluetooth
 * on "off" and brings them up again on "on", with the dongle left on the port.
 * wcpd also gets the change as "event power 0|1" on carplay.sock. Polling the file once a second let an "event iap 0"
 * that came within that second be judged with the radio still on, and the phone was paged back onto the dark radio
 * (review finding H3). On the same stream as the iAP events, under lock, the two arrive in the order they happened.
 * The file is written first, so a wcpd that reads it on the event finds the same state. */
#define POWER_PATH RUN_DIR "/power"
#define PS_USER_ON 3
#define PS_USER_OFF 4
void _ZN22SVPPowerService_Client19OnPowerStateChangedEN8SVPPower10PowerStateEhh(void *self, int state, unsigned char a,
                                                                                 unsigned char b) {
    static void (*real)(void *, int, unsigned char, unsigned char);
    if (state == PS_USER_ON || state == PS_USER_OFF) {
        int on = state == PS_USER_ON, done = 0, err, fd;
        const char *v = on ? "on\n" : "off\n";
        errno = 0;
        fd = open(POWER_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            done = write(fd, v, strlen(v)) == (ssize_t)strlen(v) && rename(POWER_PATH ".tmp", POWER_PATH) == 0;
            err = errno;
            close(fd);
        } else err = errno;
        if (done) wlog("radio power %s", on ? "on" : "off (standby)");
        else wlog("radio power %s; %s not written: %s", on ? "on" : "off (standby)", POWER_PATH, strerror(err ? err : EIO));
        pthread_mutex_lock(&lock);
        power_on = on;
        if (client_fd >= 0) send_line(client_fd, on ? "event power 1\n" : "event power 0\n");
        pthread_mutex_unlock(&lock);
    }
    if (!real) real = (void (*)(void *, int, unsigned char, unsigned char))
        dlsym(RTLD_NEXT, "_ZN22SVPPowerService_Client19OnPowerStateChangedEN8SVPPower10PowerStateEhh");
    if (real) real(self, state, a, b);
}

/* StartCarplaySession asks ipodservice to "activate CarPlay": SVPIpodMgr::ActiveCarPlay ->
 * SVP_iAP_RoleSwitch_Devicemode (libiAP) -> RoleSwitch_Devicemode (libidetector), which sends Apple's
 * USB role-switch request to a wired iPhone and then calls svapi_otg_set_mode(..., "device"),
 * unconditionally. That turns the radio's only USB port into a USB device and cuts our dongle off:
 * seen on the radio as the Bluetooth link aborting and the access point's interface going down within
 * about 1.5 s of "start session". The call goes through SVPIpod_MediaPlayer_Client's vtable in libipod.so,
 * which is bound by symbol (R_ARM_ABS32), so this definition replaces it. A wired session still gets it. */
int _ZN26SVPIpod_MediaPlayer_Client13ActiveCarPlayEv(void *self) {
    static int (*real)(void *);
    if (wcp_owned) { wlog("ActiveCarPlay skipped (wireless session keeps the USB port in host mode)"); return 1; }
    if (!real) real = (int (*)(void *))dlsym(RTLD_NEXT, "_ZN26SVPIpod_MediaPlayer_Client13ActiveCarPlayEv");
    return real ? real(self) : 0;
}
/* Audio formats offered to the iPhone in the /info reply. libAirPlay's AirPlayReceiverServerPlatformCopyProperty
 * asks libAirPlaySupport for one mask per (stream type, audio type) and sends it as the output formats (and, for
 * the voice types, the input formats). SW0317's masks (the same as SW0318's) mix PCM with a compressed codec: 100 telephony 0x30000054,
 * 100 default 0x30000050 and 100 speechRecognition 0x20000040 are Opus 16/24 kHz plus PCM mono; 100 alert and
 * 101 default 0x40008800 are Opus 48 kHz plus PCM 44.1/48 kHz stereo; 100 media 0x8800 is PCM only.
 * Over a cable the iPhone accepts that. Over Wi-Fi it requires one compressed codec per stream type (Opus or AAC
 * for 100/101, AAC with 48 kHz for 102): iPhone log 21 November 2026, "Error in creating formats for type 100 /
 * telephony", "APCarPlayAudioFormatsCreate:1274: got error -6705 kParamErr", "Buffered audio is not supported",
 * and no audio stream was ever set up (music stayed on the phone). During a wireless session this keeps only the
 * compressed formats; an entry left with none (100 media) is then not sent at all. Wired sessions get the stock
 * masks unchanged. Format bits: PCM and ALAC below 0x400000; AAC-LC 0x400000/0x800000; AAC-ELD up to
 * 0x8000000; Opus 0x10000000/0x20000000/0x40000000. */
#define FMT_COMPRESSED 0xffc00000ULL
#define FMT_OPUS 0x70000000ULL
#define FMT_AAC_LC 0x00c00000ULL /* 44.1 and 48 kHz stereo; the iPhone needs 48 kHz for buffered audio */
uint64_t APSAudioSessionGetSupportedFormats(int stream, const void *type) {
    static uint64_t (*real)(int, const void *);
    uint64_t m, w;
    if (!real) real = (uint64_t (*)(int, const void *))dlsym(RTLD_NEXT, "APSAudioSessionGetSupportedFormats");
    m = real ? real(stream, type) : 0;
    if (!wcp_owned || !m) return m;
    w = m & FMT_COMPRESSED;
    if ((stream == 100 || stream == 101) && (w & FMT_OPUS)) w &= FMT_OPUS; /* one codec family: Opus */
    else if (stream == 102 && (w & FMT_AAC_LC)) w = FMT_AAC_LC;            /* AAC-LC 44.1 + 48 kHz */
    wlog("audio formats, stream %d: 0x%llx -> 0x%llx (wireless)", stream, (unsigned long long)m, (unsigned long long)w);
    return w;
}

/* SW0317's /svp/etc/airplay.conf (loaded into the AirPlay server's config dictionary, gAirPlayReceiverServer
 * + 0xc4 in libAirPlay 280.33) carries a fixed audioFormats list, and AirPlayCopyServerInfo sends that list
 * to the iPhone instead of asking APSAudioSessionGetSupportedFormats. The list is PCM only and has no stream
 * type 102: 100 telephony 0x54, default 0x50, speechRecognition 0x40, media and alert 0x8800, 101 default
 * 0x8800. Over a cable that is what the iPhone uses; over Wi-Fi it rejects it ("Error in creating formats for
 * type 100 / telephony", kParamErr) and sets up no audio. During a wireless session the server gets a copy of
 * its config without audioFormats and audioLatencies, so /info builds both from the functions above (formats
 * filtered to Opus and AAC-LC). Only AirPlayCopyServerInfo reads audioFormats from the config. The original
 * dictionary is put back when the session stops; the copy is not freed, in case a /info reply is still using
 * it (a few hundred bytes per session). */
#define SERVER_CONFIG_OFFSET 0xc4 /* AirPlayReceiverServerCreate stores the parsed airplay.conf here */
static void *config_saved, *config_ours, *config_server;
static int max_fps; /* WCP_MAX_FPS (src/boot/wcp.conf): 1-60, 0 leaves airplay.conf's displays as they are */
static int boot_max_fps;      /* max_fps from wcp.conf at the service's start */
static char boot_buffer[16];  /* WCP_AUDIO_BUFFER_MS from wcp.conf at the service's start */
static char boot_prompt[16];  /* WCP_PROMPT_BUFFER_MS from wcp.conf at the service's start */

/* The video frame rate. airplay.conf's displays entry carries maxFPS 30, which /info sends to the iPhone; it then
 * encodes at most that many frames a second. The radio decodes CarPlay's H.264 in hardware (libcig5vdec on libdce,
 * the DRA7's IVA-HD, good for 1080p60), so 800x480 at 60 is within it. Each displays entry of the session's copy
 * gets WCP_MAX_FPS; the stock dictionary, which wired CarPlay uses, is not changed. */
static void set_max_fps(void *c, const char *when) {
    void *(*str)(void *, const char *, uint32_t) = (void *(*)(void *, const char *, uint32_t))sym("CFStringCreateWithCString");
    const void *(*get)(const void *, const void *) = (const void *(*)(const void *, const void *))sym("CFDictionaryGetValue");
    void (*set)(void *, const void *, const void *) = (void (*)(void *, const void *, const void *))sym("CFDictionarySetValue");
    void *(*dcopy)(void *, long, const void *) = (void *(*)(void *, long, const void *))sym("CFDictionaryCreateMutableCopy");
    void *(*acopy)(void *, long, const void *) = (void *(*)(void *, long, const void *))sym("CFArrayCreateMutableCopy");
    long (*count)(const void *) = (long (*)(const void *))sym("CFArrayGetCount");
    const void *(*at)(const void *, long) = (const void *(*)(const void *, long))sym("CFArrayGetValueAtIndex");
    void (*put)(void *, long, const void *) = (void (*)(void *, long, const void *))sym("CFArraySetValueAtIndex");
    void *(*num)(void *, long, const void *) = (void *(*)(void *, long, const void *))sym("CFNumberCreate");
    unsigned long (*type)(const void *) = (unsigned long (*)(const void *))sym("CFGetTypeID");
    unsigned long (*array_type)(void) = (unsigned long (*)(void))sym("CFArrayGetTypeID");
    unsigned long (*dict_type)(void) = (unsigned long (*)(void))sym("CFDictionaryGetTypeID");
    void (*release)(void *) = (void (*)(void *))sym("CFRelease");
    void *k_displays, *k_fps, *arr = NULL, *n = NULL; const void *displays; long i, len, done = 0; int32_t fps = max_fps;
    if (!max_fps) return;
    if (!str || !get || !set || !dcopy || !acopy || !count || !at || !put || !num || !type || !array_type || !dict_type || !release) {
        wlog("video (%s): CF functions not found; maxFPS left at airplay.conf's", when); return;
    }
    k_displays = str(NULL, "displays", 0x08000100); k_fps = str(NULL, "maxFPS", 0x08000100);
    if (!k_displays || !k_fps) goto out;
    displays = get(c, k_displays);
    if (!displays || type(displays) != array_type()) { wlog("video (%s): no displays in airplay.conf; maxFPS not set", when); goto out; }
    if (!(arr = acopy(NULL, 0, displays)) || !(n = num(NULL, 3 /* kCFNumberSInt32Type */, &fps))) goto out;
    len = count(arr);
    for (i = 0; i < len; i++) {
        const void *d = at(arr, i); void *md;
        if (!d || type(d) != dict_type() || !(md = dcopy(NULL, 0, d))) continue;
        set(md, k_fps, n); put(arr, i, md); release(md); done++;
    }
    if (done) set(c, k_displays, arr);
    wlog("video (%s): maxFPS %d offered for %ld of %ld display(s)", when, max_fps, done, len);
out:
    if (n) release(n);
    if (arr) release(arr);
    if (k_displays) release(k_displays);
    if (k_fps) release(k_fps);
}
static void wireless_config(int on, const char *when) {
    void **server = (void **)sym("gAirPlayReceiverServer");
    void *(*copy)(void *, long, void *) = (void *(*)(void *, long, void *))sym("CFDictionaryCreateMutableCopy");
    void *(*str)(void *, const char *, uint32_t) = (void *(*)(void *, const char *, uint32_t))sym("CFStringCreateWithCString");
    void (*remove)(void *, const void *) = (void (*)(void *, const void *))sym("CFDictionaryRemoveValue");
    void (*release)(void *) = (void (*)(void *))sym("CFRelease");
    static const char *keys[] = { "audioFormats", "audioLatencies" };
    void **slot, *cfg, *c, *k; unsigned i;
    if (!server) { wlog("AirPlay config (%s): gAirPlayReceiverServer not found; audio formats unchanged", when); return; }
    if (!copy || !str || !remove || !release) { wlog("AirPlay config (%s): CF functions not found; audio formats unchanged", when); return; }
    if (!on) {
        /* Only into the same server, and only if it still holds our copy: a server created or reconfigured
         * since may have freed the saved dictionary. */
        if (config_saved && *server == config_server && *(void **)((char *)*server + SERVER_CONFIG_OFFSET) == config_ours) {
            *(void **)((char *)*server + SERVER_CONFIG_OFFSET) = config_saved;
            wlog("AirPlay config (%s): stock audio formats back", when);
        } else if (config_saved) {
            wlog("AirPlay config (%s): server replaced or reconfigured during the session; left as it is", when);
        }
        config_saved = config_ours = config_server = NULL;
        return;
    }
    if (!*server) { wlog("AirPlay config (%s): AirPlay server not created yet", when); return; }
    if (config_saved && config_server == *server) return; /* already done for this server */
    slot = (void **)((char *)*server + SERVER_CONFIG_OFFSET);
    if (!(cfg = *slot)) { wlog("AirPlay config (%s): server has no config dictionary; audio formats unchanged", when); return; }
    if (!(c = copy(NULL, 0, cfg))) { wlog("AirPlay config (%s): copy failed; audio formats unchanged", when); return; }
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if ((k = str(NULL, keys[i], 0x08000100 /* kCFStringEncodingUTF8 */))) { remove(c, k); release(k); }
    }
    set_max_fps(c, when);
    config_saved = cfg; config_ours = c; config_server = *server;
    *slot = c;
    wlog("AirPlay config (%s): airplay.conf audio formats and latencies left out for this wireless session", when);
}

/* Microphone (telephony, Siri) over Wi-Fi. The iPhone picks Opus for the input, e.g. OPUS/24000/1 with 480
 * frames (20 ms) per packet, and libAirPlay's AirPlayAudioSender (_AirPlayReceiver_SendAudio, libAirPlay
 * 0x2cbd4) runs the radio's PCM through APSAudioConverterFillComplexBuffer each time the capture thread writes
 * a chunk. Desay's encoder (libcarplayserver 0x25474) encodes whatever the input callback hands it, and the
 * capture writes 5 ms chunks: the radio sent 120-frame Opus packets at 200 per second, each stamped as 480
 * frames (RTP timestamp += framesPerPacket). The iPhone's decoder rejected every one: iPhone log 21 November
 * 2026, "Writing 480 packets of silence ... due to decode error 'bada'" 200 times a second for the whole call,
 * so the far end heard nothing. Wired CarPlay sends PCM and never creates this converter.
 * Here PCM is collected until a full packet is available, so every packet holds exactly framesPerPacket frames.
 * Until then the callback reports no packet, and libAirPlay sends nothing and keeps its timestamp.
 * Desay's converter (calloc 0x18, APSAudioConverterNew 0x25298): input format, output format, sample rate,
 * channels, frames per packet, codec handle. Its formats use a 32-bit sample rate first, then the format ID. */
#define FOURCC_LPCM 0x6c70636dU
#define FOURCC_OPUS 0x6f707573U
#define MIC_MAX_FRAMES 2880 /* 60 ms at 48 kHz, the longest Opus packet */
struct aps_conv { uint32_t in_fmt, out_fmt, rate, channels, frames_per_packet; void *codec; };
struct aps_buf_list { uint32_t count, channels, bytes; void *data; };
typedef int (*aps_input_proc)(void *conv, uint32_t *packets, struct aps_buf_list *buf, void **desc, void *ctx);
static struct {
    void *conv; unsigned frames, bytes_per_frame, fpp; unsigned long sent, errors, chunks, chunk_frames;
    int16_t pcm[MIC_MAX_FRAMES * 2];
} mic;
static pthread_mutex_t mic_lock = PTHREAD_MUTEX_INITIALIZER;

static void mic_report(const char *when) {
    if (!mic.conv) return;
    wlog("mic (%s): %lu Opus packets of %u frames sent, %lu encode errors, capture chunks averaged %lu frames",
         when, mic.sent, mic.fpp, mic.errors, mic.chunks ? mic.chunk_frames / mic.chunks : 0);
    mic.conv = NULL;
}

int APSAudioConverterNew(const uint32_t *in, const uint32_t *out, void **conv) {
    static int (*real)(const uint32_t *, const uint32_t *, void **);
    int r;
    if (!real) real = (int (*)(const uint32_t *, const uint32_t *, void **))dlsym(RTLD_NEXT, "APSAudioConverterNew");
    r = real ? real(in, out, conv) : -6735;
    if (r == 0 && conv && *conv && in[1] == FOURCC_LPCM && out[1] == FOURCC_OPUS) {
        struct aps_conv *c = (struct aps_conv *)*conv;
        pthread_mutex_lock(&mic_lock);
        mic_report("replaced");
        if (c->in_fmt == FOURCC_LPCM && c->out_fmt == FOURCC_OPUS && c->codec && (c->channels == 1 || c->channels == 2) &&
            c->frames_per_packet >= 120 && c->frames_per_packet <= MIC_MAX_FRAMES) {
            memset(&mic, 0, sizeof mic);
            mic.conv = c; mic.fpp = c->frames_per_packet; mic.bytes_per_frame = 2 * c->channels;
            wlog("mic: Opus encoder %u Hz, %u channel(s), %u frames per packet; capture collected into full packets",
                 c->rate, c->channels, c->frames_per_packet);
        } else {
            wlog("mic: Opus encoder layout not recognised (codec %p, %u ch, %u frames); left to the stock encoder",
                 c->codec, c->channels, c->frames_per_packet);
        }
        pthread_mutex_unlock(&mic_lock);
    }
    return r;
}

int APSAudioConverterDispose(void *conv) {
    static int (*real)(void *);
    if (!real) real = (int (*)(void *))dlsym(RTLD_NEXT, "APSAudioConverterDispose");
    pthread_mutex_lock(&mic_lock);
    if (conv && conv == mic.conv) mic_report("stream ended");
    pthread_mutex_unlock(&mic_lock);
    return real ? real(conv) : 0;
}

int APSAudioConverterReset(void *conv) {
    static int (*real)(void *);
    if (!real) real = (int (*)(void *))dlsym(RTLD_NEXT, "APSAudioConverterReset");
    pthread_mutex_lock(&mic_lock);
    if (conv && conv == mic.conv) mic.frames = 0;
    pthread_mutex_unlock(&mic_lock);
    return real ? real(conv) : 0;
}

int APSAudioConverterFillComplexBuffer(void *conv, aps_input_proc proc, void *ctx, uint32_t *packets,
                                       struct aps_buf_list *out, void *desc) {
    static int (*real)(void *, aps_input_proc, void *, uint32_t *, struct aps_buf_list *, void *);
    static int (*encode)(void *, const int16_t *, int, unsigned char *, int);
    struct aps_conv *c = (struct aps_conv *)conv;
    int n, r = 0;
    if (!real) real = (int (*)(void *, aps_input_proc, void *, uint32_t *, struct aps_buf_list *, void *))
        dlsym(RTLD_NEXT, "APSAudioConverterFillComplexBuffer");
    if (!encode) encode = (int (*)(void *, const int16_t *, int, unsigned char *, int))sym("opus_encode");
    pthread_mutex_lock(&mic_lock);
    if (!conv || conv != mic.conv || !encode || !proc || !packets || !out || !out->data) {
        pthread_mutex_unlock(&mic_lock);
        return real ? real(conv, proc, ctx, packets, out, desc) : -6735;
    }
    while (mic.frames < mic.fpp) {
        uint32_t want = mic.fpp - mic.frames, got = want, bytes;
        struct aps_buf_list in = { 1, c->channels, 0, NULL };
        void *in_desc = NULL;
        if (proc(conv, &got, &in, &in_desc, ctx) != 0 || got == 0 || !in.data) break; /* ring buffer empty */
        if (got > want) got = want;
        bytes = got * mic.bytes_per_frame;
        if (in.bytes < bytes) { got = in.bytes / mic.bytes_per_frame; bytes = got * mic.bytes_per_frame; }
        memcpy((char *)mic.pcm + mic.frames * mic.bytes_per_frame, in.data, bytes);
        mic.frames += got; mic.chunks++; mic.chunk_frames += got;
        if (!got) break;
    }
    if (mic.frames < mic.fpp) { /* not a full packet yet: nothing to send */
        *packets = 0; out->bytes = 0;
    } else {
        n = encode(c->codec, mic.pcm, (int)mic.fpp, (unsigned char *)out->data, (int)out->bytes);
        mic.frames = 0;
        if (n > 0) { out->bytes = (uint32_t)n; *packets = 1; mic.sent++; }
        else { out->bytes = 0; *packets = 0; if (mic.errors++ < 3) wlog("mic: opus_encode failed (%d)", n); }
    }
    pthread_mutex_unlock(&mic_lock);
    return r;
}

/* Realtime audio (navigation prompts, Siri, calls) over Wi-Fi: a larger jitter buffer and its counts in carplay.log
 * (rt_audio.c). RTPJitterBufferInit and RTPJitterBufferFree are exported by libAirPlay and called through its PLT, so
 * the preload reaches them. Every minute the counts that changed are logged with the CPU's load over that minute (the
 * radio has one core). */
static long uptime_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}
static void cpu_load(char *out, size_t n) {
    static unsigned long long prev_busy, prev_total;
    unsigned long long v[8] = { 0 }, busy, total = 0;
    FILE *f = fopen("/proc/stat", "r");
    int i, got;
    out[0] = 0;
    if (!f) return;
    got = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(f);
    if (got < 4) return;
    for (i = 0; i < 8; i++) total += v[i];
    busy = total - v[3] - v[4]; /* all but idle and iowait */
    if (prev_total && total > prev_total)
        snprintf(out, n, "CPU %llu%% busy", 100 * (busy - prev_busy) / (total - prev_total));
    prev_busy = busy; prev_total = total;
}

/* CarPlay's video stream, wired or wireless (screen_stream.c), looked at once a second:
 *  - While it runs, a phone is projecting: PROJECTING_PATH holds "<pid> 1 wired|wireless", else "<pid> 0". wcp-init
 *    (and desay-aa's launcher) copy no logs to a card then: each copy remounts the card, writes up to a few MB and
 *    syncs, on a single core that the stream needs (docs/how-it-works.md, "The helpers and the CPU").
 *  - Once a minute while it runs, one "load" line: the video's frames per second and its slowest second, and the CPU's
 *    load by process (sysload.c), to tell whether 60 fps (WCP_MAX_FPS) fits.
 *  - When it ends, the session's frames per second.
 * Reading the counts costs nothing; /proc is read once a minute, and only during a session. */
#define PROJECTING_PATH RUN_DIR "/projecting"
static struct sl_snap sl_snaps[2];
static void projecting_write(int on, int wireless) {
    char b[64];
    int n = snprintf(b, sizeof b, "%d %d %s\n", (int)getpid(), on, wireless ? "wireless" : "wired");
    int fd = open(PROJECTING_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (write(fd, b, (size_t)n) == n) rename(PROJECTING_PATH ".tmp", PROJECTING_PATH);
    close(fd);
}
static void *stats_thread(void *arg) {
    struct ss_watch w;
    struct sl_snap *a = &sl_snaps[0], *b = &sl_snaps[1], *t;
    char line[520], load[40];
    long now, began = 0, minute = 0, audio_minute = uptime_s();
    uint32_t df, frames = 0, all = 0;
    int slowest = -1, wireless = 0, change;
    (void)arg;
    memset(&w, 0, sizeof w);
    w.starts = ss_read(SS_START); w.stops = ss_read(SS_STOP); w.frames = ss_read(SS_FRAME);
    for (;;) {
        sleep(1);
        now = uptime_s();
        change = ss_update(&w, ss_read(SS_START), ss_read(SS_STOP), ss_read(SS_FRAME), &df);
        if (change > 0) {
            wireless = wcp_owned;
            projecting_write(1, wireless);
            began = minute = now; frames = all = 0; slowest = -1;
            sl_take(a, "/proc", 1);
            wlog("video stream started (%s): a phone is projecting; no log copies to a card until it ends", wireless ? "wireless" : "wired");
        } else if (change < 0) {
            projecting_write(0, wireless);
            all += df;
            wlog("video stream ended (%s, %ld s): %u frames, %.1f fps", wireless ? "wireless" : "wired", now - began, all,
                 now > began ? (double)all / (double)(now - began) : 0.0);
        } else if (w.on) {
            /* The first second after the start is a partial one: left out of the slowest. */
            if (now - began > 1 && (slowest < 0 || (int)df < slowest)) slowest = (int)df;
            frames += df; all += df;
            if (now - minute >= 60) {
                sl_take(b, "/proc", 1);
                sl_line(a, b, (int)getpid(), line, sizeof line);
                wlog("load (%s, %ld s): video %.1f fps, slowest second %d; %s", wireless ? "wireless" : "wired",
                     now - minute, (double)frames / (double)(now - minute), slowest < 0 ? 0 : slowest, line);
                t = a; a = b; b = t;
                minute = now; frames = 0; slowest = -1;
            }
        }
        if (now - audio_minute >= 60) {
            audio_minute = now;
            cpu_load(load, sizeof load);
            rt_audio_poll(now, load);
            prompt_audio_poll(prompt_now_us());
        }
    }
    return NULL;
}

int RTPJitterBufferInit(void *ctx, const void *in, const void *out, uint32_t ms) {
    static int (*real)(void *, const void *, const void *, uint32_t);
    int wireless = wcp_owned, r;
    uint32_t use;
    if (!real) real = (int (*)(void *, const void *, const void *, uint32_t))dlsym(RTLD_NEXT, "RTPJitterBufferInit");
    if (!real) return -6700;
    use = rt_audio_buffer_ms(ms, wireless);
    r = real(ctx, in, out, use);
    if (r != 0 && use != ms) { /* its own error path has freed what it took: try the stock buffer */
        wlog("realtime audio: a %u ms buffer failed (%d); %u ms instead", use, r, ms);
        r = real(ctx, in, out, use = ms);
    }
    if (r == 0 && ctx) rt_audio_started(ctx, ms, use, wireless, uptime_s());
    return r;
}
void RTPJitterBufferFree(void *ctx) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "RTPJitterBufferFree");
    if (ctx) rt_audio_ended(ctx, uptime_s()); /* before the stock call clears the counts */
    if (real) real(ctx);
}

/* libcarplayserver creates the AirPlay server when a session starts (carplayserver_start, called inside
 * libcarplayserver itself, so a wrapper of it is never reached). These are called across libraries and so do
 * reach the preload. DNSServiceRegister (below) is a second trigger: it runs while the server starts and
 * before the iPhone asks for /info. */
int AirPlayReceiverServerCreate(void **out) {
    static int (*real)(void **);
    int r;
    if (!real) real = (int (*)(void **))dlsym(RTLD_NEXT, "AirPlayReceiverServerCreate");
    r = real ? real(out) : -1;
    if (r == 0) {
        pthread_mutex_lock(&session_lock);
        if (wcp_owned) wireless_config(1, "server created");
        pthread_mutex_unlock(&session_lock);
    }
    return r;
}
int AirPlayReceiverServerCreateWithConfigFilePath(void *path, void **out) {
    static int (*real)(void *, void **);
    int r;
    if (!real) real = (int (*)(void *, void **))dlsym(RTLD_NEXT, "AirPlayReceiverServerCreateWithConfigFilePath");
    r = real ? real(path, out) : -1;
    if (r == 0) {
        pthread_mutex_lock(&session_lock);
        if (wcp_owned) wireless_config(1, "server created");
        pthread_mutex_unlock(&session_lock);
    }
    return r;
}

/* The radio's CarPlay audio sources (25-29: media, Siri, navigation, phone, alerts) must be valid before the
 * source manager grants them. Wired, ipodservice reports the USB iAP2 authentication and
 * OnCarplayDeviceDetectStatusChange(2) sets them to 2; over Wi-Fi wcpd authenticates instead, so without
 * this sourcemgr answers "Request src_id = SID_CAR_PLAY_MEDIA Failed" and the iPhone keeps its audio. The
 * detach in stop_session sets them back, as for a wired iPhone. */
static void set_sources(void *self, int status) {
    void (*set)(void *, int, int) = (void (*)(void *, int, int))
        sym("_ZN21SVPSourceStub_CarPlay15SetSourceStatusEiN9SVPSource12SourceStatusE");
    int id;
    if (!set) { wlog("CarPlay audio sources: SetSourceStatus not found"); return; }
    for (id = 0x19; id <= 0x1d; id++) set((char *)self + SOURCES_OFFSET, id, status);
    wlog("CarPlay audio sources 25-29 set to status %d", status);
}
/* SVPCarPlay_Server::bIsStartCarPlayServer: SharedControlVar<int>, value then its mutex. */
static int server_running(void) {
    char *v = (char *)sym("_ZN17SVPCarPlay_Server21bIsStartCarPlayServerE");
    int r;
    if (!v) return -1;
    pthread_mutex_lock((pthread_mutex_t *)(v + 4));
    r = *(int *)v;
    pthread_mutex_unlock((pthread_mutex_t *)(v + 4));
    return r;
}
/* Ours no longer: wcp_owned cleared first, then the stock config back, both under session_lock, so a server created
 * meanwhile can never put the wireless config back for a wired session that follows. */
static void disown(const char *when) {
    pthread_mutex_lock(&session_lock);
    wcp_owned = 0;
    wireless_config(0, when);
    pthread_mutex_unlock(&session_lock);
    pthread_mutex_lock(&lock); iap_live = 0; pthread_mutex_unlock(&lock); /* that AirPlay session ends with the detach */
}
/* Settings from a card (docs/switches-and-logs.md, "Settings from a card"): wcp-init keeps the allowed keys of a card's
 * wcp.conf in CARD_CONF_PATH; read at the start of each wireless session, so a card changes them without a restart.
 * A key not there (or not valid) goes back to wcp.conf's value from the service's start. */
#define CARD_CONF_PATH "/storage/data/wcp/card.conf"
static void card_settings(void) {
    char v[16], b[16], said[96] = ""; long x; size_t u;
    max_fps = boot_max_fps;
    if (!card_value(CARD_CONF_PATH, "WCP_MAX_FPS", v, sizeof v)) {
        if (card_number(v, 1, 60, &x)) wlog("card settings: WCP_MAX_FPS=%s is not 1-60; wcp.conf's %d", v, boot_max_fps);
        else { max_fps = (int)x; snprintf(said, sizeof said, "WCP_MAX_FPS=%ld", x); }
    }
    snprintf(b, sizeof b, "%s", boot_buffer);
    if (!card_value(CARD_CONF_PATH, "WCP_AUDIO_BUFFER_MS", v, sizeof v)) {
        if (card_number(v, 0, RT_AUDIO_MAX_MS, &x) || (x > 0 && x < 10))
            wlog("card settings: WCP_AUDIO_BUFFER_MS=%s is not 0 or 10-%d; wcp.conf's", v, RT_AUDIO_MAX_MS);
        else {
            snprintf(b, sizeof b, "%ld", x);
            u = strlen(said);
            snprintf(said + u, sizeof said - u, "%sWCP_AUDIO_BUFFER_MS=%ld", u ? ", " : "", x);
        }
    }
    rt_audio_configure(b);
    snprintf(b, sizeof b, "%s", boot_prompt);
    if (!card_value(CARD_CONF_PATH, "WCP_PROMPT_BUFFER_MS", v, sizeof v)) {
        if (card_number(v, 0, PROMPT_MAX_MS, &x) || (x > 0 && x < PROMPT_MIN_MS))
            wlog("card settings: WCP_PROMPT_BUFFER_MS=%s is not 0 or %d-%d; wcp.conf's", v, PROMPT_MIN_MS, PROMPT_MAX_MS);
        else {
            snprintf(b, sizeof b, "%ld", x);
            u = strlen(said);
            snprintf(said + u, sizeof said - u, "%sWCP_PROMPT_BUFFER_MS=%ld", u ? ", " : "", x);
        }
    }
    prompt_audio_configure(b);
    if (said[0]) wlog("card settings for this session (%s): %s", CARD_CONF_PATH, said);
}
static int start_session_locked(void) {
    void *self = instance();
    void (*detect)(void *, int) = (void (*)(void *, int))
        sym("_ZN17SVPCarPlay_Server33OnCarplayDeviceDetectStatusChangeE26SVPAppleDeviceDetectStatus");
    int (*start)(void *, int) = (int (*)(void *, int))
        sym("_ZN17SVPCarPlay_Server19StartCarplaySessionEN10SVPCarPlay12ConnectStateE");
    if (!self || !detect || !start) return -2;
    int again;
    if (*(volatile int *)((char *)self + ATTACH_OFFSET)) return wcp_owned ? 0 : -3; /* wired wins */
    again = *(volatile int *)((char *)self + SERVER_THREAD_OFFSET) != 0;
    card_settings(); /* before the server is made: set_max_fps and the audio buffer read them */
    pthread_mutex_lock(&session_lock); wcp_owned = 1; session_gen++; pthread_mutex_unlock(&session_lock);
    detect(self, 0);
    set_sources(self, 2); /* as the wired "authentication passed" step does, before the session starts */
    if (start(self, 0) != 1) { detect(self, 1); disown("start failed"); return -4; } /* SW0317 returns 1 on success */
    /* StartCarplaySession makes the thread that runs carplayserver_start only once per process. Every later
     * session needs the AirPlay server started again, which the end of the previous one (detect 1,
     * carplayserver_stop) left stopped: wired, ipodservice's "authentication passed" does it with
     * OnCarplayDeviceDetectStatusChange(2) -> carplayserver_restart when bIsStartCarPlayServer is 0. Without it
     * the iPhone gets the Wi-Fi details but never finds _airplay._tcp and gives up (car off and on again). */
    if (again) {
        detect(self, 2);
        wlog("AirPlay server started again for this session (server_running %d)", server_running());
    }
    return 0;
}
static int stop_session_locked(void) {
    void *self = instance();
    void (*detect)(void *, int) = (void (*)(void *, int))
        sym("_ZN17SVPCarPlay_Server33OnCarplayDeviceDetectStatusChangeE26SVPAppleDeviceDetectStatus");
    if (!self || !detect) return -2;
    if (!wcp_owned) return 0; /* never detach a wired session */
    detect(self, 1); /* still ours meanwhile: the stock teardown's last-mode calls stay stubbed */
    disown("session stopped");
    return 0;
}
/* On success *gen is the number of the session now ours: a new one, or the one already running for a second start.
 * Read before control_lock is let go, so no stop or start can come between the session and its number. */
static int start_session(unsigned *gen) {
    int r;
    pthread_mutex_lock(&control_lock);
    r = start_session_locked();
    if (!r) { pthread_mutex_lock(&session_lock); *gen = session_gen; pthread_mutex_unlock(&session_lock); }
    pthread_mutex_unlock(&control_lock);
    return r;
}
static int stop_session(void) {
    int r;
    pthread_mutex_lock(&control_lock); r = stop_session_locked(); pthread_mutex_unlock(&control_lock);
    return r;
}
/* wcpd's "stop <gen>": only session gen, and only while it is still ours. A stop that wcpd sent for a session that has
 * ended since (AirPlay ended and orphan_stop ran, or a newer start took over) changes nothing; *now is then the current
 * number, for the log. Returns 1 when the session was stopped, with stop_session_locked's result in *r. */
static int stop_session_gen(unsigned gen, unsigned *now, int *r) {
    int done = 0;
    pthread_mutex_lock(&control_lock);
    if (wcp_owned && session_gen == gen) { *r = stop_session_locked(); done = 1; }
    *now = session_gen;
    pthread_mutex_unlock(&control_lock);
    return done;
}
/* event_iap's stop for a session that AirPlay ended while no wcpd was connected; skipped if a new start came first. */
static void *orphan_stop(void *arg) {
    unsigned gen = (unsigned)(uintptr_t)arg; int r = 0, done = 0;
    pthread_mutex_lock(&control_lock);
    if (wcp_owned && session_gen == gen) { r = stop_session_locked(); done = 1; }
    pthread_mutex_unlock(&control_lock);
    if (done) wlog("AirPlay ended with no wcpd connected: session stopped -> %d", r);
    return NULL;
}
/* The SW0317 Bonjour record has no pk entry, so read the Ed25519 key from the pairing identity. */
static void load_public_key(void) {
    int (*copy)(char **, uint8_t *) = (int (*)(char **, uint8_t *))sym("AirPlayCopyHomeKitPairingIdentity");
    char *id = NULL; uint8_t pk[32]; int i;
    if (adv_pk[0] || !copy || copy(&id, pk)) return;
    free(id);
    for (i = 0; i < 32; i++) snprintf(adv_pk + i * 2, 3, "%02x", pk[i]);
}
static void hex_reply(int fd, const unsigned char *d, size_t n) {
    static const char H[] = "0123456789abcdef";
    char *b = malloc(n * 2 + 5); size_t i;
    if (!b) { send_line(fd, "err memory\n"); return; }
    memcpy(b, "ok ", 3);
    for (i = 0; i < n; i++) { b[3 + i * 2] = H[d[i] >> 4]; b[4 + i * 2] = H[d[i] & 15]; }
    b[3 + n * 2] = '\n'; b[4 + n * 2] = 0;
    send_line(fd, b); free(b);
}
static int unhex(const char *s, unsigned char *o, size_t max) {
    size_t i = 0;
    while (s[0] && s[1] && i < max) { unsigned v; if (sscanf(s, "%2x", &v) != 1) return -1; o[i++] = (unsigned char)v; s += 2; }
    return *s ? -1 : (int)i;
}
static void mfi_cert(int fd) {
    int (*fn)(uint8_t **, size_t *) = (int (*)(uint8_t **, size_t *))sym("MFiPlatform_CopyCertificate");
    uint8_t *p = NULL; size_t n = 0; int r = fn ? fn(&p, &n) : -1;
    if (r || !p) { char b[40]; wlog("MFi certificate failed: %d", r); snprintf(b, sizeof b, "err mfi %d\n", r); send_line(fd, b); return; }
    wlog("MFi certificate read (%u bytes)", (unsigned)n);
    hex_reply(fd, p, n); free(p);
}
static void mfi_sign(int fd, const char *hex) {
    int (*fn)(const void *, size_t, uint8_t **, size_t *) =
        (int (*)(const void *, size_t, uint8_t **, size_t *))sym("MFiPlatform_CreateSignature");
    unsigned char d[64]; uint8_t *p = NULL; size_t n = 0; int len = unhex(hex, d, sizeof d), r;
    if (len != 20 || !fn) { wlog("MFi signature request rejected"); send_line(fd, "err digest\n"); return; }
    r = fn(d, (size_t)len, &p, &n);
    if (r || !p) { char b[40]; wlog("MFi signature failed: %d", r); snprintf(b, sizeof b, "err mfi %d\n", r); send_line(fd, b); return; }
    hex_reply(fd, p, n); free(p);
}
/* A session number as wcpd sends it: decimal digits only, within unsigned. */
static int parse_gen(const char *s, unsigned *gen) {
    unsigned long v; char *e;
    if (*s < '0' || *s > '9') return -1;
    errno = 0; v = strtoul(s, &e, 10);
    if (*e || errno || (unsigned long)(unsigned)v != v) return -1;
    *gen = (unsigned)v;
    return 0;
}
static void handle(int fd, char *l) {
    char b[520]; int r; unsigned gen = 0, now;
    if (!strcmp(l, "ping")) send_line(fd, "ok\n");
    else if (!strcmp(l, "info")) {
        pthread_mutex_lock(&lock);
        if (adv_port) load_public_key();
        if (adv_port) snprintf(b, sizeof b, "ok port=%u deviceid=%s pk=%s srcvers=%s features=%s name=%s\n",
                               adv_port, adv_deviceid, adv_pk, adv_srcvers, adv_features, adv_name);
        else snprintf(b, sizeof b, "err not-advertised\n");
        pthread_mutex_unlock(&lock); send_line(fd, b);
    } else if (!strcmp(l, "start")) {
        r = start_session(&gen);
        if (r) { wlog("start session -> %d", r); snprintf(b, sizeof b, "err start %d\n", r); }
        else { wlog("start session -> 0 (session %u)", gen); snprintf(b, sizeof b, "ok %u\n", gen); }
        send_line(fd, b);
    } else if (!strcmp(l, "stop")) { /* the old form: whatever wireless session runs */
        r = stop_session(); wlog("stop session -> %d", r); snprintf(b, sizeof b, r ? "err stop %d\n" : "ok\n", r); send_line(fd, b);
    } else if (!strncmp(l, "stop ", 5)) {
        if (parse_gen(l + 5, &gen)) { wlog("stop with a bad session number: %.40s", l + 5); send_line(fd, "err unknown\n"); }
        else if (stop_session_gen(gen, &now, &r)) {
            wlog("stop session %u -> %d", gen, r); snprintf(b, sizeof b, r ? "err stop %d\n" : "ok\n", r); send_line(fd, b);
        } else { wlog("stop for an ended session (gen %u, now %u): nothing to stop", gen, now); send_line(fd, "ok\n"); }
    }
    else if (!strcmp(l, "mfi-cert")) mfi_cert(fd);
    else if (!strncmp(l, "mfi-sign ", 9)) mfi_sign(fd, l + 9);
    else send_line(fd, "err unknown\n");
}
/* The UI colour theme (docs/switches-and-logs.md, "Colour theme"). The radio tints every app's UI with one RGB in
 * persist items 0x72/0x73/0x74 (SVP_GetAmbientColour in libapp reads them as R, G, B). The launcher writes the car
 * coding's colour there at each of its starts (amber, red or blue), and SVP_ChangeAmbientColour (libapp) posts
 * message 0x704 to every app, which repaints at once. The same calls as dniHze's Settings > Appearance
 * (desay-rcd330-android-auto, i18n/lib/appearance.cpp, GPL-3.0-or-later), which hooks the launcher's InitSkinType
 * instead; here carplayservice, which links libapp and libpersist and runs all the time, puts the chosen colour back
 * whenever it differs. wcp-init keeps the choice in /storage/data/wcp/theme ("rrggbb", or "auto" for the coding),
 * from a wcp-theme file on a card. The coding's colour is kept in theme.stock before the first change, so "auto" puts
 * it back at once; otherwise the launcher writes it again at the next start. At most THEME_MAX_WRITES a start, so
 * nothing can make this write the radio's persistent store in a loop. */
#define THEME_PATH "/storage/data/wcp/theme"
#define THEME_STOCK_PATH "/storage/data/wcp/theme.stock"
#define THEME_MAX_WRITES 10
static long read_rgb(const char *path) { /* "rrggbb" -> 0xRRGGBB; -1 none or "auto"; -2 malformed */
    char b[16] = ""; int fd = open(path, O_RDONLY | O_CLOEXEC), i; ssize_t n; long v = 0;
    if (fd < 0) return -1;
    n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0 || !strncmp(b, "auto", 4)) return -1;
    for (i = 0; i < 6; i++) {
        char c = b[i]; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -2;
        v = v << 4 | d;
    }
    return b[6] == 0 || b[6] == '\n' ? v : -2;
}
static void *theme_thread(void *arg) {
    int (*get)(unsigned *) = (int (*)(unsigned *))sym("_Z20SVP_GetAmbientColourRj");
    void (*set)(int, unsigned char) = (void (*)(int, unsigned char))sym("_ZN10SVPPersist8SetUInt8ENS_14InfoTypeUint8_Eh");
    int (*announce)(unsigned char) = (int (*)(unsigned char))sym("_Z23SVP_ChangeAmbientColourh");
    int writes = 0, told = 0; long last = -3;
    (void)arg;
    if (!get || !set || !announce) { wlog("theme: colour functions not found; the coding decides"); return NULL; }
    for (;; sleep(2)) {
        long want = read_rgb(THEME_PATH), stock; unsigned cur = 0;
        if (want != last) {
            if (want == -2) wlog("theme: %s is not rrggbb or auto; the coding decides", THEME_PATH);
            else if (want >= 0) wlog("theme: #%06lx", want);
            else if (last != -3) wlog("theme: auto (the coding's colour)");
            last = want; told = 0;
        }
        if (!get(&cur)) continue;
        cur &= 0xffffff;
        if (want < 0) { /* auto: the coding's colour back now, if we changed it */
            if ((stock = read_rgb(THEME_STOCK_PATH)) >= 0) {
                if ((long)cur != stock && writes < THEME_MAX_WRITES) {
                    set(0x72, stock >> 16 & 0xff); set(0x73, stock >> 8 & 0xff); set(0x74, stock & 0xff); announce(0);
                    writes++;
                    wlog("theme: the coding's colour #%06lx back", stock);
                }
                unlink(THEME_STOCK_PATH);
            }
            continue;
        }
        if ((long)cur == want) continue;
        if (writes >= THEME_MAX_WRITES) {
            if (!told) { told = 1; wlog("theme: colour changed back %d times this start; left as it is", writes); }
            continue;
        }
        if (access(THEME_STOCK_PATH, F_OK)) { /* the coding's colour, before the first change */
            int fd = open(THEME_STOCK_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd >= 0) { dprintf(fd, "%06x\n", cur); fsync(fd); close(fd); }
        }
        set(0x72, want >> 16 & 0xff); set(0x73, want >> 8 & 0xff); set(0x74, want & 0xff);
        announce(0);
        writes++;
        wlog("theme: #%06lx set (was #%06x)", want, cur);
    }
    return NULL;
}

static void *server(void *arg) {
    struct sockaddr_un a; int s; (void)arg;
    mkdir("/tmp/run", 0755); mkdir(RUN_DIR, 0755); unlink(SOCK_PATH);
    s = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&a, 0, sizeof a); a.sun_family = AF_UNIX; snprintf(a.sun_path, sizeof a.sun_path, "%s", SOCK_PATH);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1)) { wlog("control socket failed: %s", strerror(errno)); return NULL; }
    for (;;) {
        char buf[512], ev[48]; size_t used = 0; int live, power, c = accept(s, NULL, NULL); unsigned gen;
        if (c < 0) continue;
        /* A wcpd started again learns the radio's power, and that AirPlay is up, at once, as the one before did from
         * the callbacks: power first, then AirPlay with the session it belongs to. Under lock, so neither can cross a
         * newer event from event_iap or the power hook. */
        pthread_mutex_lock(&lock);
        client_fd = c; live = iap_live; power = power_on; gen = iap_gen;
        if (power >= 0) send_line(c, power ? "event power 1\n" : "event power 0\n");
        if (live) { snprintf(ev, sizeof ev, "event iap 1 %u\n", gen); send_line(c, ev); }
        pthread_mutex_unlock(&lock);
        if (live) wlog("wcpd connected; power %s; Wi-Fi iAP is up: event iap 1 %u sent", power < 0 ? "not known" : power ? "on" : "off", gen);
        else wlog("wcpd connected; power %s", power < 0 ? "not known" : power ? "on" : "off");
        for (;;) {
            ssize_t n = recv(c, buf + used, sizeof buf - used - 1, 0); char *nl;
            if (n <= 0) break;
            used += (size_t)n; buf[used] = 0;
            while ((nl = strchr(buf, '\n'))) {
                *nl = 0; if (nl > buf && nl[-1] == '\r') nl[-1] = 0;
                handle(c, buf); used -= (size_t)(nl + 1 - buf); memmove(buf, nl + 1, used + 1);
            }
            if (used == sizeof buf - 1) used = 0;
        }
        pthread_mutex_lock(&lock); client_fd = -1; pthread_mutex_unlock(&lock); close(c);
        wlog("wcpd disconnected");
        /* wcpd died, was stopped (standby, unplug) or exited: nobody is left to send stop. A session kept as ours
         * kept the USB port in host mode and the last-mode calls stubbed, so wired CarPlay failed until reboot. */
        if (wcp_owned) {
            int r = stop_session();
            wlog("wcpd gone during a wireless session: session stopped -> %d", r);
        }
    }
}
__attribute__((constructor)) static void init(void) {
    pthread_t t; const char *p = getenv("WCP_ENABLED"), *lib;
    char exe[128]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    /* First, in every process this library is loaded into: the video stream's trampolines go on to the real functions
     * whatever else happens here (any process the service starts inherits LD_PRELOAD). */
    int bound = ss_bind(&lib);
    if (!p || strcmp(p, "1") || n <= 0) return;
    exe[n] = 0;
    if (!strstr(exe, "carplayservice")) return;
    open_log();
    if ((p = getenv("WCP_MAX_FPS")) && *p) {
        char *e; long v = strtol(p, &e, 10);
        if (*e || v < 1 || v > 60) wlog("WCP_MAX_FPS=%s: not 1-60; maxFPS left at airplay.conf's", p);
        else max_fps = (int)v;
    }
    boot_max_fps = max_fps;
    if ((p = getenv("WCP_AUDIO_BUFFER_MS"))) snprintf(boot_buffer, sizeof boot_buffer, "%s", p);
    rt_audio_set_log(wlog);
    rt_audio_configure(boot_buffer);
    if (rt_audio_buffer_ms(0, 1)) wlog("loaded into %s; realtime audio over Wi-Fi: %u ms buffer", exe, rt_audio_buffer_ms(0, 1));
    else wlog("loaded into %s; realtime audio over Wi-Fi: the stock buffer", exe);
    if ((p = getenv("WCP_PROMPT_BUFFER_MS"))) snprintf(boot_prompt, sizeof boot_prompt, "%s", p);
    prompt_audio_set_log(wlog);
    prompt_audio_configure(boot_prompt);
    prompt_hooks_on = 1;
    if (prompt_audio_ms() > 0)
        wlog("prompt audio, wired and wireless: %d ms buffer, fed every %d us (stock: 20 ms, %d us); counted",
             prompt_audio_ms(), PROMPT_FEED_SLEEP_US, PROMPT_STOCK_SLEEP_US);
    else wlog("prompt audio, wired and wireless: the stock buffer; counted");
    if (bound == SS_CALLS) wlog("video stream calls (start, stop, frames) bound to %s", lib);
    else wlog("video stream calls: %d of %d found; no frame counts, and the scripts never see a phone projecting", bound, SS_CALLS);
    unlink(PROJECTING_PATH); /* a service that ended during a session left it */
    if (!pthread_create(&t, NULL, server, NULL)) pthread_detach(t);
    if (!pthread_create(&t, NULL, theme_thread, NULL)) pthread_detach(t);
    if (!pthread_create(&t, NULL, stats_thread, NULL)) pthread_detach(t);
}

/* The CarPlay video probe (off unless WCP_VIDEO_PROBE is set); one translation unit, so the build scripts are unchanged. */
#include "video_probe.c"
