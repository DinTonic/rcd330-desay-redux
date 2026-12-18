/*
 * The Phones screen's model (docs/phones-screen.md): wcpd's ui-state and stored phone list read, and what each view of
 * the screen shows and does, as plain data. No Kanzi, no threads and no state of its own: what the screen remembers
 * is a struct ps_local its caller keeps, and the clock is an argument. So tests/c/run.sh builds and runs it natively,
 * and phones_screen.c only draws a struct ps_model and turns taps on its buttons into the targets below.
 *
 * wcp_appconnect.c includes ps_model.c (a unity build) with PS_API defined as static first: nothing here is exported
 * from the preload library, where a name such as parse_ui could otherwise stand in for one of appconnect's own.
 */
#ifndef PS_MODEL_H
#define PS_MODEL_H
#include <stddef.h>

#ifndef PS_API
#define PS_API
#endif

#define MAX_PHONES 8      /* wcpd keeps as many (src/wcp/src/phones.rs) */
#define PS_TILES 5        /* tiles on a page, as the radio's presets */
#define PS_LINES 12       /* an Info page's lines, once wrapped: 8 in English, more in longer languages, smaller */
#define PS_DLG_LINES 5    /* a dialog's lines: toptip's templates have at most 5 (with two buttons) */
#define PS_LIST_ROWS 5    /* phones on a page of Settings' phone list */
#define PS_START_SLOW 90  /* s: a start-up longer than this is taken as stuck */
#define PS_PENDING_SECS 60 /* s: a phone tapped here spins at most this long without news from wcpd */
#define PS_TEXT 160       /* a line on the screen, in bytes */
#define PS_LABEL 64       /* a button's or a row's label */
#define PS_PARA 512       /* a text before it is wrapped into lines */

/* ---- ui-state (src/wcp/fixtures/README.md), and wcpd's stored list ---- */

enum { KIND_NONE, KIND_CP, KIND_AA };
struct phone { char addr[18]; int active; int kind; char name[72]; }; /* kind: KIND_NONE, KIND_CP, KIND_AA */
struct ui {
    int valid;
    int version; /* v=, 0 before version 1 */
    char state[16], name[72], last[72];
    int n; struct phone p[MAX_PHONES];
    /* for the Phones screen (wcpd's phones::ui_extra): the name phones see, the pairing window's end (CLOCK_MONOTONIC
     * seconds), the phone pairing in it (its code, its name) and whether it is paired, the chosen phone that did not
     * connect and why, and whether the car keeps quiet after Disconnect */
    char btname[72], pairing[18], pairing_code[8], pairing_name[72], paired[18], failed[18], failed_why[16];
    char held[18]; /* the phone the car waits for (held=): only it is tried and let in; its tile keeps the spinner */
    char confirm[18]; /* the phone whose session waits on a question on its own screen (confirm=): an iPhone asking
                       * "Use CarPlay?" after pairing, or a locked one */
    long visible; int quiet;
    int starting; /* no ui-state yet, but wcp-init is bringing the dongle up: the phones are wcpd's stored list */
    int bt_starting; /* ui-state's starting=1: wcpd runs, its Bluetooth not up yet */
    char stage[16];  /* wcp-init's step (STAGE), while starting; "standby" while the radio is off */
};

/* A field copied, cut to the buffer. copy_name cuts a longer name before the character it would split, so Kanzi
 * never gets half a UTF-8 character. */
PS_API void copy_field(char *dst, size_t n, const char *src);
PS_API void copy_name(char *dst, size_t n, const char *src);
/* ui-state's text: any line order, unknown keys ignored, files from before version 1 (no v=) too. */
PS_API void parse_ui(const char *text, struct ui *u);
/* wcpd's stored list (addr<TAB>order<TAB>wifi<TAB>name[<TAB>kind], and a "stage=" line when the caller adds one) as
 * the ui of a start-up: the most recently used first, none in use. */
PS_API void parse_registry(const char *text, struct ui *u);

/* ---- the screen ---- */

/* views: Phones, Pair, Settings (the cog: Paired phones and the three help topics), a help topic, Paired phones */
enum { PS_PHONES, PS_PAIR, PS_SETTINGS, PS_TOPIC, PS_DEVICES };
enum { D_NONE, D_SWITCH, D_FORGET, D_FAILED, D_NOPHONE };  /* dialogs */
enum { TILE_PHONE, TILE_PLUS, TILE_STEP1, TILE_STEP2, TILE_STEP3 };
enum { B_DISC, B_ADD, B_SETTINGS, B_BACK, B_COUNT }; /* the bar's buttons */
/* their icons: App-Connect's own Close-Connection (Disconnect), ours (Add phone, Cancel, Back), the radio's cog */
enum { IC_DISC, IC_ADD, IC_SETTINGS, IC_CANCEL, IC_BACK };
/* Settings' rows, in order: the phone list, then the three help topics (a topic's index is its row's less one). */
enum { R_DEVICES, R_PAIRING, R_TROUBLE, R_ABOUT, R_COUNT };
/* What a tap hit: a tile (its mark and spinner count as the tile), the bin at the end of a phone list row (index: the
 * row on the page), an arrow (the tiles' pages, or the phone list's), a bar button (index: B_*), a dialog button, the
 * shade behind a dialog, a Settings row (index: R_*). */
enum { T_NONE, T_TILE, T_BIN, T_ARR_L, T_ARR_R, T_BAR, T_DLG0, T_DLG1, T_SHADE, T_ROW };
/* What to do: a request to wcpd on ui.sock (ps_cmd_verb), or C_OPEN, back to the session's own screen. */
enum { C_NONE, C_SELECT, C_PAIR, C_PAIR_STOP, C_DISCONNECT, C_FORGET, C_OPEN };

/* What the screen remembers between two events. Zeroed, it is the Phones view. */
struct ps_local {
    int view, topic, page, list_page, pair_armed, dlg; /* topic: 0-2 (R_PAIRING less one, ...) */
    char dlg_addr[18], failed_seen[48], pending[18]; /* the dialog's phone; the failure shown; the phone tapped here */
    long pending_at, start_seen;                     /* when it was tapped; when the start-up's step was first shown */
    char start_step[20];                             /* that step (wcp-init's stage, or "wcpd"): a new one counts anew */
    char order[MAX_PHONES][18]; int order_n;         /* the tiles' order, kept while the screen is open */
    char tile_addr[PS_TILES][18];                    /* each tile's phone as built last ("" for Pair new phone) */
    char row_addr[PS_LIST_ROWS][18];                 /* each phone list row's phone as built last */
    char versions[2][64];                            /* About: 330 Air's and desay-aa's, read by the caller */
    /* About: the access point's name and password, and the radio's address on it, read by the caller each time About
     * opens (ap.secret is made anew after a phone is forgotten); "" when unknown. Never logged. */
    char ssid[40], psk[72], ip[48];
};

/* ---- texts ----
 * Every text the screen shows is made here, in English, each under a key. Its translation is desay-aa's sheet's row
 * lit:wcp:<key> (i18n/strings.csv), which desay-aa's libUIPublic.so gives for the radio's language
 * (aa_lang_wcp_text, looked up by phones_screen.c); without one, or with one whose printf conversions differ from the
 * English, the English. OK, Cancel and Disconnect are App-Connect's own phrases (GetVWString), as on its own screens.
 * Translations run longer than the English (German and Hungarian by a third), so texts are laid out at run time from
 * their measured widths: wrapped where the box has room for more lines, else made smaller down to a floor, and only
 * then cut with an ellipsis. Nothing is broken into lines by hand. */
struct ps_env {
    /* the text of lit:wcp:<key> in the radio's language, NULL for the English (en: the English, for a caller with no
     * table of its own, such as the tests) */
    const char *(*text)(const char *key, const char *en);
    const char *(*phrase)(int id);        /* one of App-Connect's phrases; NULL or "": the English */
    float (*width)(const char *s);        /* s's width in screen px at the bar label's size (k 1); 0: not known now */
};
/* Where texts and widths come from (phones_screen.c); NULL, or a member NULL: English, and widths estimated. */
PS_API void ps_set_env(const struct ps_env *e);
/* The text for `key`: its translation where there is a usable one, else `en`. */
PS_API const char *ps_text_of(const char *key, const char *en);
/* s's width in screen px at k times the bar label's size: measured, or estimated from its characters. */
PS_API float ps_width(const char *s, float k);
/* `s` broken into lines no wider than max_px at scale k: at spaces, between CJK characters, and inside a word only
 * when the word alone is too wide. At most `max` lines go to out; the number needed is returned (more than max: the
 * text did not fit). */
PS_API int ps_wrap(const char *s, float k, float max_px, char (*out)[PS_TEXT], int max);
/* `s` in at most max_lines lines no wider than max_px, at the largest scale from k0 down to kmin at which it fits
 * (in 4 % steps); where it does not fit even at kmin, the last line ends in an ellipsis. The lines go to out (as many
 * as returned, at least 1), the scale to *k. */
PS_API int ps_fit(const char *s, float k0, float kmin, float max_px, int max_lines, char (*out)[PS_TEXT], float *k);

/* A line of text: k times the bar label's size, its middle at screen (x, y), starting there (align -1), centred on it
 * (0) or ending there (1), at most max_px wide (fitted so here; the renderer still cuts anything wider with "..."). */
struct ps_text { int on; char s[PS_TEXT]; float k, x, y, max_px; int align; };
/* A tile, its middle at screen column x: its image (TILE_*), the larger selected look, its mark (KIND_*) or the
 * spinner in its place, its number (a Pair step). Its label: a phone's name as it is (cut by the renderer), or a text
 * of ours fitted to the tile at scale k (0: the tile's own), on one line or, where it is long, two (label2). */
struct ps_tile { int on, img, sel, mark, spin; float x, k; char label[96], label2[96], num[4], addr[18]; };
/* A bar button: shown, its icon (IC_*), label (fitted to its slot at scale k) and middle; dim: shown disabled
 * (Disconnect with no phone in use), its taps ignored. */
struct ps_button { int on, icon, dim; char label[PS_LABEL]; float k, x; };
/* A row of Settings' phone list, as the radio's Bluetooth device list draws one: the name; its technology's mark
 * (kind), lit for the phone in use (active) as the stock list lights a connected phone's profile icons, or the spinner
 * in its place while that phone connects or the car waits for it; and the bin at the row's end (none while the
 * adapter starts: wcpd is not there to forget it). One line, as the stock list's. */
struct ps_row { int on, active, spin, kind, bin; char name[96], addr[18]; };
struct ps_model {
    int view, starting, slow;
    int big_spin;     /* the start-up's progress circle */
    int status_spin;  /* the spinner beside the status line */
    int arrows;       /* more than a page of phones */
    int line, sep[2]; /* App-Connect's own line after the bar's first slot; ours after the second, before Settings */
    int rows;         /* Settings' list (row[]) */
    int list_more;    /* the phone list has more than a page: its arrows */
    int tick_s;       /* drawn again every second: the pairing countdown, a slow start-up */
    /* the heading, the line under it and the status line, each on one or two lines; an Info page's title and lines */
    struct ps_text title, sub[2], status[2], info[PS_LINES + 1];
    char row[R_COUNT][PS_LABEL]; float row_k[R_COUNT]; /* Settings' rows, each fitted at its scale */
    struct ps_tile tile[PS_TILES];
    struct ps_row list[PS_LIST_ROWS];
    struct ps_button bar[B_COUNT];
    /* The dialog: its lines at scale k (1.2 unless they had to be made smaller), and its buttons (b0 "" for none),
     * each with its App-Connect phrase (b0_vw, b1_vw; 0: one of ours). tip: the lines suit the radio's system tip,
     * which draws them at its own size (toptip's lines taken as wide as ours at 1.2), in one of its templates. */
    struct { int kind, n, tip; float k; char line[PS_DLG_LINES][PS_TEXT]; char b0[PS_LABEL], b1[PS_LABEL]; int b0_vw, b1_vw; } dlg;
};
struct ps_cmd { int verb; char addr[18]; };

/* ---- the dialog as the radio's system tip ----
 * App-Connect's own dialogs are system tips, which the radio's toptip app draws over every app and over the status bar
 * (docs/phones-screen.md). phones_screen.c shows the model's dialog as one when it can; this is what the tip holds.
 * The tip property picks toptip's row in its property table (g_TipPropTab: priority, time-out, what closes the tip).
 * Every dialog of ours, questions too, has App-Connect's notice's, 73 (PO_CONFIRM_INCOMPATIBLE_DEVICE): a touch beside
 * the tip or a hard key closes it, and toptip reports that (event 2), which a question takes as Cancel. App-Connect's
 * question's, 77 (PO_CONFIRM_NEW_APPLE_DEVICE), is the same row except that only the tip's buttons close it: a Switch
 * question left up when App-Connect was killed stayed over every app, and its buttons did nothing, as only the tip's
 * owner hides it after a button (emulator, 2026-12-13). The tip looks the same with either: its look is the template. */
#define PS_TIP_PROP 73
/* Button labels from App-Connect's phrase book (GetVWString), so that they follow the radio's language: */
#define PS_VW_OK 1493     /* "OK", on its notice */
#define PS_VW_CANCEL 1500 /* "Cancel", on its question */
#define PS_VW_DISCONNECT 823 /* "Disconnect", its Close-Connection button's (UpdateButtonLanguage) */
/* A button: its phrase (0: one of ours), its label in the radio's language, and the target ps_tap takes for it. */
struct ps_tip_button { int vw; const char *label; int target; };
struct ps_tip {
    int prop, type;            /* PS_TIP_PROP, and toptip's template for n lines and nb buttons (ps_tip_type) */
    int n, nb;
    const char *line[PS_DLG_LINES]; /* the model's lines (pointers into it) */
    struct ps_tip_button b[2]; /* in the tip's order: the button id toptip reports is the index */
    int closed;                /* the target when toptip closes the tip itself (a touch beside it, a hard key) */
};
/* toptip's template for that many lines and buttons (its PopDlg<n>Txt<m>Btn), or -1 when it has none. */
PS_API int ps_tip_type(int lines, int buttons);
/* The model's dialog as a tip; 0 when there is none, no template fits it, or its lines had to be made smaller than a
 * tip draws them (then the renderer draws our own dialog). */
PS_API int ps_tip_of(const struct ps_model *m, struct ps_tip *t);

/* A hard key, as toptip reports it to every tip client (SVPTipClient::OnHKEvent: the radio's key code, VKEY_*, and its
 * state): 1 when it closes a tip of ours, as Cancel. These are the keys toptip itself closes a tip for when the tip's
 * property says a hard key does (TopTipMgr::IsHKAvailable): any key let go after a short press (state 4), except OK
 * (VKEY_OK, 0x316) and the tune knob (VKNOB_TUNE, 0x3F1), which toptip keeps for one tip of its own (property 164). */
#define PS_HK_SHORT 4       /* the state of a key let go after a short press */
#define PS_VKEY_OK 0x316
#define PS_VKNOB_TUNE 0x3F1
PS_API int ps_tip_hk_closes(unsigned key, long state);

/* Our tips' handles. toptip reports every tip's events to every process's tip client, so a tip's handle tells ours
 * from App-Connect's own. A handle stays ours while its tip shows, and once it is hidden, until toptip's closing event
 * for it (PS_TIP_EV_CLOSED) or PS_TIP_FORGET_S, whichever comes first: kept for ever, a handle number toptip gives to
 * one of App-Connect's own tips later would have its events taken as ours and never reach App-Connect. */
enum { PS_TIP_EV_BUTTON = 0, PS_TIP_EV_SHOWN = 1, PS_TIP_EV_CLOSED = 2 }; /* toptip's event types (SVPTIP::EVENT_TYPE) */
#define PS_TIP_MINE 16      /* more than ever show or wait at once */
#define PS_TIP_FORGET_S 10  /* s after it was hidden */
struct ps_tip_mine {
    int n;
    struct { int id, hidden, closed; long hidden_s; } h[PS_TIP_MINE]; /* closed: toptip's closing event has come */
};
/* A tip of ours shown with handle `id`. */
PS_API void ps_mine_shown(struct ps_tip_mine *m, int id);
/* Our tip `id` hidden, by us or by toptip (its closing event taken): forgotten now if that event has come. */
PS_API void ps_mine_hidden(struct ps_tip_mine *m, int id, long now_s);
/* toptip's event `type` for tip `id`: 1 when the tip is ours. A closing event forgets a hidden tip at once. */
PS_API int ps_mine_event(struct ps_tip_mine *m, int id, int type, long now_s);

/* The tiles' order made again: the phone in use first, then the most recent; the first page. When the screen opens. */
PS_API void ps_reorder(const struct ui *u, struct ps_local *l);
/* The screen for ui-state `u` at now_s (CLOCK_MONOTONIC seconds): `m` filled, `l` moved on (a failure seen, the
 * pairing window over, a newly paired phone in use). 1 when `cmd` holds a request to send. */
PS_API int ps_build(const struct ui *u, struct ps_local *l, long now_s, struct ps_model *m, struct ps_cmd *cmd);
/* A tap on `target` (its `index`): `l` changed, and `cmd` what to send or do. 1 when the screen is to be drawn again. */
PS_API int ps_tap(const struct ui *u, struct ps_local *l, int target, int index, long now_s, struct ps_cmd *cmd);
/* ui.sock's word for a command; NULL for C_NONE and C_OPEN. */
PS_API const char *ps_cmd_verb(int verb);
/* The spinner's step (of PS_SPIN_STEPS) at now_ms: clockwise, a turn every PS_SPIN_TURN_MS, as the stock clip. Any
 * clock in ms that wraps at a multiple of the turn will do (phones_screen.c: the last 1000 s, in 32 bits). */
#define PS_SPIN_STEPS 120
#define PS_SPIN_TURN_MS 2000
PS_API int ps_spin_step(long now_ms);

#endif
