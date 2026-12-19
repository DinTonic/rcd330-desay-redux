/*
 * libwcp-radio.so - helper for the stock SW0317 radio app (sv.g5.mib2.radio, bin/radio, md5
 * 15665501b78578a0569665935d24edbe). Findings and addresses: docs/radio-stations.md.
 *
 * Loaded by the radio program itself, not LD_PRELOAD: wcp-init's RAM copy of the program names this library in
 * place of its first needed one, libGeneralCtrls-kanzi.so, which this library needs in turn. So it comes first in
 * the symbol search, as a preload would, and the program keeps its stock path, which appmgr's stop (pidof
 * /storage/app/sv.g5.mib2.radio/bin/radio) needs. Without a wrapper, this library does the start-up fallbacks:
 * with wcp-off, radio-off or WCP_MAX_FAILS starts in a row whose UI never ran, every function here only passes
 * the call on (stock behaviour) for this start.
 *
 * The China-market RCD330 shows FM stations by frequency, with the 8-character RDS name (PS) small underneath,
 * and its preset tiles show only frequencies. A station list on the SD card (radio/fm/stations.txt and
 * radio/am/stations.txt) gives each station a full name, a short tile name and a logo (radio/<band>/logos/).
 *
 * 1. Header. CRadioMainDlg keeps three ISkStaticTextCtrl: Text_Band ("99.7"), Text_Unit ("MHz") and Text_PS_Name
 *    ("BBC R1"). It sets them through vtable slots that libGeneralCtrls-kanzi fills by symbol
 *    (SkStaticTextCtrlBaseRef::SetText thunks), so defining those symbols here sees every text set. For a known
 *    station the big line becomes its name, the unit is emptied and the small line gets "99.7 MHz". A station not
 *    in the list but sending a PS gets the PS on the big line. Anything else is left as the stock app set it.
 * 2. Preset tiles. CRadioMainDlg::UpdateFMPreset/UpdateAMPreset fill a PresetListDataExchanger per preset and call
 *    SkObjectGeneratorItemDataExchanger::Update() (imported, so replaced here). The frequency text is swapped for
 *    the tile name, the unit emptied, before the stock code passes them on to the tile (Text_2, Text_3). The
 *    name's text block is then centred in the tile (scan_tiles), where the stock layout keeps it left of the middle.
 * 3. Logos. The tile's Text_2 is set through SkObjectNodePrivate::SetPropertyValue (vtable, filled by symbol).
 *    That gives the tile's node; a plane from the radio's own Btn_Back_Prefab is added to it once and its texture
 *    set to the station's logo, loaded once per file from the card. With the card out the logos are hidden.
 * 4. The RDS text line. The stock app gets only the station's 8-character RDS name; a program that decodes RDS
 *    itself (wcp-car) writes the station's RadioText to a small file (rds_line.h). A line of the app's own text
 *    prefab (Text_Content), added once per main dialog next to Text_PS_Name and one line under it, shows it on FM
 *    while a PS is shown. It is redrawn on the UI thread when the header changes (apply_header) and when the file
 *    changes (a watcher posts WCP_RDS). WCP_RDS_LINE=0 in the settings files leaves it out.
 *
 * The card is only read: two text files and PNGs, all size-capped, logo names without '/' and nothing run.
 * Nothing in the radio's code or memory is written except the exchanger's own strings through std::string.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <signal.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <glob.h>
#include <unistd.h>
#include "stations.h"
#include "rds_line.h"

#define LOG_PATH "/storage/data/wcp/radio.log"     /* capped by wcp-init */
#define FAILS_PATH "/storage/data/wcp/radio-fails" /* starts whose UI never ran, in a row */
#define OFF_PATH "/storage/data/wcp/radio-off"     /* a wcp-radio-off card */
#define WCP_OFF_PATH "/storage/data/wcp/wcp-off"   /* a wcp-off card */
#define WCP_MAX_FAILS 3                            /* as WCP_MAX_BOOT_FAILS */
#define CACHE_DIR "/storage/data/wcp"              /* radio-fm.txt, radio-am.txt: names kept from the last card */
#define WCP_LOGOS 0x5711                           /* our event: put logos on the tiles (UI thread) */
#define WCP_RELOAD 0x5712                          /* our event: the station list changed */
#define WCP_BEAT 0x5713                            /* our event: the UI thread is alive (hang watchdog) */
#define WCP_RDS 0x5714                             /* our event: the RDS file changed */
#define HANG_SECS 30                               /* a beat not handled for this long: the UI thread is stuck */
#define MAX_TILES 64 /* exchangers: the main strip (15) and the store/delete preset dialogs */
#define MAX_TEX 64
#define LOGO_MAX_BYTES (512 * 1024)
#define PREFAB_LOGO "kzb://VW_MP2017/Prefabs/Btn_Back_Prefab"
/* The stored state's button in a tile: the tile is a switch of "0" (empty) and "1" (stored) and draws only the
 * active one, so a node of ours must be inside "1" to be seen (an extra child of the tile itself is never drawn). */
#define TILE_BTN "1/Btn"
#define TILE_TEXT "1/Btn/CellX3Text_Node/Text_Band"
#define TILE_TEXT_STOCK 1.5f
#define TILE_TEXT_WIDE 2.6f

/* Interface slots (byte offsets into the vtable), from SkObjectNodePrivate (libUICore-kanzi). */
#define N_ADD_CHILD 0x44
#define N_SHOW 0x5c
#define N_IS_NULL 0x40
#define N_GET_PARENT 0x64
#define N_KZU 0x50 /* SkObjectNodePrivate's KzuObjectNode* */
#define VF(o, off) (((void **)*(void **)(o))[(off) / 4])

static FILE *log_file;
static void wlog(const char *fmt, ...) {
    char m[400]; va_list ap; struct timespec t;
    va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    fprintf(stderr, "[wcp-radio] %s\n", m);
    if (log_file) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        fprintf(log_file, "[%ld.%02ld] [wcp-radio] %s\n", (long)t.tv_sec, t.tv_nsec / 10000000L, m);
    }
}

static void *sym(const char *n) { return dlsym(RTLD_DEFAULT, n); }
static int enabled; /* set by init(); 0: every hook only passes the call on */

/* ---- the station lists: from the card when one is in, else the copy wcp-init kept ---- */

/* As wcp-init's MEDIA. SW0317's mount.sh puts the first partition of a card or stick with several in a folder of
 * its own (sdcard0/p1, usbstorage1/p1; SW0318 had sdcard0p1, usbstorage1p1). */
static const char *const media[] = {
    "/media/sdcard0", "/media/sdcard0/p1", "/media/sdcard1", "/media/hub_sdcard0", "/media/hub_sdcard1",
    "/media/usbstorage0", "/media/usbstorage1", "/media/usbstorage1/p1", "/media/usbstorage2", "/media/usbstorage2/p1",
    "/media/hub_usbstorage0", "/media/hub_usbstorage1", "/media/hub_usbstorage2",
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct station_list lists[2];   /* [BAND_AM], [BAND_FM]; under lock */
static char card[64];                  /* the card the lists came from, "" if from the kept copy */
static unsigned generation;            /* bumped on every change of the lists or the card */

static int read_file(const char *path, char *buf, size_t cap) {
    struct stat st; FILE *f; size_t n;
    if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size >= cap) return -1;
    if (!(f = fopen(path, "r"))) return -1;
    n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    return 0;
}

/* The card's list kept on /storage (text only, at most STATIONS_MAX_FILE), so names stay with the card out. An
 * empty `text` (the card has no list for that band) removes the kept one. */
static void keep_copy(const char *band, const char *text) {
    char path[96], tmp[100], old[STATIONS_MAX_FILE]; size_t n = strlen(text); FILE *f;
    snprintf(path, sizeof path, CACHE_DIR "/radio-%s.txt", band);
    if (!n) { unlink(path); return; }
    if (!read_file(path, old, sizeof old) && !strcmp(old, text)) return;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "w"))) return;
    if (fwrite(text, 1, n, f) != n) { fclose(f); unlink(tmp); return; }
    fflush(f); fsync(fileno(f)); fclose(f);
    if (rename(tmp, path)) unlink(tmp);
    else wlog("kept a copy of the %s list in %s", band, path);
}

/* One pass: which card has radio/, and both lists from it (or from the kept copy). Returns 1 if anything changed. */
static int load_lists(void) {
    static char sig_before[256];
    char path[128], sig[256] = "", buf[STATIONS_MAX_FILE], found[64] = "";
    struct station_list l[2]; struct stat st; size_t i; int b;
    for (i = 0; i < sizeof media / sizeof media[0] && !found[0]; i++) {
        snprintf(path, sizeof path, "%s/radio", media[i]);
        if (!stat(path, &st) && S_ISDIR(st.st_mode)) snprintf(found, sizeof found, "%s", media[i]);
    }
    for (b = 0; b < 2; b++) {
        const char *band = b == BAND_FM ? "fm" : "am";
        if (found[0]) snprintf(path, sizeof path, "%s/radio/%s/stations.txt", found, band);
        else snprintf(path, sizeof path, CACHE_DIR "/radio-%s.txt", band);
        if (!stat(path, &st)) {
            size_t n = strlen(sig);
            snprintf(sig + n, sizeof sig - n, "%s:%ld:%ld;", path, (long)st.st_size, (long)st.st_mtime);
        }
    }
    if (!strcmp(sig, sig_before) && !strcmp(found, card)) return 0;
    snprintf(sig_before, sizeof sig_before, "%s", sig);
    for (b = 0; b < 2; b++) {
        const char *band = b == BAND_FM ? "fm" : "am";
        if (found[0]) snprintf(path, sizeof path, "%s/radio/%s/stations.txt", found, band);
        else snprintf(path, sizeof path, CACHE_DIR "/radio-%s.txt", band);
        memset(&l[b], 0, sizeof l[b]);
        if (!read_file(path, buf, sizeof buf)) stations_parse(buf, b, &l[b]);
        else buf[0] = 0;
        if (l[b].bad) wlog("%s: %d line(s) ignored (see docs/radio-stations.md for the format)", path, l[b].bad);
        if (found[0]) keep_copy(band, buf);
    }
    pthread_mutex_lock(&lock);
    lists[0] = l[0]; lists[1] = l[1];
    snprintf(card, sizeof card, "%s", found);
    generation++;
    pthread_mutex_unlock(&lock);
    wlog("stations: %d FM, %d AM from %s", l[BAND_FM].n, l[BAND_AM].n, found[0] ? found : "the kept copy (no card)");
    return 1;
}

/* Stations found by their RDS name on a frequency the list does not give (a "*" line, or a station heard on
 * another of its frequencies), remembered so a preset tile, which knows only its frequency, and the header before
 * the RDS name comes can name it too. Kept in /storage/data/wcp/radio-learned.txt ("fm 9840 BBC R1"). */
#define LEARNED_PATH CACHE_DIR "/radio-learned.txt"
#define MAX_LEARNED 64
static struct { int band, freq; char rds[STATION_RDS]; } learned[MAX_LEARNED]; /* under lock */
static int nlearned;

static void save_learned(void) { /* with lock held */
    char tmp[] = LEARNED_PATH ".tmp"; FILE *f = fopen(tmp, "w"); int i;
    if (!f) return;
    for (i = 0; i < nlearned; i++) fprintf(f, "%s %d %s\n", learned[i].band == BAND_FM ? "fm" : "am", learned[i].freq, learned[i].rds);
    fflush(f); fsync(fileno(f)); fclose(f);
    if (rename(tmp, LEARNED_PATH)) unlink(tmp);
}
static void load_learned(void) {
    char line[64], b[4], rds[STATION_RDS]; int freq; FILE *f = fopen(LEARNED_PATH, "r");
    if (!f) return;
    pthread_mutex_lock(&lock);
    while (nlearned < MAX_LEARNED && fgets(line, sizeof line, f))
        if (sscanf(line, "%3s %d %8[^\n]", b, &freq, rds) == 3 && freq > 0 && freq < 30000) {
            learned[nlearned].band = !strcmp(b, "fm") ? BAND_FM : BAND_AM;
            learned[nlearned].freq = freq;
            snprintf(learned[nlearned].rds, sizeof learned[nlearned].rds, "%s", rds);
            nlearned++;
        }
    pthread_mutex_unlock(&lock);
    fclose(f);
}
/* Returns 1 if this is new (the tiles may need it). */
static int learn(int band, int freq, const char *rds) {
    int i, changed = 1;
    pthread_mutex_lock(&lock);
    for (i = 0; i < nlearned; i++)
        if (learned[i].band == band && learned[i].freq == freq) break;
    if (i < nlearned && !strcmp(learned[i].rds, rds)) changed = 0;
    else {
        if (i == nlearned) {
            if (nlearned == MAX_LEARNED) { memmove(learned, learned + 1, sizeof learned[0] * --nlearned); }
            i = nlearned++;
        }
        learned[i].band = band; learned[i].freq = freq;
        snprintf(learned[i].rds, sizeof learned[i].rds, "%s", rds);
        save_learned();
    }
    pthread_mutex_unlock(&lock);
    if (changed) wlog("learned: %s %d is %s", band == BAND_FM ? "FM" : "AM", freq, rds);
    return changed;
}

/* A copy of the station for (band, freq, ps), under lock. 0 if none. */
static int find_station(int band, int freq, const char *ps, struct station *out) {
    const struct station *s;
    pthread_mutex_lock(&lock);
    s = stations_lookup(&lists[band], freq, ps);
    if (s) *out = *s;
    pthread_mutex_unlock(&lock);
    return s != NULL;
}

/* The station for (band, freq, ps): the list by frequency or RDS name, else by what was learned on freq. */
static int station_for(int band, int freq, const char *ps, struct station *out) {
    char rds[STATION_RDS] = ""; int i;
    if (find_station(band, freq, ps, out)) return 1;
    pthread_mutex_lock(&lock);
    for (i = 0; i < nlearned; i++)
        if (learned[i].band == band && learned[i].freq == freq) { snprintf(rds, sizeof rds, "%s", learned[i].rds); break; }
    pthread_mutex_unlock(&lock);
    return rds[0] && find_station(band, 0, rds, out);
}

static void post(unsigned id);

/* ---- 1. the header ---- */

static void *dlg;                                  /* CRadioMainDlg, while it exists */
static void *ctl_band, *ctl_unit, *ctl_ps;         /* its ISkStaticTextCtrl (dlg + 0x4c, 0x54, 0x5c) */
static void *list_node;                            /* Allobject/TrajectoryList_Band */
static void *node_band, *node_unit, *node_ps;      /* the header's three text nodes */
static char st_freq[16], st_unit[16], st_ps[16];   /* what the stock app last set */
static int st_band = -1;                           /* from the frequency text: '.' FM, else AM */

typedef void (*set_c_fn)(void *, const char *, int);
typedef void (*set_s_fn)(void *, const void *, int);
#define SET_C "_ZThn96_N23SkStaticTextCtrlBaseRef7SetTextEPKc17SkPropertySetMode"
#define SET_S "_ZThn96_N23SkStaticTextCtrlBaseRef7SetTextERKSs17SkPropertySetMode"
static set_c_fn real_set_c;
static set_s_fn real_set_s;
static int applying;

static void trim_copy(char *dst, size_t n, const char *src) {
    size_t len;
    while (*src == ' ') src++;
    snprintf(dst, n, "%s", src);
    len = strlen(dst);
    while (len && (dst[len - 1] == ' ' || dst[len - 1] == '\r' || dst[len - 1] == '\n')) dst[--len] = 0;
}

/* SkPropertySetMode (SkObjectNodePrivate::SetPropertyValue, libUICore-kanzi): 0 the app's default, which in the radio
 * app queues the change until the next update; 1 into the Kanzi node at once; 2 queued. The header's width and
 * position are set on the node at once (header_layout), so its texts must be too: queued, they showed a frame late,
 * the new name in the old frequency layout or the other way round (seen in the car when seeking). */
#define SET_NOW 1
static void put(void *ctl, const char *text) { if (ctl && real_set_c) real_set_c(ctl, text, SET_NOW); }

/* U+F800 + c (UTF-8 EF A0..A1 xx), as ConvertToUTF8str writes the frequency, back to ASCII. 0 if s is not such text. */
static int from_private(const char *s, char *out, size_t n) {
    const unsigned char *p = (const unsigned char *)s; size_t k = 0;
    if (!p || !*p) return 0;
    while (*p) {
        unsigned cp;
        if (p[0] != 0xef || (p[1] & 0xfe) != 0xa0 || (p[2] & 0xc0) != 0x80) return 0;
        cp = ((p[1] & 0x3f) << 6) | (p[2] & 0x3f); /* low 12 bits of U+F8xx */
        if (cp < 0x800 + 0x20 || cp > 0x800 + 0x7e || k + 1 >= n) return 0;
        out[k++] = (char)(cp - 0x800);
        p += 3;
    }
    out[k] = 0;
    return 1;
}
/* And the other way, for the big line's frequency when shown as stock. */
static void to_private(const char *s, char *out, size_t n) {
    size_t k = 0;
    for (; *s && k + 4 <= n; s++) {
        unsigned cp = 0xf800 + (unsigned char)*s;
        out[k++] = (char)(0xe0 | (cp >> 12)); out[k++] = (char)(0x80 | ((cp >> 6) & 0x3f)); out[k++] = (char)(0x80 | (cp & 0x3f));
    }
    out[k] = 0;
}

/* The big line's text block: the stock one (4.5 units, right-aligned against "MHz", at x -1.76) for a frequency;
 * the width between the < and > buttons, centred, for a name. 1 unit = 38.7 px. */
#define NAME_WIDTH 15.5f
#define ALIGN_RIGHT 1
#define ALIGN_CENTER 2
static void *ptype_global(const char *name);
static void *kzu(void *n);
static int hl_saved, hl_now = -1, hl_align_due; static float hl_w0, hl_m0[16]; /* per dialog */
static void header_layout(int wide) {
    int (*set_int)(void *, void *, int) = sym("kzuObjectNodeSetIntProperty");
    void *ha = ptype_global("KZU_PROPERTY_TYPE_TEXT__HORIZONTAL_ALIGNMENT");
    int (*get_float)(void *, void *, float *) = sym("kzuObjectNodeGetFloatProperty");
    int (*set_float)(void *, void *, float) = sym("kzuObjectNodeSetFloatProperty");
    void (*get_m)(float *, void *) = sym("kzuObjectNodeGetTransformation");
    int (*set_m)(void *, const float *) = sym("kzuObjectNodeSetTransformation");
    void *lw = ptype_global("KZU_PROPERTY_TYPE_LAYOUT_WIDTH"), *k = kzu(node_band);
    float m[16];
    if (!k || !get_float || !set_float || !get_m || !set_m || !lw || wide == hl_now) return;
    if (!hl_saved) { if (!get_float(k, lw, &hl_w0)) hl_w0 = 4.5f; get_m(hl_m0, k); hl_saved = 1; }
    memcpy(m, hl_m0, sizeof m);
    if (wide) m[12] = 0;
    set_float(k, lw, wide ? NAME_WIDTH : hl_w0);
    set_m(k, m);
    /* The alignment on the node at once too; the control is told after the new text is in (header_synced). */
    if (set_int && ha) set_int(k, ha, wide ? ALIGN_CENTER : ALIGN_RIGHT);
    hl_now = wide;
    hl_align_due = 1;
}
/* SkStaticTextCtrlBase::SetHorizontalAlign keeps the control's own record of the alignment, but queues it and the
 * control's text: called before the new text was set, it put the old text back a frame later. */
static void header_synced(void) {
    if (!hl_align_due || !ctl_band) return;
    hl_align_due = 0;
    ((void (*)(void *, int))VF(ctl_band, 0x8c))(ctl_band, hl_now ? ALIGN_CENTER : ALIGN_RIGHT); /* SetHorizontalAlign */
}

static void rds_apply(void);

/* What the three header lines show now, from what the stock app last set; and the RDS line under them. */
static void apply_header(void) {
    struct station s; char small[40]; int freq;
    if (!ctl_band || st_band < 0 || !st_freq[0] || applying) return;
    applying = 1;
    freq = stations_freq(st_freq, st_band);
    snprintf(small, sizeof small, "%s %s", st_freq, st_unit);
    if (freq > 0 && station_for(st_band, freq, st_ps, &s)) {
        /* found by its RDS name on a frequency the list does not give: remembered for the tiles */
        if (st_ps[0] && s.rds[0] && s.freq != freq && stations_same_rds(s.rds, st_ps) && learn(st_band, freq, s.rds))
            post(WCP_RELOAD);
        header_layout(1);
        put(ctl_band, s.name);
        put(ctl_unit, "");
        put(ctl_ps, small);
    } else if (st_band == BAND_FM && st_ps[0]) {
        header_layout(1);
        put(ctl_band, st_ps);
        put(ctl_unit, "");
        put(ctl_ps, small);
    } else {
        header_layout(0);
        char big[64];
        to_private(st_freq, big, sizeof big);
        put(ctl_band, big);
        put(ctl_unit, st_unit);
        put(ctl_ps, st_ps);
    }
    header_synced();
    applying = 0;
    rds_apply();
}

/* Each RDS name heard, once per frequency, in the log: the names to put in stations.txt (docs/radio-stations.md). */
static void heard_rds(const char *freq, const char *ps) {
    static char seen[32][24]; static int next;
    char key[24]; int i;
    if (!ps[0] || !freq[0]) return;
    snprintf(key, sizeof key, "%s=%s", freq, ps);
    for (i = 0; i < 32; i++) if (!strcmp(seen[i], key)) return;
    snprintf(seen[next], sizeof seen[next], "%s", key);
    next = (next + 1) % 32;
    wlog("RDS on %s: \"%s\"", freq, ps);
}

/* Returns 1 when the text was one of ours and is handled. */
static int header_text(void *self, const char *text) {
    if (applying || !self || !text) return 0;
    if (self == ctl_band) {
        char t[16]; trim_copy(t, sizeof t, text);
        if (strcmp(t, st_freq)) st_ps[0] = 0; /* a new frequency: the old PS is not this station's */
        snprintf(st_freq, sizeof st_freq, "%s", t);
        st_band = strchr(t, '.') ? BAND_FM : BAND_AM;
    } else if (self == ctl_unit) {
        trim_copy(st_unit, sizeof st_unit, text);
    } else if (self == ctl_ps) {
        trim_copy(st_ps, sizeof st_ps, text);
        heard_rds(st_freq, st_ps);
    } else return 0;
    apply_header();
    return 1;
}

void _ZThn96_N23SkStaticTextCtrlBaseRef7SetTextEPKc17SkPropertySetMode(void *self, const char *text, int mode) {
    if (!real_set_c) real_set_c = (set_c_fn)dlsym(RTLD_NEXT, SET_C);
    if (enabled && header_text(self, text)) return;
    real_set_c(self, text, mode);
}
void _ZThn96_N23SkStaticTextCtrlBaseRef7SetTextERKSs17SkPropertySetMode(void *self, const void *str, int mode) {
    if (!real_set_s) real_set_s = (set_s_fn)dlsym(RTLD_NEXT, SET_S);
    if (!real_set_c) real_set_c = (set_c_fn)dlsym(RTLD_NEXT, SET_C);
    /* libstdc++'s reference-counted std::string: a pointer to the characters. The frequency comes through
     * CRadioDataMgr::ConvertToUTF8str, which maps each ASCII character c to U+F800 + c (the font's digit set). */
    if (enabled && str) {
        char plain[32];
        if (self == ctl_band && from_private(*(const char *const *)str, plain, sizeof plain)) {
            if (header_text(self, plain)) return;
        } else if (header_text(self, *(const char *const *)str)) return;
    }
    real_set_s(self, str, mode);
}

/* ---- 2. preset tiles ---- */

static void *(*str_assign)(void *, const char *, size_t);
struct tile {
    void *ex;                                   /* the PresetListDataExchanger */
    char freq[16], unit[16];                    /* the stock text we replaced */
    char name[STATION_TILE]; char logo[STATION_LOGO]; int band;
};
static struct tile tiles[MAX_TILES];              /* per PresetListDataExchanger: what we last put on it */

static int is_preset_exchanger(void *ex) {
    void **vt = ex ? *(void ***)ex : NULL;
    const char *name;
    if (!vt) return 0;
    name = ((const char **)vt[-1])[1]; /* typeinfo: vtable, then the mangled name */
    return name && !strcmp(name, "23PresetListDataExchanger");
}

static struct tile *tile_for(void *ex) {
    int i, free_slot = -1;
    for (i = 0; i < MAX_TILES; i++) {
        if (tiles[i].ex == ex) return &tiles[i];
        if (!tiles[i].ex && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return NULL;
    memset(&tiles[free_slot], 0, sizeof tiles[free_slot]);
    tiles[free_slot].ex = ex;
    return &tiles[free_slot];
}

static int numeric(const char *s) {
    if (!s || !*s) return 0;
    for (; *s; s++) if (!isdigit((unsigned char)*s) && *s != '.') return 0;
    return 1;
}

/* Stock layout (UpdateFMPreset 0x1bcb8; the same in SW0318): +0x2c unit, +0x30 frequency, +0x34 number, +0x3c 1 = stored. */
static void preset_swap(void *ex) {
    struct tile *t = tile_for(ex);
    const char *freq_s = *(const char **)((char *)ex + 0x30), *unit = *(const char **)((char *)ex + 0x2c);
    struct station s; int band, freq;
    if (!t || !str_assign) return;
    if (*(uint16_t *)((char *)ex + 0x3c) != 1) { t->name[0] = t->logo[0] = 0; return; }
    if (numeric(freq_s)) {
        band = strchr(freq_s, '.') ? BAND_FM : BAND_AM;
        freq = stations_freq(freq_s, band);
        snprintf(t->freq, sizeof t->freq, "%s", freq_s);
        if (freq > 0 && station_for(band, freq, NULL, &s)) {
            snprintf(t->name, sizeof t->name, "%s", s.tile);
            snprintf(t->logo, sizeof t->logo, "%s", s.logo);
            t->band = band;
            str_assign((char *)ex + 0x30, t->name, strlen(t->name));
        } else t->name[0] = t->logo[0] = 0;
    }
    /* the stock code sets the unit after the frequency: kept for a redo, then emptied under a name */
    if (unit && unit[0]) snprintf(t->unit, sizeof t->unit, "%s", unit);
    if (t->name[0] && unit && unit[0] && !strcmp(*(const char **)((char *)ex + 0x30), t->name))
        str_assign((char *)ex + 0x2c, "", 0);
}

void _ZN34SkObjectGeneratorItemDataExchanger6UpdateEv(void *self) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "_ZN34SkObjectGeneratorItemDataExchanger6UpdateEv");
    if (enabled && self && dlg && is_preset_exchanger(self)) preset_swap(self);
    real(self);
}

/* ---- 3. logos ---- */

/* Textures made from logo files. One per file and version (size, time): a card taken out and put back reuses
 * them, as Kanzi keeps a texture once added. A changed file gets a new one, up to MAX_TEX in all. */
static struct { char key[STATION_LOGO + 4]; char url[96]; int ok; long size, mtime; } tex[MAX_TEX];
static int ntex;

static int node_ok(void *n) {
    static void *vt;
    if (!vt) { char *v = sym("_ZTV19SkObjectNodePrivate"); vt = v ? v + 8 : NULL; }
    return n && vt && *(void **)n == vt && !((int (*)(void *))VF(n, N_IS_NULL))(n);
}
static void *kzu(void *n) { return node_ok(n) ? *(void **)((char *)n + N_KZU) : NULL; }
static void *ptype_global(const char *name) { void **p = sym(name); return p ? *p : NULL; }

/* Kanzi's own node calls (libUICore-kanzi): the list makes and drops its tiles as it likes (a page change makes
 * new ones, filled without the calls hooked here), so the tiles are looked at as they are, every time. */
static void *k_child(void *k, const char *name) {
    const char *(*name_of)(void *) = sym("kzuObjectNodeGetName");
    unsigned (*count)(void *) = sym("kzuObjectNodeGetChildCount");
    void *(*child)(void *, unsigned) = sym("kzuObjectNodeGetChildAtIndex");
    unsigned i, n;
    if (!k || !name_of || !count || !child) return NULL;
    n = count(k);
    for (i = 0; i < n; i++) {
        void *c = child(k, i); const char *cn = c ? name_of(c) : NULL;
        if (cn && !strcmp(cn, name)) return c;
    }
    return NULL;
}
static void *k_path(void *k, const char *path) { /* "a/b/c" below k */
    char part[64]; const char *p = path;
    while (k && *p) {
        size_t n = strcspn(p, "/");
        if (n >= sizeof part) return NULL;
        memcpy(part, p, n); part[n] = 0;
        k = k_child(k, part);
        p += n; if (*p == '/') p++;
    }
    return k;
}

/* A texture for radio/<band>/logos/<file> on the current card. */
static const char *logo_url(void *k, int band, const char *file) {
    void *(*domain_of)(void *) = sym("kzuObjectNodeGetUIDomain");
    void *(*rm_of)(void *) = sym("kzuUIDomainGetResourceManager");
    void *(*mm_of)(void *) = sym("kzcMemoryGetManager");
    int (*load)(void *, const char *, void **) = sym("kzcImageLoadFile");
    int (*create)(void *, const char *, void *, int, int, float, void **) = sym("kzuImageTextureCreateFromImage");
    void *(*to_res)(void *) = sym("kzuImageTextureToResource");
    int (*add)(void *, const char *, void *) = sym("kzuResourceManagerAddResource");
    char key[STATION_LOGO + 4], path[160], c[64]; void *domain, *rm, *img = NULL, *t = NULL, *res;
    struct stat st; int i, r;
    pthread_mutex_lock(&lock); snprintf(c, sizeof c, "%s", card); pthread_mutex_unlock(&lock);
    if (!c[0] || !file[0] || band < 0) return NULL;
    snprintf(key, sizeof key, "%s/%s", band == BAND_FM ? "fm" : "am", file);
    snprintf(path, sizeof path, "%s/radio/%s/logos/%s", c, band == BAND_FM ? "fm" : "am", file);
    if (stat(path, &st) || !S_ISREG(st.st_mode)) return NULL;
    for (i = 0; i < ntex; i++)
        if (!strcmp(tex[i].key, key) && tex[i].size == (long)st.st_size && tex[i].mtime == (long)st.st_mtime)
            return tex[i].ok ? tex[i].url : NULL;
    if (ntex >= MAX_TEX) return NULL;
    if (!mm_of || !load || !create || !to_res || !add || !domain_of || !rm_of) return NULL;
    if (!k || !(domain = domain_of(k)) || !(rm = rm_of(domain))) return NULL;
    i = ntex++;
    snprintf(tex[i].key, sizeof tex[i].key, "%s", key);
    tex[i].size = (long)st.st_size; tex[i].mtime = (long)st.st_mtime; tex[i].ok = 0;
    snprintf(tex[i].url, sizeof tex[i].url, "kzb://vw_mp2017/Textures/WCP_Logo_%d", i);
    if (st.st_size > LOGO_MAX_BYTES) { wlog("logo: %s larger than %d KB; skipped", path, LOGO_MAX_BYTES / 1024); return NULL; }
    if ((r = load(mm_of(rm), path, &img)) || !img) { wlog("logo: loading %s failed (%d)", path, r); return NULL; }
    if ((r = create(rm, tex[i].url + strlen("kzb://vw_mp2017/"), img, 1, 1, 1.0f, &t)) || !t) {
        wlog("logo: texture from %s failed (%d)", path, r); return NULL;
    }
    if (!(res = to_res(t)) || (r = add(rm, tex[i].url, res))) { wlog("logo: adding %s failed (%d)", tex[i].url, r); return NULL; }
    tex[i].ok = 1;
    wlog("logo: %s loaded", path);
    return tex[i].url;
}

/* Where the logo sits in a tile's button (measured in the emulator, docs/radio-stations.md): centred in the empty top part. */
static const float logo_x = 0.0f, logo_y = 1.2f, logo_size = 1.2f, logo_z = 0.02f;

/* Our logo nodes: instances of the radio's Btn_Back_Prefab (a button that is only a Plane), in a tile's stored-state
 * button, never hit-testable so a tap still reaches the tile. The list deletes and remakes its tiles on a page
 * change; just before a tile goes (SkObjectNodePrivate::DeleteKanzi below) our node is taken out and kept for the
 * next tile, so a page change makes no new ones. Their SkObjectNode wrappers are never released: releasing one
 * while its node is drawn crashed the app (emulator), as did releasing one after its tile had gone. */
#define MAX_LOGO_NODES 32
static struct { void *sk; int free; } lpool[MAX_LOGO_NODES]; /* per dialog */
static int nlpool;

static void *logo_plane(void *btn) {
    void *(*make)(const char *, const char *) = sym("_ZN15SkObjectNodePtr26InstanceFromPrefabTemplateEPKcS1_");
    int (*add_child)(void *, void *) = sym("kzuObjectNodeAddChild");
    int (*set_bool)(void *, void *, int) = sym("kzuObjectNodeSetBoolProperty");
    int (*set_m)(void *, const float *) = sym("kzuObjectNodeSetTransformation");
    void *ht = ptype_global("KZU_PROPERTY_TYPE_HIT_TESTABLE"), *htc = ptype_global("KZU_PROPERTY_TYPE_HIT_TESTABLE_CONTAINER");
    void *k = NULL, *plane; float m[16] = { 0 }; int q, slot = -1;
    if ((k = k_child(btn, "WCP_Logo"))) return k_child(k, "Plane");
    if (!make || !add_child || !set_m) { wlog("logo: Kanzi functions missing"); return NULL; }
    for (q = 0; q < nlpool && slot < 0; q++) if (lpool[q].free && kzu(lpool[q].sk)) slot = q;
    if (slot < 0) {
        void *n;
        if (nlpool >= MAX_LOGO_NODES) { wlog("logo: %d logo nodes in use; no more", MAX_LOGO_NODES); return NULL; }
        if (!(n = make(PREFAB_LOGO, "WCP_Logo")) || !kzu(n)) { wlog("logo: cannot make a plane from %s", PREFAB_LOGO); return NULL; }
        slot = nlpool++;
        lpool[slot].sk = n;
        wlog("logo: node %d made", slot + 1);
    }
    k = kzu(lpool[slot].sk);
    if (add_child(btn, k)) { wlog("logo: adding the plane failed"); return NULL; }
    lpool[slot].free = 0;
    if (!(plane = k_child(k, "Plane"))) { wlog("logo: %s has no Plane", PREFAB_LOGO); return NULL; }
    if (set_bool && ht) { set_bool(k, ht, 0); set_bool(plane, ht, 0); }
    if (set_bool && htc) set_bool(k, htc, 0);
    m[0] = m[5] = logo_size; m[10] = 1; m[15] = 1; m[12] = logo_x; m[13] = logo_y; m[14] = logo_z;
    set_m(k, m);
    m[0] = m[5] = 1; m[12] = m[13] = m[14] = 0;
    set_m(plane, m);
    return plane;
}

/* void SkObjectNodePrivate::DeleteKanzi() (vtable, filled by symbol): a node about to be deleted. A preset tile with
 * our logo in it gives the logo back first. */
void _ZN19SkObjectNodePrivate11DeleteKanziEv(void *self) {
    static void (*real)(void *);
    int (*remove_child)(void *, void *) = sym("kzuObjectNodeRemoveChild");
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "_ZN19SkObjectNodePrivate11DeleteKanziEv");
    if (enabled && nlpool && remove_child) {
        void *btn = k_path(kzu(self), TILE_BTN), *logo = k_child(btn, "WCP_Logo"); int q;
        for (q = 0; logo && q < nlpool; q++)
            if (!lpool[q].free && kzu(lpool[q].sk) == logo) {
                if (!remove_child(btn, logo)) lpool[q].free = 1;
                break;
            }
    }
    real(self);
}

/* A tile's text block: stock, the frequency is right-aligned against the tile's middle with "MHz" after it; so a
 * name (no unit) sat left of the middle, the longer the further. For a name the block is centred in the tile and
 * the text in the block (measured in the emulator: layout alignment 1 and a -0.1 left margin put any name within
 * 2 px of the tile's middle).
 * The press glow (FlowLayout_Cell: Mat_Left, Mat_Middle, Mat_Right in a flow layout as wide as the tile) has its
 * middle piece's x scale bound to the text block's width, so the wider block made the glow too wide for the flow
 * and Mat_Right wrapped under the tile. For a name the middle piece gets the stock scale back (set after the width,
 * which is when the binding runs) and the glow moves right to sit under the centred name (a margin, with as much
 * taken off on the right so the tile keeps its size). Only what differs is set; a tile without a name gets the
 * stock layout again. */
#define TILE_ALIGN_STOCK 1       /* Text.HorizontalAlignment: right */
#define TILE_ALIGN_NAME 2        /* centre (as SkStaticTextCtrlBase::SetHorizontalAlign) */
#define TILE_LAYOUT_STOCK 2      /* the block's Layout Horizontal Alignment in the cell */
#define TILE_LAYOUT_NAME 1
#define TILE_MARGIN_NAME (-0.1f) /* left margin of the block, units */
#define TILE_GLOW_SCALE TILE_TEXT_STOCK /* Mat_Middle's x scale: as for a frequency */
#define TILE_GLOW_SHIFT 0.2f     /* the glow's left margin for a name (right margin the negative), units */
#define TILE_GLOW "1/Btn/CellX3Text_Node/FlowLayout_Cell"
struct kz_v2 { float x, y; };
static void tile_text_layout(void *tile, void *text, int named) {
    int (*get_int)(void *, void *, int *) = sym("kzuObjectNodeGetIntProperty");
    int (*set_int)(void *, void *, int) = sym("kzuObjectNodeSetIntProperty");
    int (*get_lha)(void *) = sym("kzuObjectNodeGetLayoutHorizontalAlignment");
    int (*set_lha)(void *, int) = sym("kzuObjectNodeSetLayoutHorizontalAlignment");
    struct kz_v2 (*get_mar)(void *) = sym("kzuObjectNodeGetLayoutHorizontalMargin");
    int (*set_mar)(void *, struct kz_v2) = sym("kzuObjectNodeSetLayoutHorizontalMargin");
    void (*get_m)(float *, void *) = sym("kzuObjectNodeGetTransformation");
    int (*set_m)(void *, const float *) = sym("kzuObjectNodeSetTransformation");
    void *ha = ptype_global("KZU_PROPERTY_TYPE_TEXT__HORIZONTAL_ALIGNMENT");
    void *glow = k_path(tile, TILE_GLOW), *middle = k_child(glow, "Mat_Middle");
    struct kz_v2 m, want_m = { named ? TILE_MARGIN_NAME : 0.0f, 0.0f };
    struct kz_v2 want_g = { named ? TILE_GLOW_SHIFT : 0.0f, named ? -TILE_GLOW_SHIFT : 0.0f };
    int al = -1, want_al = named ? TILE_ALIGN_NAME : TILE_ALIGN_STOCK, want_l = named ? TILE_LAYOUT_NAME : TILE_LAYOUT_STOCK;
    float t[16];
    if (!get_int || !set_int || !get_lha || !set_lha || !get_mar || !set_mar || !get_m || !set_m || !ha) return;
    if (!get_int(text, ha, &al) || al != want_al) set_int(text, ha, want_al);
    if (get_lha(text) != want_l) set_lha(text, want_l);
    m = get_mar(text);
    if (m.x != want_m.x || m.y != want_m.y) set_mar(text, want_m);
    if (!glow || !middle) return;
    get_m(t, middle);
    if (t[0] != TILE_GLOW_SCALE) { t[0] = TILE_GLOW_SCALE; set_m(middle, t); }
    m = get_mar(glow);
    if (m.x != want_g.x || m.y != want_g.y) set_mar(glow, want_g);
}

/* Every tile of the preset strip as it is now: its Text_2 (the tile name we gave the stock code, or the stock
 * frequency) gives the station; a name widens the text block and is centred in the tile (tile_text_layout), a
 * logo is shown, anything else is left stock. */
static void scan_tiles(void) {
    void *(*pm_of)(void *) = sym("kzuObjectNodeGetPropertyManager");
    void *(*find_type)(void *, const char *) = sym("kzuPropertyManagerFindPropertyType");
    int (*get_str)(void *, void *, const char **) = sym("kzuObjectNodeGetStringProperty");
    int (*get_float)(void *, void *, float *) = sym("kzuObjectNodeGetFloatProperty");
    int (*set_float)(void *, void *, float) = sym("kzuObjectNodeSetFloatProperty");
    int (*set_visible)(void *, int) = sym("kzuObjectNodeSetVisible");
    int (*add_id)(void *, const char *, const char *) = sym("kzuObjectNodeAddResource");
    int (*set_id)(void *, void *, const char *) = sym("kzuObjectNodeSetResourceIDProperty");
    unsigned (*count)(void *) = sym("kzuObjectNodeGetChildCount");
    void *(*child)(void *, unsigned) = sym("kzuObjectNodeGetChildAtIndex");
    void *lw = ptype_global("KZU_PROPERTY_TYPE_LAYOUT_WIDTH"), *texture = ptype_global("KZU_PROPERTY_TYPE_TEXTURE");
    void *lk = kzu(list_node), *view, *t2;
    unsigned i, n;
    if (!lk || !pm_of || !find_type || !get_str || !get_float || !set_float || !set_visible || !add_id || !set_id ||
        !count || !child || !lw || !texture) return;
    /* TrajectoryList_Band / Kanzi Scroll View / Kanzi Trajectory Layout / (List Box Item) x the window / tile */
    view = count(lk) ? child(lk, 0) : NULL;
    view = view && count(view) ? child(view, 0) : NULL;
    if (!view || !(t2 = find_type(pm_of(lk), "Text_2"))) return;
    n = count(view);
    for (i = 0; i < n && i < 64; i++) {
        void *box = child(view, i), *it = box && count(box) ? child(box, 0) : NULL;
        void *btn = k_path(it, TILE_BTN), *text = k_path(it, TILE_TEXT), *logo = k_child(btn, "WCP_Logo");
        const char *name = NULL, *file = "", *url = NULL; int k, band = -1; float w = 0, want;
        if (!btn || !get_str(it, t2, &name) || !name) continue;
        for (k = 0; k < MAX_TILES && name[0]; k++)
            if (tiles[k].ex && tiles[k].name[0] && !strcmp(tiles[k].name, name)) { file = tiles[k].logo; band = tiles[k].band; break; }
        want = band >= 0 ? TILE_TEXT_WIDE : TILE_TEXT_STOCK;
        if (text && get_float(text, lw, &w) && w != want) set_float(text, lw, want);
        if (text) tile_text_layout(it, text, band >= 0);
        if (file[0]) url = logo_url(it, band, file);
        if (url) {
            int fresh = !logo; void *plane = logo_plane(btn);
            if (!plane) continue;
            logo = k_child(btn, "WCP_Logo");
            /* the resource ID is the URL itself; adding it again is refused harmlessly, setting it again is a no-op */
            add_id(plane, url, url);
            if (set_id(plane, texture, url)) wlog("logo: setting %s failed", file);
            else if (fresh) wlog("logo %s on a tile", file);
            set_visible(logo, 1);
        } else if (logo) set_visible(logo, 0);
    }
}

static int scan_pending;
static void post(unsigned id);
/* Straight onto the UI thread's queue (it runs after the current event): no thread per request. */
static void want_scan(void) { if (!scan_pending) { scan_pending = 1; post(WCP_LOGOS); } }

/* void SkObjectNodePrivate::SetPropertyValue(const char*, const SkPropertyVariant&, SkPropertySetMode): a tile's
 * Text_2 changing (PresetListDataExchanger::OnUpdateItemCtrl 0x23aa4) asks for a look at the tiles. */
#define SETPROP "_ZN19SkObjectNodePrivate16SetPropertyValueEPKcRK17SkPropertyVariant17SkPropertySetMode"
int _ZN19SkObjectNodePrivate16SetPropertyValueEPKcRK17SkPropertyVariant17SkPropertySetMode(void *self, const char *name,
                                                                                          const void *var, int mode) {
    static int (*real)(void *, const char *, const void *, int);
    int r;
    if (!real) real = (int (*)(void *, const char *, const void *, int))dlsym(RTLD_NEXT, SETPROP);
    r = real(self, name, var, mode);
    if (enabled && list_node && name && name[0] == 'T' && !strcmp(name, "Text_2")) want_scan();
    return r;
}

/* ---- 4. the RDS text line ---- */

/* An instance of the app's own text prefab, beside Text_PS_Name and one line under it (SW0317: the frequency and PS
 * lines are 48 px apart, 37 px a unit), as wide as the space between the < and > buttons (x -9 to 9) and aligned as
 * the PS line. Text_PS_Name itself is one line cut with an ellipsis, so the text cannot go there; a copy of its node
 * (kzuObjectNodeCopy) crashed the app when drawn. Made only once there is something to show, so without an RDS file
 * the screen is as before. Its SkObjectNode wrapper is never released, as the logos' (released while drawn, they
 * crashed the app). */
#define RDS_NODE "WCP_RDS_Text"
#define RDS_PREFAB "kzb://VW_MP2017/Prefabs/Text_Content"
#define RDS_DY 0.62f
#define RDS_WIDTH 15.5f
static int rds_on;                            /* WCP_RDS_LINE, read in init() */
static char rds_path[128] = RDS_FILE_DEFAULT; /* WCP_RDS_FILE in the environment (tests), else the default */
static int rds_failed;                        /* per dialog: making the line failed; not tried again */
static int rds_said;                          /* per dialog: the first text shown was logged */
static void *rds_node_last;                   /* per dialog: the node rds_shown was set on */
static char rds_shown[RDS_LINE_MAX];

/* Our line's Kanzi node, under the PS line's parent; made if there is none and `make` is set. */
static void *rds_line_node(int make) {
    void *(*get_parent)(void *) = sym("kzuObjectNodeGetParent");
    unsigned (*count)(void *) = sym("kzuObjectNodeGetChildCount");
    void *(*child)(void *, unsigned) = sym("kzuObjectNodeGetChildAtIndex");
    void *(*make_fn)(const char *, const char *) = sym("_ZN15SkObjectNodePtr26InstanceFromPrefabTemplateEPKcS1_");
    int (*set_name)(void *, const char *) = sym("kzuObjectNodeSetName");
    int (*add_at)(void *, unsigned, void *) = sym("kzuObjectNodeAddChildAtIndex");
    void (*get_srt)(void *, void *, float *, float *, float *) = sym("kzuObjectNodeGetMatrix4x4PropertyDefaultSRT");
    int (*set_srt)(void *, void *, const float *, const float *, const float *) = sym("kzuObjectNodeSetMatrix4x4SRTProperty");
    int (*set_float)(void *, void *, float) = sym("kzuObjectNodeSetFloatProperty");
    int (*get_int)(void *, void *) = sym("kzuObjectNodeGetIntPropertyDefault");
    int (*set_int)(void *, void *, int) = sym("kzuObjectNodeSetIntProperty");
    void *tr = ptype_global("KZU_PROPERTY_TYPE_TRANSFORMATION"), *lw = ptype_global("KZU_PROPERTY_TYPE_LAYOUT_WIDTH");
    void *ha = ptype_global("KZU_PROPERTY_TYPE_TEXT__HORIZONTAL_ALIGNMENT");
    void *ps = kzu(node_ps), *parent, *line, *sk;
    float s[3], r[3], t[3], ls[3], lr[3], lt[3];
    unsigned i, n, at;
    if (!ps || !get_parent || !count || !child || !(parent = get_parent(ps))) return NULL;
    if ((line = k_child(parent, RDS_NODE)) || !make || rds_failed) return line;
    rds_failed = 1; /* until the line is in */
    if (!make_fn || !set_name || !add_at || !get_srt || !set_srt || !set_float || !tr || !lw) {
        wlog("RDS line: a Kanzi function is missing; no line");
        return NULL;
    }
    n = count(parent);
    for (i = 0, at = n; i < n; i++)
        if (child(parent, i) == ps) at = i + 1;
    if (!(sk = make_fn(RDS_PREFAB, RDS_NODE)) || !(line = kzu(sk))) { wlog("RDS line: no %s; no line", RDS_PREFAB); return NULL; }
    set_name(line, RDS_NODE);
    if (add_at(parent, at, line)) { wlog("RDS line: adding it failed; no line"); return NULL; }
    get_srt(ps, tr, s, r, t);    /* the PS line's place ... */
    get_srt(line, tr, ls, lr, lt); /* ... with the prefab's own scale and rotation */
    t[1] -= RDS_DY;
    set_srt(line, tr, ls, lr, t);
    set_float(line, lw, RDS_WIDTH);
    if (get_int && set_int && ha) set_int(line, ha, get_int(ps, ha));
    rds_failed = 0;
    wlog("RDS line made under the PS line (from %s)", rds_path);
    return line;
}

/* What the line shows now (rds_line_text), on the UI thread: from apply_header and on WCP_RDS. */
static void rds_apply(void) {
    int (*set_str)(void *, void *, const char *) = sym("kzuObjectNodeSetStringProperty");
    void *text_type = ptype_global("KZU_PROPERTY_TYPE_TEXT_BLOCK__TEXT"), *line;
    struct rds_record r;
    char text[RDS_LINE_MAX] = "";
    if (!enabled || !rds_on || !dlg || !node_ps || !set_str || !text_type) return;
    if (st_band == BAND_FM && st_ps[0] && rds_read(rds_path, &r)) rds_line_text(1, st_ps, &r, text, sizeof text);
    if (!(line = rds_line_node(text[0] != 0))) return;
    if (line == rds_node_last && !strcmp(text, rds_shown)) return;
    if (set_str(line, text_type, text)) { wlog("RDS line: setting its text failed"); return; }
    rds_node_last = line;
    snprintf(rds_shown, sizeof rds_shown, "%s", text);
    if (text[0] && !rds_said) { rds_said = 1; wlog("RDS line: first text shown"); }
}

/* WCP_RDS_LINE as the shell scripts read it: wcp.conf, then each .conf file in wcp.d in name order, then the radio's own copy
 * (docs/switches-and-logs.md); WCP_RDS_LINE in the environment (tests) first. On unless it is set to something
 * other than 1, as the scripts' ${WCP_RDS_LINE:-1} = 1. */
static void rds_settings(void) {
    const char *files[34], *e;
    char v[16] = "";
    glob_t g;
    size_t i;
    int n = 0;
    files[n++] = "/svp/wcp/wcp.conf";
    memset(&g, 0, sizeof g);
    if (!glob("/svp/wcp/wcp.d/*.conf", 0, NULL, &g))
        for (i = 0; i < g.gl_pathc && n < 33; i++) files[n++] = g.gl_pathv[i];
    files[n++] = CACHE_DIR "/wcp.conf";
    if ((e = getenv("WCP_RDS_LINE"))) snprintf(v, sizeof v, "%s", e);
    else rds_conf_value(files, n, "WCP_RDS_LINE", v, sizeof v);
    globfree(&g);
    rds_on = !v[0] || !strcmp(v, "1");
    if ((e = getenv("WCP_RDS_FILE")) && *e) snprintf(rds_path, sizeof rds_path, "%s", e);
    if (rds_on) wlog("RDS line: on, from %s", rds_path);
    else wlog("RDS line: off (WCP_RDS_LINE=%s)", v);
}

/* ---- the dialog, events and start-up ---- */

/* ISkObjectNode* SVPBaseDlg::LoadRelativeNode(const char*): CRadioMainDlg::Init loads its nodes with it (0x20198);
 * its text controls are made right after, from those nodes. */
void *_ZN10SVPBaseDlg16LoadRelativeNodeEPKc(void *self, const char *path) {
    static void *(*real)(void *, const char *);
    void *r;
    if (!real) real = (void *(*)(void *, const char *))dlsym(RTLD_NEXT, "_ZN10SVPBaseDlg16LoadRelativeNodeEPKc");
    r = real(self, path);
    if (!enabled || !path || !self) return r;
    if (!strcmp(path, "Allobject/TrajectoryList_Band")) {
        dlg = self; list_node = r;
        memset(tiles, 0, sizeof tiles);
        st_freq[0] = st_unit[0] = st_ps[0] = 0; st_band = -1;
        nlpool = 0; /* the old dialog's logo nodes are left to it */
        ctl_band = ctl_unit = ctl_ps = node_band = node_unit = node_ps = NULL;
        hl_saved = 0; hl_now = -1; hl_align_due = 0;
        rds_failed = rds_said = 0; rds_node_last = NULL; rds_shown[0] = 0; /* the old dialog's line goes with it */
        wlog("main dialog %p: preset strip %p", self, r);
    } else if (self == dlg && !strcmp(path, "Allobject/Text_Band")) node_band = r;
    else if (self == dlg && !strcmp(path, "Allobject/Text_Unit")) node_unit = r;
    else if (self == dlg && !strcmp(path, "Allobject/Text_PS_Name")) node_ps = r;
    else if (self == dlg && !strcmp(path, "Allobject/Btn_Page_Prefab")) {
        /* by now Init has made Text_Band, Text_Unit and Text_PS_Name's controls (ISkStaticTextCtrl at +0x4c...) */
        ctl_band = *(void **)((char *)self + 0x4c);
        ctl_unit = *(void **)((char *)self + 0x54);
        ctl_ps = *(void **)((char *)self + 0x5c);
        wlog("header controls %p %p %p", ctl_band, ctl_unit, ctl_ps);
    }
    return r;
}

void _ZN10SVPBaseDlgD2Ev(void *self) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "_ZN10SVPBaseDlgD2Ev");
    if (enabled && self && self == dlg) {
        dlg = list_node = ctl_band = ctl_unit = ctl_ps = node_ps = NULL;
        memset(tiles, 0, sizeof tiles);
        rds_node_last = NULL; rds_shown[0] = 0;
        wlog("main dialog closed");
    }
    real(self);
}

/* Hang watchdog. The watcher thread posts WCP_BEAT every 2 s and the UI thread answers it at once (OnProcEvent);
 * a beat still unanswered after HANG_SECS means the UI thread is stuck, in our code or the stock code. The crash
 * counter only covers a start that never reaches the UI (App-Connect's hang notes, docs/how-it-works.md), so this covers the rest:
 * the start is counted as failed to the limit, so the next radio start is stock (until a wcp-radio-on card), and the
 * app is ended, so appmgr starts it again instead of a frozen screen staying up.
 *
 * Not in standby (car off, the radio still powered): with the screen off the radio's UI thread stops handling
 * events, and that is stock behaviour, not a hang. In the car (SW0317, 29 November 2026) standby began at 79 s and
 * the watchdog fired at 760 s, ended the app and left the feature off from then on, which looked like names and logos
 * working only sometimes. libwcp-carplay writes the power state to /tmp/run/wcp/power ("off" in standby, "on" at
 * power-on); while it is "off" no beats are sent and nothing else is posted, and after power-on the UI thread gets
 * HANG_SECS again before an unanswered beat counts. No file (the CarPlay part off) counts as on. */
#define POWER_PATH "/tmp/run/wcp/power"
static volatile int ui_seen;            /* the UI thread has run: before that, start-up may be slow */
static volatile long beat_sent;         /* monotonic seconds when the unanswered beat was posted, 0 if none */
static long mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long)t.tv_sec; }
static int standby(void) {
    char b[8] = ""; int fd = open(POWER_PATH, O_RDONLY | O_CLOEXEC); ssize_t n;
    if (fd < 0) return 0;
    n = read(fd, b, sizeof b - 1); close(fd);
    return n >= 3 && !memcmp(b, "off", 3);
}
static void hung(long secs) {
    int fd = open(FAILS_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    char b[16];
    wlog("UI thread stuck for %ld s; the radio app is ended and starts stock from now on (wcp-radio-on to retry)", secs);
    snprintf(b, sizeof b, "%d\n", WCP_MAX_FAILS);
    if (fd >= 0) { if (write(fd, b, strlen(b)) > 0) fsync(fd); close(fd); }
    if (log_file) fflush(log_file);
    sync();
    kill(getpid(), SIGKILL);
}

static void ui_running(void) {
    int fd = open(FAILS_PATH, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, "0\n", 2) == 2) fsync(fd);
        close(fd);
    }
}

long _ZN15SVPAppFw_GUI_UI11OnProcEventEiPPv(void *self, int id, void **args) {
    static long (*real)(void *, int, void **);
    static int first = 1;
    if (!real) real = (long (*)(void *, int, void **))dlsym(RTLD_NEXT, "_ZN15SVPAppFw_GUI_UI11OnProcEventEiPPv");
    if (!enabled) return real(self, id, args);
    if (first) { first = 0; ui_running(); ui_seen = 1; wlog("UI events seen"); }
    if (id == WCP_BEAT) { beat_sent = 0; return 0; }
    if (id == WCP_LOGOS) { scan_pending = 0; scan_tiles(); return 0; }
    if (id == WCP_RDS) { rds_apply(); return 0; }
    if (id == WCP_RELOAD) {
        apply_header();
        /* The tiles again, by the radio's own preset update for the current band (CRadioMainDlg::OnEvent 9 does the
         * same after a preset is stored), then its current-preset highlight, as UpdateBandFreq does. All exported by
         * the program, so found by name. Only for the main dialog, and only while it exists. */
        if (dlg) {
            int *band = sym("_ZN13CRadioDataMgr9m_CurBandE");
            void (*fm)(void *) = sym("_ZN13CRadioMainDlg14UpdateFMPresetEv");
            void (*am)(void *) = sym("_ZN13CRadioMainDlg14UpdateAMPresetEv");
            void (*cur)(void *, int) = sym("_ZN13CRadioMainDlg19UpdateCurPlayPresetEi");
            if (band && fm && am && cur) { (*band ? fm : am)(dlg); cur(dlg, 1); }
            else wlog("preset update functions not found; tile names at the next preset update");
        }
        scan_tiles();
        return 0;
    }
    return real(self, id, args);
}

static void post(unsigned id) {
    void *(*get_ws)(void) = sym("_ZN9ISVPAppFw5GetWSEv");
    void *ws = get_ws ? get_ws() : NULL;
    if (ws) ((void (*)(void *, unsigned, int, void **, int *, unsigned))VF(ws, 0x10))(ws, id, 0, NULL, NULL, 0);
}

/* The RDS file changing (it is renamed over at every change, or removed): looked at twice a second, its text redrawn
 * on the UI thread. Nothing is posted in standby or without the main dialog; a change then is posted afterwards. */
static void *rds_watch(void *arg) {
    char id[96], last[96] = "";
    struct stat st;
    (void)arg;
    for (;;) {
        usleep(500 * 1000);
        if (stat(rds_path, &st)) snprintf(id, sizeof id, "none");
        else snprintf(id, sizeof id, "%lu %ld.%09ld %ld", (unsigned long)st.st_ino, (long)st.st_mtim.tv_sec,
                      (long)st.st_mtim.tv_nsec, (long)st.st_size);
        if (!strcmp(id, last) || !dlg || standby()) continue;
        snprintf(last, sizeof last, "%s", id);
        post(WCP_RDS);
    }
    return NULL;
}

/* The card coming and going, and the lists changing: checked every 2 seconds. */
static void *watch(void *arg) {
    int reload = 0, asleep = 0; long awake = mono();
    (void)arg;
    for (;;) {
        sleep(2);
        if (load_lists()) reload = 1;
        if (standby()) {                /* the UI thread may not run: post nothing, count nothing */
            if (!asleep) { asleep = 1; wlog("radio standby: hang watchdog paused"); }
            beat_sent = 0;
            continue;
        }
        if (asleep) { asleep = 0; awake = mono(); wlog("radio on again: hang watchdog resumes in %d s", HANG_SECS); }
        if (reload) { reload = 0; post(WCP_RELOAD); }
        if (list_node) post(WCP_LOGOS); /* tiles the list made without a hooked call (a page change) */
        if (ui_seen) {
            long now = mono();
            if (!beat_sent) { beat_sent = now; post(WCP_BEAT); }
            else if (now - beat_sent >= HANG_SECS && now - awake >= HANG_SECS) hung(now - beat_sent);
        }
    }
    return NULL;
}

__attribute__((constructor)) static void init(void) {
    pthread_t t; char exe[256]; ssize_t n;
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    if (!strstr(exe, "sv.g5.mib2.radio/bin/radio")) return; /* only ever meant for the radio app */
    {
        int fd = open(LOG_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0 && !(log_file = fdopen(fd, "a"))) close(fd);
        if (log_file) setvbuf(log_file, NULL, _IOLBF, 0);
    }
    if (!access(WCP_OFF_PATH, F_OK) || !access(OFF_PATH, F_OK)) { wlog("switched off (%s); stock", access(WCP_OFF_PATH, F_OK) ? "wcp-radio-off" : "wcp-off"); return; }
    {
        char b[16] = ""; int f = 0, fd = open(FAILS_PATH, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { ssize_t k = read(fd, b, sizeof b - 1); if (k > 0) b[k] = 0; close(fd); f = atoi(b); }
        if (f >= WCP_MAX_FAILS) { wlog("%d failed starts or a hang (radio-fails); stock until a wcp-radio-on card", f); return; }
        /* counted as a failure until the UI runs (ui_running writes 0) */
        snprintf(b, sizeof b, "%d\n", f + 1);
        if ((fd = open(FAILS_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) >= 0) {
            if (write(fd, b, strlen(b)) > 0) fsync(fd);
            close(fd);
        }
    }
    enabled = 1;
    str_assign = (void *(*)(void *, const char *, size_t))sym("_ZNSs6assignEPKcj");
    real_set_c = (set_c_fn)dlsym(RTLD_NEXT, SET_C);
    real_set_s = (set_s_fn)dlsym(RTLD_NEXT, SET_S);
    load_lists();
    load_learned();
    wlog("loaded in %s; logo at %.2f,%.2f size %.2f", exe, logo_x, logo_y, logo_size);
    if (pthread_create(&t, NULL, watch, NULL) == 0) pthread_detach(t);
    rds_settings();
    if (rds_on && pthread_create(&t, NULL, rds_watch, NULL) == 0) pthread_detach(t);
}

