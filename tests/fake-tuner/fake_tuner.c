/*
 * libwcp-fake-tuner.so - emulator test only (emulator/radio-test.sh); never part of the payload (tests/test_package.py
 * fails if it is). The Docker emulator has no tuner and no RDS, so this stands in for the tuner service inside the
 * radio app. The stock radio code (CRadioDataMgr, CRadioMainDlg::UpdateMainFreq, UpdatePsName, UpdateFMPreset ...)
 * runs exactly as in the car; only what the tuner answers is made up (docs/radio-stations.md).
 *
 * It replaces SVPTunerService_Client::GetPsName and ::Play (libtuner.so, vtable filled by symbol) and calls the
 * client's own OnFrequencyChanged / OnPsNameChanged, which pass the news to the app's listeners as the RCF callbacks
 * from tunerservice do.
 *
 * Loaded into any other program (dra7 emulator: preloaded into every app), it only passes each call on to libtuner.
 *
 * Driven by /tmp/run/wcp/fake-tuner, read whenever it changes. One station per line; the first line is tuned at
 * once, the rest only answer a Play (a preset tap) on their frequency:
 *   fm 99.7 BBC R1                       PS "BBC R1" one second after tuning
 *   fm 101.0 rotate NOW ON|SCOTT|MILLS   a PS that changes every 2 seconds
 *   fm 88.1                              no RDS
 *   fm 90.0 HANG                         the radio's UI thread is held for 45 s in GetPsName (hang watchdog test)
 *   am 1215
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAKE_FILE "/tmp/run/wcp/fake-tuner"
#define MAX_ST 32

struct fst { int band, freq, nps; char ps[4][9]; };
static struct fst table[MAX_ST];
static int ntable;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int cur_band = -1, cur_freq, cur_idx = -1, ps_on, ps_k; /* under lock */
static unsigned tune_gen;
static int in_radio; /* set once, in the constructor: everything here is the radio app's only */
#define REAL(var, name) do { if (!var) var = dlsym(RTLD_NEXT, name); } while (0)
#define PSNAME_SYM "_ZN22SVPTunerService_Client9GetPsNameERSt6vectorIhSaIhEE"
#define SEEK_SYM "_ZN22SVPTunerService_Client4SeekEN8SVPTuner6SeekOpE"

static void flog(const char *m, int a, int b) { fprintf(stderr, "[fake-tuner] %s %d %d\n", m, a, b); }

static void *client(void) {
    void *(*get)(void) = dlsym(RTLD_DEFAULT, "_Z19SVP_GetTunerServicev");
    return get ? get() : NULL;
}
static void fire_freq(int band, int freq) {
    void (*f)(void *, int, unsigned short) = dlsym(RTLD_DEFAULT, "_ZN22SVPTunerService_Client18OnFrequencyChangedEN8SVPTuner6BandIDEt");
    void *c = client();
    if (f && c) f(c, band, (unsigned short)freq);
}
static void fire_ps(int band) {
    void (*f)(void *, int) = dlsym(RTLD_DEFAULT, "_ZN22SVPTunerService_Client15OnPsNameChangedEN8SVPTuner6BandIDE");
    void *c = client();
    if (f && c) f(c, band);
}

static int find_st(int band, int freq) {
    int i;
    for (i = 0; i < ntable; i++) if (table[i].band == band && table[i].freq == freq) return i;
    return -1;
}

/* After a tune: the PS a second later (as RDS takes a moment), then every 2 s for a rotating one. */
static void *ps_thread(void *arg) {
    unsigned gen = (unsigned)(uintptr_t)arg; int band, n;
    sleep(1);
    for (;;) {
        pthread_mutex_lock(&lock);
        if (gen != tune_gen) { pthread_mutex_unlock(&lock); return NULL; }
        band = cur_band; n = cur_idx >= 0 ? table[cur_idx].nps : 0;
        ps_on = n > 0;
        pthread_mutex_unlock(&lock);
        if (n == 0 || band != 1) return NULL;
        fire_ps(band);
        if (n == 1) return NULL;
        sleep(2);
        pthread_mutex_lock(&lock); ps_k++; pthread_mutex_unlock(&lock);
    }
}

static void tuned(int band, int freq) {
    pthread_t t; unsigned gen;
    pthread_mutex_lock(&lock);
    cur_band = band; cur_freq = freq; cur_idx = find_st(band, freq); ps_on = 0; ps_k = 0;
    gen = ++tune_gen;
    pthread_mutex_unlock(&lock);
    flog("tuned", band, freq);
    if (pthread_create(&t, NULL, ps_thread, (void *)(uintptr_t)gen) == 0) pthread_detach(t);
}

/* void SVPTunerService_Client::GetPsName(std::vector<unsigned char>&): 8 characters, space padded. */
void _ZN22SVPTunerService_Client9GetPsNameERSt6vectorIhSaIhEE(void *self, void *vec) {
    void *(*op_new)(size_t) = dlsym(RTLD_DEFAULT, "_Znwj");
    unsigned char **v = vec; char ps[9] = "        ";
    static void (*real)(void *, void *);
    if (!in_radio) { REAL(real, PSNAME_SYM); if (real) real(self, vec); return; }
    pthread_mutex_lock(&lock);
    if (ps_on && cur_idx >= 0) {
        const struct fst *s = &table[cur_idx];
        const char *p = s->ps[ps_k % s->nps];
        memcpy(ps, p, strlen(p));
    }
    pthread_mutex_unlock(&lock);
    if (!strncmp(ps, "HANG", 4)) { fprintf(stderr, "[fake-tuner] holding the UI thread for 45 s\n"); sleep(45); }
    if (!op_new || !v) return;
    if (!v[0]) { v[0] = op_new(8); v[2] = v[0] + 8; }
    memcpy(v[0], ps, 8);
    v[1] = v[0] + 8;
}

/* int SVPTunerService_Client::Play(SVPTuner::BandID, unsigned short): what a preset tap or a tune asks for. */
int _ZN22SVPTunerService_Client4PlayEN8SVPTuner6BandIDEt(void *self, int band, unsigned short freq) {
    static int (*real)(void *, int, unsigned short);
    int r;
    if (!real) real = dlsym(RTLD_NEXT, "_ZN22SVPTunerService_Client4PlayEN8SVPTuner6BandIDEt");
    r = real ? real(self, band, freq) : 0;
    if (!in_radio) return r;
    fire_freq(band, freq);
    tuned(band, freq);
    return r;
}

/* int SVPTunerService_Client::Seek(SVPTuner::SeekOp): the < > buttons (CRadioMainDlg::OnEvent 0x18/0x19). > sends op 0
 * (seen in the emulator): the next station up the band the fake knows, else down; round the end, as a seek finds the
 * next station that can be heard. */
int _ZN22SVPTunerService_Client4SeekEN8SVPTuner6SeekOpE(void *self, int op) {
    int i, best = -1, band, freq;
    static int (*real)(void *, int);
    if (!in_radio) { REAL(real, SEEK_SYM); return real ? real(self, op) : 0; }
    op = !op; /* 1: up */
    pthread_mutex_lock(&lock);
    band = cur_band; freq = cur_freq;
    for (i = 0; i < ntable; i++) {
        const struct fst *s = &table[i];
        if (s->band != band || s->freq == freq) continue;
        if (best < 0) { best = i; continue; }
        if (op ? ((s->freq > freq) == (table[best].freq > freq) ? s->freq < table[best].freq : s->freq > freq)
               : ((s->freq < freq) == (table[best].freq < freq) ? s->freq > table[best].freq : s->freq < freq))
            best = i;
    }
    if (best >= 0) freq = table[best].freq;
    pthread_mutex_unlock(&lock);
    flog("seek", op, freq);
    if (best >= 0) { fire_freq(band, freq); tuned(band, freq); }
    return 0;
}

static void parse(char *buf, int *first_band, int *first_freq) {
    char *line = strtok(buf, "\n");
    ntable = 0; *first_band = -1;
    for (; line && ntable < MAX_ST; line = strtok(NULL, "\n")) {
        struct fst s; char b[4], f[16], *rest; int n = 0; float mhz;
        memset(&s, 0, sizeof s);
        if (sscanf(line, "%3s %15s %n", b, f, &n) < 2) continue;
        s.band = !strcmp(b, "fm") ? 1 : 0;
        mhz = strtof(f, NULL);
        s.freq = s.band ? (int)(mhz * 100 + 0.5f) : (int)mhz;
        rest = line + n;
        if (!strncmp(rest, "rotate ", 7)) {
            char *p = rest + 7, *bar;
            while (p && s.nps < 4) {
                bar = strchr(p, '|');
                if (bar) *bar = 0;
                snprintf(s.ps[s.nps++], 9, "%s", p);
                p = bar ? bar + 1 : NULL;
            }
        } else if (*rest) { snprintf(s.ps[0], 9, "%s", rest); s.nps = 1; }
        if (*first_band < 0) { *first_band = s.band; *first_freq = s.freq; }
        table[ntable++] = s;
    }
}

static void *watch(void *arg) {
    char seen[2048] = "", buf[2048]; (void)arg;
    sleep(15); /* the app's own start-up first */
    for (;;) {
        FILE *f = fopen(FAKE_FILE, "r"); size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
        if (f) fclose(f);
        buf[n] = 0;
        if (n && strcmp(buf, seen)) {
            int band, freq; char copy[2048];
            memcpy(seen, buf, n + 1); memcpy(copy, buf, n + 1);
            pthread_mutex_lock(&lock); parse(copy, &band, &freq); pthread_mutex_unlock(&lock);
            if (band >= 0) { fire_freq(band, freq); tuned(band, freq); }
        }
        usleep(500000);
    }
    return NULL;
}

__attribute__((constructor)) static void init(void) {
    pthread_t t; char exe[256]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    if (!strstr(exe, "sv.g5.mib2.radio/bin/radio")) return;
    in_radio = 1;
    fprintf(stderr, "[fake-tuner] loaded in %s; reading %s\n", exe, FAKE_FILE);
    if (pthread_create(&t, NULL, watch, NULL) == 0) pthread_detach(t);
}
