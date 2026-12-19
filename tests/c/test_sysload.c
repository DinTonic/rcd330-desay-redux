/*
 * The radio's load over an interval (src/libwcp-carplay/sysload.c), against a made-up /proc: two snapshots, the busy
 * share, the groups (this process, weston, pulseaudio, wcpd, hostapd, the shells), the three busiest others, a process
 * started in between, a pid used again, and a name with spaces and parentheses.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sysload.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char root[256];
static void put(const char *rel, const char *text) {
    char p[512], d[512];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", root, rel);
    snprintf(d, sizeof d, "%s", p);
    *strrchr(d, '/') = 0;
    mkdir(d, 0755);
    f = fopen(p, "w");
    if (!f) { perror(p); exit(2); }
    fputs(text, f);
    fclose(f);
}
/* A /proc/<pid>/stat line with the times that matter. */
static void proc(int pid, const char *comm, unsigned ut, unsigned st, unsigned cut, unsigned cst, unsigned start) {
    char rel[32], t[512];
    snprintf(rel, sizeof rel, "%d/stat", pid);
    snprintf(t, sizeof t, "%d (%s) S 1 %d %d 0 -1 4194560 100 0 0 0 %u %u %u %u 13 -7 4 0 %u 1000000 50 4294967295\n",
             pid, comm, pid, pid, ut, st, cut, cst, start);
    put(rel, t);
}
static void gone(int pid) {
    char p[512];
    snprintf(p, sizeof p, "%s/%d/stat", root, pid); unlink(p);
    snprintf(p, sizeof p, "%s/%d", root, pid); rmdir(p);
}

int main(void) {
    static struct sl_snap a, b;
    char line[600];
    snprintf(root, sizeof root, "/tmp/test_sysload.%d", (int)getpid());
    mkdir(root, 0755);

    /* Before: idle 8000 of 10000 ticks. */
    put("stat", "cpu  1000 0 600 8000 200 50 150 0 0 0\ncpu0 1000 0 600 8000 200 50 150 0 0 0\nintr 1\n");
    proc(100, "carplayservice", 300, 100, 0, 0, 5);
    proc(200, "weston", 50, 50, 0, 0, 6);
    proc(300, "sh", 1, 1, 40, 40, 7);
    proc(301, "sh", 1, 1, 0, 0, 8);
    proc(400, "app) x (y", 10, 0, 0, 0, 9);
    proc(500, "ksoftirqd/0", 0, 20, 0, 0, 2);
    proc(700, "old", 5, 5, 0, 0, 10);
    proc(800, "pulseaudio", 10, 10, 0, 0, 11);
    CHECK(sl_take(&a, root, 1) == 0 && a.ok && a.n == 8);
    CHECK(sl_busy(&a, &a) == -1); /* no interval */

    /* A minute later: 6000 more ticks, of which 1500 idle and 300 iowait: 70% busy. */
    put("stat", "cpu  3500 0 1900 9500 500 110 490 0 0 0\n");
    proc(100, "carplayservice", 1600, 500, 0, 0, 5);  /* +1700 */
    proc(200, "weston", 260, 140, 0, 0, 6);           /* +300 */
    proc(300, "sh", 2, 2, 60, 58, 7);                 /* +40 */
    proc(301, "sh", 1, 1, 0, 0, 8);                   /* +0 */
    proc(400, "app) x (y", 250, 50, 0, 0, 9);         /* +290 */
    proc(500, "ksoftirqd/0", 0, 140, 0, 0, 2);        /* +120 */
    gone(700);
    proc(700, "reused", 30, 0, 0, 0, 900);            /* a new process on an old pid: all 30 */
    proc(900, "newcomer", 60, 0, 0, 0, 950);          /* started in between: all 60 */
    proc(800, "pulseaudio", 40, 40, 0, 0, 11);        /* +60 */
    proc(950, "hostapd", 3, 3, 0, 0, 12);             /* new: 6 */
    CHECK(sl_take(&b, root, 1) == 0 && b.n == 10);
    CHECK(sl_busy(&a, &b) == 70);
    sl_line(&a, &b, 100, line, sizeof line);
    printf("  %s\n", line);
    CHECK(!strncmp(line, "CPU 70% busy (irq 1.0%, softirq 5.7%); ", 39));
    CHECK(strstr(line, "carplayservice 28%, weston 5.0%, pulseaudio 1.0%, wcpd 0.0%, hostapd 0.1%, scripts 0.7%") != NULL);
    CHECK(strstr(line, "; others: app) x (y 4.8%, ksoftirqd/0 2.0%, newcomer 1.0%") != NULL);
    CHECK(!strstr(line, "reused")); /* fourth of the others */

    /* Without processes: only the CPU. */
    CHECK(sl_take(&b, root, 0) == 0 && b.n == 0 && sl_busy(&a, &b) == 70);
    /* No /proc/stat: nothing. */
    {
        char p[512];
        snprintf(p, sizeof p, "%s/stat", root); unlink(p);
        CHECK(sl_take(&b, root, 1) == -1 && !b.ok);
        sl_line(&a, &b, 100, line, sizeof line);
        CHECK(line[0] == 0);
    }
    if (system("true") == 0) { char c[300]; snprintf(c, sizeof c, "rm -rf %s", root); if (system(c)) {} }
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
