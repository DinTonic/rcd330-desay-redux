/*
 * The Phones screen (desay-aa; docs/phones-screen.md): with the dongle on the port, App-Connect's single-device page
 * (Node_Connect, Node_NotConnect: the USB device's name and its CarPlay / Android Auto / MirrorLink buttons, none of
 * which fit a phone on the dongle) is replaced by every phone wcpd knows, as tiles in the style of the radio's preset
 * tiles; a Pair screen that follows the pairing as it happens; dialogs, shown as the radio's system tips over the
 * status bar as App-Connect's own are (or, without tips, drawn in App-Connect's own style); and Settings (the radio's
 * cog): the phone list, in the style of the radio's Bluetooth device list, where phones are forgotten, and help pages
 * of our own. Everything is read from wcpd's ui-state and asked for on ui.sock, as the Phones pop-up was.
 *
 * What each view shows and does, its texts and the requests a tap makes, are ps_model.c's (struct ps_model, built from
 * ui-state by ps_build; ps_tap for a tap): it has no Kanzi in it and is tested natively (tests/c/run.sh). This file
 * draws a struct ps_model: it makes the nodes, gives them their images, labels, sizes and depths, turns the spinners,
 * and tells ps_tap which of its targets a tapped button is.
 *
 * Included by wcp_appconnect.c after its helpers (find, instance, place, button_for, measure_text, send_cmd, ...),
 * which this file uses as they are. Nodes are made from the bar's Close-Connection prefab with images from
 * tools/phones_art.py, children of Allobject (or of the bar, for the bar's buttons), without the prefab's press glow
 * (ps_no_glow), and are forgotten with the dialog (ps_forget). WCP_UI_SCREEN=0 turns the screen off: the Phones button
 * and pop-up are then used instead.
 */

#define A_CUR_TECH 0x36734 /* CAppconnectDataMgr::SetCurrentDlgToCurTechnology(): back to CarPlay's or CarLife's screen */
#define WCP_TICK 0x5704    /* ours: the spinners turn and the pairing countdown moves (ps_tick_thread) */
#define WCP_TIP 0x5705     /* ours: an event for one of our system tips, or time to check one (ps_tip_poll) */
#define TILE_Y 258.0f      /* the tiles' middle row (the radio's 193-322) */
#define BAR_Y 464.0f       /* the bar buttons' origin row (the Phones button's, ORIGIN_X) */
#define DLG_TOP 41.0f      /* the dialog's top: under the status bar and its line (rows 0-40) */

static int ps_enabled = 1, ps_tex, ps_active_now;
static struct ps_local ps_l;  /* what the screen remembers between events (ps_model.h) */
static struct ps_model ps_m;  /* what it shows: the last ps_build */
static float ps_base[16]; /* the Close-Connection button's matrix: its origin is screen (ORIGIN_X, BAR_Y) */
static int ps_base_ok;

/* Nodes and their buttons: tiles and what sits on them, the heading, the Pair screen's status line, the bar's
 * buttons and lines, the dialog, the Info list and page. */
static void *t_node[PS_TILES], *t_btn[PS_TILES], *t_mark[PS_TILES], *t_mark_btn[PS_TILES], *t_spin[PS_TILES], *t_spin_btn[PS_TILES];
static void *t_num[PS_TILES], *t_num_btn[PS_TILES], *t_refl[PS_TILES], *t_refl_btn[PS_TILES];
static void *t_lab2[PS_TILES], *t_lab2_btn[PS_TILES]; /* a label's second line, under the first */
static void *h_title, *h_title_btn, *h_sub[2], *h_sub_btn[2], *st_text[2], *st_text_btn[2], *st_spin, *st_spin_btn;
static void *big_spin, *big_spin_btn; /* the start-up's progress circle */
static void *arr_l, *arr_l_btn, *arr_r, *arr_r_btn;
static void *b_node[B_COUNT], *b_btn[B_COUNT], *sep[2], *sep_btn[2];
static char b_sized[B_COUNT][PS_LABEL]; /* the label each bar button's text block was last made as wide as */
static float b_cell[B_COUNT][16];       /* each bar button's label cell as the prefab placed it (b_cell_ok) */
static int b_cell_ok[B_COUNT];
static void *d_shade, *d_shade_btn, *d_frame, *d_frame_btn, *d_line[PS_DLG_LINES], *d_line_btn[PS_DLG_LINES], *d_b[2], *d_b_btn[2];
static void *i_row[R_COUNT], *i_row_btn[R_COUNT], *i_line[PS_LINES + 1], *i_line_btn[PS_LINES + 1];
/* Settings' phone list (ps_model.h struct ps_row): each row's bar, CarPlay or Android Auto mark (or spinner), name,
 * divider, bin, and the bin's larger catcher. */
static void *l_row[PS_LIST_ROWS], *l_row_btn[PS_LIST_ROWS], *l_mark[PS_LIST_ROWS], *l_mark_btn[PS_LIST_ROWS];
static void *l_spin[PS_LIST_ROWS], *l_spin_btn[PS_LIST_ROWS], *l_name[PS_LIST_ROWS], *l_name_btn[PS_LIST_ROWS];
static void *l_line[PS_LIST_ROWS], *l_line_btn[PS_LIST_ROWS], *l_catch[PS_LIST_ROWS], *l_catch_btn[PS_LIST_ROWS];
static void *l_bin[PS_LIST_ROWS], *l_bin_btn[PS_LIST_ROWS];
/* The spinners' Plane nodes (a tile's, the status line's, the start-up's), found once when each spinner is made:
 * they are turned up to 30 times a second (ps_tick), which looked up seven paths each time before. */
enum { SP_STATUS = PS_TILES, SP_BIG, SP_LIST, SP_COUNT = SP_LIST + PS_LIST_ROWS };
static void *spin_plane[SP_COUNT];

static const char *const ps_textures[][2] = {
    { "wcp-tile-N.png", URL("WCP_Tile-N") }, { "wcp-tile-P.png", URL("WCP_Tile-P") }, { "wcp-tile-S.png", URL("WCP_Tile-S") },
    { "wcp-tile-plus-N.png", URL("WCP_TilePlus-N") }, { "wcp-tile-plus-P.png", URL("WCP_TilePlus-P") },
    { "wcp-refl-N.png", URL("WCP_Refl-N") }, { "wcp-refl-S.png", URL("WCP_Refl-S") },
    { "wcp-step-gear-N.png", URL("WCP_Step1-N") }, { "wcp-step-gear-S.png", URL("WCP_Step1-S") },
    { "wcp-step-list-N.png", URL("WCP_Step2-N") }, { "wcp-step-list-S.png", URL("WCP_Step2-S") },
    { "wcp-step-check-N.png", URL("WCP_Step3-N") }, { "wcp-step-check-S.png", URL("WCP_Step3-S") },
    { "wcp-b-add-N.png", URL("WCP_BAdd-N") }, { "wcp-b-add-P.png", URL("WCP_BAdd-P") },
    { "wcp-b-cancel-N.png", URL("WCP_BCancel-N") }, { "wcp-b-cancel-P.png", URL("WCP_BCancel-P") },
    { "wcp-b-back-N.png", URL("WCP_BBack-N") }, { "wcp-b-back-P.png", URL("WCP_BBack-P") },
    { "wcp-b-unplug-N.png", URL("WCP_BUnplug-N") }, { "wcp-b-unplug-P.png", URL("WCP_BUnplug-P") },
    { "wcp-b-unplug-D.png", URL("WCP_BUnplug-D") },
    { "wcp-b-gear-N.png", URL("WCP_BGear-N") }, { "wcp-b-gear-P.png", URL("WCP_BGear-P") },
    { "wcp-bin-N.png", URL("WCP_Bin-N") }, { "wcp-bin-P.png", URL("WCP_Bin-P") },
    { "wcp-spin-l.png", URL("WCP_SpinL") }, { "wcp-clear.png", URL("WCP_Clear") }, { "wcp-sep.png", URL("WCP_Sep") },
    { "wcp-dlg-3-1.png", URL("WCP_Dlg31") }, { "wcp-dlg-3-2.png", URL("WCP_Dlg32") },
    { "wcp-dlg-4-1.png", URL("WCP_Dlg41") }, { "wcp-dlg-4-2.png", URL("WCP_Dlg42") },
    { "wcp-dlgb-N.png", URL("WCP_DlgB-N") }, { "wcp-dlgb-P.png", URL("WCP_DlgB-P") },
    { "wcp-row-N.png", URL("WCP_Row-N") }, { "wcp-row-P.png", URL("WCP_Row-P") },
    { "wcp-row-last-N.png", URL("WCP_RowLast-N") }, { "wcp-row-last-P.png", URL("WCP_RowLast-P") },
    { "wcp-arr-l-N.png", URL("WCP_ArrL-N") }, { "wcp-arr-l-P.png", URL("WCP_ArrL-P") },
    { "wcp-arr-r-N.png", URL("WCP_ArrR-N") }, { "wcp-arr-r-P.png", URL("WCP_ArrR-P") },
};
/* The bar buttons' icons (ps_model.h IC_*), normal and pressed, and their nodes' names. */
static const char *const ps_icons[][2] = {
    { URL("WCP_BUnplug-N"), URL("WCP_BUnplug-P") }, { URL("WCP_BAdd-N"), URL("WCP_BAdd-P") },
    { URL("WCP_BGear-N"), URL("WCP_BGear-P") }, { URL("WCP_BCancel-N"), URL("WCP_BCancel-P") },
    { URL("WCP_BBack-N"), URL("WCP_BBack-P") },
};
static const char *const ps_bar_names[B_COUNT] = { "Btn_WCP_PS_Disc", "Btn_WCP_PS_Add", "Btn_WCP_PS_Settings", "Btn_WCP_PS_Back" };

/* ---- The spinner: the radio's own, in the radio's accent colour ----
 * The stock apps (Bluetooth, the media player, the radio, the pop-ups) show Mat_BT_Loading_An: two arcs with fading
 * tails, 54 px, turned by their AC_POPWaiting clip (RenderTransformation's Z rotation, 0 to -360 degrees in 2.0 s,
 * linear, repeated: clockwise, a turn every 2 s). Their kzbs carry it in amber, blue and red, the same shape (alpha)
 * in each, the colour premultiplied; App-Connect's own Loading_Anim_000-C is that shape too, in red. Here it is read
 * out of the radio's own Bluetooth app at run time (nothing of the firmware's is in this payload), recoloured to the
 * accent colour (`accent`, from the app framework) and made a texture; a new accent makes another. Without it,
 * wcp-spin-l.png (tools/phones_art.py) is recoloured the same way. */
#define STOCK_SPIN_NAME "Mat_BT_Loading_An.png"
#define STOCK_SPIN_PNG "/tmp/run/wcp/stock-spinner.png"
#define SPIN_PX 54.0f       /* the stock spinner's size (its arcs fill about 30 px of it) */
#define SPIN_TILE_PX 44.0f  /* on a tile, in the mark's place: the mark's size */
#define SPIN_LINE_PX 40.0f  /* beside a status line */
#define ACCENT_AMBER 0xffbe00 /* until the accent is known: the coding's default */
static const char *const stock_spin_kzbs[] = {
    "/storage/app/sv.g5.mib2.bluetooth/res/VW_MP2017.kzb", "/storage/app/sv.g5.mib2.toptip/res/VW_MP2017.kzb",
    "/storage/app/sv.g5.mib2.mediaplayer/res/VW_MP2017_MEDIA.kzb", "/storage/app/sv.g5.mib2.radio/res/VW_MP2017_RADIO.kzb",
};
static void *spin_rm;                          /* the resource manager the spinner's textures go to */
static long spin_rgb = -1;                     /* the colour of spin_url's texture */
static char spin_url[48] = URL("WCP_SpinL");   /* the spinner's texture now (our drawing, until one is made) */
static long spin_made[16]; static int spin_made_n; /* colours made already (their URLs are in the resource manager) */
static int spin_src = -1;                      /* 1: the stock spinner extracted, 0: ours, -1: not looked yet */

static unsigned be32(const unsigned char *p) { return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
/* One file out of a kzb: its directory entries are offset, size, type, flags (big-endian, 32-bit), the name's
 * length (16-bit), the name; a file's bytes start at 4 + offset. 0 when `out` was written. */
static int kzb_extract(const char *kzb, const char *name, const char *out) {
    int fd = open(kzb, O_RDONLY | O_CLOEXEC), ok = -1;
    size_t nl = strlen(name), len;
    struct stat st; unsigned char *m, *p, *end;
    if (fd < 0) return -1;
    if (fstat(fd, &st) || st.st_size < 64) { close(fd); return -1; }
    len = (size_t)st.st_size;
    m = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    for (p = m + 18, end = m + len; p < end && (p = memmem(p, (size_t)(end - p), name, nl)); p += nl) {
        unsigned off = be32(p - 18), size = be32(p - 14);
        char tmp[64]; FILE *f;
        if ((size_t)(p[-2] << 8 | p[-1]) != nl || size < 8 || 4ull + off + size > len || memcmp(m + 4 + off, "\x89PNG", 4)) continue;
        snprintf(tmp, sizeof tmp, "%s.tmp", out);
        if (!(f = fopen(tmp, "w"))) break;
        ok = fwrite(m + 4 + off, 1, size, f) == size ? 0 : -1;
        if (fclose(f) || ok || rename(tmp, out)) { unlink(tmp); ok = -1; }
        break;
    }
    munmap(m, len);
    return ok;
}
/* The image at `path` as texture `url` in `rgb`: its pixels' colour replaced by rgb times their alpha (premultiplied,
 * as Kanzi blends ours), the alpha kept. 0 when made. The spinner's, and the phone list's marks. */
static int tint_texture(void *rm, const char *path, long rgb, const char *url) {
    void *img = NULL, *tex = NULL, *res; unsigned char *px; unsigned w, h, bpp, i, r = rgb >> 16 & 0xff, g = rgb >> 8 & 0xff, b = rgb & 0xff;
    int e;
    if (!kz_ok || !kz.image_data || !kz.image_width || !kz.image_height || !kz.image_format || !kz.image_bpp) {
        wlog("tint: Kanzi functions missing"); return -1;
    }
    if ((e = kz.image_load(kz.memory_of(rm), path, &img)) || !img) { wlog("tint: loading %s failed (%d)", path, e); return -1; }
    px = kz.image_data(img); w = kz.image_width(img); h = kz.image_height(img); bpp = kz.image_bpp(kz.image_format(img));
    if (!px || bpp != 4) { wlog("tint: %s is %u bytes a pixel, not recoloured", path, bpp); }
    else for (i = 0; i < w * h; i++, px += 4) { px[0] = r * px[3] / 255; px[1] = g * px[3] / 255; px[2] = b * px[3] / 255; }
    if ((e = kz.texture_from_image(rm, url + strlen("kzb://vw_mp2017/"), img, 1, 1, 1.0f, &tex)) || !tex) { wlog("tint: texture failed (%d)", e); return -1; }
    if (!(res = kz.texture_to_res(tex)) || (e = kz.rm_add(rm, url, res))) { wlog("tint: adding %s failed (%d)", url, e); return -1; }
    return 0;
}
static int spin_texture(void *rm, long rgb, const char *url) {
    return tint_texture(rm, spin_src > 0 ? STOCK_SPIN_PNG : ICON_DIR "/wcp-spin-l.png", rgb, url);
}
/* The spinner's texture URL for the accent now; made the first time a colour is needed. On the UI thread. */
static const char *ps_spin_url(void) {
    long rgb = accent >= 0 ? accent : ACCENT_AMBER;
    char url[48]; int i;
    if (rgb == spin_rgb || !spin_rm) return spin_url;
    if (spin_src < 0) {
        size_t k;
        spin_src = 0;
        for (k = 0; k < sizeof stock_spin_kzbs / sizeof stock_spin_kzbs[0] && !spin_src; k++)
            if (!kzb_extract(stock_spin_kzbs[k], STOCK_SPIN_NAME, STOCK_SPIN_PNG)) {
                spin_src = 1;
                wlog("spinner: the radio's own (%s from %s)", STOCK_SPIN_NAME, stock_spin_kzbs[k]);
            }
        if (!spin_src) wlog("spinner: %s not found in the radio's apps; ours instead", STOCK_SPIN_NAME);
    }
    snprintf(url, sizeof url, URL("WCP_Spin_%06lx"), rgb);
    for (i = 0; i < spin_made_n && spin_made[i] != rgb; i++) ;
    if (i == spin_made_n) {
        if (spin_made_n == (int)(sizeof spin_made / sizeof spin_made[0]) || spin_texture(spin_rm, rgb, url)) {
            spin_rgb = rgb; /* not tried again for this colour: the texture before stays */
            return spin_url;
        }
        spin_made[spin_made_n++] = rgb;
        wlog("spinner: #%06lx", rgb);
    }
    snprintf(spin_url, sizeof spin_url, "%s", url);
    spin_rgb = rgb;
    return spin_url;
}

/* ---- Texts: where the model's come from (ps_model.h, struct ps_env) ----
 * Our texts' translations come from desay-aa's libUIPublic.so, which App-Connect loads as the radio's phrase book:
 * aa_lang_wcp_text(key) gives row lit:wcp:<key> of its sheet in the radio's language, reading the language state as a
 * phrase lookup does, so a language chosen in Settings shows the next time the screen is drawn (every App-Connect
 * event draws it, its page coming back too). NULL for English, or where the row has none: then the model's English.
 * Without that library (330 Air alone), English throughout. Looked up once, on the UI thread. */
static const char *ps_wcp_text(const char *key, const char *en) {
    static const char *(*fn)(const char *);
    static int looked;
    (void)en;
    if (!looked) {
        looked = 1;
        fn = (const char *(*)(const char *))dlsym(RTLD_DEFAULT, "aa_lang_wcp_text");
        wlog("texts: %s", fn ? "desay-aa's translations (aa_lang_wcp_text)" : "English (no aa_lang_wcp_text)");
    }
    return fn ? fn(key) : NULL;
}
/* One of App-Connect's own phrases (GetVWString), in the radio's language; NULL without it. */
static const char *ps_vw_text(int id) {
    static const char *(*vw)(int);
    static int looked;
    if (!looked) { vw = (const char *(*)(int))dlsym(RTLD_DEFAULT, "_Z11GetVWStringi"); looked = 1; }
    return vw ? vw(id) : NULL;
}
/* A text's width for the model and the labels, in screen px at the bar label's size: Kanzi's own measure of the label
 * font (measure_text) with the allowance labels are given (it falls about 7 % short on long lines, emulator); 0 while
 * the measurer cannot answer, and the model then estimates. Kept per text: a build measures the same few dozen
 * candidate lines each time it is drawn (every second while the pairing countdown runs). */
#define WIDTH_CACHE 256
static struct { float w; char s[PS_TEXT]; } ps_wcache[WIDTH_CACHE];
static float ps_text_px(const char *s) {
    unsigned h = 2166136261u;
    const unsigned char *p;
    size_t n = strlen(s);
    float raw, w;
    if (!n || n >= PS_TEXT) return 0;
    for (p = (const unsigned char *)s; *p; p++) h = (h ^ *p) * 16777619u;
    h %= WIDTH_CACHE;
    if (ps_wcache[h].w > 0 && !strcmp(ps_wcache[h].s, s)) return ps_wcache[h].w;
    raw = measure_text(find(measurer, "CellX3Text_Node/Text_Media"), s);
    if (!(raw > 0)) return 0;
    w = ((raw * MEASURE_K + LABEL_PAD) * 1.07f + 0.1f) * PX;
    memcpy(ps_wcache[h].s, s, n + 1);
    ps_wcache[h].w = w;
    return w;
}
static const struct ps_env ps_env = { ps_wcp_text, ps_vw_text, ps_text_px };

/* ---- The radio's own images, read out of its apps at run time (as the spinner; nothing of the firmware's is in this
 * payload): the Bluetooth device list's bar, divider and bin for Settings' phone list (Phone › Setup › Bluetooth ›
 * Paired devices: BTPairedDeviceDlg, rows from Btn_PairSet_Node), the radio's Setup cog for Settings, and
 * App-Connect's own Close-Connection icon for Disconnect (set on its layer's placeholder, so not in the prefab our
 * buttons are made from). Each group all or nothing: without one, ours (tools/phones_art.py) in its place. */
#define BT_KZB "/storage/app/sv.g5.mib2.bluetooth/res/VW_MP2017.kzb"
#define RADIO_KZB "/storage/app/sv.g5.mib2.radio/res/VW_MP2017_RADIO.kzb"
#define APPC_KZB "/storage/app/sv.g5.mib2.appconnect/res/VW_MP2017.kzb"
enum { SG_LIST, SG_COG, SG_DISC, SG_COUNT };
static const struct { int group; const char *kzb, *name, *url; } stock_tex[] = {
    { SG_LIST, BT_KZB, "Mat_Setting-bar.png", URL("WCP_S_Bar") },    /* 757 x 63, the bar 750 x 60 at (3, 1) */
    { SG_LIST, BT_KZB, "Mat_BT_Set_line.png", URL("WCP_S_Line") },   /* 2 x 44 */
    { SG_LIST, BT_KZB, "Mat_BT_Set_Del_N.png", URL("WCP_S_Del-N") }, /* 48 x 34, dark for the grey bar */
    { SG_LIST, BT_KZB, "Mat_BT_Set_Del_P.png", URL("WCP_S_Del-P") },
    { SG_COG, RADIO_KZB, "Mat_Radio_Setup-N.png", URL("WCP_S_Setup-N") }, /* 58 x 39 */
    { SG_COG, RADIO_KZB, "Mat_Radio_Setup-P.png", URL("WCP_S_Setup-P") },
    { SG_DISC, APPC_KZB, "Mat_AppConnect_Close_Connection-N.png", URL("WCP_S_Disc-N") }, /* 58 x 39 */
    { SG_DISC, APPC_KZB, "Mat_AppConnect_Close_Connection-P.png", URL("WCP_S_Disc-P") },
    { SG_DISC, APPC_KZB, "Mat_AppConnect_Close_Connection-D.png", URL("WCP_S_Disc-D") },
};
static int stock_ok[SG_COUNT];
static void ps_stock_textures(void *rm) {
    static const char *const what[SG_COUNT] = { "the Bluetooth list's bar, divider and bin", "the radio's Setup cog", "App-Connect's Disconnect icon" };
    size_t i; int g;
    for (g = 0; g < SG_COUNT; g++) stock_ok[g] = 1;
    for (i = 0; i < sizeof stock_tex / sizeof stock_tex[0]; i++) {
        char out[96];
        if (!stock_ok[stock_tex[i].group]) continue;
        snprintf(out, sizeof out, "/tmp/run/wcp/stock-%s", stock_tex[i].name);
        if (kzb_extract(stock_tex[i].kzb, stock_tex[i].name, out) || add_texture_path(rm, out, stock_tex[i].url)) {
            wlog("textures: %s not found in %s; ours instead", stock_tex[i].name, stock_tex[i].kzb);
            stock_ok[stock_tex[i].group] = 0;
        }
    }
    for (g = 0; g < SG_COUNT; g++) if (stock_ok[g]) wlog("textures: %s, the radio's own", what[g]);
}

/* A phone list row's CarPlay or Android Auto mark in `rgb`: ours (wcp-kind-*.png) recoloured as the stock list colours
 * its profile icons (dark grey; the accent colour for the phone in use). Made the first time it is needed. */
static const char *ps_kind_url(int kind, long rgb) {
    static struct { int kind; long rgb; } made[12];
    static int n;
    static char url[48];
    int i;
    snprintf(url, sizeof url, URL("WCP_K%c_%06lx"), kind == KIND_CP ? 'c' : 'a', rgb);
    for (i = 0; i < n; i++) if (made[i].kind == kind && made[i].rgb == rgb) return url;
    if (n == (int)(sizeof made / sizeof made[0]) || !spin_rm ||
        tint_texture(spin_rm, kind == KIND_CP ? ICON_DIR "/wcp-kind-cp.png" : ICON_DIR "/wcp-kind-aa.png", rgb, url))
        return kind == KIND_CP ? URL("WCP_Kind_CP") : URL("WCP_Kind_AA"); /* white, as on the tiles */
    made[n].kind = kind; made[n].rgb = rgb; n++;
    return url;
}

/* Called once the pop-up's textures are in (textures_ready): ours, all or none. The phone in use's pressed tile is
 * optional (an image set from before it): without it that tile keeps its look when pressed. */
static int ps_tex_sel_pressed;
static void ps_load_textures(void *rm) {
    size_t i;
    spin_rm = rm;
    ps_tex = 1;
    for (i = 0; i < sizeof ps_textures / sizeof ps_textures[0] && ps_tex > 0; i++)
        if (add_texture(rm, ps_textures[i][0], ps_textures[i][1])) ps_tex = -1;
    ps_tex_sel_pressed = ps_tex > 0 && !add_texture(rm, "wcp-tile-S-P.png", URL("WCP_Tile-SP"));
    if (ps_tex > 0) ps_stock_textures(rm);
    wlog("textures: Phones screen %s", ps_tex > 0 ? "ready" : "missing; the Phones pop-up is used");
}

static int ps_addresses_ok(void) {
    const uint32_t *w = (const uint32_t *)A_CUR_TECH;
    return w[0] == 0xe92d4070 && w[1] == 0xe24dd010 && w[2] == 0xe59f5260;
}

/* Is the Phones screen in use? The dongle is App-Connect's device (or wireless CarPlay runs on it), the SW0317 build,
 * the screen's images loaded, and wcpd running, or wcp-init bringing the dongle up (ui.starting: the stored phones,
 * "Starting…"; App-Connect's own page showed until wcpd ran, about 20 s after boot: car, 2026-12-12), or the
 * emulator's fake device. */
static int ps_wanted(void) {
    int valid, starting;
    if (!ps_enabled || !addresses_ok || !kz_ok || !dlg || !top || !bar || ps_tex <= 0) return 0;
    if (fake) return 1;
    pthread_mutex_lock(&lock); valid = ui.valid; starting = ui.starting; pthread_mutex_unlock(&lock);
    if (valid) return dongle_current || carplay_wireless || dongle_usb;
    /* Starting: as soon as the dongle is on the USB port (its driver disk first), before App-Connect has made it
     * its device: App-Connect's own page showed until then (car, 2026-12-12). */
    return starting && dongle_usb;
}

static long ps_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }
/* Milliseconds within the last 1000 s, for the spinner's angle: in 32 bits, as a 64-bit division would make this
 * library need libgcc_s for its helper. */
static long ps_now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec % 1000 * 1000 + t.tv_nsec / 1000000; }

/* ---- placing ---- */

static int ps_get_base(void) {
    if (!ps_base_ok && !get_matrix(closebtn, ps_base)) ps_base_ok = 1;
    return ps_base_ok;
}
/* Node n with its image w x h px, centred on screen pixel (sx, sy), z units nearer than the bar. */
static void at(void *n, float sx, float sy, float z, float w, float h) {
    if (n && ps_get_base()) place(n, ps_base, sx - ORIGIN_X, BAR_Y - sy, z, w, h);
}
/* ---- the press feedback ----
 * Every node here is an instance of the bar's Close-Connection prefab. Its state manager (Btn_MediaBtn_StateManagers in
 * App-Connect's kzb) does two things on a press: it gives the Plane the PressImage, and it makes the label cell's glow
 * visible (./CellX3Text_Node/FlowLayout_Cell: the light under a bar button's label, its pieces sized for a short label
 * on the bar). Normal, Focus, Disable and Select hide the glow again. On a tile, a bin, an arrow, an Info row or a
 * dialog button that glow lit up as a stray bar around the label (car, 2026-12-12: "odd response textures"). The state
 * manager sets the cell's Visible by its path on every state change, so hiding the cell does not last; its pieces (the
 * cell's children, which the state manager does not touch) are hidden instead, once, and Kanzi draws a node only when
 * its parents are visible too. Our pressed look is then the PressImage alone, as on the radio's preset tiles. The bar's
 * buttons are not made here (ps_bar_button) and keep the stock glow, as App-Connect's own Info button has it. */
static void ps_log_tree(void *k, int depth) {
    unsigned i, n;
    const char *name;
    if (!k || depth > 6) return;
    n = kz.child_count(k);
    name = kz.node_name(k);
    wlog("prefab: %*s%s%s, %u children", depth * 2, "", name ? name : "?", kz.is_visible && !kz.is_visible(k) ? " (hidden)" : "", n);
    for (i = 0; i < n && i < 16; i++) ps_log_tree(kz.child_at(k, i), depth + 1);
}
static void ps_no_glow(void *n) {
    static int logged;
    unsigned i, count;
    int hidden = 0;
    void *cell;
    if (!kz.child_count || !kz.child_at || !kz.set_visible) {
        if (!logged) { logged = 1; wlog("press glow: Kanzi's child functions missing; the prefab's glow stays"); }
        return;
    }
    /* The prefab as it is, once, for the log. In the emulator (SW0317): Plane, Mat_Click, CellX3Text_Node with
     * FlowLayout_Cell (Mat_Left, Mat_Middle, Mat_Right) and Text_Media. The state manager's other path,
     * ./CellX3Text_Node_x1/FlowLayout_Cell, belongs to other prefabs that share it: this one has no such node. */
    if (!logged) { logged = 1; if (kz.node_name) ps_log_tree(kzu(n), 0); }
    if ((cell = kzu(find(n, "CellX3Text_Node/FlowLayout_Cell")))) {
        count = kz.child_count(cell);
        for (i = 0; i < count; i++) {
            void *piece = kz.child_at(cell, i);
            if (piece && !kz.set_visible(piece, 0)) hidden++;
        }
    }
    if (!hidden) wlog("press glow: no pieces found on %p", n);
}

/* A node of ours under Allobject: tappable over w x h px, or only seen (no hit area). Every node gets a button:
 * the prefab's state manager puts the images on the Plane only on a button state change (button_for). The prefab's
 * press glow is taken off it (ps_no_glow). */
static void *ps_node(const char *name, int tappable, float w, float h, void **btn) {
    void *n = instance(PREFAB_BUTTON, TOP, top, name);
    if (!n) return NULL;
    if (tappable) make_tappable(n, NULL, w / PX, h / PX);
    show(find(n, "Mat_Click"), 0);
    ps_no_glow(n);
    if (!*btn) *btn = button_for(n);
    return n;
}
/* Its images, replaced when they change: a node's resource dictionary keeps the first ones it was given
 * (kzuObjectNodeAddResource does not replace), so they are removed first; and the prefab's state manager applies
 * them only on a button state change, so the button goes to Disable and back once frames have been drawn (kick). The URL
 * is kept only once all five are set: one that failed is removed and set again on the next draw. */
#define PS_IMG_CACHE 96
static struct { void *n; char url[48]; } ps_img[PS_IMG_CACHE];
static void ps_images(void *n, void *btn, const char *normal, const char *pressed) {
    static const char *const ids[] = { "NormalImage", "FocusImage", "DisableImage", "PressImage", "SelectImage" };
    int i, free_at = -1, found = -1, ok;
    size_t k;
    if (!kzu(n)) return;
    for (i = 0; i < PS_IMG_CACHE; i++) {
        if (ps_img[i].n == n) { found = i; break; }
        if (!ps_img[i].n && free_at < 0) free_at = i;
    }
    if (found >= 0 && !strncmp(ps_img[found].url, normal, sizeof ps_img[found].url - 1)) return;
    if (found >= 0 && kz.remove_res_id)
        for (k = 0; k < sizeof ids / sizeof ids[0]; k++) kz.remove_res_id(kzu(n), ids[k]);
    ok = set_images(n, normal, pressed);
    if (found < 0) found = free_at;
    if (found >= 0) { ps_img[found].n = n; snprintf(ps_img[found].url, sizeof ps_img[found].url, "%s", ok ? normal : ""); }
    if (btn) disable_button(btn);
}

/* Its label: `text`, k times the bar label's size, its middle (dx, dy) px from the node's origin (y up), starting
 * there (align -1), centred on it (0) or ending there (1), at most max_px wide (then it ends in "..."). */
static void ps_label(void *n, const char *text, float k, float dx, float dy, int align, float max_px) {
    void *t = find(n, "CellX3Text_Node/Text_Media"), *cell = find(n, "CellX3Text_Node");
    float m[16], w = ps_text_px(text) / PX, half; /* with room, so that a line is not cut (ps_text_px) */
    if (!t || !cell) return;
    if (!(w > 0) || w > 40.0f) w = 2.8f; /* the measurer not answering yet: the prefab's own block */
    if (max_px > 0 && w * k * PX > max_px) w = max_px / (k * PX);
    set_text(t, text);
    text_width(t, w);
    half = w * k * PX / 2;
    scale_translate(m, k, k, (dx + (align < 0 ? half : align > 0 ? -half : 0)) / PX, dy / PX);
    m[14] = TEXT_DZ;
    set_matrix(cell, m);
}
/* A node that only carries text, its middle at screen (sx, sy). */
static void ps_text(void **n, void **btn, const char *name, const char *text, float k, float sx, float sy, int align, float max_px, float z) {
    if (!*n && !(*n = ps_node(name, 0, 1, 1, btn))) return;
    ps_images(*n, *btn, URL("WCP_Clear"), URL("WCP_Clear"));
    at(*n, sx, sy, z, 1, 1);
    ps_label(*n, text, k, 0, 0, align, max_px);
    show(*n, 1);
}
/* A line of the model's, or its node hidden. */
static void ps_draw_text(void **n, void **btn, const char *name, const struct ps_text *t, float z) {
    if (!t->on) { show(*n, 0); return; }
    ps_text(n, btn, name, t->s, t->k, t->x, t->y, t->align, t->max_px, z);
}

/* ---- the spinner's turn ----
 * As the stock apps' (their AC_POPWaiting clip: a turn every 2 s, clockwise, smoothly), by the clock (ps_spin_step),
 * in 3 degree steps from a table: the library is not linked with libm. */
static const float ps_cos_sin[PS_SPIN_STEPS][2] = {
    { 1.0000f, 0.0000f }, { 0.9986f, -0.0523f }, { 0.9945f, -0.1045f }, { 0.9877f, -0.1564f }, { 0.9781f, -0.2079f }, { 0.9659f, -0.2588f },
    { 0.9511f, -0.3090f }, { 0.9336f, -0.3584f }, { 0.9135f, -0.4067f }, { 0.8910f, -0.4540f }, { 0.8660f, -0.5000f }, { 0.8387f, -0.5446f },
    { 0.8090f, -0.5878f }, { 0.7771f, -0.6293f }, { 0.7431f, -0.6691f }, { 0.7071f, -0.7071f }, { 0.6691f, -0.7431f }, { 0.6293f, -0.7771f },
    { 0.5878f, -0.8090f }, { 0.5446f, -0.8387f }, { 0.5000f, -0.8660f }, { 0.4540f, -0.8910f }, { 0.4067f, -0.9135f }, { 0.3584f, -0.9336f },
    { 0.3090f, -0.9511f }, { 0.2588f, -0.9659f }, { 0.2079f, -0.9781f }, { 0.1564f, -0.9877f }, { 0.1045f, -0.9945f }, { 0.0523f, -0.9986f },
    { 0.0000f, -1.0000f }, { -0.0523f, -0.9986f }, { -0.1045f, -0.9945f }, { -0.1564f, -0.9877f }, { -0.2079f, -0.9781f }, { -0.2588f, -0.9659f },
    { -0.3090f, -0.9511f }, { -0.3584f, -0.9336f }, { -0.4067f, -0.9135f }, { -0.4540f, -0.8910f }, { -0.5000f, -0.8660f }, { -0.5446f, -0.8387f },
    { -0.5878f, -0.8090f }, { -0.6293f, -0.7771f }, { -0.6691f, -0.7431f }, { -0.7071f, -0.7071f }, { -0.7431f, -0.6691f }, { -0.7771f, -0.6293f },
    { -0.8090f, -0.5878f }, { -0.8387f, -0.5446f }, { -0.8660f, -0.5000f }, { -0.8910f, -0.4540f }, { -0.9135f, -0.4067f }, { -0.9336f, -0.3584f },
    { -0.9511f, -0.3090f }, { -0.9659f, -0.2588f }, { -0.9781f, -0.2079f }, { -0.9877f, -0.1564f }, { -0.9945f, -0.1045f }, { -0.9986f, -0.0523f },
    { -1.0000f, 0.0000f }, { -0.9986f, 0.0523f }, { -0.9945f, 0.1045f }, { -0.9877f, 0.1564f }, { -0.9781f, 0.2079f }, { -0.9659f, 0.2588f },
    { -0.9511f, 0.3090f }, { -0.9336f, 0.3584f }, { -0.9135f, 0.4067f }, { -0.8910f, 0.4540f }, { -0.8660f, 0.5000f }, { -0.8387f, 0.5446f },
    { -0.8090f, 0.5878f }, { -0.7771f, 0.6293f }, { -0.7431f, 0.6691f }, { -0.7071f, 0.7071f }, { -0.6691f, 0.7431f }, { -0.6293f, 0.7771f },
    { -0.5878f, 0.8090f }, { -0.5446f, 0.8387f }, { -0.5000f, 0.8660f }, { -0.4540f, 0.8910f }, { -0.4067f, 0.9135f }, { -0.3584f, 0.9336f },
    { -0.3090f, 0.9511f }, { -0.2588f, 0.9659f }, { -0.2079f, 0.9781f }, { -0.1564f, 0.9877f }, { -0.1045f, 0.9945f }, { -0.0523f, 0.9986f },
    { 0.0000f, 1.0000f }, { 0.0523f, 0.9986f }, { 0.1045f, 0.9945f }, { 0.1564f, 0.9877f }, { 0.2079f, 0.9781f }, { 0.2588f, 0.9659f },
    { 0.3090f, 0.9511f }, { 0.3584f, 0.9336f }, { 0.4067f, 0.9135f }, { 0.4540f, 0.8910f }, { 0.5000f, 0.8660f }, { 0.5446f, 0.8387f },
    { 0.5878f, 0.8090f }, { 0.6293f, 0.7771f }, { 0.6691f, 0.7431f }, { 0.7071f, 0.7071f }, { 0.7431f, 0.6691f }, { 0.7771f, 0.6293f },
    { 0.8090f, 0.5878f }, { 0.8387f, 0.5446f }, { 0.8660f, 0.5000f }, { 0.8910f, 0.4540f }, { 0.9135f, 0.4067f }, { 0.9336f, 0.3584f },
    { 0.9511f, 0.3090f }, { 0.9659f, 0.2588f }, { 0.9781f, 0.2079f }, { 0.9877f, 0.1564f }, { 0.9945f, 0.1045f }, { 0.9986f, 0.0523f }
};
static void ps_turn(int slot, float px, int step) {
    float m[16], c = ps_cos_sin[step % PS_SPIN_STEPS][0], s = ps_cos_sin[step % PS_SPIN_STEPS][1], sx = px / ICON_W, sy = px / ICON_H;
    if (!spin_plane[slot]) return;
    memset(m, 0, sizeof m);
    m[0] = c * sx; m[1] = s * sx; m[4] = -s * sy; m[5] = c * sy; m[10] = 1; m[15] = 1;
    set_matrix(spin_plane[slot], m);
}
/* A spinner's node, made once, and its Plane found once. */
static void *ps_spinner(void **n, void **btn, const char *name, int slot) {
    if (!*n && (*n = ps_node(name, 0, 1, 1, btn))) set_text(find(*n, "CellX3Text_Node/Text_Media"), "");
    if (*n && !spin_plane[slot]) spin_plane[slot] = find(*n, "Plane");
    return *n;
}
/* A spinner placed, at once at the clock's angle: placing it (place) resets its Plane, and redrawn every second (the
 * pairing countdown) it jumped back to its start for a frame until the next tick turned it. */
static void ps_place_spinner(void *n, int slot, float sx, float sy, float px, int step) {
    ps_images(n, slot < PS_TILES ? t_spin_btn[slot] : slot == SP_STATUS ? st_spin_btn : slot == SP_BIG ? big_spin_btn : l_spin_btn[slot - SP_LIST],
              ps_spin_url(), ps_spin_url());
    at(n, sx, sy, 0.02f, px, px);
    ps_turn(slot, px, step);
    show(n, 1);
}

/* ---- drawing the model ---- */

static void ps_hide_tile(int i) {
    show(t_node[i], 0); show(t_mark[i], 0); show(t_spin[i], 0); show(t_num[i], 0); show(t_refl[i], 0); show(t_lab2[i], 0);
}
static void ps_hide_row(int i) {
    show(l_row[i], 0); show(l_mark[i], 0); show(l_spin[i], 0); show(l_name[i], 0); show(l_line[i], 0); show(l_bin[i], 0); show(l_catch[i], 0);
}
static void ps_hide_all(void) {
    int i;
    for (i = 0; i < PS_TILES; i++) ps_hide_tile(i);
    for (i = 0; i < PS_LIST_ROWS; i++) ps_hide_row(i);
    show(h_title, 0); show(st_spin, 0); show(big_spin, 0); show(arr_l, 0); show(arr_r, 0);
    for (i = 0; i < 2; i++) { show(h_sub[i], 0); show(st_text[i], 0); }
    for (i = 0; i < R_COUNT; i++) show(i_row[i], 0);
    for (i = 0; i <= PS_LINES; i++) show(i_line[i], 0);
}
static void ps_hide_dialog(void) {
    int i;
    show(d_shade, 0); show(d_frame, 0);
    for (i = 0; i < PS_DLG_LINES; i++) show(d_line[i], 0);
    for (i = 0; i < 2; i++) show(d_b[i], 0);
}

/* One tile, i-th on the page: its image, label, mark (cp, aa) or spinner, number, and its reflection on the floor (the
 * radio's presets have one: the tile's body mirrored and fading, wcp-refl-*.png). */
static void ps_tile(int i, const struct ps_tile *t, int step) {
    char name[24], url[64];
    int sel = t->sel;
    float x = t->x, w = sel ? 167 : 143, h = sel ? 152 : 130, k = t->k > 0 ? t->k : sel ? 0.98f : 0.88f;
    float below = h / 2 - 20 - (sel ? 3 : 0), pitch = 27 * k; /* the label's middle under the tile's; two lines' gap */
    snprintf(name, sizeof name, "WCP_PS_Tile%d", i);
    if (!t_node[i] && !(t_node[i] = ps_node(name, 1, 143, 130, &t_btn[i]))) return;
    if (t->img == TILE_PHONE)
        ps_images(t_node[i], t_btn[i], sel ? URL("WCP_Tile-S") : URL("WCP_Tile-N"),
                  !sel ? URL("WCP_Tile-P") : ps_tex_sel_pressed ? URL("WCP_Tile-SP") : URL("WCP_Tile-S"));
    else if (t->img == TILE_PLUS) ps_images(t_node[i], t_btn[i], URL("WCP_TilePlus-N"), URL("WCP_TilePlus-P"));
    else {
        snprintf(url, sizeof url, sel ? URL("WCP_Step%d-S") : URL("WCP_Step%d-N"), t->img - TILE_STEP1 + 1);
        ps_images(t_node[i], t_btn[i], url, url);
    }
    at(t_node[i], x, TILE_Y, sel ? 0.012f : 0.01f, w, h);
    /* Under the divider: one line, or two around the same middle (the model made them small enough for the space) */
    ps_label(t_node[i], t->label, k, 0, -(below - (t->label2[0] ? pitch / 2 : 0)), 0, w - 16);
    show(t_node[i], 1);
    snprintf(name, sizeof name, "WCP_PS_Lab2%d", i);
    if (t->label2[0]) ps_text(&t_lab2[i], &t_lab2_btn[i], name, t->label2, k, x, TILE_Y + below + pitch / 2, 0, w - 16, sel ? 0.013f : 0.011f);
    else show(t_lab2[i], 0);
    /* the mark, or the spinner in its place, where the radio's preset number is */
    snprintf(name, sizeof name, "WCP_PS_Mark%d", i);
    if (t->mark != KIND_NONE && kind_tex > 0) {
        if (!t_mark[i]) t_mark[i] = ps_node(name, 0, 1, 1, &t_mark_btn[i]);
        if (t_mark[i]) {
            const char *u = t->mark == KIND_CP ? URL("WCP_Kind_CP") : URL("WCP_Kind_AA");
            ps_images(t_mark[i], t_mark_btn[i], u, u);
            set_text(find(t_mark[i], "CellX3Text_Node/Text_Media"), "");
            at(t_mark[i], x + w / 2 - 24, TILE_Y - h / 2 + 24, 0.02f, sel ? 48 : 44, sel ? 48 : 44);
            show(t_mark[i], 1);
        }
    } else show(t_mark[i], 0);
    snprintf(name, sizeof name, "WCP_PS_Spin%d", i);
    if (t->spin && ps_spinner(&t_spin[i], &t_spin_btn[i], name, i))
        ps_place_spinner(t_spin[i], i, x + w / 2 - 24, TILE_Y - h / 2 + 24, SPIN_TILE_PX, step);
    else show(t_spin[i], 0);
    snprintf(name, sizeof name, "WCP_PS_Num%d", i);
    if (t->num[0]) ps_text(&t_num[i], &t_num_btn[i], name, t->num, sel ? 1.95f : 1.75f, x + w / 2 - 11, TILE_Y - h / 2 + 24, 1, 0, 0.02f);
    else show(t_num[i], 0);
    snprintf(name, sizeof name, "WCP_PS_Refl%d", i);
    if (!t_refl[i]) t_refl[i] = ps_node(name, 0, 1, 1, &t_refl_btn[i]);
    if (t_refl[i]) {
        float rh = sel ? 51 : 44, gap = sel ? 2 : 1; /* as the radio's: 44 px, 1 px under a preset tile */
        const char *u = sel ? URL("WCP_Refl-S") : URL("WCP_Refl-N");
        ps_images(t_refl[i], t_refl_btn[i], u, u);
        set_text(find(t_refl[i], "CellX3Text_Node/Text_Media"), "");
        at(t_refl[i], x, TILE_Y + h / 2 + gap + rh / 2, 0.005f, w, rh);
        show(t_refl[i], 1);
    }
}

/* ---- Settings' phone list, as the radio's Bluetooth device list (Phone › Setup › Bluetooth › Paired devices) ----
 * Measured on its screens in the emulator (2026-12-14): a 750 x 60 grey bar (Mat_Setting-bar, drawn 1:1) every 68 px
 * with black between and no line; the name in black at x 48, centred on the bar, about 1.6 times a bar label; the
 * profile icons (the handset's centre at x 650), dark grey and lit in the accent colour for the connected phone; a
 * divider (Mat_BT_Set_line) at x 685; the bin (Mat_BT_Set_Del, dark; white with a halo when pressed) centred at x 730.
 * Ours: one mark, the phone's technology, in the handset's place (the spinner there while it connects), lit for the
 * phone in use. The stock page has no bottom bar and starts under its title at y 80; App-Connect keeps its status bar
 * and bar, so five rows from y 58, the arrows for a second page in the bar. Without the stock images (or its text
 * colour), the same layout in our dark rows with white names. */
#define LIST_TOP 58.0f      /* the first bar's top: 8 px under the status bar's line (y 50), as the stock rows' gap */
#define LIST_PITCH 68.0f
#define LIST_NAME_X 38.0f   /* the label's start: its text then starts at x 48, as the stock name */
#define LIST_MARK_X 650.0f
#define LIST_LINE_X 685.5f
#define LIST_BIN_X 730.0f
#define LIST_ARR_Y 444.0f   /* the arrows, in the bar */
#define LIST_MARK_OFF 0x1a1a1aL /* the stock profile icons' dark grey */
static float ps_row_y(int i) { return LIST_TOP + 30 + LIST_PITCH * i; } /* a bar's middle */
static void ps_list_row(int i, const struct ps_row *r, int step) {
    char name[24];
    int stock = stock_ok[SG_LIST] && kz.set_text_color;
    float y = ps_row_y(i);
    snprintf(name, sizeof name, "WCP_PS_LRow%d", i);
    if (!l_row[i] && !(l_row[i] = ps_node(name, 0, 757, 63, &l_row_btn[i]))) return;
    if (stock) {
        ps_images(l_row[i], l_row_btn[i], URL("WCP_S_Bar"), URL("WCP_S_Bar"));
        at(l_row[i], 401.5f, y + 0.5f, 0.01f, 757, 63); /* 1:1, its bar's corner (3, 1) on screen (26, top) */
    } else {
        ps_images(l_row[i], l_row_btn[i], URL("WCP_RowLast-N"), URL("WCP_RowLast-N"));
        at(l_row[i], 400.5f, y, 0.01f, 750, 60);
    }
    set_text(find(l_row[i], "CellX3Text_Node/Text_Media"), "");
    show(l_row[i], 1);
    snprintf(name, sizeof name, "WCP_PS_LMark%d", i);
    if (!r->spin && r->kind != KIND_NONE && kind_tex > 0) {
        if (!l_mark[i]) l_mark[i] = ps_node(name, 0, 1, 1, &l_mark_btn[i]);
        if (l_mark[i]) {
            const char *u = ps_kind_url(r->kind, r->active ? (accent >= 0 ? accent : ACCENT_AMBER) : stock ? LIST_MARK_OFF : 0x8c8c8cL);
            ps_images(l_mark[i], l_mark_btn[i], u, u);
            set_text(find(l_mark[i], "CellX3Text_Node/Text_Media"), "");
            at(l_mark[i], LIST_MARK_X, y, 0.02f, 46, 46); /* its glyph then about the stock icons' 31 px */
            show(l_mark[i], 1);
        }
    } else show(l_mark[i], 0);
    snprintf(name, sizeof name, "WCP_PS_LSpin%d", i);
    if (r->spin && ps_spinner(&l_spin[i], &l_spin_btn[i], name, SP_LIST + i)) ps_place_spinner(l_spin[i], SP_LIST + i, LIST_MARK_X, y, SPIN_LINE_PX, step);
    else show(l_spin[i], 0);
    snprintf(name, sizeof name, "WCP_PS_LName%d", i);
    ps_text(&l_name[i], &l_name_btn[i], name, r->name, 1.55f, LIST_NAME_X, y, -1, LIST_MARK_X - 24 - LIST_NAME_X, 0.02f);
    if (stock && l_name[i]) {
        static const float black[4] = { 0, 0, 0, 1 };
        void *t = find(l_name[i], "CellX3Text_Node/Text_Media");
        if (t) kz.set_text_color(t, black, 0);
    }
    snprintf(name, sizeof name, "WCP_PS_LLine%d", i);
    if (!l_line[i]) l_line[i] = ps_node(name, 0, 1, 1, &l_line_btn[i]);
    if (l_line[i]) {
        ps_images(l_line[i], l_line_btn[i], stock ? URL("WCP_S_Line") : URL("WCP_Sep"), stock ? URL("WCP_S_Line") : URL("WCP_Sep"));
        set_text(find(l_line[i], "CellX3Text_Node/Text_Media"), "");
        at(l_line[i], LIST_LINE_X, y - 1, 0.02f, stock ? 2 : 1, 44);
        show(l_line[i], 1);
    }
    /* The bin, and a larger catcher behind it (the stock bin's glyph is 21 x 26 px): the space from the divider to the
     * bar's end takes the tap too; the glyph itself shows the pressed look. */
    snprintf(name, sizeof name, "WCP_PS_LBin%d", i);
    if (r->bin) {
        if (!l_bin[i]) l_bin[i] = ps_node(name, 1, 48, 34, &l_bin_btn[i]);
        if (l_bin[i]) {
            if (stock) ps_images(l_bin[i], l_bin_btn[i], URL("WCP_S_Del-N"), URL("WCP_S_Del-P"));
            else ps_images(l_bin[i], l_bin_btn[i], URL("WCP_Bin-N"), URL("WCP_Bin-P"));
            set_text(find(l_bin[i], "CellX3Text_Node/Text_Media"), "");
            at(l_bin[i], LIST_BIN_X, y - 0.5f, 0.03f, stock ? 48 : 56, stock ? 34 : 40);
            show(l_bin[i], 1);
        }
        snprintf(name, sizeof name, "WCP_PS_LCatch%d", i);
        if (!l_catch[i]) l_catch[i] = ps_node(name, 1, 88, 60, &l_catch_btn[i]);
        if (l_catch[i]) {
            ps_images(l_catch[i], l_catch_btn[i], URL("WCP_Clear"), URL("WCP_Clear"));
            set_text(find(l_catch[i], "CellX3Text_Node/Text_Media"), "");
            at(l_catch[i], 731, y, 0.015f, 88, 60);
            show(l_catch[i], 1);
        }
    } else { show(l_bin[i], 0); show(l_catch[i], 0); }
}

/* A bar button of ours, at screen column x: made as the Phones button was (the bar's own prefab), with a hit area of
 * its own (the prefab's Mat_Click spans the whole bar to the right). */
static void ps_bar_button(int b, const struct ps_button *m) {
    float mm[16];
    if (!m->on) { show(b_node[b], 0); return; }
    if (!b_node[b]) {
        if (!(b_node[b] = instance(PREFAB_BUTTON, BAR, bar, ps_bar_names[b]))) return;
        make_tappable(b_node[b], NULL, 121 / PX, 132 / PX);
        show(find(b_node[b], "Mat_Click"), 0);
        b_btn[b] = button_for(b_node[b]);
    }
    if (ps_get_base()) {
        memcpy(mm, ps_base, sizeof mm);
        mm[12] += (m->x - ORIGIN_X) / PX;
        mm[14] += POP_Z;
        set_matrix(b_node[b], mm);
    }
    {
        const char *n = ps_icons[m->icon][0], *p = ps_icons[m->icon][1];
        /* App-Connect's own Close-Connection icon (its label, App-Connect's phrase, comes with the model), and the radio's
         * Setup cog: the stock look where it could be read (ps_stock_textures) */
        if (m->icon == IC_DISC && stock_ok[SG_DISC]) { n = URL("WCP_S_Disc-N"); p = URL("WCP_S_Disc-P"); }
        if (m->icon == IC_SETTINGS && stock_ok[SG_COG]) { n = URL("WCP_S_Setup-N"); p = URL("WCP_S_Setup-P"); }
        if (m->dim) n = p = stock_ok[SG_DISC] ? URL("WCP_S_Disc-D") : URL("WCP_BUnplug-D"); /* only Disconnect dims */
        ps_images(b_node[b], b_btn[b], n, p);
        set_text(find(b_node[b], "CellX3Text_Node/Text_Media"), m->label);
    }
    /* The press glow (kept on the bar, ps_no_glow) is as wide as the label's block: the prefab's 2.8 units, for the
     * Close-Connection button's longer text. Made as wide as the label, as the Phones button's (kick_buttons), so that it
     * hugs the text as on App-Connect's own Info button; with ps_label's allowance, so that a long label is not cut. A
     * label the model made smaller to fit its slot (a longer translation) is scaled about its middle, glow and all. */
    if (strcmp(b_sized[b], m->label)) {
        float w = ps_text_px(m->label) / PX;
        void *cell = find(b_node[b], "CellX3Text_Node");
        if (w > 0) { /* 0: the measurer not answering yet, asked again next time */
            text_width(find(b_node[b], "CellX3Text_Node/Text_Media"), w);
            if (!b_cell_ok[b] && !get_matrix(cell, b_cell[b])) b_cell_ok[b] = 1;
            if (b_cell_ok[b]) {
                float mm2[16];
                memcpy(mm2, b_cell[b], sizeof mm2);
                mm2[0] *= m->k; mm2[1] *= m->k; mm2[4] *= m->k; mm2[5] *= m->k;
                set_matrix(cell, mm2);
            }
            snprintf(b_sized[b], sizeof b_sized[b], "%s", m->label);
        }
    }
    show(b_node[b], 1);
}
static void ps_sep(int i, float x, int on) {
    char name[20];
    snprintf(name, sizeof name, "WCP_PS_Sep%d", i);
    if (!on) { show(sep[i], 0); return; }
    if (!sep[i] && !(sep[i] = ps_node(name, 0, 1, 1, &sep_btn[i]))) return;
    ps_images(sep[i], sep_btn[i], URL("WCP_Sep"), URL("WCP_Sep"));
    set_text(find(sep[i], "CellX3Text_Node/Text_Media"), "");
    at(sep[i], x, 441, 0.01f, 1, 66);
    show(sep[i], 1);
}

/* The dialog, in App-Connect's own style: its lines in a frame for three or four (fewer are centred in three; five
 * share four's room, closer and smaller), and one or two buttons. */
static void ps_dialog(const struct ps_model *m) {
    /* App-Connect's own dialog starts at the screen's top edge; the status bar (another layer, drawn over
     * App-Connect) would hide its first line, so ours starts under the status bar's line (DLG_TOP). */
    int n = m->dlg.n, fn = n <= 3 ? 3 : 4, i;
    float h = fn == 3 ? 202 : 242, div = DLG_TOP + 39 + 40 * (fn - 1) + 24, pitch = n > fn ? 40.0f * (fn - 1) / (n - 1) : 40;
    float k = n > fn && m->dlg.k > 1.2f * pitch / 40 ? 1.2f * pitch / 40 : m->dlg.k, top = DLG_TOP + 30 + (40 * (fn - 1) - pitch * (n - 1)) / 2;
    char url[64];
    if (m->dlg.kind == D_NONE) { ps_hide_dialog(); return; }
    /* The shade over the whole screen, the bar too: it takes every tap outside the dialog's buttons. */
    if (!d_shade && (d_shade = ps_node("WCP_PS_Shade", 1, SCREEN_W, 480, &d_shade_btn))) {
        ps_images(d_shade, d_shade_btn, URL("WCP_Pop_dim"), URL("WCP_Pop_dim"));
        set_text(find(d_shade, "CellX3Text_Node/Text_Media"), "");
    }
    at(d_shade, 400, 240, 0.08f, SCREEN_W, 480);
    show(d_shade, 1);
    if (!d_frame) d_frame = ps_node("WCP_PS_Frame", 0, 1, 1, &d_frame_btn);
    snprintf(url, sizeof url, URL("WCP_Dlg%d%d"), fn, m->dlg.b0[0] ? 2 : 1);
    ps_images(d_frame, d_frame_btn, url, url);
    set_text(find(d_frame, "CellX3Text_Node/Text_Media"), "");
    at(d_frame, 399.5f, DLG_TOP - 1 + h / 2, 0.085f, 661, h);
    show(d_frame, 1);
    for (i = 0; i < PS_DLG_LINES; i++) {
        char name[20];
        snprintf(name, sizeof name, "WCP_PS_DLine%d", i);
        if (i < n) ps_text(&d_line[i], &d_line_btn[i], name, m->dlg.line[i], k, 400, top + pitch * i, 0, 630, 0.09f);
        else show(d_line[i], 0);
    }
    for (i = 0; i < 2; i++) {
        const char *t = i == 0 ? m->dlg.b0 : m->dlg.b1;
        char name[20];
        snprintf(name, sizeof name, "WCP_PS_DBtn%d", i);
        if (!t[0]) { show(d_b[i], 0); continue; }
        if (!d_b[i] && !(d_b[i] = ps_node(name, 1, 300, 46, &d_b_btn[i]))) continue;
        ps_images(d_b[i], d_b_btn[i], URL("WCP_DlgB-N"), URL("WCP_DlgB-P"));
        at(d_b[i], i == 0 ? 235 : 563, div + 30, 0.09f, 300, 46);
        ps_label(d_b[i], t, 1.2f, 0, 0, 0, 280);
        show(d_b[i], 1);
    }
    kick_pending = 1;
}

static volatile int ps_spinning, ps_seconds; /* a spinner shows; the view is drawn again every second (ps_tick_thread) */
static int ps_tip_sync(const struct ps_model *m);

/* The whole model, node by node, in the order the views made their nodes before (heading, tiles, status, Info). */
static void ps_render(const struct ps_model *m) {
    int i, step = ps_spin_step(ps_now_ms()), spinning = m->big_spin || m->status_spin;
    ps_draw_text(&h_title, &h_title_btn, "WCP_PS_Title", &m->title, 0.01f);
    ps_draw_text(&h_sub[0], &h_sub_btn[0], "WCP_PS_Sub", &m->sub[0], 0.01f);
    ps_draw_text(&h_sub[1], &h_sub_btn[1], "WCP_PS_Sub2", &m->sub[1], 0.01f);
    /* the start-up's progress circle, in the middle of the page (between the status bar's line, row 41, and the
     * bar's, row 408) */
    if (m->big_spin && ps_spinner(&big_spin, &big_spin_btn, "WCP_PS_BigSpin", SP_BIG)) ps_place_spinner(big_spin, SP_BIG, 400, 200, SPIN_PX, step);
    else show(big_spin, 0);
    for (i = 0; i < PS_TILES; i++) {
        if (m->tile[i].on) ps_tile(i, &m->tile[i], step); else ps_hide_tile(i);
        spinning = spinning || (m->tile[i].on && m->tile[i].spin);
    }
    for (i = 0; i < PS_LIST_ROWS; i++) {
        if (m->list[i].on) ps_list_row(i, &m->list[i], step); else ps_hide_row(i);
        spinning = spinning || (m->list[i].on && m->list[i].spin);
    }
    /* more than a page: the radio's arrows beside the heading, or under the phone list */
    if (m->arrows || m->list_more) {
        float ay = m->list_more ? LIST_ARR_Y : 80;
        if (!arr_l && (arr_l = ps_node("WCP_PS_ArrL", 1, 60, 60, &arr_l_btn))) set_text(find(arr_l, "CellX3Text_Node/Text_Media"), "");
        if (!arr_r && (arr_r = ps_node("WCP_PS_ArrR", 1, 60, 60, &arr_r_btn))) set_text(find(arr_r, "CellX3Text_Node/Text_Media"), "");
        ps_images(arr_l, arr_l_btn, URL("WCP_ArrL-N"), URL("WCP_ArrL-P"));
        ps_images(arr_r, arr_r_btn, URL("WCP_ArrR-N"), URL("WCP_ArrR-P"));
        at(arr_l, m->list_more ? 680 : 52, ay, 0.01f, 60, 60);
        at(arr_r, 747, ay, 0.01f, 60, 60);
        show(arr_l, 1); show(arr_r, 1);
    } else { show(arr_l, 0); show(arr_r, 0); }
    ps_draw_text(&st_text[0], &st_text_btn[0], "WCP_PS_Status", &m->status[0], 0.01f);
    ps_draw_text(&st_text[1], &st_text_btn[1], "WCP_PS_Status2", &m->status[1], 0.01f);
    /* the spinner just left of the status line's text (the Pair screen's, one line) */
    if (m->status_spin && ps_spinner(&st_spin, &st_spin_btn, "WCP_PS_StSpin", SP_STATUS)) {
        float w = ps_width(m->status[0].s, m->status[0].k);
        if (!(w > 0) || w > m->status[0].max_px) w = 300;
        ps_place_spinner(st_spin, SP_STATUS, m->status[0].x - w / 2 - 20, m->status[0].y, SPIN_LINE_PX, step);
    } else show(st_spin, 0);
    for (i = 0; i < R_COUNT; i++) { /* Settings' list */
        char name[20];
        snprintf(name, sizeof name, "WCP_PS_Row%d", i);
        if (!m->rows) { show(i_row[i], 0); continue; }
        if (!i_row[i] && !(i_row[i] = ps_node(name, 1, 760, 59, &i_row_btn[i]))) continue;
        if (i < R_COUNT - 1) ps_images(i_row[i], i_row_btn[i], URL("WCP_Row-N"), URL("WCP_Row-P"));
        else ps_images(i_row[i], i_row_btn[i], URL("WCP_RowLast-N"), URL("WCP_RowLast-P"));
        at(i_row[i], 400, 41 + 29.5f + 59 * i, 0.01f, 760, 59);
        ps_label(i_row[i], m->row[i], m->row_k[i], -366, 0, -1, 680);
        show(i_row[i], 1);
    }
    ps_draw_text(&i_line[0], &i_line_btn[0], "WCP_PS_ITitle", &m->info[0], 0.01f); /* an Info page */
    for (i = 0; i < PS_LINES; i++) {
        char name[20];
        snprintf(name, sizeof name, "WCP_PS_ILine%d", i);
        ps_draw_text(&i_line[i + 1], &i_line_btn[i + 1], name, &m->info[i + 1], 0.01f);
    }
    for (i = 0; i < B_COUNT; i++) ps_bar_button(i, &m->bar[i]);
    show(plane, m->line); /* App-Connect's own line after the first slot */
    ps_sep(0, 251, m->sep[0]);
    ps_sep(1, 670, m->sep[1]);
    if (ps_tip_sync(m)) ps_hide_dialog(); /* the dialog as a system tip, over the status bar as App-Connect's own */
    else ps_dialog(m);                    /* or as our own, when tips are not to be had */
    ps_spinning = spinning;
    ps_seconds = m->tick_s;
}

/* `KEY=value` lines of a settings file (wcp-init's ap.env): the last value of `key` into v, its quotes and any comment
 * after it left out. v is kept when the file has none. */
static void ps_conf_value(const char *path, const char *key, char *v, size_t size) {
    char line[256];
    size_t kl = strlen(key);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *p = line, *e;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, key, kl) || p[kl] != '=') continue;
        p += kl + 1;
        if (*p == '"' || *p == '\'') { char q = *p++; e = strchr(p, q); }
        else e = p + strcspn(p, " \t\r\n#;");
        if (e) *e = 0;
        snprintf(v, size, "%s", p);
    }
    fclose(f);
}

/* About's facts, each time About opens: both projects' versions; and the access point's name, its password and the
 * radio's address on it as wcp-init brought it up (ap.env, written at each bring-up for wcpd; a Forget makes a new name
 * and password at the next one). Before the first bring-up there is no access point: "-". Shown on the screen only:
 * never logged. */
#define WCP_DIR "/svp/wcp"
#define WCP_AP_ENV "/tmp/run/wcp/ap.env"
static int ps_about_open; /* About's facts read, and kept until it closes (ps_forget_about) */
static void ps_read_about(void) {
    static const char *const files[2] = { WCP_DIR "/version", "/svp/etc/aa_version" };
    int i;
    for (i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "r");
        char *v = ps_l.versions[i];
        v[0] = 0;
        if (f) {
            if (fgets(v, sizeof ps_l.versions[i], f)) v[strcspn(v, " \t\r\n")] = 0;
            fclose(f);
        }
        if (!v[0]) snprintf(v, sizeof ps_l.versions[i], "-");
    }
    ps_l.ssid[0] = ps_l.psk[0] = ps_l.ip[0] = 0;
    ps_conf_value(WCP_AP_ENV, "WCP_SSID", ps_l.ssid, sizeof ps_l.ssid);
    ps_conf_value(WCP_AP_ENV, "WCP_PSK", ps_l.psk, sizeof ps_l.psk);
    ps_conf_value(WCP_AP_ENV, "WCP_IP", ps_l.ip, sizeof ps_l.ip);
    ps_about_open = 1;
}
/* About closed, the screen off or App-Connect's page gone: our copies of its password go (the facts, and the width
 * cache, which kept its lines as measured), and About reads them anew when it shows again. Its labels are emptied by
 * the caller while their nodes are sure to be alive (ps_sync). */
static void ps_forget_about(void) {
    memset(ps_l.psk, 0, sizeof ps_l.psk);
    memset(ps_l.ssid, 0, sizeof ps_l.ssid);
    memset(ps_wcache, 0, sizeof ps_wcache);
    ps_about_open = 0;
}
/* ps_forget_about, and About's lines emptied in their labels (hidden ones keep their last text). */
static void ps_close_about(void) {
    int i;
    ps_forget_about();
    for (i = 0; i <= PS_LINES; i++) set_text(find(i_line[i], "CellX3Text_Node/Text_Media"), "");
}

/* ---- requests ---- */

/* A request to wcpd on ui.sock, in the background (send_cmd waits up to 3 s for the answer). */
static void ps_send(const char *verb, const char *addr) {
    char *c = malloc(48); pthread_t t;
    if (!c) return;
    if (addr) snprintf(c, 48, "%s %s", verb, addr); else snprintf(c, 48, "%s", verb);
    if (pthread_create(&t, NULL, send_cmd, c) == 0) pthread_detach(t); else free(c);
}
static void ps_open_session(void) {
    void (*cur)(void *) = (void (*)(void *))A_CUR_TECH;
    void *mgr = *(void **)A_DATAMGR_SINGLETON;
    if (!mgr || !ps_addresses_ok()) { wlog("Phones screen: cannot open the session (unknown build)"); return; }
    wlog("Phones screen: back to the session");
    cur(mgr);
}
/* What the model asked for: a request to wcpd, or the session's own screen. */
static void ps_run(const struct ps_cmd *c) {
    const char *verb = ps_cmd_verb(c->verb);
    if (c->verb == C_OPEN) ps_open_session();
    else if (verb) ps_send(verb, c->addr[0] ? c->addr : NULL);
}

/* ---- the dialog as a system tip ----
 * App-Connect's own dialogs ("Connecting to Apple CarPlay", "Could not connect", the new Apple device question) are not
 * in its scene: they are system tips, which the radio's toptip app draws over every app and over the status bar. Ours
 * are shown the same way (ps_tip_of says what), so they cover the status bar as App-Connect's do: drawn in App-Connect's
 * scene, under the status bar's layer, our own dialog had to start below it (DLG_TOP).
 *
 * libtip.so's SVPTipClient (one a process, SVP_CreateTipServer) sends a tip to toptip with ShowTipDlg(attribute) and
 * gets a handle back; toptip answers with OnTipDlgEvent(handle, type, parameter) on an RCF thread: type 1 when the tip
 * is up, 0 a button (the parameter is its id), 2 gone (hidden by its owner, or closed by toptip: a touch beside it or a
 * hard key, where its property says so). After a button the tip stays up until its owner hides it (HideTipDlg), as
 * App-Connect does on OK. Every tip client gets every tip's events, so ours are told apart by handle (ps_mine_*).
 *
 * A tip must not outlive its owner: toptip draws it over every app, and only the owner hides it after a button.
 *  - A hard key (toptip reports it to every client: SVPTipClient::OnHKEvent, hooked in wcp_appconnect.c) hides ours as
 *    Cancel, as toptip itself closes a tip for one where its property says so (ps_tip_hk_closes). The emulator cannot
 *    send hard keys to apps (its uinput goes nowhere): untested there. Leaving App-Connect for another app does not
 *    close its main screen, so nothing else would hide the tip (emulator, 2026-12-13: it stayed over Media).
 *  - Questions have the notice's property (PS_TIP_PROP): a tip left up by an App-Connect that was killed can still be
 *    closed with a touch beside it or a hard key, which toptip does by itself.
 *  - Its handle is kept in TIP_FILE while it shows. App-Connect started again (appmgr does after a crash) hides a tip
 *    its last run left up: toptip's HideTipDlg takes a handle from any client (ps_tip_start).
 *
 * The attribute, as App-Connect builds it (AppconncetPopUpMgr::OnPOAPPCONNECTIncompatibleDeviceTipShow, 0x39d70) and
 * libtip serialises it (SF::Serializer<SVPTIP::TIP_DLG_ATTRIBUTE>::serializeContents): the tip property (toptip's row:
 * priority, timeout, what closes it), the template, a title (empty), the lines, the buttons, a button id (3, as
 * TIP_DLG_ATTRIBUTE's constructor leaves it) and the background (1). This libstdc++ has a std::string of one pointer,
 * and a std::vector of three; toptip only reads the attribute, so the vectors point at arrays here.
 *
 * Our own dialog (ps_dialog) is drawn instead, unchanged, when a libtip or framework function is missing, the tip
 * service is not running (asked again after 30 s), ShowTipDlg fails or toptip never says the tip is up (TIP_ACK_S: tips
 * are tried again after TIP_RETRY_S; one slow answer once turned them off until App-Connect started again), or
 * WCP_UI_TIPS=0. A dialog drawn as our own stays so until it closes. */
struct tip_pos { int v[4]; };                                  /* SVPTIP::POSITION: -1s, the template's own */
struct tip_line { void *text; struct tip_pos pos; };           /* SVPTIP::CONTENT_STATUS, 20 bytes */
struct tip_btn { int id; void *label; int on, shown; struct tip_pos pos; }; /* SVPTIP::BTN_STATUS, 32 bytes (on, shown: 1, as App-Connect) */
struct tip_attr {                                              /* SVPTIP::TIP_DLG_ATTRIBUTE, 44 bytes */
    int prop, type;
    void *title;
    struct tip_line *lines, *lines_end, *lines_cap;
    struct tip_btn *btns, *btns_end, *btns_cap;
    int focus, bg;
};
typedef char tip_attr_size_check[sizeof(struct tip_attr) == 44 && sizeof(struct tip_line) == 20 && sizeof(struct tip_btn) == 32 ? 1 : -1];
enum { TIP_EV_HK = 100 }; /* ours, after toptip's (PS_TIP_EV_*): a hard key that closes our tip (ps_tip_hk) */
#define TIP_SERVICE "svp.svc.appfw.tipdlg" /* the service libtip waits for (SVPTipClient::CheckDlgService) */
#define TIP_ACK_S 4  /* s: a tip toptip has not reported up by then is taken as lost (the tip channel broken) */
#define TIP_RETRY_S 300 /* s: our own dialogs after that, or after a failed ShowTipDlg; then tips again */
#define TIP_QUEUE 16
#define TIP_FILE RUN_DIR "/appconnect-tip" /* the handle of our tip that shows (hex), for the next run if this one dies */

static int ps_tips_enabled = 1; /* WCP_UI_TIPS=0: our own dialogs */
static struct tip_api {
    void *(*server)(const char *);                  /* SVP_CreateTipServer: the process's SVPTipClient */
    int (*show)(void *, const struct tip_attr *);   /* SVPTipClient::ShowTipDlg(const TIP_DLG_ATTRIBUTE&): a handle, -1 */
    void (*hide)(void *, int);                      /* SVPTipClient::HideTipDlg(int) */
    void (*event)(void *, int, int, int);           /* SVPTipClient::OnTipDlgEvent, libtip's own: App-Connect's listeners */
    int (*wait)(const char *, unsigned);            /* SVP_WaitService(name, ms): 1 when the service is there */
} tip;
static int tip_state;          /* 0: not tried yet (or again from tip_retry_at), 1: tips, -1: our own dialogs (logged once) */
static long tip_retry_at;      /* tips tried again from then (s): the tip service was not running, or a tip was lost */
static int tip_lapsed;         /* tips were given up for a while (TIP_RETRY_S): the next start is logged as a retry */
static void *tip_client;
static int tip_up, tip_cur, tip_acked; /* one of ours shows: its handle, and whether toptip said it is up */
static long tip_shown_s;
static char tip_key[PS_TEXT * (PS_DLG_LINES + 2)];    /* what it shows, to tell a changed dialog from the same one */
static struct ps_tip tip_spec;                         /* its buttons' targets */
static char tip_own_key[PS_TEXT * (PS_DLG_LINES + 2)]; /* the dialog drawn as our own: logged once, and kept so until it closes */
/* Shared with the RCF thread toptip's events come on (ps_tip_event, ps_tip_hk), under tip_lock. */
static pthread_mutex_t tip_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ps_tip_mine tip_mine; /* our handles: the tip that shows, and hidden ones until toptip says they are gone */
static int tip_hk_id = -1;          /* the handle of our tip that shows, for a hard key; -1: none */
static int tip_busy; /* a ShowTipDlg in flight: its handle is not known yet, so every event waits for it */
/* mine: 1 ours (decided when it came), 0 held while a ShowTipDlg was in flight (decided on the UI thread) */
static struct { void *self; int id, type, param, mine; } tip_q[TIP_QUEUE];
static int tip_qn;

static void tip_queue(void *self, int id, int type, int param, int mine) { /* under tip_lock, with room */
    tip_q[tip_qn].self = self; tip_q[tip_qn].id = id; tip_q[tip_qn].type = type; tip_q[tip_qn].param = param;
    tip_q[tip_qn].mine = mine;
    tip_qn++;
}

/* An event from toptip, on its RCF thread (wcp_appconnect.c's SVPTipClient::OnTipDlgEvent): 1 when it is taken here,
 * for the UI thread (ps_tip_poll); 0 for App-Connect's own listeners. While a ShowTipDlg of ours is in flight every
 * event is held: toptip may report the new tip up before its handle is back here. Whether an event is ours is decided
 * as it comes: the closing event of a hidden tip of ours drops its handle at once (ps_mine_event). */
static int ps_tip_event(void *self, int id, int type, int param) {
    int take, mine;
    pthread_mutex_lock(&tip_lock);
    mine = ps_mine_event(&tip_mine, id, type, ps_now());
    take = (mine || tip_busy) && tip_qn < TIP_QUEUE;
    if (take) tip_queue(self, id, type, param, mine);
    pthread_mutex_unlock(&tip_lock);
    if (take) post(WCP_TIP);
    return take;
}

/* A hard key toptip reports, on its RCF thread (wcp_appconnect.c's SVPTipClient::OnHKEvent, which passes it on to
 * App-Connect's listeners too): one that closes a tip (ps_tip_hk_closes) while ours shows is for the UI thread, which
 * hides the tip as Cancel. Leaving App-Connect with a hard key does not close its main screen, so the tip would
 * otherwise stay over the next app. */
static void ps_tip_hk(unsigned key, long state) {
    int take;
    if (!ps_tip_hk_closes(key, state)) return;
    pthread_mutex_lock(&tip_lock);
    take = tip_hk_id != -1 && tip_qn < TIP_QUEUE;
    if (take) tip_queue(NULL, tip_hk_id, TIP_EV_HK, (int)key, 1);
    pthread_mutex_unlock(&tip_lock);
    if (take) post(WCP_TIP);
}

/* TIP_FILE holds `h` (-1: removed). Best effort: without it, a tip left by a dead App-Connect is closed by the driver. */
static void tip_file(int h) {
    FILE *f;
    if (h == -1) { unlink(TIP_FILE); return; }
    if ((f = fopen(TIP_FILE ".tmp", "w"))) {
        int ok = fprintf(f, "%x\n", (unsigned)h) > 0;
        if (fclose(f) == 0 && ok) rename(TIP_FILE ".tmp", TIP_FILE);
    }
}

static void tip_orphan(void);
/* libtip's and the framework's functions, and the tip service; once (a missing function), every 30 s while the
 * service is not running, or after TIP_RETRY_S once a tip was lost. On the UI thread. */
static int tip_ready(void) {
    static const struct { const char *name; size_t off; int optional; } names[] = {
        { "_Z19SVP_CreateTipServerPKc", offsetof(struct tip_api, server), 0 },
        { "_ZN12SVPTipClient10ShowTipDlgERKN6SVPTIP17TIP_DLG_ATTRIBUTEE", offsetof(struct tip_api, show), 0 },
        { "_ZN12SVPTipClient10HideTipDlgEi", offsetof(struct tip_api, hide), 0 },
        { "_Z15SVP_WaitServicePKcj", offsetof(struct tip_api, wait), 1 }, /* without it: ShowTipDlg's own wait (5 s) */
    };
    size_t i;
    if (tip_state) return tip_state > 0;
    if (!ps_tips_enabled) { tip_state = -1; wlog("tips: off (WCP_UI_TIPS=0); dialogs are our own"); return 0; }
    if (!tip.show) {
        for (i = 0; i < sizeof names / sizeof names[0]; i++) {
            void *p = dlsym(RTLD_DEFAULT, names[i].name);
            if (p) memcpy((char *)&tip + names[i].off, &p, sizeof p);
            else if (!names[i].optional) { tip_state = -1; wlog("tips: %s missing; dialogs are our own", names[i].name); return 0; }
            else wlog("tips: %s missing (optional)", names[i].name);
        }
        tip.event = (void (*)(void *, int, int, int))dlsym(RTLD_NEXT, "_ZN12SVPTipClient13OnTipDlgEventEiN6SVPTIP10EVENT_TYPEEi");
    }
    if (ps_now() < tip_retry_at) return 0;
    /* At least 100 ms (SVP_WaitService counts 50 ms steps less one: 0 would wait for ever). */
    if (tip.wait && !tip.wait(TIP_SERVICE, 300)) {
        tip_retry_at = ps_now() + 30;
        wlog("tips: %s not running; our own dialog for now", TIP_SERVICE);
        return 0;
    }
    if (!tip_client && !(tip_client = tip.server("appconnect"))) { tip_state = -1; wlog("tips: no tip client; dialogs are our own"); return 0; }
    tip_state = 1;
    if (tip_lapsed) wlog("tips: trying system tips again");
    else wlog("tips: dialogs are system tips (toptip), over the status bar");
    tip_lapsed = 0;
    tip_orphan();
    return 1;
}

/* A tip was lost (ShowTipDlg failed, or toptip never said it was up): our own dialogs for TIP_RETRY_S, then tips again.
 * Not for good, as before: one slow answer from toptip (a busy start-up, say) turned tips off until App-Connect started
 * again. */
static void tip_lapse(void) {
    tip_state = 0;
    tip_lapsed = 1;
    tip_retry_at = ps_now() + TIP_RETRY_S;
}

/* Our tip is gone, hidden here or closed by toptip: its handle waits for toptip's closing event (ps_mine_hidden), a
 * hard key is no longer for it, and the next run has nothing to hide. */
static void tip_gone(void) {
    tip_up = 0;
    tip_key[0] = 0;
    pthread_mutex_lock(&tip_lock);
    tip_hk_id = -1;
    ps_mine_hidden(&tip_mine, tip_cur, ps_now());
    pthread_mutex_unlock(&tip_lock);
    tip_file(-1);
}

static void ps_tip_hide(void) {
    if (!tip_up) return;
    tip_gone();
    if (tip_client && tip.hide) tip.hide(tip_client, tip_cur);
    wlog("tip 0x%x hidden", (unsigned)tip_cur);
}

/* A tip a run of App-Connect that died left up (TIP_FILE): hidden by handle, which toptip takes from any client. Its
 * buttons did nothing (only the owner hides a tip after a button), so it stayed over every app. Once tips are ready. */
static void tip_orphan(void) {
    FILE *f = fopen(TIP_FILE, "r");
    unsigned h = 0;
    int got;
    if (!f) return;
    got = fscanf(f, "%x", &h) == 1;
    fclose(f);
    tip_file(-1);
    if (!got || !h || (int)h == -1) return;
    tip.hide(tip_client, (int)h);
    wlog("tip 0x%x, left up by App-Connect's last run, hidden", h);
}

/* App-Connect's UI is up (its first event): a tip its last run left up is hidden now, not when a dialog of ours first
 * needs tips. Nothing is asked of libtip when there is none. */
static void ps_tip_start(void) {
    if (access(TIP_FILE, F_OK) == 0) tip_ready();
}

static void *tip_check_thread(void *arg) { (void)arg; sleep(TIP_ACK_S); post(WCP_TIP); return NULL; }

/* The tip for `t`; 1 when toptip took it. Lines and labels go as std::strings, made and freed here (libstdc++'s own
 * constructor and destructor, as measure_text uses them). */
static int ps_tip_show(const struct ps_tip *t, const char *key) {
    struct tip_attr a; struct tip_line ln[PS_DLG_LINES]; struct tip_btn bt[2];
    char alloc = 0;
    int i, h;
    pthread_t th;
    memset(&a, 0, sizeof a); memset(ln, 0, sizeof ln); memset(bt, 0, sizeof bt);
    a.prop = t->prop; a.type = t->type; a.focus = 3; a.bg = 1;
    kz.str_new(&a.title, "", &alloc);
    for (i = 0; i < t->n && i < PS_DLG_LINES; i++) {
        kz.str_new(&ln[i].text, t->line[i], &alloc);
        memset(&ln[i].pos, 0xff, sizeof ln[i].pos);
    }
    for (i = 0; i < t->nb && i < 2; i++) { /* labels in the radio's language already: OK and Cancel are App-Connect's */
        bt[i].id = i; bt[i].on = bt[i].shown = 1;
        memset(&bt[i].pos, 0xff, sizeof bt[i].pos);
        kz.str_new(&bt[i].label, t->b[i].label, &alloc);
    }
    a.lines = ln; a.lines_end = a.lines_cap = ln + (t->n < PS_DLG_LINES ? t->n : PS_DLG_LINES);
    a.btns = bt; a.btns_end = a.btns_cap = bt + (t->nb < 2 ? t->nb : 2);
    pthread_mutex_lock(&tip_lock); tip_busy = 1; pthread_mutex_unlock(&tip_lock);
    h = tip.show(tip_client, &a);
    pthread_mutex_lock(&tip_lock);
    tip_busy = 0;
    if (h != -1) { ps_mine_shown(&tip_mine, h); tip_hk_id = h; }
    pthread_mutex_unlock(&tip_lock);
    kz.str_del(&a.title);
    for (i = 0; i < t->n && i < PS_DLG_LINES; i++) kz.str_del(&ln[i].text);
    for (i = 0; i < t->nb && i < 2; i++) kz.str_del(&bt[i].label);
    post(WCP_TIP); /* the events held meanwhile */
    if (h == -1) {
        tip_lapse();
        wlog("tips: ShowTipDlg failed; our own dialogs for %d s, then tips again", TIP_RETRY_S);
        return 0;
    }
    tip_up = 1; tip_cur = h; tip_acked = 0; tip_shown_s = ps_now();
    tip_spec = *t;
    snprintf(tip_key, sizeof tip_key, "%s", key);
    tip_file(h);
    wlog("dialog %d as a system tip 0x%x (property %d, template %d)", ps_m.dlg.kind, (unsigned)h, t->prop, t->type);
    if (pthread_create(&th, NULL, tip_check_thread, NULL) == 0) pthread_detach(th);
    return 1;
}

/* The model's dialog as a system tip: shown, replaced or hidden to match it. 1 when a tip shows it now; 0 when there is
 * none to show, or our own dialog is to be drawn. On the UI thread. */
static int ps_tip_sync(const struct ps_model *m) {
    struct ps_tip t;
    char key[sizeof tip_key];
    int i;
    size_t n;
    if (!ps_tip_of(m, &t)) { ps_tip_hide(); tip_own_key[0] = 0; return 0; }
    n = (size_t)snprintf(key, sizeof key, "%d|%d", t.prop, t.type);
    for (i = 0; i < t.n && n < sizeof key; i++) n += (size_t)snprintf(key + n, sizeof key - n, "|%s", t.line[i]);
    for (i = 0; i < t.nb && n < sizeof key; i++) n += (size_t)snprintf(key + n, sizeof key - n, "|%s", t.b[i].label);
    if (tip_up && !strcmp(key, tip_key)) return 1;
    /* Drawn as our own already: so until it closes, not moved into a tip half-way once tips can be had again. */
    if (!tip_up && !strcmp(key, tip_own_key)) return 0;
    ps_tip_hide();
    if (tip_ready() && ps_tip_show(&t, key)) return 1;
    if (strcmp(key, tip_own_key)) {
        snprintf(tip_own_key, sizeof tip_own_key, "%s", key);
        wlog("dialog %d as our own", m->dlg.kind);
    }
    return 0;
}

static void ps_sync(void);
/* A tip's button, or toptip closing it: the model's dialog target, as a tap on our own dialog's button would be. */
static void ps_tip_answer(int target) {
    struct ui u;
    struct ps_cmd cmd;
    if (target == T_NONE || !ps_active_now || ps_l.dlg == D_NONE) return;
    pthread_mutex_lock(&lock); u = ui; pthread_mutex_unlock(&lock);
    ps_tap(&u, &ps_l, target, 0, ps_now(), &cmd);
    ps_run(&cmd);
    ps_sync();
}

/* On the UI thread (WCP_TIP): toptip's events for our tips, App-Connect's own ones held while ours was being shown,
 * a hard key that closes ours, and a tip toptip never reported up. */
static void ps_tip_poll(void) {
    struct { void *self; int id, type, param, mine; } q[TIP_QUEUE];
    int n, i;
    pthread_mutex_lock(&tip_lock);
    if (tip_busy) { pthread_mutex_unlock(&tip_lock); return; } /* (not on this thread: ShowTipDlg runs on it) */
    n = tip_qn;
    for (i = 0; i < n; i++) {
        q[i].self = tip_q[i].self; q[i].id = tip_q[i].id; q[i].type = tip_q[i].type; q[i].param = tip_q[i].param;
        /* held while a ShowTipDlg was in flight: ours if it was for the tip that ShowTipDlg brought */
        q[i].mine = tip_q[i].mine || ps_mine_event(&tip_mine, q[i].id, q[i].type, ps_now());
    }
    tip_qn = 0;
    pthread_mutex_unlock(&tip_lock);
    for (i = 0; i < n; i++) {
        if (!q[i].mine) { /* App-Connect's, held while a ShowTipDlg of ours was in flight: to its listeners now */
            if (tip.event) tip.event(q[i].self, q[i].id, q[i].type, q[i].param);
            continue;
        }
        if (q[i].type == TIP_EV_HK) {
            if (!tip_up || q[i].id != tip_cur) continue; /* gone meanwhile */
            wlog("tip 0x%x: hard key 0x%x; hidden as Cancel", (unsigned)q[i].id, (unsigned)q[i].param);
            ps_tip_hide();
            ps_tip_answer(tip_spec.closed); /* as toptip's own close: Cancel on a question, OK on a notice */
            continue;
        }
        wlog("tip 0x%x: event %d, %d%s", (unsigned)q[i].id, q[i].type, q[i].param, tip_up && q[i].id == tip_cur ? "" : " (hidden already)");
        if (!tip_up || q[i].id != tip_cur) continue;
        if (q[i].type == PS_TIP_EV_SHOWN) tip_acked = 1;
        else if (q[i].type == PS_TIP_EV_BUTTON) {
            int target = q[i].param >= 0 && q[i].param < tip_spec.nb ? tip_spec.b[q[i].param].target : T_NONE;
            tip_acked = 1;
            ps_tip_hide(); /* toptip leaves it up after a button: its owner hides it, as App-Connect does */
            ps_tip_answer(target);
        } else if (q[i].type == PS_TIP_EV_CLOSED) { /* closed by toptip: a touch beside it, a hard key */
            tip_gone();
            ps_tip_answer(tip_spec.closed);
        }
    }
    if (tip_up && !tip_acked && ps_now() - tip_shown_s >= TIP_ACK_S) {
        wlog("tips: toptip never reported tip 0x%x up; our own dialogs for %d s, then tips again", (unsigned)tip_cur, TIP_RETRY_S);
        ps_tip_hide();
        tip_lapse();
        ps_sync();
    }
}

/* Draw the current view from ui-state; on the UI thread. */
static void ps_sync(void) {
    struct ui u;
    struct ps_cmd cmd;
    if (!ps_wanted()) {
        if (ps_active_now) {
            int i;
            ps_hide_all(); ps_hide_dialog();
            ps_tip_hide(); /* a system tip is not in App-Connect's scene: it would stay over whatever comes */
            for (i = 0; i < B_COUNT; i++) show(b_node[i], 0);
            show(sep[0], 0); show(sep[1], 0);
            show(info, 1);
            ps_active_now = ps_spinning = ps_seconds = 0;
            if (ps_about_open) ps_close_about();
            wlog("Phones screen off");
        }
        return;
    }
    pthread_mutex_lock(&lock); u = ui; pthread_mutex_unlock(&lock);
    if (!ps_active_now) {
        ps_set_env(&ps_env); /* the texts' translations and widths, from now on */
        ps_reorder(&u, &ps_l);
        ps_active_now = 1;
        wlog("Phones screen on");
    }
    /* App-Connect's own single-device page and bar buttons stay hidden: the stock code shows them as it likes. */
    show(find(root, "Scene/Allobject/Node_Connect"), 0);
    show(find(root, "Scene/Allobject/Node_NotConnect"), 0);
    show(info, 0); show(closebtn, 0); show(phones_node, 0);
    if (popup_open) close_popup();
    {   /* About read anew each time it opens or shows again (its Wi-Fi password may be new), and its password dropped
         * once it closes */
        int about = ps_l.view == PS_TOPIC && ps_l.topic == R_ABOUT - 1;
        if (about && !ps_about_open) ps_read_about();
        else if (!about && ps_about_open) ps_close_about();
    }
    if (ps_build(&u, &ps_l, ps_now(), &ps_m, &cmd)) {
        if (cmd.verb == C_PAIR_STOP) wlog("Phones screen: %s paired and in use; back to Phones", u.pairing);
        ps_run(&cmd);
    }
    ps_render(&ps_m);
    if (kick_pending) post_later(WCP_KICK);
}

/* ---- taps ---- */

/* A tap on one of our buttons: 1 if it was one the model takes. On the UI thread. */
static int ps_click(void *b) {
    int target = T_NONE, index = 0, i;
    struct ui u;
    struct ps_cmd cmd;
    if (!ps_active_now || !b) return 0;
    if (b == d_b_btn[0]) target = T_DLG0;
    else if (b == d_b_btn[1]) target = T_DLG1;
    else if (b == d_shade_btn) target = T_SHADE;
    else if (b == arr_l_btn) target = T_ARR_L;
    else if (b == arr_r_btn) target = T_ARR_R;
    for (i = 0; target == T_NONE && i < PS_TILES; i++)
        if (b == t_btn[i] || b == t_mark_btn[i] || b == t_spin_btn[i]) { target = T_TILE; index = i; }
    for (i = 0; target == T_NONE && i < PS_LIST_ROWS; i++) if (b == l_bin_btn[i] || b == l_catch_btn[i]) { target = T_BIN; index = i; }
    for (i = 0; target == T_NONE && i < B_COUNT; i++) if (b == b_btn[i]) { target = T_BAR; index = i; }
    for (i = 0; target == T_NONE && i < R_COUNT; i++) if (b == i_row_btn[i]) { target = T_ROW; index = i; }
    if (target == T_NONE) return 0; /* a number, a reflection, a line: nothing to do */
    pthread_mutex_lock(&lock); u = ui; pthread_mutex_unlock(&lock);
    i = ps_tap(&u, &ps_l, target, index, ps_now(), &cmd);
    ps_run(&cmd);
    if (i) ps_sync();
    return 1;
}

/* Our button whose SkButtonBase OnClick was called on `self`, if any. */
static void *ps_owner(void *self) {
    void **lists[] = { t_btn, t_mark_btn, t_spin_btn, t_num_btn, t_refl_btn, t_lab2_btn, b_btn, d_b_btn, i_row_btn,
                       l_row_btn, l_mark_btn, l_spin_btn, l_name_btn, l_line_btn, l_catch_btn, l_bin_btn };
    int counts[] = { PS_TILES, PS_TILES, PS_TILES, PS_TILES, PS_TILES, PS_TILES, B_COUNT, 2, R_COUNT,
                     PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS };
    void *singles[] = { arr_l_btn, arr_r_btn, d_shade_btn, big_spin_btn };
    size_t i; int k;
    if (!ps_active_now || !self) return NULL;
    for (i = 0; i < sizeof lists / sizeof lists[0]; i++)
        for (k = 0; k < counts[i]; k++)
            if (lists[i][k] && self == full_object(lists[i][k])) return lists[i][k];
    for (i = 0; i < sizeof singles / sizeof singles[0]; i++)
        if (singles[i] && self == full_object(singles[i])) return singles[i];
    return NULL;
}

/* Buttons are made disabled (button_for); ours enabled (on) once frames have been drawn, as kick_buttons does the pop-up's,
 * or all disabled again (kick_buttons, when frames come after an enable that saw none). */
static void ps_buttons(int on) {
    void **lists[] = { t_btn, t_mark_btn, t_spin_btn, t_num_btn, t_refl_btn, t_lab2_btn, b_btn, d_b_btn, i_row_btn, d_line_btn,
                       i_line_btn, sep_btn, h_sub_btn, st_text_btn,
                       l_row_btn, l_mark_btn, l_spin_btn, l_name_btn, l_line_btn, l_catch_btn, l_bin_btn };
    int counts[] = { PS_TILES, PS_TILES, PS_TILES, PS_TILES, PS_TILES, PS_TILES, B_COUNT, 2, R_COUNT, PS_DLG_LINES, PS_LINES + 1, 2, 2, 2,
                     PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS, PS_LIST_ROWS };
    void *singles[] = { arr_l_btn, arr_r_btn, d_shade_btn, d_frame_btn, h_title_btn, st_spin_btn, big_spin_btn };
    size_t i; int k;
    for (i = 0; i < sizeof lists / sizeof lists[0]; i++)
        for (k = 0; k < counts[i]; k++)
            if (lists[i][k]) ((void (*)(void *, int))VF(lists[i][k], B_SET_ENABLED))(lists[i][k], on);
    for (i = 0; i < sizeof singles / sizeof singles[0]; i++)
        if (singles[i]) ((void (*)(void *, int))VF(singles[i], B_SET_ENABLED))(singles[i], on);
    /* a dimmed bar button (Disconnect with no phone in use) stays disabled: its state manager shows DisableImage */
    for (k = 0; on && k < B_COUNT; k++)
        if (b_btn[k] && ps_m.bar[k].on && ps_m.bar[k].dim) ((void (*)(void *, int))VF(b_btn[k], B_SET_ENABLED))(b_btn[k], 0);
}

/* ---- the tick ----
 * WCP_TICK turns the spinners and, once a second, draws the view again where it changes with the clock (the
 * pairing countdown, the start-up's advice after PS_START_SLOW). It is posted about 30 times a second while a
 * spinner shows, once a second while only the clock matters, and not at all otherwise; and one at a time: before,
 * 30 a second were posted whether or not the UI thread had taken the last (with a spinner or not, 10 a second). */
static volatile int ps_tick_queued;   /* a WCP_TICK posted and not handled yet */
static volatile long ps_tick_posted;  /* when (CLOCK_MONOTONIC seconds) */

/* On the UI thread. */
static void ps_tick(void) {
    static long last_s;
    long now = ps_now();
    int i, step;
    __sync_lock_release(&ps_tick_queued); /* taken: the next may be posted */
    if (!ps_active_now) return;
    step = ps_spin_step(ps_now_ms());
    for (i = 0; i < PS_TILES; i++) if (ps_m.tile[i].on && ps_m.tile[i].spin) ps_turn(i, SPIN_TILE_PX, step);
    if (ps_m.status_spin) ps_turn(SP_STATUS, SPIN_LINE_PX, step);
    if (ps_m.big_spin) ps_turn(SP_BIG, SPIN_PX, step);
    for (i = 0; i < PS_LIST_ROWS; i++) if (ps_m.list[i].on && ps_m.list[i].spin) ps_turn(SP_LIST + i, SPIN_LINE_PX, step);
    if (now != last_s && ps_m.tick_s) ps_sync(); /* the countdown; a slow start */
    last_s = now;
}
static void *ps_tick_thread(void *arg) {
    long last_s = 0;
    (void)arg;
    for (;;) {
        int fast = ps_spinning, slow = ps_seconds;
        long now;
        usleep(fast ? 33333 : 100000);
        if (!ps_active_now || !(fast || slow)) continue;
        now = ps_now();
        if (!fast && now == last_s) continue; /* only the clock: once a second */
        /* One in flight: none while the last is still queued, unless it has been for 2 s (then it is taken as lost). */
        if (!__sync_bool_compare_and_swap(&ps_tick_queued, 0, 1) && now - ps_tick_posted < 2) continue;
        ps_tick_posted = now;
        if (post(WCP_TICK)) last_s = now;
        else __sync_lock_release(&ps_tick_queued);
    }
    return NULL;
}

/* The dialog is gone: everything found through it goes too (wcp_appconnect.c forget_dialog). Our system tip goes with
 * it (CarPlay's video takes the screen, for one); the model keeps its dialog, which shows again with the screen. */
static void ps_forget(void) {
    ps_tip_hide();
    if (ps_about_open) ps_forget_about(); /* not its labels: their nodes go with the dialog */
    memset(t_node, 0, sizeof t_node); memset(t_btn, 0, sizeof t_btn); memset(t_mark, 0, sizeof t_mark); memset(t_mark_btn, 0, sizeof t_mark_btn);
    memset(t_spin, 0, sizeof t_spin); memset(t_spin_btn, 0, sizeof t_spin_btn); memset(t_num, 0, sizeof t_num); memset(t_num_btn, 0, sizeof t_num_btn);
    memset(t_refl, 0, sizeof t_refl); memset(t_refl_btn, 0, sizeof t_refl_btn); memset(t_lab2, 0, sizeof t_lab2); memset(t_lab2_btn, 0, sizeof t_lab2_btn);
    h_title = h_title_btn = st_spin = st_spin_btn = NULL;
    memset(h_sub, 0, sizeof h_sub); memset(h_sub_btn, 0, sizeof h_sub_btn); memset(st_text, 0, sizeof st_text); memset(st_text_btn, 0, sizeof st_text_btn);
    big_spin = big_spin_btn = NULL;
    memset(spin_plane, 0, sizeof spin_plane);
    arr_l = arr_l_btn = arr_r = arr_r_btn = NULL;
    memset(b_node, 0, sizeof b_node); memset(b_btn, 0, sizeof b_btn); memset(sep, 0, sizeof sep); memset(sep_btn, 0, sizeof sep_btn);
    memset(b_sized, 0, sizeof b_sized); memset(b_cell_ok, 0, sizeof b_cell_ok);
    d_shade = d_shade_btn = d_frame = d_frame_btn = NULL;
    memset(d_line, 0, sizeof d_line); memset(d_line_btn, 0, sizeof d_line_btn); memset(d_b, 0, sizeof d_b); memset(d_b_btn, 0, sizeof d_b_btn);
    memset(i_row, 0, sizeof i_row); memset(i_row_btn, 0, sizeof i_row_btn); memset(i_line, 0, sizeof i_line); memset(i_line_btn, 0, sizeof i_line_btn);
    memset(l_row, 0, sizeof l_row); memset(l_row_btn, 0, sizeof l_row_btn); memset(l_mark, 0, sizeof l_mark); memset(l_mark_btn, 0, sizeof l_mark_btn);
    memset(l_spin, 0, sizeof l_spin); memset(l_spin_btn, 0, sizeof l_spin_btn); memset(l_name, 0, sizeof l_name); memset(l_name_btn, 0, sizeof l_name_btn);
    memset(l_line, 0, sizeof l_line); memset(l_line_btn, 0, sizeof l_line_btn); memset(l_catch, 0, sizeof l_catch); memset(l_catch_btn, 0, sizeof l_catch_btn);
    memset(l_bin, 0, sizeof l_bin); memset(l_bin_btn, 0, sizeof l_bin_btn);
    memset(ps_img, 0, sizeof ps_img);
    ps_base_ok = ps_active_now = ps_spinning = ps_seconds = 0;
}
