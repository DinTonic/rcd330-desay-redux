/*
 * wcp-mirror: an AirPlay screen-mirroring receiver for the RCD330 (Control Center > Screen Mirroring on the iPhone),
 * on the dongle's access point beside wireless CarPlay. Started by wcp-init when WCP_MIRROR=1 (docs/mirroring.md).
 *
 * The AirPlay side is UxPlay's receiver library (lib/ of github.com/FDH2/UxPlay, pinned in config/pins.env, GPL-3.0):
 * pairing, FairPlay, the mirror stream's decryption, and the Bonjour adverts, which go through the radio's own
 * mDNSResponder (/svp/bin/mdnsd, /svp/lib/libdns_sd.so, opened with dlopen). This file is the program around it, in
 * place of UxPlay's uxplay.cpp: no GStreamer here. The H.264 stream (Annex B, as UxPlay hands it on) goes down a pipe
 * to vp-player's mirror mode (src/video-player/vp_player.c), which shows it with the radio's decoder, on top of
 * CarPlay, and keeps the speed lock: no picture while the car moves. When the player ends by itself (the speed lock,
 * or an error), the iPhone is disconnected, so its screen says mirroring stopped.
 *
 * Sound: the iPhone sends its sound with the screen (AAC-ELD, 44.1 kHz stereo, 480 samples a frame). It is decoded with
 * FFmpeg's AAC decoder (built in, scripts/build_mirror.sh) and played on ALSA "default", as vp-player plays a video's
 * sound, with the radio switched to its CarPlay media source the same way (FIFO /tmp/run/wcp/video-audio, served by
 * carplayservice's preload). Played as it comes, about 0.1 s behind, as the picture is shown as it comes.
 * An app that picks the receiver as a speaker (YouTube's AirPlay button) sends sound only, as ALAC (44.1 kHz 16-bit
 * stereo, 352 samples a frame), decoded with FFmpeg's ALAC decoder and played the same way.
 *
 * Settings (environment; wcp-init passes wcp.conf's):
 *   WCP_MIRROR_NAME    the name on the iPhone (default "<WCP_NAME> Mirror", or "RCD330 Mirror")
 *   WCP_MIRROR_SIZE    the display offered to the iPhone, WxH (default 800x480, the radio's screen)
 *   WCP_MIRROR_FPS     the frame rate offered (default 30)
 *   WCP_MIRROR_IF      the interface whose MAC the receiver's own id is made from (default WCP_IFACE, else wlan1)
 *   WCP_MIRROR_KEY     where the receiver's key is kept (default /storage/data/wcp/mirror-key.pem)
 *   WCP_MIRROR_PLAYER  the player (default /tmp/vp-player if there is one, else /svp/wcp/bin/vp-player)
 *   WCP_MIRROR_DEBUG=1 the library's debug messages
 * Messages go to stderr (wcp-init: mirror.log); the player's to vp-player.log.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <dlfcn.h>
#include <math.h>
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>

#include "raop.h"
#include "dnssd.h"
#include "logger.h"
#include "stream.h"

#ifndef F_SETPIPE_SZ
#define F_SETPIPE_SZ 1031
#endif

extern char **environ;

/* ------------------------------------------------------------------ logging */
static struct timespec t0;
static int debug;
static void say(const char *fmt, ...) {
    struct timespec t; va_list ap; char b[700];
    clock_gettime(CLOCK_MONOTONIC, &t);
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    fprintf(stderr, "[mirror %ld.%03ld] %s\n", (long)(t.tv_sec - t0.tv_sec) - (t.tv_nsec < t0.tv_nsec),
            ((t.tv_nsec - t0.tv_nsec + 1000000000L) % 1000000000L) / 1000000L, b);
}
static void lib_log(void *cls, int level, const char *msg) {
    (void)cls;
    if (level > (debug ? LOGGER_DEBUG : LOGGER_INFO)) return;
    say("%s%s", level <= LOGGER_ERR ? "error: " : level == LOGGER_WARNING ? "warning: " : "", msg);
}

/* ------------------------------------------------------------------ the player
 * One vp-player per picture: started at the first parameter sets (SPS, PPS) of a session, and started again when the
 * iPhone sends new ones (the phone turned: the picture's size changed), since the radio's decoder is set up for one
 * size. Its stdin takes commands ("quit"), fd 3 the stream. All under pl.lock: the stream comes on UxPlay's mirror
 * thread, the player's end is noticed on the main thread. */
static struct {
    pthread_mutex_t lock;
    pid_t pid;
    int data, cmd;
    unsigned char sps[512]; int sps_len;  /* the last SPS, as it came (start code included) */
    int blocked;       /* the player ended by itself in this session: nothing more is shown until it ends */
    int kick;          /* ... and the iPhone is to be disconnected (main thread) */
    long frames;
} pl = { PTHREAD_MUTEX_INITIALIZER, 0, -1, -1, {0}, 0, 0, 0, 0 };

static const char *player_bin(void) {
    const char *b = getenv("WCP_MIRROR_PLAYER");
    if (b && *b) return b;
    return access("/tmp/vp-player", X_OK) == 0 ? "/tmp/vp-player" : "/svp/wcp/bin/vp-player";
}

/* Called with pl.lock held. */
static void player_stop(const char *why) {
    int i, st;
    if (!pl.pid) return;
    say("player %d: stopping (%s)", (int)pl.pid, why);
    if (pl.cmd >= 0) { if (write(pl.cmd, "quit\n", 5) < 0) {} close(pl.cmd); pl.cmd = -1; }
    if (pl.data >= 0) { close(pl.data); pl.data = -1; }
    /* It puts CarPlay's surfaces back before stopping its pipeline; one that does not end within 3 s is killed
     * (its SIGKILL leaves them hidden until carplayservice shows them again). */
    for (i = 0; i < 30; i++) {
        if (waitpid(pl.pid, &st, WNOHANG) == pl.pid) { pl.pid = 0; return; }
        usleep(100000);
    }
    say("player %d: did not stop; killed", (int)pl.pid);
    kill(pl.pid, SIGKILL);
    waitpid(pl.pid, &st, 0);
    pl.pid = 0;
}

/* Called with pl.lock held. */
static int player_start(void) {
    const char *bin = player_bin(); char *argv[4]; char **env; int in[2], dat[2], log, n, k;
    posix_spawn_file_actions_t fa; pid_t pid;
    if (pipe(in)) return -1;
    if (pipe(dat)) { close(in[0]); close(in[1]); return -1; }
    /* Room for about a second of picture, so a slow start of the decoder does not hold up the iPhone's stream. */
    if (fcntl(dat[1], F_SETPIPE_SZ, 1 << 20) < 0) say("player: pipe size not raised (%s)", strerror(errno));
    argv[0] = (char *)bin; argv[1] = "mirror"; argv[2] = "3"; argv[3] = NULL;
    /* wcp-init's environment (the radio's service environment, from carplayservice's start), without our settings. */
    for (n = 0; environ[n]; n++) {}
    env = calloc((size_t)n + 1, sizeof *env);
    for (n = k = 0; env && environ[n]; n++)
        if (strncmp(environ[n], "LD_PRELOAD=", 11) && strncmp(environ[n], "WCP_", 4)) env[k++] = environ[n];
    log = open("/storage/data/wcp/vp-player.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (log < 0) log = open("/tmp/vp-player.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);   /* its status lines: not needed here */
    if (log >= 0) posix_spawn_file_actions_adddup2(&fa, log, 2);
    posix_spawn_file_actions_adddup2(&fa, dat[0], 3);
    posix_spawn_file_actions_addclose(&fa, in[1]);
    posix_spawn_file_actions_addclose(&fa, dat[1]);
    k = posix_spawn(&pid, bin, &fa, NULL, argv, env ? env : environ);
    posix_spawn_file_actions_destroy(&fa);
    if (log >= 0) close(log);
    free(env);
    close(in[0]); close(dat[0]);
    if (k) {
        say("player: %s could not be started: %s", bin, strerror(k));
        close(in[1]); close(dat[1]);
        return -1;
    }
    fcntl(in[1], F_SETFD, FD_CLOEXEC); fcntl(dat[1], F_SETFD, FD_CLOEXEC);
    pl.pid = pid; pl.cmd = in[1]; pl.data = dat[1]; pl.frames = 0;
    say("player %d started (%s)", (int)pid, bin);
    return 0;
}

/* Writes it all, waiting at most 2 s for room: a player that takes nothing for that long is stopped. */
static int write_all(int fd, const unsigned char *b, int n) {
    while (n > 0) {
        struct pollfd p = { fd, POLLOUT, 0 }; ssize_t w;
        if (poll(&p, 1, 2000) <= 0) { errno = ETIMEDOUT; return -1; }
        if ((w = write(fd, b, (size_t)n)) < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; }
        b += w; n -= (int)w;
    }
    return 0;
}

/* The SPS at the start of a buffer: UxPlay puts the iPhone's SPS and PPS, with 4-byte start codes, before the first
 * frame after it sends them. Its length with the start code, or 0. (No start code can occur inside a NAL unit.) */
static int find_sps(const unsigned char *d, int n) {
    int i;
    if (n < 5 || memcmp(d, "\0\0\0\1", 4) || (d[4] & 0x1f) != 7) return 0;
    for (i = 5; i + 4 <= n; i++) if (!memcmp(d + i, "\0\0\0\1", 4)) return i;
    return n;
}

/* ------------------------------------------------------------------ sound
 * UxPlay's thread decodes each frame into a ring of 16-bit stereo samples; a thread of ours writes them to ALSA. The
 * device is opened once 0.1 s is waiting and closed (the radio's source given back) after 1.5 s without sound or when
 * the session ends. ALSA busy (CarPlay still has it: the iPhone moves its sound over within a second or so): tried
 * again every 0.1 s, keeping only the newest sound. More than 0.3 s waiting: the oldest is dropped, so the sound
 * stays with the picture. */
#define AU_RATE 44100
#define AU_RING (AU_RATE * 2)                  /* frames: 2 s */
#define AU_START (AU_RATE / 10)                /* 0.1 s */
#define AU_MAX (AU_RATE * 3 / 10)              /* 0.3 s */
static struct {
    pthread_mutex_t lock; pthread_cond_t cond;
    AVCodecContext *dec; AVFrame *frame; AVPacket *pkt; int ct;
    int16_t ring[AU_RING * 2]; long head, tail;   /* frames written, frames played (both only grow) */
    float gain; int stop; long bad;
} au = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, NULL, 0, {0}, 0, 0, 1.0f, 0, 0 };

static struct {
    int (*open)(void **, const char *, int, int);
    int (*set_params)(void *, int, int, unsigned, unsigned, int, unsigned);
    long (*writei)(void *, const void *, unsigned long);
    int (*recover)(void *, int, int);
    int (*nonblock)(void *, int);
    int (*close)(void *);
    const char *(*strerror)(int);
} alsa;

static int alsa_load(void) {
    void *a = dlopen("libasound.so.2", RTLD_NOW);
    if (!a) { say("sound: libasound.so.2 not loaded: %s", dlerror()); return -1; }
    alsa.open = (int (*)(void **, const char *, int, int))dlsym(a, "snd_pcm_open");
    alsa.set_params = (int (*)(void *, int, int, unsigned, unsigned, int, unsigned))dlsym(a, "snd_pcm_set_params");
    alsa.writei = (long (*)(void *, const void *, unsigned long))dlsym(a, "snd_pcm_writei");
    alsa.recover = (int (*)(void *, int, int))dlsym(a, "snd_pcm_recover");
    alsa.nonblock = (int (*)(void *, int))dlsym(a, "snd_pcm_nonblock");
    alsa.close = (int (*)(void *))dlsym(a, "snd_pcm_close");
    alsa.strerror = (const char *(*)(int))dlsym(a, "snd_strerror");
    if (!alsa.open || !alsa.set_params || !alsa.writei || !alsa.recover || !alsa.nonblock || !alsa.close || !alsa.strerror) {
        say("sound: libasound lacks the calls needed"); return -1;
    }
    return 0;
}

/* The radio's audio source: CarPlay media while we play (as vp-player's audio_source). */
static void audio_source(int on) {
    int fd = open("/tmp/run/wcp/video-audio", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { if (on) say("sound: no source switch (carplayservice not in play mode?): %s", strerror(errno)); return; }
    if (write(fd, on ? "on\n" : "off\n", on ? 3 : 4) < 0) {}
    close(fd);
    say("sound: %s the CarPlay media source", on ? "asked for" : "gave back");
}

/* Called with au.lock held. */
static void dec_close(void) {
    if (au.dec) avcodec_free_context(&au.dec);
    au.ct = 0;
}
static const char *ct_name(int ct) { return ct == 8 ? "AAC-ELD" : ct == 4 ? "AAC-LC" : ct == 2 ? "ALAC" : "?"; }
static int dec_open(int ct) {
    /* As UxPlay gives GStreamer: AudioSpecificConfig for AAC-ELD 44100/2 (ct 8) and AAC-LC 44100/2 (ct 4); for ALAC
     * (ct 2) the 36-byte 'alac' cookie: 352 samples a frame, 16 bits, rice 40/10/14, 2 channels, 44100 Hz. */
    static const unsigned char eld[4] = { 0xf8, 0xe8, 0x50, 0x00 }, lc[2] = { 0x12, 0x10 },
        alac[36] = { 0x00, 0x00, 0x00, 0x24, 'a', 'l', 'a', 'c', 0, 0, 0, 0, 0x00, 0x00, 0x01, 0x60, 0x00, 0x10,
                     0x28, 0x0a, 0x0e, 0x02, 0x00, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x00, 0xac, 0x44 };
    const unsigned char *x = ct == 8 ? eld : ct == 4 ? lc : alac; int xn = ct == 8 ? 4 : ct == 4 ? 2 : 36;
    AVCodec *c = avcodec_find_decoder(ct == 2 ? AV_CODEC_ID_ALAC : AV_CODEC_ID_AAC);
    if (!c || !(au.dec = avcodec_alloc_context3(c))) return -1;
    au.dec->extradata_size = xn;
    au.dec->extradata = av_mallocz((size_t)xn + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(au.dec->extradata, x, (size_t)xn);
    au.dec->sample_rate = AU_RATE; au.dec->channels = 2;
    if (avcodec_open2(au.dec, c, NULL) < 0) { avcodec_free_context(&au.dec); return -1; }
    if (!au.frame) au.frame = av_frame_alloc();
    if (!au.pkt) au.pkt = av_packet_alloc();
    au.ct = ct;
    say("sound: decoding %s", ct_name(ct));
    return 0;
}

static int16_t to_s16(float v) {
    v *= 32767.0f;
    return v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int16_t)lrintf(v);
}

static void audio_frame(const unsigned char *d, int n, int ct) {
    int r;
    if (ct != 8 && ct != 4 && ct != 2) { if (!au.bad++) say("sound: format %d not played", ct); return; }
    /* UxPlay's checks (renderers/audio_renderer.c): an AAC-ELD frame starts 0x8c-0x8e (0x80-0x82 from iOS 9 and 10). */
    if (ct == 8 && (d[0] & 0xf0) != 0x80) { if (!au.bad++) say("sound: frame starting 0x%02x skipped", d[0]); return; }
    pthread_mutex_lock(&au.lock);
    if (au.ct != ct) { dec_close(); if (dec_open(ct)) { say("sound: no %s decoder", ct_name(ct)); goto out; } }
    au.pkt->data = (uint8_t *)d; au.pkt->size = n;
    if ((r = avcodec_send_packet(au.dec, au.pkt)) < 0) { if (!au.bad++) say("sound: frame not decoded (%d)", r); goto out; }
    while (avcodec_receive_frame(au.dec, au.frame) == 0) {
        AVFrame *f = au.frame; int i, ch = f->channels < 2 ? f->channels : 2;
        for (i = 0; i < f->nb_samples && ch > 0; i++) {
            int16_t *o = au.ring + (au.head % AU_RING) * 2;
            if (f->format == AV_SAMPLE_FMT_FLTP) {
                float l = ((float *)f->extended_data[0])[i], rr = ((float *)f->extended_data[ch - 1])[i];
                o[0] = to_s16(l * au.gain); o[1] = to_s16(rr * au.gain);
            } else if (f->format == AV_SAMPLE_FMT_S16P) {
                o[0] = (int16_t)(((int16_t *)f->extended_data[0])[i] * au.gain);
                o[1] = (int16_t)(((int16_t *)f->extended_data[ch - 1])[i] * au.gain);
            } else if (f->format == AV_SAMPLE_FMT_S16) {
                o[0] = (int16_t)(((int16_t *)f->extended_data[0])[i * f->channels] * au.gain);
                o[1] = (int16_t)(((int16_t *)f->extended_data[0])[i * f->channels + ch - 1] * au.gain);
            } else { o[0] = o[1] = 0; }
            au.head++;
        }
        if (au.head - au.tail > AU_RING) au.tail = au.head - AU_RING;
        av_frame_unref(f);
    }
    pthread_cond_signal(&au.cond);
out:
    pthread_mutex_unlock(&au.lock);
}

/* Ends the sound: the device is closed and the source given back by the thread. */
static void audio_end(void) {
    pthread_mutex_lock(&au.lock);
    au.stop = 1; au.tail = au.head;
    dec_close();
    pthread_cond_signal(&au.cond);
    pthread_mutex_unlock(&au.lock);
}

static void *audio_thread(void *unused) {
    void *pcm = NULL; long idle = 0; int16_t buf[1024 * 2]; long waited = 0;
    (void)unused;
    for (;;) {
        long n;
        pthread_mutex_lock(&au.lock);
        if (!pcm) {   /* wait for enough to start */
            while (!au.stop && au.head - au.tail < AU_START) pthread_cond_wait(&au.cond, &au.lock);
        } else if (!au.stop && au.head == au.tail) {   /* playing, nothing waiting: up to 1.5 s, then close */
            struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
            t.tv_nsec += 100000000L; if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&au.cond, &au.lock, &t);
        }
        if (au.stop) {
            au.stop = 0; au.tail = au.head;
            pthread_mutex_unlock(&au.lock);
            if (pcm) { alsa.close(pcm); pcm = NULL; audio_source(0); say("sound: stopped"); }
            waited = 0;
            continue;
        }
        if (au.head - au.tail > AU_MAX) {   /* behind: catch up with the picture */
            long drop = au.head - au.tail - AU_START;
            au.tail += drop;
            if (pcm) say("sound: %ld ms behind; skipped", drop * 1000 / AU_RATE);
        }
        n = au.head - au.tail;
        if (n > 1024) n = 1024;
        if (n > 0) {
            long i, t = au.tail % AU_RING;
            for (i = 0; i < n; i++) { buf[i * 2] = au.ring[((t + i) % AU_RING) * 2]; buf[i * 2 + 1] = au.ring[((t + i) % AU_RING) * 2 + 1]; }
            if (pcm) au.tail += n;
        }
        pthread_mutex_unlock(&au.lock);
        if (!pcm) {
            int r = alsa.open(&pcm, "default", 0 /* playback */, 1 /* SND_PCM_NONBLOCK */);
            if (r < 0) {
                pcm = NULL;
                if (!waited) say("sound: ALSA default busy (%s); trying every 0.1 s", alsa.strerror(r));
                waited += 100; usleep(100000);
                continue;
            }
            alsa.nonblock(pcm, 0);
            /* S16_LE (2), RW_INTERLEAVED (3), stereo, 44.1 kHz ("default" is a plug device), 0.1 s of buffer. */
            if ((r = alsa.set_params(pcm, 2, 3, 2, AU_RATE, 1, 100000)) < 0) {
                say("sound: ALSA set-up failed (%s): no sound", alsa.strerror(r));
                alsa.close(pcm); pcm = NULL; audio_end(); continue;
            }
            say("sound: playing on ALSA default%s", waited ? " (after it was busy)" : "");
            if (waited) say("sound: waited %ld ms for the device", waited);
            audio_source(1);
            idle = 0;
            continue;
        }
        if (n <= 0) {
            if (++idle >= 15) { say("sound: none for 1.5 s"); audio_end(); }
            continue;
        }
        idle = 0;
        {
            long w = alsa.writei(pcm, buf, (unsigned long)n);
            if (w < 0 && alsa.recover(pcm, (int)w, 1) < 0) {
                say("sound: ALSA write failed (%s)", alsa.strerror((int)w));
                audio_end();
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ UxPlay's callbacks */
static int open_connections;
static volatile int reset_httpd, missed_feedback;

static void video_process(void *cls, raop_ntp_t *ntp, video_decode_struct *v) {
    int sps_len;
    (void)cls; (void)ntp;
    if (v->is_h265 || v->data_len <= 0) return;
    pthread_mutex_lock(&pl.lock);
    if (pl.blocked) goto out;
    sps_len = find_sps(v->data, v->data_len);
    if (sps_len) {
        if (pl.pid && (sps_len != pl.sps_len || memcmp(v->data, pl.sps, (size_t)sps_len)))
            player_stop("new picture size (the phone turned?)");
        if (sps_len <= (int)sizeof pl.sps) { memcpy(pl.sps, v->data, (size_t)sps_len); pl.sps_len = sps_len; }
    }
    if (!pl.pid) {
        if (!sps_len) goto out;            /* a player needs the parameter sets first: wait for them */
        if (player_start()) { pl.blocked = 1; pl.kick = 1; goto out; }
    }
    if (write_all(pl.data, v->data, v->data_len)) {
        say("player %d: stream not taken (%s)", (int)pl.pid, strerror(errno));
        player_stop("stream not taken");
        pl.blocked = 1; pl.kick = 1;       /* the iPhone is told: mirroring stops */
        goto out;
    }
    if (++pl.frames == 1) say("player %d: first frame sent", (int)pl.pid);
out:
    pthread_mutex_unlock(&pl.lock);
}

static void stop_session(const char *why) {
    pthread_mutex_lock(&pl.lock);
    player_stop(why);
    pl.sps_len = 0;
    pthread_mutex_unlock(&pl.lock);
    audio_end();
}

static int video_set_codec_and_size(void *cls, video_codec_t codec, unsigned short ws, unsigned short hs,
                                    unsigned short x, unsigned short y, unsigned short w, unsigned short h) {
    (void)cls;
    say("mirror stream: %s, %ux%u (picture %ux%u at %u,%u)", codec == VIDEO_CODEC_H265 ? "H.265" : "H.264",
        ws, hs, w, h, x, y);
    return codec == VIDEO_CODEC_H264 ? 0 : -1;   /* H.265 is not offered (feature bit 42) and cannot be decoded */
}
static void video_reset(void *cls, reset_type_t type) {
    (void)cls;
    say("mirroring ended (reset type %d)", (int)type);
    stop_session("mirroring ended");
}
static void conn_init(void *cls) {
    (void)cls;
    pthread_mutex_lock(&pl.lock);
    open_connections++;
    pthread_mutex_unlock(&pl.lock);
    say("connections: %d", open_connections);
}
static void conn_destroy(void *cls) {
    (void)cls;
    pthread_mutex_lock(&pl.lock);
    if (open_connections > 0) open_connections--;
    if (!open_connections) { player_stop("iPhone gone"); pl.blocked = 0; pl.kick = 0; pl.sps_len = 0; }
    pthread_mutex_unlock(&pl.lock);
    if (!open_connections) audio_end();
    say("connections: %d", open_connections);
}
static void conn_reset(void *cls, int reason) {
    (void)cls;
    say("connection lost (reason %d)", reason);
    stop_session("connection lost");
    reset_httpd = 1;
}
static void conn_feedback(void *cls) { (void)cls; missed_feedback = 0; }
static void report_client_request(void *cls, char *deviceid, char *model, char *name, bool *admit) {
    (void)cls;
    say("connection request from %s (%s)", name ? name : "?", model ? model : "?");
    (void)deviceid;
    *admit = true;
}
static void video_pause(void *cls) { (void)cls; say("iPhone paused the stream (screen off?)"); }
static void video_resume(void *cls) { (void)cls; say("iPhone resumed the stream"); }
static void video_flush(void *cls) { (void)cls; }
static int sound_ok;   /* libasound loaded and the thread running */
static void audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *a) {
    (void)cls; (void)ntp;
    if (!sound_ok || a->data_len <= 0) return;
    pthread_mutex_lock(&pl.lock);
    if (pl.blocked) { pthread_mutex_unlock(&pl.lock); return; }   /* the speed lock (or an error) stopped this session */
    pthread_mutex_unlock(&pl.lock);
    audio_frame(a->data, a->data_len, a->ct);
}
static void audio_flush(void *cls) {
    (void)cls;
    pthread_mutex_lock(&au.lock); au.tail = au.head; pthread_mutex_unlock(&au.lock);
}
static float volume_db;
static double audio_set_client_volume(void *cls) { (void)cls; return volume_db; }
/* The iPhone's volume: -30 to 0 dB, -144 for mute. The radio's own knob still sets the overall level. */
static void audio_set_volume(void *cls, float v) {
    (void)cls;
    volume_db = v;
    pthread_mutex_lock(&au.lock);
    au.gain = v <= -144.0f ? 0.0f : v >= 0.0f ? 1.0f : v < -30.0f ? 0.0f : powf(10.0f, v / 20.0f);
    pthread_mutex_unlock(&au.lock);
    say("sound: iPhone volume %.1f dB", v);
}
static void audio_get_format(void *cls, unsigned char *ct, unsigned short *spf, bool *screen, bool *media, uint64_t *fmt) {
    static int told;
    (void)cls; (void)spf; (void)media; (void)fmt;
    if (!told++) say("iPhone sound: type %u%s%s", ct ? *ct : 0, screen && *screen ? ", with the screen" : "",
                     sound_ok ? "" : " (not played: no ALSA)");
}
static void audio_set_metadata(void *cls, const void *b, int n) { (void)cls; (void)b; (void)n; }
static void audio_set_coverart(void *cls, const void *b, int n) { (void)cls; (void)b; (void)n; }
static void audio_stop_coverart_rendering(void *cls) { (void)cls; }
static void audio_remote_control_id(void *cls, const char *a, const char *b) { (void)cls; (void)a; (void)b; }
static void audio_set_progress(void *cls, uint32_t *a, uint32_t *b, uint32_t *c) { (void)cls; (void)a; (void)b; (void)c; }
static void mirror_video_running(void *cls, bool on) { (void)cls; say("mirror stream %s", on ? "running" : "stopped"); }
static void display_pin(void *cls, char *pin) { (void)cls; (void)pin; }
static void register_client(void *cls, const char *id, const char *pk, const char *name) { (void)cls; (void)id; (void)pk; (void)name; }
static bool check_register(void *cls, const char *pk) { (void)cls; (void)pk; return true; }
static const char *passwd(void *cls, int *len) { (void)cls; *len = 0; return NULL; }   /* no PIN or password */
static void export_dacp(void *cls, const char *a, const char *b) { (void)cls; (void)a; (void)b; }
static void on_video_play(void *cls, const char *l, const float s) { (void)cls; (void)l; (void)s; }
static void on_video_scrub(void *cls, const float p) { (void)cls; (void)p; }
static void on_video_rate(void *cls, const float r) { (void)cls; (void)r; }
static void on_video_stop(void *cls) { (void)cls; }
static void on_video_acquire_playback_info(void *cls, playback_info_t *p) { (void)cls; (void)p; }
static float on_video_playlist_remove(void *cls) { (void)cls; return 0.0f; }
static void get_custom_profile(void *cls, const char **p) { (void)cls; *p = NULL; }

/* ------------------------------------------------------------------ start-up */
/* The receiver's own id, which the iPhone remembers it by: made from the dongle's MAC, with the locally administered
 * bit set and the last byte changed, so it is never the MAC (and never carplayservice's own AirPlay id). Fixed
 * otherwise, so it stays the same across starts. */
static void make_hw_addr(unsigned char hw[6], char *str, size_t max) {
    const char *ifc = getenv("WCP_MIRROR_IF"); char path[128], line[64]; FILE *f; unsigned v[6]; int i, ok = 0;
    if (!ifc || !*ifc) ifc = getenv("WCP_IFACE");
    if (!ifc || !*ifc) ifc = "wlan1";
    snprintf(path, sizeof path, "/sys/class/net/%s/address", ifc);
    if ((f = fopen(path, "r"))) {
        if (fgets(line, sizeof line, f) && sscanf(line, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) ok = 1;
        fclose(f);
    }
    if (!ok) { static const unsigned d[6] = { 0x02, 0x52, 0x43, 0x33, 0x33, 0x30 }; memcpy(v, d, sizeof v); say("no MAC from %s: a fixed id", path); }
    for (i = 0; i < 6; i++) hw[i] = (unsigned char)v[i];
    if (ok) { hw[0] = (unsigned char)((hw[0] | 0x02) & 0xfe); hw[5] ^= 0x4d; }
    snprintf(str, max, "%02X:%02X:%02X:%02X:%02X:%02X", hw[0], hw[1], hw[2], hw[3], hw[4], hw[5]);
}

static volatile int stop_now;
static void on_signal(int sig) { (void)sig; stop_now = 1; }

int main(void) {
    raop_callbacks_t cbs; raop_t *raop; dnssd_t *dnssd; int err, i, w = 800, h = 480, fps = 30;
    unsigned char hw[6]; char hw_str[24], name[128], keyfile[256];
    unsigned short tcp[3] = { 0, 0, 0 }, udp[3] = { 0, 0, 0 }, port;
    const char *e; long ticks = 0;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGHUP, on_signal);
    debug = (e = getenv("WCP_MIRROR_DEBUG")) && !strcmp(e, "1");
    if ((e = getenv("WCP_MIRROR_NAME")) && *e) snprintf(name, sizeof name, "%s", e);
    else snprintf(name, sizeof name, "%s Mirror", (e = getenv("WCP_NAME")) && *e ? e : "RCD330");
    if ((e = getenv("WCP_MIRROR_SIZE")) && sscanf(e, "%dx%d", &w, &h) != 2) { w = 800; h = 480; }
    if (w < 320 || w > 1920 || h < 240 || h > 1920) { say("WCP_MIRROR_SIZE %dx%d out of range: 800x480", w, h); w = 800; h = 480; }
    if ((e = getenv("WCP_MIRROR_FPS")) && (fps = atoi(e)) < 1) fps = 30;
    if (fps > 60) fps = 60;
    snprintf(keyfile, sizeof keyfile, "%s", (e = getenv("WCP_MIRROR_KEY")) && *e ? e : "/storage/data/wcp/mirror-key.pem");
    make_hw_addr(hw, hw_str, sizeof hw_str);
    say("starting: \"%s\", id %s, %dx%d at %d fps, player %s", name, hw_str, w, h, fps, player_bin());

    if (!alsa_load()) {
        pthread_t t;
        if (!pthread_create(&t, NULL, audio_thread, NULL)) { pthread_detach(t); sound_ok = 1; }
    }
    ntp_global_init();
    dnssd = dnssd_init(name, (int)strlen(name), (const char *)hw, 6, 0, &err);
    if (err || !dnssd) { say("Bonjour (libdns_sd.so) not available: error %d", err); return 1; }
    dnssd_set_airplay_features(dnssd, 0, 0);    /* no AirPlay video (URLs): CarPlay's receiver does that */
    dnssd_set_airplay_features(dnssd, 4, 0);    /* no HLS */
    dnssd_set_airplay_features(dnssd, 27, 0);   /* AirPlay 2 pairing, as UxPlay's default */
    dnssd_set_airplay_features(dnssd, 42, 0);   /* no H.265: the radio has no decoder for it */

    memset(&cbs, 0, sizeof cbs);
    cbs.conn_init = conn_init; cbs.conn_destroy = conn_destroy; cbs.conn_reset = conn_reset; cbs.conn_feedback = conn_feedback;
    cbs.audio_process = audio_process; cbs.video_process = video_process; cbs.audio_flush = audio_flush; cbs.video_flush = video_flush;
    cbs.video_pause = video_pause; cbs.video_resume = video_resume;
    cbs.audio_set_client_volume = audio_set_client_volume; cbs.audio_set_volume = audio_set_volume;
    cbs.audio_get_format = audio_get_format; cbs.audio_set_metadata = audio_set_metadata;
    cbs.audio_set_coverart = audio_set_coverart; cbs.audio_stop_coverart_rendering = audio_stop_coverart_rendering;
    cbs.audio_remote_control_id = audio_remote_control_id; cbs.audio_set_progress = audio_set_progress;
    cbs.mirror_video_running = mirror_video_running;
    cbs.report_client_request = report_client_request; cbs.display_pin = display_pin;
    cbs.register_client = register_client; cbs.check_register = check_register; cbs.passwd = passwd;
    cbs.export_dacp = export_dacp; cbs.video_reset = video_reset; cbs.video_set_codec_and_size = video_set_codec_and_size;
    cbs.get_custom_profile = get_custom_profile;
    cbs.on_video_play = on_video_play; cbs.on_video_scrub = on_video_scrub; cbs.on_video_rate = on_video_rate;
    cbs.on_video_stop = on_video_stop; cbs.on_video_acquire_playback_info = on_video_acquire_playback_info;
    cbs.on_video_playlist_remove = on_video_playlist_remove;

    if (!(raop = raop_init(&cbs))) { say("receiver not set up"); return 1; }
    raop_set_log_callback(raop, lib_log, NULL);
    raop_set_log_level(raop, debug ? LOGGER_DEBUG : LOGGER_INFO);
    if (raop_init2(raop, 1 /* a new iPhone takes over */, hw_str, keyfile)) { say("receiver not set up (key %s)", keyfile); return 1; }
    raop_set_plist(raop, "width", w);
    raop_set_plist(raop, "height", h);
    raop_set_plist(raop, "refreshRate", 60);
    raop_set_plist(raop, "maxFPS", fps);
    /* Every port chosen by the system: 7000, AirPlay's usual, may be carplayservice's. They are in the adverts. */
    raop_set_tcp_ports(raop, tcp);
    raop_set_udp_ports(raop, udp);
    port = raop_get_port(raop);
    if (raop_start_httpd(raop, &port) < 0) { say("could not listen"); return 1; }
    raop_set_port(raop, port);
    raop_set_dnssd(raop, dnssd);
    if ((err = dnssd_register_raop(dnssd, port))) say("Bonjour: RAOP advert failed (%d)", err);
    if ((err = dnssd_register_airplay(dnssd, port))) { say("Bonjour: AirPlay advert failed (%d)", err); return 1; }
    say("listening on port %u; advertised as \"%s\"", port, name);

    while (!stop_now) {
        struct pollfd pf[2]; int nf = 0, svc[2], fd, kick = 0, st;
        for (i = 0; i < 2; i++) {
            int s = i ? DNSSD_SERVICE_AIRPLAY : DNSSD_SERVICE_RAOP;
            if ((fd = dnssd_get_service_fd(dnssd, s)) >= 0) { pf[nf].fd = fd; pf[nf].events = POLLIN; pf[nf].revents = 0; svc[nf++] = s; }
        }
        if (poll(pf, (nfds_t)nf, 200) > 0)
            for (i = 0; i < nf; i++)
                if (pf[i].revents & (POLLIN | POLLHUP | POLLERR)) dnssd_process_service(dnssd, svc[i]);
        /* The player ending by itself: the speed lock, or an error. Nothing more is shown in this session. */
        pthread_mutex_lock(&pl.lock);
        if (pl.pid && waitpid(pl.pid, &st, WNOHANG) == pl.pid) {
            say("player %d ended by itself (%s %d); mirroring stopped", (int)pl.pid,
                WIFSIGNALED(st) ? "signal" : "status", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
            pl.pid = 0;
            if (pl.cmd >= 0) { close(pl.cmd); pl.cmd = -1; }
            if (pl.data >= 0) { close(pl.data); pl.data = -1; }
            pl.blocked = 1; pl.kick = 1;
        }
        if (pl.kick) { pl.kick = 0; kick = 1; }
        pthread_mutex_unlock(&pl.lock);
        if (kick) { say("disconnecting the iPhone"); raop_remove_known_connections(raop); }
        /* The iPhone asks for feedback every 2 s while connected; 15 s without it: gone. */
        if (++ticks % 5 == 0) {
            if (open_connections && ++missed_feedback > 15) {
                say("no word from the iPhone for 15 s: dropping it");
                stop_session("iPhone silent"); missed_feedback = 0; reset_httpd = 1;
            } else if (!open_connections) missed_feedback = 0;
        }
        if (reset_httpd) {
            reset_httpd = 0;
            raop_stop_httpd(raop);
            raop_remove_known_connections(raop);
            port = raop_get_port(raop);
            if (raop_start_httpd(raop, &port) < 0) { say("could not listen again"); break; }
            raop_set_port(raop, port);
            say("listening again on port %u", port);
        }
    }
    say("stopping");
    stop_session("receiver stopping");
    raop_stop_httpd(raop);
    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    raop_destroy(raop);
    dnssd_destroy(dnssd);
    return 0;
}
