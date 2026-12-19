/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The RDS text line under the station name (docs/radio-stations.md). Header-only, so the host test
 * (tests/c/test_rds_line.c) checks the same code the radio runs.
 *
 * The stock radio app gets only the station's 8-character RDS name (PS) from the tuner service: the radio MCU decodes
 * RadioText but never passes it on. A program that decodes RDS itself (wcp-car, or the desay-aa add-on's shim) writes
 * the station it receives to a small text file, by default /tmp/run/wcp/rds:
 *
 *   AARDS1
 *   seq=<n>          one more on every change
 *   pi=<4 hex digits>
 *   pty=<0..31>
 *   ps=<text>        UTF-8; control characters written as spaces
 *   rt=<text>        RadioText
 *   artist=<text>    RadioText+: the item tagged artist, or empty
 *   title=<text>     and title
 *
 * one key=value per line, written to a temporary name and renamed over the old one, and removed when no station is
 * received (RDS quiet, or the decoder off). Unknown keys are ignored, so the format can grow.
 *
 * What the line shows (rds_line_text): on FM, while the radio shows a PS, RadioText+'s "artist - title" when the
 * station tags both, else the RadioText; otherwise nothing. The PS on screen need not be the file's: many stations
 * scroll text through the PS ("dynamic PS"), and two decoders then rarely hold the same 8 characters at once. The file
 * is the station being received all the same: its writer removes it as the station changes or RDS stops.
 *
 * Every text is checked before it reaches Kanzi: control characters become spaces, a byte that is not part of a
 * well-formed UTF-8 sequence becomes '?', and a text cut to its buffer is cut between characters.
 */
#ifndef WCP_RDS_LINE_H
#define WCP_RDS_LINE_H
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RDS_FILE_DEFAULT "/tmp/run/wcp/rds"
#define RDS_MAGIC "AARDS1"
#define RDS_MAX_FILE 2048 /* a record is a few hundred bytes; anything larger is not one */
#define RDS_PS 32         /* 8 characters, up to 3 bytes each in UTF-8, and a 0 */
#define RDS_TEXT 256      /* RadioText is at most 64 characters */
#define RDS_LINE_MAX 520  /* "artist - title" */

struct rds_record {
    unsigned seq;
    char ps[RDS_PS];
    char rt[RDS_TEXT];
    char artist[RDS_TEXT];
    char title[RDS_TEXT];
};

/* The length of the well-formed UTF-8 sequence at s (at most `left` bytes), or 0 if there is none. */
static size_t rds_utf8_len(const unsigned char *s, size_t left) {
    size_t n, i;
    unsigned cp;
    if (s[0] < 0x80) return 1;
    if (s[0] >= 0xc2 && s[0] <= 0xdf) n = 2, cp = s[0] & 0x1f;
    else if (s[0] >= 0xe0 && s[0] <= 0xef) n = 3, cp = s[0] & 0x0f;
    else if (s[0] >= 0xf0 && s[0] <= 0xf4) n = 4, cp = s[0] & 0x07;
    else return 0;
    if (n > left) return 0;
    for (i = 1; i < n; i++) {
        if ((s[i] & 0xc0) != 0x80) return 0;
        cp = cp << 6 | (s[i] & 0x3f);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10ffff)) || (cp >= 0xd800 && cp <= 0xdfff))
        return 0; /* overlong, out of range, or a surrogate */
    return n;
}

/* src[0..len) into dst (size n, n >= 1): control characters as spaces, malformed bytes as '?', cut between
 * characters, spaces trimmed at both ends. */
static void rds_clean(char *dst, size_t n, const char *src, size_t len) {
    const unsigned char *s = (const unsigned char *)src;
    size_t i = 0, k = 0, start = 0;
    while (i < len) {
        size_t c = rds_utf8_len(s + i, len - i);
        if (c == 0) {
            if (k + 1 >= n) break;
            dst[k++] = '?';
            i++;
            continue;
        }
        if (k + c >= n) break;
        if (c == 1) dst[k++] = (s[i] < 0x20 || s[i] == 0x7f) ? ' ' : (char)s[i];
        else if (c == 2 && s[i] == 0xc2 && s[i + 1] < 0xa0) dst[k++] = ' '; /* C1 controls, U+0080..U+009F */
        else memcpy(dst + k, s + i, c), k += c;
        i += c;
    }
    while (k && dst[k - 1] == ' ') k--;
    dst[k] = 0;
    while (dst[start] == ' ') start++;
    if (start) memmove(dst, dst + start, k - start + 1);
}

/* Cuts a trailing partial UTF-8 sequence off s (what snprintf may leave when it truncates). */
static void rds_utf8_cut(char *s) {
    size_t len = strlen(s), i = len, back = 0;
    while (i && back < 4 && ((unsigned char)s[i - 1] & 0xc0) == 0x80) i--, back++;
    if (i && (unsigned char)s[i - 1] >= 0xc0 && rds_utf8_len((const unsigned char *)s + i - 1, len - i + 1) != back + 1)
        s[i - 1] = 0;
}

/* buf[0..len): 1 and *r filled if it is a record, else 0. */
static int rds_parse(const char *buf, size_t len, struct rds_record *r) {
    const char *p = buf, *end = buf + len;
    size_t m = strlen(RDS_MAGIC);
    memset(r, 0, sizeof *r);
    if (len < m || memcmp(buf, RDS_MAGIC, m)) return 0;
    p += m;
    if (p < end && *p == '\r') p++;
    if (p < end && *p != '\n') return 0;
    while (p < end) {
        const char *line = p, *nl = memchr(p, '\n', (size_t)(end - p)), *eq;
        size_t ll = nl ? (size_t)(nl - line) : (size_t)(end - line), k, v;
        p = nl ? nl + 1 : end;
        if (ll && line[ll - 1] == '\r') ll--;
        if (!(eq = memchr(line, '=', ll))) continue;
        k = (size_t)(eq - line);
        v = ll - k - 1;
        if (k == 3 && !memcmp(line, "seq", 3)) {
            char t[16];
            rds_clean(t, sizeof t, eq + 1, v);
            r->seq = (unsigned)strtoul(t, NULL, 10);
        } else if (k == 2 && !memcmp(line, "ps", 2)) rds_clean(r->ps, sizeof r->ps, eq + 1, v);
        else if (k == 2 && !memcmp(line, "rt", 2)) rds_clean(r->rt, sizeof r->rt, eq + 1, v);
        else if (k == 6 && !memcmp(line, "artist", 6)) rds_clean(r->artist, sizeof r->artist, eq + 1, v);
        else if (k == 5 && !memcmp(line, "title", 5)) rds_clean(r->title, sizeof r->title, eq + 1, v);
    }
    return 1;
}

/* The record in `path`: 1 and *r filled, or 0 (no file, too large, or not a record). */
static int rds_read(const char *path, struct rds_record *r) {
    char buf[RDS_MAX_FILE];
    struct stat st;
    ssize_t n;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    memset(r, 0, sizeof *r);
    if (fd < 0) return 0;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size >= RDS_MAX_FILE) {
        close(fd);
        return 0;
    }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    return n > 0 && rds_parse(buf, (size_t)n, r);
}

/* The line for the radio's state: `fm` set on FM, `ps_shown` the PS the radio shows (may be empty), `r` the record
 * (NULL: no file). Empty when nothing is to be shown. */
static void rds_line_text(int fm, const char *ps_shown, const struct rds_record *r, char *out, size_t n) {
    char shown[RDS_PS];
    out[0] = 0;
    if (!fm || !r || !ps_shown) return;
    rds_clean(shown, sizeof shown, ps_shown, strlen(ps_shown));
    if (!shown[0]) return;
    if (r->artist[0] && r->title[0]) snprintf(out, n, "%s - %s", r->artist, r->title);
    else snprintf(out, n, "%s", r->rt);
    rds_utf8_cut(out);
}

/* A setting from shell-style files (KEY=value, KEY="value" or KEY='value', one per line, '#' comments), the last
 * of `nfiles` files that sets it winning, as the shell scripts read wcp.conf, then each wcp.d file, then the local copy. Returns
 * 1 and the value in out, or 0 if none sets it. Nothing in the files is run or expanded. */
static int rds_conf_value(const char *const *files, int nfiles, const char *key, char *out, size_t n) {
    int found = 0, f;
    size_t kl = strlen(key);
    for (f = 0; f < nfiles; f++) {
        char line[256];
        FILE *fp = fopen(files[f], "r");
        if (!fp) continue;
        while (fgets(line, sizeof line, fp)) {
            char *p = line, *v, q = 0;
            size_t k = 0;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, key, kl) || p[kl] != '=') continue;
            v = p + kl + 1;
            if (*v == '"' || *v == '\'') q = *v++;
            while (v[k] && v[k] != '\n' && v[k] != '\r' &&
                   (q ? v[k] != q : (v[k] != ' ' && v[k] != '\t' && v[k] != '#')))
                k++;
            if (k >= n) k = n - 1;
            memcpy(out, v, k);
            out[k] = 0;
            found = 1;
        }
        fclose(fp);
    }
    return found;
}

#endif
