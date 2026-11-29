/*
 * libwcp-info.so - one row in Settings > System information for the stock SW0317 Settings app
 * (sv.g5.mib2.setting, bin/setting, md5 ef39e20f6e43133fbbd3a2f04044be4b): "Wireless CarPlay: 330 Air <version>".
 * Findings and addresses: docs/how-it-works.md ("System information").
 *
 * Loaded by the program itself, as libwcp-radio.so is by the radio app: wcp-init's RAM copy of bin/setting names
 * /svp/wcp/libwcp-info.so in place of its first needed library, libGeneralCtrls-kanzi.so, which this library needs
 * in turn. The program keeps its stock path, so appmgr's stop (pidof) still finds it.
 *
 * SysInfoDlg::UpdateInfo (0x3da94, read with REA/Ghidra) fills the screen's six text rows
 * (Allobject/Text_Enter_x1..x6, ISkStaticTextCtrl* at this + 0x44 + 8 * k): part number, hardware, software, then
 * Bluetooth when this + 0x24 is set, then Apple CarPlay. SysInfoDlg::Init gives the used rows the light font and
 * hides the others, so the row after Apple CarPlay (4, or 5 with Bluetooth) is free. UpdateInfo is called directly
 * from OnToStageFinished and UpdateLanguage, so it is wrapped in place: its first two words jump here, and a
 * trampoline runs them and goes on at the third. After the stock code, the free row is set up as Init sets up a
 * used one (light font, the text, shown).
 *
 * The same technique, row layout and vtable slots as dniHze's Settings hook for SW0317/SW0394
 * (desay-rcd330-android-auto, i18n/lib/settings.cpp, GPL-3.0-or-later), checked again on SW0318 and SW0317
 * (SW0317's UpdateInfo is SW0318's instruction for instruction, 0xef8 later; only string IDs and literals differ).
 *
 * Safety: the "Update software" button is on this screen, so any doubt means stock.
 *  - Only in bin/setting, only when every guard word below is this build's, and only after wcp-init has checked
 *    the program's MD5 (stock and patched copy).
 *  - wcp-off or info-off: nothing is changed.
 *  - Each pass through the wrapped UpdateInfo counts as failed until it returns (info-fails); WCP_MAX_FAILS in a
 *    row and the screen is stock from the next start, until a wcp-info-on card.
 *  - No version file, or one with unexpected characters: the stock screen, unchanged.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define LOG_PATH "/storage/data/wcp/info.log"     /* capped by wcp-init */
#define FAILS_PATH "/storage/data/wcp/info-fails" /* wrapped UpdateInfo calls that never returned, in a row */
#define OFF_PATH "/storage/data/wcp/info-off"     /* a wcp-info-off card */
#define WCP_OFF_PATH "/storage/data/wcp/wcp-off"  /* a wcp-off card */
#define VERSION_PATH "/svp/wcp/version"           /* written by scripts/package.py */
#define WCP_MAX_FAILS 3                           /* as WCP_MAX_BOOT_FAILS */
#define CAPTION "Wireless CarPlay:330 Air" /* no space, as the stock rows ("Software:0317") */

/* setting SW0317 (ET_EXEC, fixed addresses). */
#define A_UPDATE_INFO 0x3da94
#define ROWS 0x44   /* ISkStaticTextCtrl* of row k at this + ROWS + 8 * k */
#define HAS_BT 0x24 /* the Bluetooth row is shown */
#define C_NODE 0x38 /* ISkStaticTextCtrl: its ISkObjectNode */
#define C_SET_TEXT 0x40 /* SetText(const char *, int) */
#define C_SET_VISIBLE 0x30
#define N_SET_FONT 0x168 /* ISkObjectNode: font by name, as Init sets it on the used rows */
static const struct { uintptr_t addr; uint32_t w[3]; int n; } guards[] = {
    { A_UPDATE_INFO, { 0xe59f1670, 0xe92d4ff0, 0xe24dd02c }, 3 }, /* ldr r1, [pc, #1648]; push; sub sp, #44 */
    { 0x3dae0, { 0xe5987044 }, 1 },                               /* ldr r7, [r8, #0x44]: row 0 */
    { 0x3dce8, { 0xe5983024 }, 1 },                               /* ldr r3, [r8, #0x24]: Bluetooth shown */
    { 0x3ddcc, { 0xe088818a }, 1 },                               /* add r8, r8, sl, lsl #3: CarPlay's row ... */
    { 0x3ddd4, { 0xe5988044 }, 1 },                               /* ... ldr r8, [r8, #0x44] */
    { 0x3e10c, { 0x0002131c }, 1 },                               /* the first word's literal */
};

#define VF(o, off) (((void **)*(void **)(o))[(off) / 4])

static FILE *log_file;
static void wlog(const char *fmt, ...) {
    char m[300]; va_list ap; struct timespec t;
    va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    fprintf(stderr, "[wcp-info] %s\n", m);
    if (log_file) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        fprintf(log_file, "[%ld.%02ld] [wcp-info] %s\n", (long)t.tv_sec, t.tv_nsec / 10000000L, m);
    }
}

static int read_fails(void) {
    char b[16] = ""; int fd = open(FAILS_PATH, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { ssize_t k = read(fd, b, sizeof b - 1); if (k > 0) b[k] = 0; close(fd); }
    return atoi(b);
}
static void write_fails(int f) {
    char b[16]; int fd = open(FAILS_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    snprintf(b, sizeof b, "%d\n", f);
    if (fd >= 0) { if (write(fd, b, strlen(b)) > 0) fsync(fd); close(fd); }
}

/* The version, one line of letters, digits and . - _ ( ) and spaces; "" when missing or anything else. */
static void read_version(char *v, size_t n) {
    int fd = open(VERSION_PATH, O_RDONLY | O_CLOEXEC); ssize_t k; char *c;
    v[0] = 0;
    if (fd < 0) return;
    k = read(fd, v, n - 1);
    close(fd);
    v[k > 0 ? k : 0] = 0;
    v[strcspn(v, "\r\n")] = 0;
    for (c = v; *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
              strchr(".-_() ", *c))) { v[0] = 0; return; }
}

typedef void (*method0)(void *);
static method0 orig_update_info; /* the trampoline */
static int fails;                /* info-fails when this start began */

static void hook_update_info(void *self) {
    static int logged;
    char version[48], text[96]; void *ctrl, *node; int row;
    write_fails(fails + 1); /* until this returns */
    orig_update_info(self);
    read_version(version, sizeof version);
    row = *(int *)((char *)self + HAS_BT) ? 5 : 4;
    ctrl = *(void **)((char *)self + ROWS + 8 * row);
    if (version[0] && ctrl) {
        snprintf(text, sizeof text, "%s %s", CAPTION, version);
        if ((node = ((void *(*)(void *))VF(ctrl, C_NODE))(ctrl)))
            ((void (*)(void *, const char *))VF(node, N_SET_FONT))(node, "FZHT_GB18030-Light");
        ((void (*)(void *, const char *, int))VF(ctrl, C_SET_TEXT))(ctrl, text, 0);
        ((void (*)(void *, int))VF(ctrl, C_SET_VISIBLE))(ctrl, 1);
        if (!logged) { logged = 1; wlog("row %d: %s", row, text); }
    } else if (!logged) { logged = 1; wlog("no row: %s", version[0] ? "no text control" : "no version file"); }
    write_fails(fails);
}

/* "ldr pc, [pc, #-4]" and the address: a jump from addr to target. */
static int write_jump(uintptr_t addr, const void *target) {
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t start = addr & ~(uintptr_t)(page - 1), end = (addr + 8 + page - 1) & ~(uintptr_t)(page - 1);
    uint32_t *p = (uint32_t *)addr;
    if (mprotect((void *)start, end - start, PROT_READ | PROT_WRITE | PROT_EXEC)) return -1;
    p[0] = 0xe51ff004u;
    p[1] = (uint32_t)(uintptr_t)target;
    __builtin___clear_cache((char *)p, (char *)(p + 2));
    mprotect((void *)start, end - start, PROT_READ | PROT_EXEC);
    return 0;
}

/* The stock function's first two words, then a jump to its third. The first is "ldr r1, [pc, #1648]" (checked
 * above): it is moved as "ldr r1, [pc, #8]" reading a copy of its literal placed after the jump. */
static method0 trampoline(uintptr_t addr) {
    const uint32_t *f = (const uint32_t *)addr;
    uint32_t imm = f[0] & 0xfff, at = (f[0] & (1u << 23)) ? addr + 8 + imm : addr + 8 - imm;
    uint32_t *t = mmap(NULL, 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t == MAP_FAILED) return NULL;
    t[0] = 0xe59f0008u | (f[0] & 0xf000u); /* ldr rd, [pc, #8] -> t[4] */
    t[1] = f[1];
    t[2] = 0xe51ff004u;                    /* ldr pc, [pc, #-4] */
    t[3] = addr + 8;
    t[4] = *(const uint32_t *)(uintptr_t)at;
    __builtin___clear_cache((char *)t, (char *)(t + 5));
    return (method0)t;
}

__attribute__((constructor)) static void init(void) {
    char exe[256]; ssize_t n; size_t i; int k;
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    if (!strstr(exe, "sv.g5.mib2.setting/bin/setting")) return; /* only ever meant for the Settings app */
    {
        int fd = open(LOG_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0 && !(log_file = fdopen(fd, "a"))) close(fd);
        if (log_file) setvbuf(log_file, NULL, _IOLBF, 0);
    }
    if (!access(WCP_OFF_PATH, F_OK) || !access(OFF_PATH, F_OK)) {
        wlog("switched off (%s); stock", access(WCP_OFF_PATH, F_OK) ? "wcp-info-off" : "wcp-off");
        return;
    }
    if ((fails = read_fails()) >= WCP_MAX_FAILS) {
        wlog("System information failed %d times (info-fails); stock until a wcp-info-on card", fails);
        return;
    }
    for (i = 0; i < sizeof guards / sizeof guards[0]; i++)
        for (k = 0; k < guards[i].n; k++)
            if (((const uint32_t *)guards[i].addr)[k] != guards[i].w[k]) {
                wlog("not the SW0317 code at 0x%lx (0x%08x); stock", (unsigned long)guards[i].addr + 4 * k,
                     ((const uint32_t *)guards[i].addr)[k]);
                return;
            }
    if (!(orig_update_info = trampoline(A_UPDATE_INFO)) || write_jump(A_UPDATE_INFO, (const void *)hook_update_info)) {
        wlog("patching failed; stock");
        return;
    }
    wlog("loaded in %s; System information gets the 330 Air row", exe);
}
