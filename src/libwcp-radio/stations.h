/*
 * The SD card's station lists (radio/fm/stations.txt, radio/am/stations.txt; docs/radio-stations.md). Header-only, so the host
 * test (tests/test_stations.c) checks the same code the radio runs. One station per line:
 *
 *   # freq | RDS name (optional) | name | tile name (optional) | logo file (optional)
 *   99.7   | BBC R1              | BBC Radio 1 | BBC R1 | BBC-Radio-1.png
 *
 * FM frequencies in MHz ("99.7"), AM in kHz ("1215"); "*" for a station matched by its RDS name only, on any
 * frequency (it then needs an RDS name). Blank lines and lines starting with '#' are skipped; a line
 * that does not parse is counted in `bad` and skipped. The logo must be a plain .png file name (no '/', no "..").
 */
#ifndef WCP_STATIONS_H
#define WCP_STATIONS_H
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define BAND_AM 0
#define BAND_FM 1
#define STATIONS_MAX 128
#define STATIONS_MAX_FILE 16384
#define STATIONS_MAX_LINE 160
#define STATION_RDS 9
#define STATION_NAME 48
#define STATION_TILE 24
#define STATION_LOGO 64

struct station { int freq; char rds[STATION_RDS]; char name[STATION_NAME]; char tile[STATION_TILE]; char logo[STATION_LOGO]; };
struct station_list { int n, bad; struct station s[STATIONS_MAX]; };

/* "99.7" (FM) -> 9970, the tuner's 10 kHz units; "1215" (AM) -> 1215 kHz. -1 if it is not a frequency in range. */
static int stations_freq(const char *t, int band) {
    long whole = 0, frac = 0; int digits = 0, fd = 0;
    while (*t == ' ' || *t == '\t') t++;
    if (!isdigit((unsigned char)*t)) return -1;
    while (isdigit((unsigned char)*t) && digits < 6) whole = whole * 10 + (*t++ - '0'), digits++;
    if (*t == '.') {
        t++;
        while (isdigit((unsigned char)*t)) { if (fd < 2) frac = frac * 10 + (*t - '0'); fd++; t++; }
        if (fd == 1) frac *= 10;
        if (band == BAND_AM && frac) return -1;
    }
    while (*t == ' ' || *t == '\t') t++;
    if (*t || isdigit((unsigned char)*t)) return -1;
    if (band == BAND_FM) {
        long f = whole * 100 + frac;
        return f >= 6400 && f <= 10800 ? (int)f : -1;
    }
    return whole >= 100 && whole <= 30000 ? (int)whole : -1;
}

/* Copy field [s, e) without surrounding blanks into dst (n bytes); -1 if it does not fit. */
static int stations_field(char *dst, size_t n, const char *s, const char *e) {
    while (s < e && (*s == ' ' || *s == '\t')) s++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    if ((size_t)(e - s) >= n) return -1;
    memcpy(dst, s, e - s);
    dst[e - s] = 0;
    return 0;
}

static int stations_logo_ok(const char *f) {
    size_t n = strlen(f);
    if (!n) return 1; /* no logo */
    if (strchr(f, '/') || strchr(f, '\\') || strstr(f, "..") || f[0] == '.') return 0;
    return n > 4 && (!strcmp(f + n - 4, ".png") || !strcmp(f + n - 4, ".PNG"));
}

static int stations_line(const char *l, size_t len, int band, struct station *st) {
    const char *f[6], *end = l + len; int nf = 0; char freq[16];
    memset(st, 0, sizeof *st);
    f[nf++] = l;
    for (; l < end; l++) if (*l == '|') { if (nf == 5) return -1; f[nf++] = l + 1; }
    if (nf < 3) return -1;
#define FIELD_END(i) ((i) + 1 < nf ? f[(i) + 1] - 1 : end)
    if (stations_field(freq, sizeof freq, f[0], FIELD_END(0))) return -1;
    if (!strcmp(freq, "*")) st->freq = 0; /* any frequency: by RDS name */
    else if ((st->freq = stations_freq(freq, band)) < 0) return -1;
    if (stations_field(st->rds, sizeof st->rds, f[1], FIELD_END(1))) return -1;
    if (!st->freq && !st->rds[0]) return -1;
    if (stations_field(st->name, sizeof st->name, f[2], FIELD_END(2)) || !st->name[0]) return -1;
    if (nf > 3 && stations_field(st->tile, sizeof st->tile, f[3], FIELD_END(3))) return -1;
    if (nf > 4 && (stations_field(st->logo, sizeof st->logo, f[4], FIELD_END(4)) || !stations_logo_ok(st->logo))) return -1;
#undef FIELD_END
    if (!st->tile[0]) {
        const char *d = st->rds[0] ? st->rds : st->name;
        size_t k = strlen(d) < sizeof st->tile - 1 ? strlen(d) : sizeof st->tile - 1;
        memcpy(st->tile, d, k); st->tile[k] = 0;
    }
    return 0;
}

static void stations_parse(const char *text, int band, struct station_list *out) {
    memset(out, 0, sizeof *out);
    while (*text) {
        const char *e = strchr(text, '\n'); size_t len = e ? (size_t)(e - text) : strlen(text);
        const char *p = text;
        while (p < text + len && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        if (p < text + len && *p != '#') {
            if (len > STATIONS_MAX_LINE || out->n >= STATIONS_MAX || stations_line(text, len, band, &out->s[out->n])) out->bad++;
            else out->n++;
        }
        if (!e) break;
        text = e + 1;
    }
}

static int stations_same_rds(const char *a, const char *b) {
    while (*a == ' ') a++;
    while (*b == ' ') b++;
    for (; *a && *b; a++, b++) if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) break;
    while (*a == ' ') a++;
    while (*b == ' ') b++;
    return !*a && !*b;
}

/* The station on freq (> 0); else the one whose RDS name is ps; else NULL. */
static const struct station *stations_lookup(const struct station_list *l, int freq, const char *ps) {
    int i;
    for (i = 0; i < l->n && freq > 0; i++) if (l->s[i].freq == freq) return &l->s[i];
    if (ps && *ps)
        for (i = 0; i < l->n; i++) if (l->s[i].rds[0] && stations_same_rds(l->s[i].rds, ps)) return &l->s[i];
    return NULL;
}
#endif
