/*
 * The radio's load over an interval, for carplay.log during CarPlay sessions (wcp_carplay.c's stats thread): the CPU
 * from /proc/stat and each process's CPU time from /proc/<pid>/stat, grouped. Two snapshots a minute apart give one
 * line. Natively tested against a made-up /proc (tests/c/test_sysload.c).
 */
#ifndef SYSLOAD_H
#define SYSLOAD_H
#include <stddef.h>

#define SL_MAX_PROCS 512 /* the radio runs about 170 processes */

struct sl_proc {
    int pid;
    unsigned long long start; /* starttime: tells a reused pid apart */
    unsigned long long ticks; /* utime + stime + cutime + cstime: its own time and its ended children's */
    char comm[17];
};
struct sl_snap {
    int ok;                    /* /proc/stat was read */
    unsigned long long cpu[8]; /* user nice system idle iowait irq softirq steal */
    int n;                     /* processes in p; 0 when taken without them */
    struct sl_proc p[SL_MAX_PROCS];
};

/* Reads ROOT/stat and, when procs is set, ROOT/<pid>/stat of every process. 0, or -1 when ROOT/stat cannot be read. */
int sl_take(struct sl_snap *s, const char *root, int procs);
/* Busy share of the CPU from a to b in percent (0-100), or -1 without a valid interval. */
int sl_busy(const struct sl_snap *a, const struct sl_snap *b);
/* The interval from a to b in one line, shares of the CPU's time:
 * "CPU 72% busy (irq 2.0%, softirq 9.0%); carplayservice 38%, weston 8.0%, pulseaudio 3.0%, wcpd 0.3%, hostapd 0.1%,
 *  scripts 0.4%; others: appconnect.stoc 5.0%, statusbar 2.0%, ksoftirqd/0 1.0%"
 * self is this process (carplayservice); scripts are all shells ("sh") with what they ran. Empty without a valid
 * interval. */
void sl_line(const struct sl_snap *a, const struct sl_snap *b, int self, char *out, size_t n);

#endif
