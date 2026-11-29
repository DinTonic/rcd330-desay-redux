/*
 * libwcp-appconnect.so - LD_PRELOAD helper for the stock SW0317 App-Connect app (appconnect, md5
 * 6e2d0e161630f6f2427714123cebf545). Findings and addresses: docs/how-it-works.md.
 *
 * 1. Name. With the dongle in, connectionservice reports it as a non-Apple phone named after its USB
 *    manufacturer ("Realtek"), and appconnect shows that name. appconnect asks for it through
 *    SVPConnectionService_Client::Get_Phone_Name(), reached through a vtable slot that libconnection.so fills by
 *    symbol, so defining the symbol here replaces it. For the dongle only, the answer becomes the phone wcpd is
 *    connecting or connected to, else the last phone used (/tmp/run/wcp/ui-state), else "CarPlay".
 * 2. Refresh. appconnect keeps the name (CAppconnectDataMgr +0x90) and asks again only when it is empty. When
 *    ui-state changes, a watcher thread posts WCP_EVT to the app's own event queue. On the UI thread (in
 *    SVPAppFw_GUI_UI::OnProcEvent, also filled by symbol) that empties the kept name, then event 0x15, the
 *    stock "phone connected" event, redraws it.
 * 3. Phones button. When the main dialog loads its bottom bar (SVPBaseDlg::LoadRelativeNode, imported), a
 *    "Phones" button is added beside Info, made from the bar's own Close-Connection prefab and placed where
 *    that button sits, with what the kzb's placeholder gives the stock button (hit area, size, images) and the
 *    radio's station-list icon. With the dongle in, the stock Close-Connection button is hidden: during
 *    wireless CarPlay it would reset the radio's USB port and so the dongle. The button opens a pop-up drawn
 *    like the radio's FM/AM band pop-up: one row per phone and "Add phone". A row sends "select <addr>" or
 *    "pair" to wcpd on /tmp/run/wcp/ui.sock. A phone's row ends in a cross: a first tap asks "Forget this
 *    phone?" on the row, a second within DEL_ARM_SECS sends "forget <addr>".
 *
 * Everything that uses an appconnect address is checked against that build's instruction words first; on any
 * difference only the name (1) stays on, and nothing in appconnect's code or memory is written.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define RUN_DIR "/tmp/run/wcp"
#define UI_STATE RUN_DIR "/ui-state"
#define UI_SOCK RUN_DIR "/ui.sock"
#define LOG_PATH "/storage/data/wcp/appconnect.log" /* capped by wcp-init */
#define FAILS_PATH "/storage/data/wcp/appconnect-fails" /* the wrapper's count of starts whose UI never ran */
#define PHONES_PATH "/storage/data/wcp/phones"         /* wcpd's paired phones: addr, order, wifi, name */
#define FAKE_PATH "/storage/data/wcp/appconnect-fake"  /* emulator test: the current device is taken as the dongle */
#define WCP_EVT 0x5701                              /* not used by appconnect or the app framework */
#define WCP_KICK 0x5702                             /* ours too: kick_buttons */
#define WCP_DISARM 0x5703                           /* ours too: a cross's "Forget ...?" timed out */
#define DEL_ARM_SECS 5
#define EVT_ANDROID_CONNECTED 0x15                  /* CAppconnectMainDlg::OnEvent: reloads the name */
#define MAX_PHONES 8
#define MAX_ROWS (MAX_PHONES + 1)
#define PREFAB_BUTTON "kzb://VW_MP2017/Prefabs/Btn_AppConnect_Close_Connection_Prefab"
#define TOP "Scene/Allobject" /* the bar's parent, same coordinates (the bar is at its origin) */
#define BAR TOP "/UMP_AppConnect_Node"

/* appconnect SW0317 (ET_EXEC, fixed addresses, from its symbol table), each checked against its first words
 * before use. The functions' code is the same as SW0318's; only the addresses moved. */
#define A_DATAMGR_SINGLETON 0x7cac8 /* SVPSingleton<CAppconnectDataMgr>::ms_pSingleton */
#define A_CLEAR_NAME 0x34b8c        /* CAppconnectDataMgr::SVPClearConnectDeviceName() */
#define A_IS_ANDROID 0x2ce08        /* CAppconnectMainDlg::SVPIsAndriodDevice() */
#define A_MAINDLG_VTABLE 0x7a968    /* vtable for CAppconnectMainDlg (0x7a960), address point */
static const struct { uintptr_t addr; uint32_t w[3]; } guards[] = {
    { A_CLEAR_NAME, { 0xe59f100c, 0xe2800090, 0xe3a02000 } },
    { A_IS_ANDROID, { 0xe92d4070, 0xe59f405c, 0xe59f305c } },
    { 0x35ef0, { 0xe92d45f0, 0xe24dd024, 0xe59fa28c } }, /* SVPGetConnectDeviceName: +0x90 is the kept name */
};

/* Interface slots (byte offsets into the vtable), from the vtables of SkObjectNodePrivate (libUICore-kanzi)
 * and SkButtonBaseRef's ISkButton part (libGeneralCtrls-kanzi). */
#define N_ADD_CHILD 0x44
#define N_SHOW 0x5c
#define N_IS_SHOW 0x60
#define N_IS_NULL 0x40
#define N_SET_TEXT 0xbc
#define N_KZU 0x50 /* SkObjectNodePrivate's KzuObjectNode* */
/* ISkButton slots (secondary vtable of SkButtonBaseRef, address point +0x118 in SW0317's libGeneralCtrls-kanzi,
 * +0x110 in SW0318's: the primary part gained two entries; these slots, counted from the address point, did not move). */
#define B_CANCEL_DESTROY_CB 0x0c /* SkRefObject<ISkButton>::CancelDestroyBackCallFun(unsigned long) */
#define B_SET_ENABLED 0x20
#define B_IS_ENABLED 0x24
#define B_SHOW 0x30
#define VF(o, off) (((void **)*(void **)(o))[(off) / 4])

static FILE *log_file;
static void wlog(const char *fmt, ...) {
    char m[400]; va_list ap; struct timespec t;
    va_start(ap, fmt); vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    fprintf(stderr, "[wcp-appconnect] %s\n", m);
    if (log_file) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        fprintf(log_file, "[%ld.%02ld] [wcp-appconnect] %s\n", (long)t.tv_sec, t.tv_nsec / 10000000L, m);
    }
}

/* ---- ui-state, as written by wcpd (src/wcp/src/phones.rs, ui_state) ---- */

struct phone { char addr[18]; int active; char name[72]; };
struct ui {
    int valid;
    char state[16], name[72], last[72];
    int n; struct phone p[MAX_PHONES];
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct ui ui; /* under lock */
static char dongle_names[128] = "Realtek"; /* USB manufacturer strings of supported dongles, '|' separated */
static volatile int dongle_current;        /* the device appconnect shows is the dongle */
static volatile int carplay_wireless;      /* appconnect shows an Apple device the CarPlay service has no name for */
static int addresses_ok;
static const char *label_phones = "Phones", *label_add = "+ Add phone", *label_forget = "Forget this phone?";

static void copy_field(char *dst, size_t n, const char *src) { snprintf(dst, n, "%s", src); }

static void parse_ui(const char *text, struct ui *u) {
    const char *l = text;
    memset(u, 0, sizeof *u);
    u->valid = 1;
    while (*l) {
        const char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l) : strlen(l); char line[160];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, l, len); line[len] = 0;
        if (!strncmp(line, "state=", 6)) copy_field(u->state, sizeof u->state, line + 6);
        else if (!strncmp(line, "name=", 5)) copy_field(u->name, sizeof u->name, line + 5);
        else if (!strncmp(line, "last=", 5)) copy_field(u->last, sizeof u->last, line + 5);
        else if (!strncmp(line, "phone=", 6) && u->n < MAX_PHONES) {
            char *a = line + 6, *b = strchr(a, '|'), *c = b ? strchr(b + 1, '|') : NULL;
            if (c && b - a == 17) {
                struct phone *p = &u->p[u->n++];
                memcpy(p->addr, a, 17); p->addr[17] = 0;
                p->active = b[1] == '1';
                copy_field(p->name, sizeof p->name, c + 1);
            }
        }
        if (!e) break;
        l = e + 1;
    }
}

static const char *label_idle = "CarPlay";
static char reg_last[72]; /* the most recently used phone in PHONES_PATH, for before wcpd writes ui-state */
static int fake;          /* FAKE_PATH existed at start */

/* The last phone's name from wcpd's own list: lines "addr<TAB>order<TAB>wifi<TAB>name", the highest order last used. */
static void read_registry(void) {
    char line[160], best[72] = ""; unsigned long top = 0; FILE *f = fopen(PHONES_PATH, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *o = strchr(line, '\t'), *w = o ? strchr(o + 1, '\t') : NULL, *n = w ? strchr(w + 1, '\t') : NULL;
        unsigned long order;
        if (!n) continue;
        order = strtoul(o + 1, NULL, 10);
        n[strcspn(n, "\r\n")] = 0;
        if (n[1] && order >= top) { top = order; copy_field(best, sizeof best, n + 1); }
    }
    fclose(f);
    pthread_mutex_lock(&lock); copy_field(reg_last, sizeof reg_last, best); pthread_mutex_unlock(&lock);
}

/* The name to show for the dongle: the phone in use, else the last one, else WCP_UI_IDLE ("CarPlay": no phone
 * paired yet, or wcpd not running). Never the dongle's own "Realtek". Called with lock held. */
static const char *shown_name(void) {
    if (ui.valid && (!strcmp(ui.state, "connecting") || !strcmp(ui.state, "connected")) && ui.name[0]) return ui.name;
    if (ui.valid && ui.last[0]) return ui.last;
    if (reg_last[0]) return reg_last; /* wcpd not running yet (or any more): the phone used last */
    return label_idle;
}

static int is_dongle_name(const char *s) {
    const char *p = dongle_names; size_t n = strlen(s);
    if (!n) return 0;
    while (*p) {
        const char *e = strchr(p, '|'); size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, s, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* ---- 1. the name ---- */

/* std::string SVPConnectionService_Client::Get_Phone_Name(): the string is returned through r0, this in r1. */
void _ZN27SVPConnectionService_Client14Get_Phone_NameEv(void *ret, void *self) {
    static void (*real)(void *, void *);
    static void *(*assign)(void *, const char *, size_t);
    const char *got, *name; char copy[72];
    if (!real) real = (void (*)(void *, void *))dlsym(RTLD_NEXT, "_ZN27SVPConnectionService_Client14Get_Phone_NameEv");
    if (!assign) assign = (void *(*)(void *, const char *, size_t))dlsym(RTLD_DEFAULT, "_ZNSs6assignEPKcj");
    real(ret, self);
    got = *(const char **)ret; /* libstdc++'s reference-counted std::string: a pointer to the characters */
    if (fake && got && !is_dongle_name(got)) wlog("fake: device \"%s\" taken as the dongle", got);
    if (!got || (!is_dongle_name(got) && !fake)) {
        if (dongle_current) wlog("device \"%s\" is not the dongle", got ? got : "");
        dongle_current = 0;
        return;
    }
    dongle_current = 1;
    pthread_mutex_lock(&lock);
    name = shown_name();
    copy_field(copy, sizeof copy, name ? name : "");
    pthread_mutex_unlock(&lock);
    if (copy[0] && assign) {
        assign(ret, copy, strlen(copy));
        wlog("name \"%s\" shown for the dongle", copy);
    }
}

/* std::string SVPCarPlay_Client::GetCarplayDeviceName() (libcarplay.so, vtable slot 0xe8, filled by symbol).
 * Once the wireless session runs, appconnect takes the dongle for an Apple device and asks the CarPlay service
 * for its name (CAppconnectDataMgr::GetConnectCarlayDevicName). The stock service learns a name only from a
 * cable, so the answer is empty and appconnect shows its fallback "Apple iPhone" (0x3614c). An empty answer
 * while wcpd runs becomes wcpd's phone; any name the stock service knows (wired CarPlay) is kept. */
void _ZN17SVPCarPlay_Client20GetCarplayDeviceNameEv(void *ret, void *self) {
    static void (*real)(void *, void *);
    static void *(*assign)(void *, const char *, size_t);
    const char *got, *name; char copy[72]; int valid;
    if (!real) real = (void (*)(void *, void *))dlsym(RTLD_NEXT, "_ZN17SVPCarPlay_Client20GetCarplayDeviceNameEv");
    if (!assign) assign = (void *(*)(void *, const char *, size_t))dlsym(RTLD_DEFAULT, "_ZNSs6assignEPKcj");
    real(ret, self);
    got = *(const char **)ret;
    if (got && got[0]) {
        if (carplay_wireless) wlog("CarPlay device \"%s\" named by the stock service", got);
        carplay_wireless = 0;
        return;
    }
    pthread_mutex_lock(&lock);
    valid = ui.valid || fake;
    name = shown_name();
    copy_field(copy, sizeof copy, name ? name : "");
    pthread_mutex_unlock(&lock);
    if (!valid || !copy[0] || !assign) return; /* wcpd not running: stock ("Apple iPhone") */
    carplay_wireless = 1;
    assign(ret, copy, strlen(copy));
    wlog("name \"%s\" shown for the wireless CarPlay device", copy);
}

/* ---- 4. no USB power cycle for the dongle ----
 * When a CarPlay session ends (CCarplayDataMgr::OnStatusChange, also OnEvent and OnDisableBtaddrChange), appconnect
 * runs DisconnectAndResetUSBThread -> CAppconnectDataMgr::ResetE522Fun (0x3429c): E522DisableSync(),
 * Choose_Technology(type), E522EnableSync(). connectionservice then cuts the port's VBUS for about 1.2 s
 * (DeviceHandle::vbusReset). Right for a wired iPhone; for the dongle it removes and recreates wlan1, after which
 * the stock mDNSResponder keeps sending on the old interface ("error 99"), the AirPlay service is never seen on
 * Wi-Fi and the phone cannot connect again (car log 25 November 2026: car off, walk away, come back). While a
 * dongle (WCP_USB_IDS) is on the port, both calls are skipped; anything else on the port is reset as stock.
 * Both are vtable slots (0x68, 0x64) that libconnection.so fills by symbol, as Get_Phone_Name above. */
static char usb_ids[256] = "0bda:c820 0bda:c821 0bda:c82a 0bda:c82b 0bda:c811 0bda:b820 0bda:b82b 0bda:8811";
static int dongle_on_port(void) {
    char path[96], v[8], p[8], id[16]; int i, found = 0; FILE *f;
    for (i = 0; i < 64 && !found; i++) { /* /sys/bus/usb/devices/<bus>-<port>: the devices on the radio's ports */
        int bus = 1 + i / 16, port = 1 + i % 16;
        snprintf(path, sizeof path, "/sys/bus/usb/devices/%d-%d/idVendor", bus, port);
        if (!(f = fopen(path, "r"))) continue;
        v[0] = 0; if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f);
        snprintf(path, sizeof path, "/sys/bus/usb/devices/%d-%d/idProduct", bus, port);
        if (!(f = fopen(path, "r"))) continue;
        p[0] = 0; if (!fgets(p, sizeof p, f)) p[0] = 0; fclose(f);
        v[strcspn(v, "\n")] = 0; p[strcspn(p, "\n")] = 0;
        snprintf(id, sizeof id, "%s:%s", v, p);
        if (v[0] && p[0] && strstr(usb_ids, id)) found = 1;
    }
    return found;
}
#define E522_DISABLE "_ZN27SVPConnectionService_Client15E522DisableSyncEv"
#define E522_ENABLE "_ZN27SVPConnectionService_Client14E522EnableSyncEv"
static volatile int e522_skipped;
long _ZN27SVPConnectionService_Client15E522DisableSyncEv(void *self) {
    static long (*real)(void *);
    if (!real) real = (long (*)(void *))dlsym(RTLD_NEXT, E522_DISABLE);
    if (dongle_on_port()) { e522_skipped = 1; wlog("USB power cycle skipped: the dongle is on the port"); return 0; }
    e522_skipped = 0;
    return real ? real(self) : 0;
}
long _ZN27SVPConnectionService_Client14E522EnableSyncEv(void *self) {
    static long (*real)(void *);
    if (!real) real = (long (*)(void *))dlsym(RTLD_NEXT, E522_ENABLE);
    if (e522_skipped) { e522_skipped = 0; return 0; } /* its pair was skipped: VBUS never went off */
    return real ? real(self) : 0;
}

/* ---- the UI thread: refresh, Phones button and pop-up ---- */

static void *dlg;                         /* CAppconnectMainDlg, while it exists */
static void *root, *top, *bar, *info, *closebtn, *plane;
static void *phones_node, *phones_btn;
static void *rows[MAX_ROWS], *row_btn[MAX_ROWS];
static void *dim, *dim_btn;                /* the pop-up's shade over the screen */
static char row_cmd[MAX_ROWS][32];
static void *del[MAX_PHONES], *del_btn[MAX_PHONES]; /* the crosses at the end of the phones' rows */
static char del_cmd[MAX_PHONES][32];
static char confirm_addr[18];                      /* the phone whose row asks "Forget ...?", or "" (by address:
                                                    * the rows may be redrawn in another order meanwhile) */
static struct timespec confirm_at;
static int popup_open, row_count;

static void *sym(const char *n) { return dlsym(RTLD_DEFAULT, n); }

static int node_ok(void *n) {
    static void *vt;
    if (!vt) { char *v = sym("_ZTV19SkObjectNodePrivate"); vt = v ? v + 8 : NULL; }
    return n && vt && *(void **)n == vt && !((int (*)(void *))VF(n, N_IS_NULL))(n);
}
static void *find(void *from, const char *path) {
    void *(*f)(void *, const char *) = sym("_ZN15SkObjectNodePtr16InstanceFromPathEP13ISkObjectNodePKc");
    void *n = f && from ? f(from, path) : NULL;
    return node_ok(n) ? n : NULL;
}
static void show(void *n, int on) { if (node_ok(n)) ((void (*)(void *, int))VF(n, N_SHOW))(n, on); }
static int shown(void *n) { return node_ok(n) && ((int (*)(void *))VF(n, N_IS_SHOW))(n); }
static void set_text(void *n, const char *t) { if (node_ok(n)) ((void (*)(void *, const char *, int))VF(n, N_SET_TEXT))(n, t, 0); }

static int get_matrix(void *n, float m[16]) {
    void (*get)(float *, void *) = sym("kzuObjectNodeGetTransformation");
    if (!get || !node_ok(n)) return -1;
    get(m, *(void **)((char *)n + N_KZU));
    return 0;
}
static void set_matrix(void *n, const float m[16]) {
    int (*set)(void *, const float *) = sym("kzuObjectNodeSetTransformation");
    if (set && node_ok(n)) set(*(void **)((char *)n + N_KZU), m);
}

/* ---- What the kzb's prefab placeholder gives the stock button, and a prefab instance lacks (docs/how-it-works.md) ----
 * The bar's Close-Connection button is a placeholder in AppConnectLayer_Prefab that sets HitTestableContainer,
 * LayoutWidth/Height and the icon (NormalImage, PressImage, ... textures, which the prefab's state manager puts
 * on its Plane). InstanceFromPrefabTemplate gives only the prefab: no icon and nothing a tap can hit.
 * Kanzi 2.8 calls (libUICore-kanzi, checked in Ghidra): all return a kzsError, 0 = ok. */
#define ICON_DIR "/svp/wcp/res"
static void *kzu(void *n) { return node_ok(n) ? *(void **)((char *)n + N_KZU) : NULL; }
static void *ptype_global(const char *name) { void **p = sym(name); return p ? *p : NULL; }

/* HitTestableContainer on, and a layout size: the stock button's (`like`), else w x h units when given. */
static void make_tappable(void *n, void *like, float w, float h) {
    int (*set_bool)(void *, void *, int) = sym("kzuObjectNodeSetBoolProperty");
    int (*set_float)(void *, void *, float) = sym("kzuObjectNodeSetFloatProperty");
    int (*get_float)(void *, void *, float *) = sym("kzuObjectNodeGetFloatProperty");
    void *k = kzu(n), *kl = kzu(like), *htc = ptype_global("KZU_PROPERTY_TYPE_HIT_TESTABLE_CONTAINER");
    void *lw = ptype_global("KZU_PROPERTY_TYPE_LAYOUT_WIDTH"), *lh = ptype_global("KZU_PROPERTY_TYPE_LAYOUT_HEIGHT");
    int r;
    if (!k || !set_bool || !set_float || !get_float || !htc || !lw || !lh) { wlog("tappable: Kanzi missing"); return; }
    r = set_bool(k, htc, 1);
    if (kl && !(get_float(kl, lw, &w) && get_float(kl, lh, &h))) w = h = 0;
    if (w > 0 && h > 0) { set_float(k, lw, w); set_float(k, lh, h); }
    wlog("tappable %p: hit-test %d, layout %.2f x %.2f", n, r, w, h);
}

/* Our textures in App-Connect's resource manager, made once from PNGs in /svp/wcp/res: the radio's station-list
 * icon (copied out of this firmware's radio app by tools/radio_icons.py) and the pop-up's row pieces (drawn by
 * tools/popup_art.py). 1: ready, -1: failed (then Phones stays text only and the pop-up is not shown). */
#define URL(name) "kzb://vw_mp2017/Textures/" name
static const char *const textures[][2] = {
    { "wcp-list-N.png", URL("WCP_List-N") }, { "wcp-list-P.png", URL("WCP_List-P") },
    { "wcp-pop-top-N.png", URL("WCP_Pop_top-N") }, { "wcp-pop-top-P.png", URL("WCP_Pop_top-P") },
    { "wcp-pop-mid-N.png", URL("WCP_Pop_mid-N") }, { "wcp-pop-mid-P.png", URL("WCP_Pop_mid-P") },
    { "wcp-pop-bot-N.png", URL("WCP_Pop_bot-N") }, { "wcp-pop-bot-P.png", URL("WCP_Pop_bot-P") },
    { "wcp-pop-one-N.png", URL("WCP_Pop_one-N") }, { "wcp-pop-one-P.png", URL("WCP_Pop_one-P") },
    { "wcp-pop-dim.png", URL("WCP_Pop_dim") },
};
/* The cross is optional: without it the pop-up is drawn as before, with no way to forget a phone. */
static const char *const del_textures[][2] = {
    { "wcp-del-N.png", URL("WCP_Del-N") }, { "wcp-del-P.png", URL("WCP_Del-P") },
};
static int tex_state, del_tex;
static int add_texture(void *rm, const char *file, const char *url) {
    void *(*mm_of)(void *) = sym("kzcMemoryGetManager");
    int (*load)(void *, const char *, void **) = sym("kzcImageLoadFile");
    int (*create)(void *, const char *, void *, int, int, float, void **) = sym("kzuImageTextureCreateFromImage");
    void *(*to_res)(void *) = sym("kzuImageTextureToResource");
    int (*add)(void *, const char *, void *) = sym("kzuResourceManagerAddResource");
    void *img = NULL, *tex = NULL, *res; int r; char path[96];
    snprintf(path, sizeof path, "%s/%s", ICON_DIR, file);
    if (!mm_of || !load || !create || !to_res || !add) { wlog("texture: Kanzi functions missing"); return -1; }
    if (access(path, R_OK)) { wlog("texture: %s missing", path); return -1; }
    if ((r = load(mm_of(rm), path, &img)) || !img) { wlog("texture: loading %s failed (%d)", path, r); return -1; }
    /* KZU_TEXTURE_FILTER_BILINEAR 1, KZU_TEXTURE_WRAP_CLAMP 1, anisotropy 1 */
    if ((r = create(rm, url + strlen("kzb://vw_mp2017/"), img, 1, 1, 1.0f, &tex)) || !tex) {
        wlog("texture: from %s failed (%d)", path, r); return -1;
    }
    if (!(res = to_res(tex)) || (r = add(rm, url, res))) { wlog("texture: adding %s failed (%d)", url, r); return -1; }
    return 0;
}
static int textures_ready(void *n) {
    void *(*domain_of)(void *) = sym("kzuObjectNodeGetUIDomain");
    void *(*rm_of)(void *) = sym("kzuUIDomainGetResourceManager");
    void *domain, *rm; size_t i;
    if (tex_state) return tex_state > 0;
    if (!kzu(n) || !domain_of || !rm_of || !(domain = domain_of(kzu(n))) || !(rm = rm_of(domain))) return 0;
    tex_state = 1;
    for (i = 0; i < sizeof textures / sizeof textures[0] && tex_state > 0; i++)
        if (add_texture(rm, textures[i][0], textures[i][1])) tex_state = -1;
    del_tex = tex_state > 0 ? 1 : -1;
    for (i = 0; i < sizeof del_textures / sizeof del_textures[0] && del_tex > 0; i++)
        if (add_texture(rm, del_textures[i][0], del_textures[i][1])) del_tex = -1;
    if (tex_state > 0 && del_tex < 0) wlog("textures: no cross; phones cannot be forgotten here");
    wlog("textures: %s", tex_state > 0 ? "icon and pop-up made" : "none; Phones stays text only, no pop-up");
    return tex_state > 0;
}
/* The stock placeholder's NormalImage, PressImage, ... are entries of the node's resource dictionary (resource
 * ID -> URL); the prefab's state manager (Btn_MediaBtn_StateManagers) sets the Plane's Texture to the ID for each
 * ButtonState. Normal, Focus and Disable get `normal`, Press and Select get `pressed`. */
static int set_images(void *n, const char *normal, const char *pressed) {
    int (*add_id)(void *, const char *, const char *) = sym("kzuObjectNodeAddResource");
    static const char *const ids[] = { "NormalImage", "FocusImage", "DisableImage", "PressImage", "SelectImage" };
    size_t i; int set = 0;
    if (!kzu(n) || !add_id || !textures_ready(n)) return 0;
    for (i = 0; i < sizeof ids / sizeof ids[0]; i++)
        if (!add_id(kzu(n), ids[i], i < 3 ? normal : pressed)) set++;
    if (set < 5) wlog("images: %d of 5 set on %p", set, n);
    return set == 5;
}

/* A new node from a prefab, or the one made earlier under that name. */
static void *instance(const char *prefab, const char *parent_path, void *parent, const char *name) {
    void *(*make)(const char *, const char *) = sym("_ZN15SkObjectNodePtr26InstanceFromPrefabTemplateEPKcS1_");
    char path[96]; void *n;
    snprintf(path, sizeof path, "%s/%s", parent_path, name);
    if ((n = find(root, path))) return n;
    if (!parent) return NULL;
    if (!make || !(n = make(prefab, name)) || !node_ok(n)) { wlog("cannot make %s from %s", name, prefab); return NULL; }
    ((void (*)(void *, void *))VF(parent, N_ADD_CHILD))(parent, n);
    return n;
}

static void on_click(void *accepter, void *button, void *param);
static int kick_pending; /* buttons made disabled, to be enabled on the next UI event */
static void post_later(unsigned id);

/* The object SkButtonBase::OnClick is called on: the ISkButton's full object (offset-to-top from its vtable). */
static void *full_object(void *b) { return b ? (char *)b + ((long *)*(void **)b)[-2] : NULL; }

/* An ISkButton for a node. Its clicks reach on_click through the SkButtonBase::OnClick hook below: a handler
 * added with SkEventHandle::Add, as appconnect does for its own buttons, was never called for buttons made here
 * (dra7-emu, 25 November 2026; the same handler on the stock Info button was not called either). */
static void *button_for(void *n) {
    void (*create)(void *, void *) = sym("_ZN11SkButtonPtr28CreateInstanceFromObjectNodeEP13ISkObjectNode");
    char *vt = sym("_ZTV11SkButtonPtr");
    void *ptr[2], *b;
    if (!create || !vt || !n) {
        wlog("button: missing %s%s%s", create ? "" : "create ", vt ? "" : "vtable ", n ? "" : "node");
        return NULL;
    }
    ptr[0] = vt + 8; ptr[1] = NULL;
    create(ptr, n); /* the reference it holds is kept: the button lives as long as the scene */
    if (!(b = ptr[1])) { wlog("button: none made for node %p", n); return NULL; }
    /* As appconnect does with its own SkButtonPtr: the pointer registered a callback to clear itself when the
     * button goes; it lives on this stack, so cancel that. */
    ((void (*)(void *, unsigned long))VF(b, B_CANCEL_DESTROY_CB))(b, (unsigned long)ptr);
    /* The prefab's state manager (Btn_MediaBtn / Btn_Radio-AMFM) sets the icon texture, blend intensity and text
     * visibility only on a ButtonState change, and a new button starts in the state it already has. It goes to
     * Disable now and back to Normal on a later UI event (kick_buttons), so the Normal state is applied. */
    ((void (*)(void *, int))VF(b, B_SET_ENABLED))(b, 0);
    kick_pending = 1;
    return b;
}

/* Text widths in the label font, through one SkStaticTextCtrl (SkStaticTextCtrlBase::GetTextWidth(std::string),
 * libGeneralCtrls-kanzi) on `measurer`, a label block far wider than any label: the control wraps text at its
 * block's width, so a narrow block gave the widest wrapped line. The result is in the font's pixels, 0.727 screen
 * px each at TEXT_SCALE ("Second iPhone" 282 -> 205 px, "+ Add phone" 252 -> 182, "Test iPhone 15" 280 -> 203 in
 * the emulator); MEASURE_K turns it into block units. The control's first answer is wrong, so it is asked once. */
#define MEASURE_K (0.727f / (PX * TEXT_SCALE))
static void *measure_ctrl, *measure_block;
static void *measurer; /* a label block far wider than any label, off the screen: text there is never wrapped */
static int phones_sized; /* the Phones label's block made as wide as its text (kick_buttons) */
static float measure_text(void *block, const char *text) {
    void (*create)(void *, void *) = sym("_ZN19SkStaticTextCtrlPtr28CreateInstanceFromObjectNodeEP13ISkObjectNode");
    float (*width)(void *, void *) = sym("_ZNK20SkStaticTextCtrlBase12GetTextWidthESs");
    void (*str_new)(void *, const char *, const void *) = sym("_ZNSsC1EPKcRKSaIcE");
    void (*str_del)(void *) = sym("_ZNSsD1Ev");
    char *vt = sym("_ZTV19SkStaticTextCtrlPtr");
    void *str[1]; char alloc = 0; float w;
    if (!create || !width || !str_new || !str_del || !vt || !block) return 0;
    if (measure_block != block) { /* one control per block, made once: it lives as long as the scene */
        void *ptr[2] = { vt + 8, NULL };
        create(ptr, block);
        if (!(measure_ctrl = ptr[1])) { wlog("measure: no SkStaticTextCtrl"); return 0; }
        ((void (*)(void *, unsigned long))VF(measure_ctrl, B_CANCEL_DESTROY_CB))(measure_ctrl, (unsigned long)ptr);
        measure_block = block;
        str_new(str, "M", &alloc); width(full_object(measure_ctrl), str); str_del(str); /* the first answer is wrong */
    }
    str_new(str, text, &alloc);  /* a std::string by value is passed by reference to a copy (ARM EABI) */
    w = width(full_object(measure_ctrl), str); /* x MEASURE_K: block units */
    str_del(str);
    return w;
}

static int bar_slot_width(float *w) {
    float a[16], b[16];
    if (get_matrix(info, a) || get_matrix(closebtn, b)) return -1;
    *w = b[12] - a[12];
    return 0;
}

static void close_popup(void) {
    int i;
    for (i = 0; i < MAX_ROWS; i++) show(rows[i], 0);
    for (i = 0; i < MAX_PHONES; i++) show(del[i], 0);
    show(dim, 0);
    popup_open = 0;
    confirm_addr[0] = 0;
}

/* The pop-up, drawn to match the radio's FM/AM band pop-up (measured in the emulator, docs/how-it-works.md): a box of rows whose
 * bottom edge lies on the bar's red line, its arrow under that edge on the Phones button, and the screen above
 * the line shaded behind it; the phones, most recent first, then "Add phone". Each row is made from the bar's
 * button prefab (the one Phones is made from; appconnect's own Btn_PopUP_Normal_4_Prefab draws nothing outside
 * the radio app), with a piece from tools/popup_art.py as its image, and is a last child of Allobject so it
 * draws over the screen (a child of the bar draws under the screen's background). Sizes in screen pixels; PX is
 * one Kanzi unit of this scene (Info at x -8.50 is at pixel 72, the screen centre at x 0). */
#define PX 38.7f
#define POP_W 400.0f     /* tools/popup_art.py: W, ROW + its line, the last piece's extra lines, ARROW_X */
#define POP_PITCH 61.0f
#define POP_LAST_EXTRA 12.0f
#define POP_ARROW_X 92.5f /* the tip pixel's centre */
#define POP_TEXT_X 22.0f /* the radio's text starts 22 px inside the frame */
#define LINE_BELOW 57.0f /* the red line's pixel row above the Phones button's origin (407 vs 464) */
#define ORIGIN_X 191.0f  /* the Phones button's origin, screen pixels (for the shade) */
#define SCREEN_W 800.0f
#define ICON_W 56.66f    /* the prefab's Plane: 56.66 x 39 screen pixels, its centre 1.07 px right of the button's */
#define ICON_DX 1.07f    /* (measured in the emulator: scaled up to a row, that offset moved the arrow 8 px) */
#define ICON_H 39.0f
#define TEXT_SCALE 1.57f /* the bar label's text (capitals 14.7 px) enlarged to the band pop-up's 23 px */
#define GRID_X 0.5f      /* the rows onto the pixel grid (measured): edges otherwise fall between two pixels */
#define GRID_Y 0.0f
#define POP_Z 0.05f      /* towards the camera: Phones over Info's hit area; the camera has perspective, so little */
#define POP_DZ 0.002f    /* the shade, then the rows, a little nearer again */
#define ROW_DZ 0.008f    /* each row nearer than the one above, by more than TEXT_DZ: no label layer hides a row */
#define LABEL_MAX ((POP_W - 2 * POP_TEXT_X) / PX / TEXT_SCALE) /* the widest label that fits the box */
#define LABEL_PAD 0.02f  /* 1 px of room so the text never ends in "..." */
#define TEXT_DZ 0.006f   /* a row's label and press glow in front of its image (0.002 lost the depth test) */
#define DEL_W 60.0f      /* tools/popup_art.py: DEL, the cross's square, at the row's right end */
#define DEL_INSET 4.0f   /* from the frame's right edge */
#define LABEL_MAX_DEL ((POP_W - 2 * POP_TEXT_X - DEL_W) / PX / TEXT_SCALE) /* a phone's label, left of its cross */

/* A text block w units wide (the prefab's is 2.8: a phone's name would end in "..."). */
static void text_width(void *n, float w) {
    int (*set_float)(void *, void *, float) = sym("kzuObjectNodeSetFloatProperty");
    void *lw = ptype_global("KZU_PROPERTY_TYPE_LAYOUT_WIDTH");
    if (kzu(n) && set_float && lw) set_float(kzu(n), lw, w);
}

static void scale_translate(float m[16], float sx, float sy, float x, float y) {
    memset(m, 0, 16 * sizeof *m);
    m[0] = sx; m[5] = sy; m[10] = 1; m[15] = 1; m[12] = x; m[13] = y;
}

/* A pop-up node from the bar's button prefab: its own hit area (Mat_Click, the bar slot's) off, w x h px tappable. */
static void *popup_node(const char *name, float w, float h, void **btn) {
    void *n = instance(PREFAB_BUTTON, TOP, top, name);
    if (!n) return NULL;
    make_tappable(n, NULL, w / PX, h / PX);
    show(find(n, "Mat_Click"), 0);
    *btn = button_for(n);
    return n;
}

/* Place node n with its image h px tall, centred at (x, y) px from the Phones button's origin (y up). */
static void place(void *n, const float base[16], float x, float y, float z, float w, float h) {
    float m[16];
    scale_translate(m, 1, 1, base[12] + x / PX, base[13] + y / PX);
    m[14] = base[14] + z;
    set_matrix(n, m);
    scale_translate(m, w / ICON_W, h / ICON_H, -ICON_DX * w / ICON_W / PX, 0);
    set_matrix(find(n, "Plane"), m);
}

static char labels[MAX_ROWS][96];

static void open_popup(void) {
    float base[16];
    char name[16], text[96]; int i, count;
    struct ui u;
    if (!phones_node || !top || get_matrix(phones_node, base) || !textures_ready(phones_node)) return;
    pthread_mutex_lock(&lock); u = ui; pthread_mutex_unlock(&lock);
    count = u.n + 1 < MAX_ROWS ? u.n + 1 : MAX_ROWS;
    /* The shade: the whole screen above the red line, as the radio's; a tap on it closes the pop-up. */
    if (!dim && (dim = popup_node("WCP_Shade", SCREEN_W, 407, &dim_btn))) {
        set_images(dim, URL("WCP_Pop_dim"), URL("WCP_Pop_dim"));
        set_text(find(dim, "CellX3Text_Node/Text_Media"), "");
    }
    if (dim) {
        place(dim, base, SCREEN_W / 2 - ORIGIN_X, LINE_BELOW + 407.0f / 2, POP_DZ, SCREEN_W, 407);
        show(dim, 1);
    }
    row_count = 0;
    for (i = 0; i < count; i++) {
        const char *part = count == 1 ? "one" : i == 0 ? "top" : i == count - 1 ? "bot" : "mid";
        float h = POP_PITCH + (i == count - 1 ? POP_LAST_EXTRA : 0), top_y;
        char normal[64], pressed[64];
        snprintf(name, sizeof name, "WCP_Row_%d", i);
        if (!rows[i] && !(rows[i] = popup_node(name, POP_W, POP_PITCH, &row_btn[i]))) break;
        snprintf(normal, sizeof normal, URL("WCP_Pop_%s-N"), part);
        snprintf(pressed, sizeof pressed, URL("WCP_Pop_%s-P"), part);
        set_images(rows[i], normal, pressed);
        if (row_btn[i]) { /* applied on the next ButtonState change (button_for, kick_buttons) */
            ((void (*)(void *, int))VF(row_btn[i], B_SET_ENABLED))(row_btn[i], 0);
            kick_pending = 1;
        }
        if (i < u.n && confirm_addr[0] && !strcmp(u.p[i].addr, confirm_addr)) {
            snprintf(text, sizeof text, "%s", label_forget); /* "Forget <name>?" did not fit beside the cross */
            snprintf(row_cmd[i], sizeof row_cmd[i], "select %s", u.p[i].addr);
        } else if (i < u.n) {
            snprintf(text, sizeof text, "%s%s", u.p[i].active ? "\xe2\x80\xa2 " : "", u.p[i].name);
            snprintf(row_cmd[i], sizeof row_cmd[i], "select %s", u.p[i].addr);
        } else {
            snprintf(text, sizeof text, "%s", label_add);
            snprintf(row_cmd[i], sizeof row_cmd[i], "pair");
        }
        set_text(find(rows[i], "CellX3Text_Node/Text_Media"), text);
        snprintf(labels[i], sizeof labels[i], "%s", text);
        /* Piece i's first line is (count - i) pitches above the red line; the last piece's frame edge is on it. */
        top_y = LINE_BELOW + (count - i) * POP_PITCH;
        /* each row a hair nearer than the one above: where they meet, its line is drawn, not the other's black */
        place(rows[i], base, POP_W / 2 - POP_ARROW_X + GRID_X, top_y - h / 2 + GRID_Y, 2 * POP_DZ + i * ROW_DZ, POP_W, h);
        /* The text: its capitals' middle 30 px under the piece's line, as the radio's (line 285, FM 304-326). */
        show(rows[i], 1);
        /* The cross: nearer than its row by the label's step, centred on the row's 60 px under its line. */
        if (i < u.n && del_tex > 0) {
            snprintf(name, sizeof name, "WCP_Del_%d", i);
            if (!del[i] && (del[i] = popup_node(name, DEL_W, DEL_W, &del_btn[i]))) {
                float m[16];
                set_images(del[i], URL("WCP_Del-N"), URL("WCP_Del-P"));
                set_text(find(del[i], "CellX3Text_Node/Text_Media"), "");
                text_width(find(del[i], "CellX3Text_Node/Text_Media"), 0.01f); /* no text: the glow is a round spot */
                /* The press glow (the label cell's, shown by the state manager) onto the cross: the prefab keeps its
                 * label above the icon, so it lit up 40 px above: centred on the cross instead, as a row's label is
                 * on its row (open_popup). The glow is translucent, so the cross shows through. */
                if (!get_matrix(find(del[i], "CellX3Text_Node"), m)) {
                    /* The prefab's is 38 px up and 0.1 nearer: so near that the camera's perspective pushed the glow
                     * down onto the row below. TEXT_DZ in front of the cross's image, as a row's label is in front of
                     * its row. Its clear part still writes depth, so it keeps its own size (scaled up as the rows'
                     * labels are, it hid the line below while pressed). */
                    m[12] = 0; m[13] = (DEL_W / 2 - 29.5f) / PX; m[14] = TEXT_DZ;
                    set_matrix(find(del[i], "CellX3Text_Node"), m);
                }
            }
            if (del[i]) {
                if (del_btn[i]) { ((void (*)(void *, int))VF(del_btn[i], B_SET_ENABLED))(del_btn[i], 0); kick_pending = 1; }
                place(del[i], base, POP_W - POP_ARROW_X - DEL_INSET - DEL_W / 2 + GRID_X, top_y - 1 - (POP_PITCH - 1) / 2 + GRID_Y,
                      2 * POP_DZ + i * ROW_DZ + TEXT_DZ, DEL_W, DEL_W);
                snprintf(del_cmd[i], sizeof del_cmd[i], "forget %s", u.p[i].addr);
                show(del[i], 1);
            }
        } else if (i < MAX_PHONES) show(del[i], 0);
        row_count++;
    }
    for (i = row_count; i < MAX_PHONES; i++) show(del[i], 0);
    /* Each label as wide as its text, so its press glow (FlowLayout_Cell, as wide as the block) hugs it as the
     * radio's does; 22 px inside the frame (the block is centred on its node); its capitals' middle 30 px under
     * the piece's line, as the radio's (line 285, FM 304-326). Longer names end in "...". */
    for (i = 0; i < row_count; i++) {
        void *t = find(rows[i], "CellX3Text_Node/Text_Media"), *cell = find(rows[i], "CellX3Text_Node");
        float h = POP_PITCH + (i == row_count - 1 ? POP_LAST_EXTRA : 0), m[16];
        float w = measure_text(find(measurer, "CellX3Text_Node/Text_Media"), labels[i]) * MEASURE_K + LABEL_PAD;
        float max = i < u.n && i < MAX_PHONES && del[i] && del_tex > 0 ? LABEL_MAX_DEL : LABEL_MAX;
        if (!(w > LABEL_PAD) || w > max) w = max;
        text_width(t, w);
        scale_translate(m, TEXT_SCALE, TEXT_SCALE, (-POP_W / 2 + POP_TEXT_X) / PX + w * TEXT_SCALE / 2, (h / 2 - 29.5f) / PX);
        m[14] = TEXT_DZ;
        set_matrix(cell, m);
    }
    for (i = row_count; i < MAX_ROWS; i++) show(rows[i], 0);
    popup_open = row_count > 0;
    if (!popup_open) show(dim, 0);
    wlog("pop-up with %d phone(s)", u.n);
    if (kick_pending) post_later(WCP_KICK);
}

static void *send_cmd(void *arg) {
    char *cmd = arg, reply[64] = ""; struct sockaddr_un a = { .sun_family = AF_UNIX };
    struct timeval tv = { 3, 0 }; int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); ssize_t n;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", UI_SOCK);
    if (fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a)) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) > 0 && send(fd, "\n", 1, MSG_NOSIGNAL) > 0 &&
            (n = recv(fd, reply, sizeof reply - 1, 0)) > 0) reply[n] = 0;
    }
    if (fd >= 0) close(fd);
    reply[strcspn(reply, "\n")] = 0;
    wlog("wcpd \"%s\" -> %s", cmd, reply[0] ? reply : "no answer");
    free(cmd);
    return NULL;
}

static void post(unsigned id);
static void *disarm_thread(void *arg) { (void)arg; sleep(DEL_ARM_SECS); post(WCP_DISARM); return NULL; }

static void on_click(void *accepter, void *button, void *param) {
    int i; pthread_t t;
    (void)param;
    wlog("click: button %p (Phones %p, accepter %p, pop-up %s)", button, phones_btn, accepter, popup_open ? "open" : "closed");
    if (!button) return;
    if (button == phones_btn) { if (popup_open) close_popup(); else open_popup(); return; }
    if (button == dim_btn) { close_popup(); return; }
    for (i = 0; i < row_count && i < MAX_PHONES; i++) {
        if (button == del_btn[i] && del_btn[i] && popup_open) {
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            if (confirm_addr[0] && !strcmp(del_cmd[i] + strlen("forget "), confirm_addr) &&
                now.tv_sec - confirm_at.tv_sec < DEL_ARM_SECS) {
                char *c = strdup(del_cmd[i]);
                close_popup();
                if (c && pthread_create(&t, NULL, send_cmd, c) == 0) pthread_detach(t); else free(c);
            } else { /* first tap: the row asks, and goes back DEL_ARM_SECS later (WCP_DISARM) */
                snprintf(confirm_addr, sizeof confirm_addr, "%s", del_cmd[i] + strlen("forget "));
                confirm_at = now;
                wlog("forget %s? (tap the cross again)", confirm_addr);
                open_popup();
                if (pthread_create(&t, NULL, disarm_thread, NULL) == 0) pthread_detach(t);
            }
            return;
        }
    }
    for (i = 0; i < row_count; i++) {
        if (button == row_btn[i] && popup_open) {
            char *c = strdup(row_cmd[i]);
            close_popup();
            if (c && pthread_create(&t, NULL, send_cmd, c) == 0) pthread_detach(t); else free(c);
            return;
        }
    }
}

/* void SkButtonBase::OnClick(bool&) (libGeneralCtrls-kanzi, vtable slot filled by symbol): every button's click.
 * Ours (Phones, the pop-up rows and their crosses) go to on_click and stop there; every other button is left to the stock code. */
void _ZN12SkButtonBase7OnClickERb(void *self, char *handled) {
    static void (*real)(void *, char *);
    void *mine = NULL; int i;
    if (!real) real = (void (*)(void *, char *))dlsym(RTLD_NEXT, "_ZN12SkButtonBase7OnClickERb");
    if (self && phones_btn && self == full_object(phones_btn)) mine = phones_btn;
    if (!mine && self && dim_btn && popup_open && self == full_object(dim_btn)) mine = dim_btn;
    for (i = 0; !mine && self && i < row_count; i++)
        if (row_btn[i] && self == full_object(row_btn[i])) mine = row_btn[i];
    for (i = 0; !mine && self && popup_open && i < MAX_PHONES; i++)
        if (del_btn[i] && self == full_object(del_btn[i])) mine = del_btn[i];
    if (!mine) { if (real) real(self, handled); return; }
    if (handled) *handled = 1;
    on_click(dlg, mine, NULL);
}

/* Whether the button belongs on the bar. The device type is asked again only when `recheck` is set (events that
 * can change the device), as SVPIsAndriodDevice logs a line each time. */
static int want_button(int recheck) {
    static int android;
    int (*is_android)(void *) = (int (*)(void *))A_IS_ANDROID;
    int on;
    pthread_mutex_lock(&lock); on = ui.valid || fake; pthread_mutex_unlock(&lock);
    if (recheck) android = dongle_current && dlg && (fake || is_android(dlg));
    if (fake) return on; /* emulator test: the button whatever the device (there is none there) */
    /* The dongle as a non-Apple device (before the session), or as the Apple device of the wireless session. */
    return on && ((dongle_current && android) || carplay_wireless);
}

/* Keep the bar right after every event: the stock code shows and hides its own buttons as it likes. */
static void sync_bar(int recheck) {
    int want;
    if (!dlg || !phones_node) return;
    want = want_button(recheck);
    if (want) {
        if (shown(closebtn)) show(closebtn, 0);
        if (!shown(phones_node)) { show(phones_node, 1); show(plane, 1); wlog("Phones button shown"); }
    } else if (shown(phones_node)) {
        show(phones_node, 0);
        show(plane, shown(closebtn));
        close_popup();
        wlog("Phones button hidden");
    }
}

/* Everything that points into a dialog's nodes, or describes its pop-up, forgotten: when the dialog goes and before
 * a new one is set up. appconnect makes a new CAppconnectMainDlg each time its main screen comes back (after
 * CarPlay's video has had the screen, for one), and the old one's nodes and buttons are freed with it. The pop-up's
 * crosses (del, del_btn) were once left out here: back on the main screen after the pop-up had been opened with a
 * phone, kick_buttons called SetEnabled on a freed button and appconnect died (SIGSEGV, car, 29 November 2026;
 * appmgr started it again, and that copy did not take the phone into CarPlay). Textures and the glow's prefab
 * sizes belong to the process, not a dialog, and stay. */
static void forget_dialog(void) {
    dlg = root = top = bar = info = closebtn = plane = NULL;
    phones_node = phones_btn = dim = dim_btn = NULL;
    measure_ctrl = measure_block = measurer = NULL;
    memset(rows, 0, sizeof rows); memset(row_btn, 0, sizeof row_btn); memset(row_cmd, 0, sizeof row_cmd);
    memset(del, 0, sizeof del); memset(del_btn, 0, sizeof del_btn); memset(del_cmd, 0, sizeof del_cmd);
    confirm_addr[0] = 0;
    popup_open = row_count = phones_sized = 0;
}

static void setup_bar(void *d) {
    float m[16];
    void *(*rootf)(void *);
    void *holder = *(void **)((char *)d + 0x20); /* SVPBaseDlg's layer; slot 0x10 gives its root node */
    forget_dialog();
    dlg = d;
    if (!holder) return;
    rootf = (void *(*)(void *))VF(holder, 0x10);
    root = rootf(holder);
    top = find(root, TOP);
    bar = find(root, BAR);
    info = find(root, BAR "/Btn_AppConnect_Info_Prefab");
    closebtn = find(root, BAR "/Btn_AppConnect_Close_Connection_Prefab");
    plane = find(root, BAR "/Line_Node/Plane");
    if (!bar || !info || !closebtn) { wlog("bottom bar not found; no Phones button"); return; }
    if (!(phones_node = instance(PREFAB_BUTTON, BAR, bar, "Btn_WCP_Phones"))) return;
    /* The Close-Connection button's place, a little nearer the camera. Kanzi gives a tap to the nearest node hit,
     * and Info's hit area (its prefab's Mat_Click, 17.2 units wide from 1.45 left of Info to far right) covers
     * the whole bar: level with it, Info took most taps on Phones. In front, Phones takes its own area
     * (Mat_Click again: from 1.45 units left of the button, just right of the Info | Phones line). */
    if (!get_matrix(closebtn, m)) { m[14] += POP_Z; set_matrix(phones_node, m); }
    set_text(find(phones_node, "CellX3Text_Node/Text_Media"), label_phones);
    /* Mat_Click is the prefab's hit area (HitTestableContainer, 17.2 x 3), not its icon: it stays shown. */
    make_tappable(phones_node, closebtn, 0, 0);
    wlog("Phones icon %s", set_images(phones_node, URL("WCP_List-N"), URL("WCP_List-P")) ? "set" : "missing");
    phones_btn = button_for(phones_node);
    if ((measurer = instance(PREFAB_BUTTON, TOP, top, "WCP_Measure"))) {
        float mm[16];
        text_width(find(measurer, "CellX3Text_Node/Text_Media"), 60.0f);
        scale_translate(mm, 1, 1, 1000.0f, 0); /* laid out (a hidden node is not), never seen */
        set_matrix(measurer, mm);
        show(find(measurer, "Mat_Click"), 0);
    }
    show(phones_node, 0);
    { float w = 0; bar_slot_width(&w); wlog("Phones button made (slot width %.1f, at x %.1f y %.1f)", w, m[12], m[13]); }
    sync_bar(1);
    if (kick_pending) post_later(WCP_KICK);
}

/* ISkObjectNode* SVPBaseDlg::LoadRelativeNode(const char*): CAppconnectMainDlg::Init loads its bar with it. */
void *_ZN10SVPBaseDlg16LoadRelativeNodeEPKc(void *self, const char *path) {
    static void *(*real)(void *, const char *);
    void *r;
    size_t n = path ? strlen(path) : 0;
    static const char tail[] = "Btn_AppConnect_Close_Connection_Prefab";
    if (!real) real = (void *(*)(void *, const char *))dlsym(RTLD_NEXT, "_ZN10SVPBaseDlg16LoadRelativeNodeEPKc");
    r = real(self, path);
    if (addresses_ok && self && *(void **)self == (void *)A_MAINDLG_VTABLE &&
        n >= sizeof tail - 1 && !strcmp(path + n - (sizeof tail - 1), tail)) setup_bar(self);
    return r;
}

/* The dialog going away: forget it and everything found through it. */
void _ZN10SVPBaseDlgD2Ev(void *self) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "_ZN10SVPBaseDlgD2Ev");
    if (self && self == dlg) {
        forget_dialog();
        wlog("main dialog closed");
    }
    real(self);
}

static void clear_kept_name(void) {
    void (*clear)(void *) = (void (*)(void *))A_CLEAR_NAME;
    void *mgr = *(void **)A_DATAMGR_SINGLETON;
    if (mgr) clear(mgr);
}

/* App-Connect's UI is running: the start counts as good, so the wrapper's crash fallback starts over. */
static void ui_running(void) {
    int fd = open(FAILS_PATH, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, "0\n", 2) == 2) fsync(fd);
        close(fd);
    }
}

/* The press glow's ends (FlowLayout_Cell/Mat_Left, Mat_Right) at the radio's width: the label is enlarged
 * TEXT_SCALE times and they with it, so their fade was 1.6 times the radio's (measured: 30 px against 18).
 * Each is narrowed; FlowLayout_Cell, a stack layout, places it by its scaled width, so it still meets the middle. */
static float glow_m0[2], glow_x0[2];
static void narrow_glow_ends(void *row) {
    int (*size)(void *, float *) = sym("kzuObjectNodeGetActualSize");
    static const char *const ends[] = { "CellX3Text_Node/FlowLayout_Cell/Mat_Left", "CellX3Text_Node/FlowLayout_Cell/Mat_Right" };
    float m[16], a[3], s = 1 / TEXT_SCALE; int k;
    for (k = 0; k < 2 && size; k++) {
        void *e = find(row, ends[k]);
        if (!kzu(e) || size(kzu(e), a) || !(a[0] > 0) || get_matrix(e, m)) continue;
        if (glow_m0[k] == 0) glow_m0[k] = m[0], glow_x0[k] = m[12]; /* the prefab's own (rows are reused) */
        m[0] = glow_m0[k] * s;
        m[12] = glow_x0[k]; /* the stack layout places it by its scaled width: it meets the middle again */
        set_matrix(e, m);
    }
}

/* Enable the buttons button_for left disabled (on the UI thread, after the event that made them). */
static void kick_buttons(void) {
    int i;
    kick_pending = 0;
    for (i = 0; popup_open && i < row_count; i++) narrow_glow_ends(rows[i]);
    /* The Phones label keeps the Close-Connection prefab's block (2.8 units, for its longer text), and the press
     * glow is as wide as the block: made as wide as "Phones", as the pop-up's labels are (open_popup). The label
     * is not enlarged, so no glow ends to narrow. Once the measurer can answer (after the bar's first event). */
    if (phones_node && measurer && !phones_sized) {
        float w = measure_text(find(measurer, "CellX3Text_Node/Text_Media"), label_phones) * MEASURE_K + LABEL_PAD;
        if (w > LABEL_PAD && w < 2.8f) {
            text_width(find(phones_node, "CellX3Text_Node/Text_Media"), w);
            phones_sized = 1;
            wlog("Phones label %.2f units wide", w);
        }
    }
    if (phones_btn) ((void (*)(void *, int))VF(phones_btn, B_SET_ENABLED))(phones_btn, 1);
    if (dim_btn) ((void (*)(void *, int))VF(dim_btn, B_SET_ENABLED))(dim_btn, 1);
    for (i = 0; i < MAX_ROWS; i++)
        if (row_btn[i]) ((void (*)(void *, int))VF(row_btn[i], B_SET_ENABLED))(row_btn[i], 1);
    for (i = 0; i < MAX_PHONES; i++)
        if (del_btn[i]) ((void (*)(void *, int))VF(del_btn[i], B_SET_ENABLED))(del_btn[i], 1);
}

/* Events reach the app's views here, on its UI thread. */
long _ZN15SVPAppFw_GUI_UI11OnProcEventEiPPv(void *self, int id, void **args) {
    static long (*real)(void *, int, void **);
    static int first = 1;
    long r;
    if (!real) real = (long (*)(void *, int, void **))dlsym(RTLD_NEXT, "_ZN15SVPAppFw_GUI_UI11OnProcEventEiPPv");
    if (first) { first = 0; ui_running(); wlog("UI events seen"); }
    if (id == WCP_KICK) { kick_buttons(); return 0; }
    if (id == WCP_DISARM) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        if (confirm_addr[0] && now.tv_sec - confirm_at.tv_sec >= DEL_ARM_SECS) {
            confirm_addr[0] = 0;
            if (popup_open) open_popup();
        }
        return 0;
    }
    if (id == WCP_EVT) {
        if (addresses_ok && dongle_current) clear_kept_name();
        if (popup_open) open_popup();
        sync_bar(1);
        return 0;
    }
    r = real(self, id, args);
    /* 1, 2, 0x14-0x17: device and connection changes in CAppconnectMainDlg::OnEvent */
    if (addresses_ok) sync_bar(id == 1 || id == 2 || (id >= 0x14 && id <= 0x17));
    return r;
}

static void post(unsigned id) {
    void *(*get_ws)(void) = sym("_ZN9ISVPAppFw5GetWSEv");
    void *ws = get_ws ? get_ws() : NULL;
    if (ws) ((void (*)(void *, unsigned, int, void **, int *, unsigned))VF(ws, 0x10))(ws, id, 0, NULL, NULL, 0);
}

/* Post an event to the UI thread after a frame or two have been drawn (kick_buttons needs the change seen). */
static void *post_thread(void *arg) { usleep(150000); post((unsigned)(uintptr_t)arg); return NULL; }
static void post_later(unsigned id) {
    pthread_t t;
    if (pthread_create(&t, NULL, post_thread, (void *)(uintptr_t)id) == 0) pthread_detach(t);
}

/* Follow wcpd's ui-state and ask the UI thread to redraw when the name or the list changes. */
static void *watch(void *arg) {
    char buf[2048], seen[2048] = "", shown_before[72] = ""; unsigned idle_ticks = 0;
    (void)arg;
    for (;;) {
        FILE *f = fopen(UI_STATE, "r");
        size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
        if (f) fclose(f);
        buf[n] = 0;
        if (!n && ++idle_ticks % 20 == 0) read_registry(); /* wcpd not running: a phone paired since? */
        if (strcmp(buf, seen)) {
            struct ui u; const char *name; char now[72];
            memcpy(seen, buf, n + 1);
            if (n) parse_ui(buf, &u); else memset(&u, 0, sizeof u);
            pthread_mutex_lock(&lock);
            ui = u;
            name = shown_name();
            copy_field(now, sizeof now, name ? name : "");
            pthread_mutex_unlock(&lock);
            if (addresses_ok) {
                post(WCP_EVT);
                if (dongle_current && strcmp(now, shown_before)) post(EVT_ANDROID_CONNECTED);
            }
            if (strcmp(now, shown_before)) wlog("wcpd: %s, showing \"%s\"", u.valid ? u.state : "not running", now);
            copy_field(shown_before, sizeof shown_before, now);
        }
        usleep(500000);
    }
    return NULL;
}

static int check_addresses(void) {
    size_t i; int k;
    for (i = 0; i < sizeof guards / sizeof guards[0]; i++)
        for (k = 0; k < 3; k++)
            if (((const uint32_t *)guards[i].addr)[k] != guards[i].w[k]) {
                wlog("appconnect is not the SW0317 build (0x%lx differs); only the name is changed",
                     (unsigned long)guards[i].addr);
                return 0;
            }
    return 1;
}

__attribute__((constructor)) static void init(void) {
    pthread_t t; const char *e; char exe[256]; ssize_t n;
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    if (!strstr(exe, "appconnect")) return; /* only ever meant for appconnect */
    {
        int fd = open(LOG_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0 && !(log_file = fdopen(fd, "a"))) close(fd);
        if (log_file) setvbuf(log_file, NULL, _IOLBF, 0);
    }
    if ((e = getenv("WCP_DONGLE_NAMES")) && *e) copy_field(dongle_names, sizeof dongle_names, e);
    if ((e = getenv("WCP_UI_PHONES")) && *e) label_phones = e;
    if ((e = getenv("WCP_UI_ADD_PHONE")) && *e) label_add = e;
    if ((e = getenv("WCP_UI_FORGET")) && *e) label_forget = e;
    if ((e = getenv("WCP_UI_IDLE")) && *e) label_idle = e;
    if ((e = getenv("WCP_USB_IDS")) && *e) copy_field(usb_ids, sizeof usb_ids, e);
    fake = access(FAKE_PATH, F_OK) == 0;
    read_registry();
    addresses_ok = check_addresses();
    wlog("loaded in %s; dongle names %s; %s; last phone \"%s\"%s", exe, dongle_names,
         addresses_ok ? "SW0317 build" : "name only", reg_last, fake ? "; FAKE device (appconnect-fake)" : "");
    if (pthread_create(&t, NULL, watch, NULL) == 0) pthread_detach(t);
}
