/* The radio's load over an interval (sysload.h). */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sysload.h"

static int read_file(const char *path, char *b, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r;
    if (fd < 0) return -1;
    r = read(fd, b, n - 1);
    close(fd);
    if (r <= 0) return -1;
    b[r] = 0;
    return 0;
}

/* One /proc/<pid>/stat: "pid (comm) state ppid ... utime stime cutime cstime ... starttime ...". The name may hold
 * spaces and parentheses, so the fields are counted from the last ')'. */
static int parse_proc(const char *b, struct sl_proc *p) {
    const char *open = strchr(b, '('), *close = strrchr(b, ')'), *s;
    unsigned long long v[20];
    size_t len;
    int i;
    char *e;
    if (!open || !close || close < open) return -1;
    p->pid = atoi(b);
    len = (size_t)(close - open - 1);
    if (len > sizeof p->comm - 1) len = sizeof p->comm - 1;
    memcpy(p->comm, open + 1, len);
    p->comm[len] = 0;
    s = close + 1;
    while (*s == ' ') s++;
    if (*s) s++; /* the state letter */
    for (i = 0; i < 20; i++) {
        while (*s == ' ') s++;
        if (!*s) return -1;
        v[i] = strtoull(s, &e, 10);
        if (e == s) { /* negative values (priority, nice) */
            if (*s == '-') { strtoll(s, &e, 10); v[i] = 0; }
            if (e == s) return -1;
        }
        s = e;
    }
    /* after the state: ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime(10) stime cutime cstime
     * priority nice threads itrealvalue starttime(18) */
    p->ticks = v[10] + v[11] + v[12] + v[13];
    p->start = v[18];
    return p->pid > 0 ? 0 : -1;
}

int sl_take(struct sl_snap *s, const char *root, int procs) {
    char path[300], b[1024];
    DIR *d;
    struct dirent *e;
    s->ok = 0;
    s->n = 0;
    snprintf(path, sizeof path, "%s/stat", root);
    if (read_file(path, b, sizeof b) ||
        sscanf(b, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &s->cpu[0], &s->cpu[1], &s->cpu[2], &s->cpu[3],
               &s->cpu[4], &s->cpu[5], &s->cpu[6], &s->cpu[7]) < 4)
        return -1;
    s->ok = 1;
    if (!procs || !(d = opendir(root))) return 0;
    while ((e = readdir(d)) && s->n < SL_MAX_PROCS) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        snprintf(path, sizeof path, "%s/%s/stat", root, e->d_name);
        if (read_file(path, b, sizeof b) == 0 && parse_proc(b, &s->p[s->n]) == 0) s->n++;
    }
    closedir(d);
    return 0;
}

static unsigned long long total_of(const struct sl_snap *s) {
    unsigned long long t = 0;
    int i;
    for (i = 0; i < 8; i++) t += s->cpu[i];
    return t;
}

int sl_busy(const struct sl_snap *a, const struct sl_snap *b) {
    unsigned long long ta, tb, ia, ib;
    if (!a->ok || !b->ok) return -1;
    ta = total_of(a), tb = total_of(b), ia = a->cpu[3] + a->cpu[4], ib = b->cpu[3] + b->cpu[4];
    if (tb <= ta || ib < ia) return -1;
    return (int)(100 * ((tb - ta) - (ib - ia)) / (tb - ta));
}

/* A share as text: one decimal below 10%. */
static void pct(char *o, size_t n, unsigned long long part, unsigned long long total) {
    double v = total ? 100.0 * (double)part / (double)total : 0;
    snprintf(o, n, v < 10 ? "%.1f%%" : "%.0f%%", v);
}

/* The process's ticks in the interval: since a for one that was there, all of them for one started since. */
static unsigned long long delta_of(const struct sl_snap *a, const struct sl_proc *p) {
    int i;
    for (i = 0; i < a->n; i++)
        if (a->p[i].pid == p->pid && a->p[i].start == p->start)
            return p->ticks >= a->p[i].ticks ? p->ticks - a->p[i].ticks : 0;
    return p->ticks;
}

#define SL_GROUPS 6
static const char *const group_name[SL_GROUPS] = { "carplayservice", "weston", "pulseaudio", "wcpd", "hostapd", "scripts" };

void sl_line(const struct sl_snap *a, const struct sl_snap *b, int self, char *out, size_t n) {
    unsigned long long total, grp[SL_GROUPS] = { 0 }, top_d[3] = { 0 };
    const char *top_name[3] = { NULL, NULL, NULL };
    char t1[16], t2[16];
    size_t used;
    int busy = sl_busy(a, b), i, g, k;
    out[0] = 0;
    if (busy < 0) return;
    total = total_of(b) - total_of(a);
    for (i = 0; i < b->n; i++) {
        const struct sl_proc *p = &b->p[i];
        unsigned long long d = delta_of(a, p);
        if (p->pid == self) g = 0;
        else if (!strcmp(p->comm, "weston")) g = 1;
        else if (!strcmp(p->comm, "pulseaudio")) g = 2;
        else if (!strcmp(p->comm, "wcpd")) g = 3;
        else if (!strcmp(p->comm, "hostapd")) g = 4;
        else if (!strcmp(p->comm, "sh")) g = 5;
        else g = -1;
        if (g >= 0) { grp[g] += d; continue; }
        for (k = 0; k < 3; k++) /* the three busiest of the rest */
            if (d > top_d[k]) {
                memmove(&top_d[k + 1], &top_d[k], (2 - k) * sizeof top_d[0]);
                memmove(&top_name[k + 1], &top_name[k], (2 - k) * sizeof top_name[0]);
                top_d[k] = d; top_name[k] = p->comm;
                break;
            }
    }
    pct(t1, sizeof t1, b->cpu[5] - a->cpu[5], total);
    pct(t2, sizeof t2, b->cpu[6] - a->cpu[6], total);
    snprintf(out, n, "CPU %d%% busy (irq %s, softirq %s)", busy, t1, t2);
    for (g = 0; g < SL_GROUPS; g++) {
        used = strlen(out);
        pct(t1, sizeof t1, grp[g], total);
        snprintf(out + used, n - used, "%s%s %s", g ? ", " : "; ", group_name[g], t1);
    }
    for (k = 0; k < 3 && top_name[k]; k++) {
        used = strlen(out);
        pct(t1, sizeof t1, top_d[k], total);
        snprintf(out + used, n - used, "%s%s %s", k ? ", " : "; others: ", top_name[k], t1);
    }
}
