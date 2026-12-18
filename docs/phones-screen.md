# The Phones screen (desay-aa)

With the dongle on the USB port, App-Connect's single-device page is replaced by a screen for every phone the car
knows. App-Connect's own page shows the dongle as a USB device: a name and the CarPlay, Android Auto or MirrorLink
buttons, none of which work for a phone on the dongle. Code: `src/libwcp-appconnect/ps_model.c` decides what each
view shows and does (its texts, and the requests a tap makes) with no Kanzi in it, and `phones_screen.c` draws that;
both are included by `wcp_appconnect.c`. Images: `tools/phones_art.py`. `WCP_UI_SCREEN=0` turns it off, and the
Phones button and pop-up come back. So does a Kanzi or app-framework function the library cannot find (it looks them
up once, as it checks App-Connect's own addresses): then only the phone's name is changed.

## What it shows

- **Phones:**
  - one tile per phone, in the style of the radio's preset tiles, 5 to a page, with the radio's arrows for more;
  - under each tile, its reflection on the floor, as under the radio's presets (`wcp-refl-*.png`). It is drawn as
    light added to the floor: App-Connect's floor is twice as bright as the radio's, so a see-through copy would
    barely show;
  - the larger tile of the phone in use pushes its neighbours aside rather than overlapping them, as the radio's
    playing preset does, so two reflections never overlap;
  - the phone in use first, then the most recent; the order stays put while the screen is open;
  - top right on each tile, its CarPlay or Android Auto mark, or a spinner while it connects or while the car waits
    for it (`held=`: then its name is the title, with "Waiting for the phone to connect… Tap another phone to
    switch");
  - the phone in use in the playing preset's style, its name and "Apple CarPlay · Connected" above; while it waits on
    a question on its own screen (`confirm=`: an iPhone asking "Use CarPlay?" after pairing), "Check your iPhone and
    allow CarPlay" instead;
  - with no phone in use and none awaited, no title at all: "Disconnected" or "Choose a phone" over the tiles said
    nothing the tiles did not;
  - with no phone, one tile: "Pair new phone";
  - while the dongle comes up, the progress circle and one line in
    the middle of the page, no title and no tiles, with Settings only in the bar. The line follows wcp-init's step
    (`/tmp/run/wcp/stage`): the adapter found, Bluetooth, the Wi-Fi network, then "Almost ready" while `wcpd` runs
    but its Bluetooth is not up (`starting=1` in `ui-state`). After 90 s on one step the circle goes and the line
    says to unplug the adapter and plug it back in. Each new step counts anew, and the radio's standby (`power` is
    `off`: the line says Wireless starts when the radio is on) does not count at all, as the count once
    ran through a whole standby and met the driver at the radio's next start. It shows from the moment the dongle is on the USB port
    (the library reads its USB ID, the driver disk's first), not once App-Connect has made it its device, and only
    while wcp-init's own run is alive (its pid in `/tmp/run/wcp/init.pid`): in the stock fallback App-Connect keeps
    its own page. Before this, App-Connect's own page showed for 10 to 25 s after the dongle went in (car,
    2026-12-12).
- **The spinner** (on a tile, beside a status line, and the start-up's progress circle) is the radio's own: the
  stock apps' `Mat_BT_Loading_An` (Bluetooth, the media player, the radio, the pop-ups), turned as their
  `AC_POPWaiting` clip turns it (clockwise, a turn every 2 s, smoothly: about 30 steps a second while one shows,
  and one step in the UI thread's queue at a time; with no spinner, once a second while the countdown or the
  start-up's advice needs it, else not at all). The
  library reads it out of the radio's Bluetooth app at run time, so nothing of the firmware's is in the payload, and
  recolours it to the radio's accent colour (the coding's amber, red or blue, or a theme): the stock kzbs carry it
  in amber, blue and red, the same shape each time. The accent comes from the app framework
  (`SVPAppFw_GUI_View::OnUpdateAmbientColour`, which App-Connect's view calls through the PLT before it tints its own
  UI), or from `SVP_GetAmbientColour` until then; a new accent makes a new texture at once. It is 54 px as in the
  stock apps, 44 px on a tile (the mark's size) and 40 px beside a line. Without the stock image, `wcp-spin-l.png` is
  recoloured the same way.
- **Tapping a phone:**
  - the phone in use: its CarPlay or Android Auto screen
    (`CAppconnectDataMgr::SetCurrentDlgToCurTechnology`, 0x36734);
  - another phone while one is in use: "Switch to …?" first;
  - otherwise: `select <addr>`.
- **Bottom bar**: Disconnect first, where App-Connect's wired screen has its own
  Close-Connection button, dimmed (disabled) while no phone is in use so that nothing moves under a finger; then Add
  phone; and Settings with the radio's cog at the right end, with no line before it (the radio has none before its
  Setup). With no phone paired (the tile pairs) or while the
  adapter starts, Settings alone. App-Connect's own Info and Close-Connection buttons are hidden; Close-Connection
  would cut the port's power, and the dongle with it. Earlier, the bar was Info, Add phone, Forget and Disconnect
  at the right.
- **Settings** (the cog): a list in the radio's style, as Info was: Paired phones, then the three help topics
  (Pairing a phone, Troubleshooting, About). Back returns to Phones.
- **Paired phones** (Settings' first row): the radio's own Bluetooth device list copied (Phone › Setup › Bluetooth ›
  Paired devices, `BTPairedDeviceDlg`; measured on its screens in the emulator with stubbed phones, 2026-12-14):
  - a 750 × 60 grey bar per phone every 68 px, black between (`Mat_Setting-bar`), five from y 58 (the stock page has
    no status bar or bottom bar and fits six from y 80); the arrows for a second page in the bar (the stock list
    scrolls by dragging);
  - the name in black at x 48, about 1.6 times a bar label, cut with "…" before the divider (the library sets the
    label's colour with `SkObjectNodePrivate::SetTextColor`);
  - where the stock list has its profile icons (lit in the accent colour for the connected phone), one mark: the
    phone's CarPlay or Android Auto mark, dark grey, in the accent colour for the phone in use, and the spinner in
    its place while it connects or the car waits for it; none for a phone that never connected;
  - the divider (`Mat_BT_Set_line`) and the bin (`Mat_BT_Set_Del`, dark on the grey bar, white with a halo when
    pressed), which asks "Forget …?", then `forget <addr>`. The space from the divider to the bar's end takes the tap
    too (the bin's glyph is 21 × 26 px). No bins while the adapter starts (`wcpd` is not there to forget);
  - in the tiles' order, the phone in use first. One line per row, as the stock list's. Forget left the Phones
    screen for this list (earlier: a Forget button and a bin under each tile).
- **The radio's own images,** read out of its apps at run time as the spinner is (nothing of the firmware's is in
  the payload; `phones_screen.c` `ps_stock_textures`): the Bluetooth list's bar, divider and bin; the radio's Setup
  cog (`Mat_Radio_Setup-N/-P`, `VW_MP2017_RADIO.kzb`) for Settings; App-Connect's own Close-Connection icon
  (`Mat_AppConnect_Close_Connection-N/-P/-D`, set on its layer's placeholder, so not in the prefab our buttons are
  made from) and its phrase (`GetVWString(823)`, "Disconnect", "Trennen" in German) for Disconnect. A group that
  cannot be read is drawn with ours instead (`tools/phones_art.py`: a gear, the crossed plug, our rows and bin, and
  white names), and the log says which.
- **Pair:**
  - three numbered step tiles;
  - the status line follows the pairing: waiting (with the window's time left), the phone and its code, paired, then
    starting;
  - once the new phone is in use, back to Phones;
  - when the window ends with no phone paired in it, "No phone paired": also when `wcpd` has already taken
    `visible=` away because a dialog was open over the Pair screen as the window ended (it showed 0:00 and kept
    spinning before). A phone that paired but has not started by the time `wcpd` stops showing it (5 minutes): back
    to Phones, as it is in the list;
  - Cancel sends `pair-stop`.
- **Dialogs:** "Switch to …?", "Forget …?", a chosen phone that did not connect, and "No phone paired". A chosen
  iPhone that did not answer gets "On it, open Settings › Bluetooth and tap RCD330 AIR": some iPhones never answer the
  car's Bluetooth call and connect only when they call the car themselves (car, 2026-12-12).
  - They are the radio's system tips, as App-Connect's own dialogs are ("Connecting through …", "Could not connect",
    the new Apple device question): the toptip app draws them over every app and over the status bar. Drawn in
    App-Connect's scene before, ours had to start under the status bar (car, 2026-12-12: "the dialog doesn't overlay
    the top bar, like other App Connect dialogs do").
  - The library sends them with `libtip.so`'s `SVPTipClient::ShowTipDlg`, the same attribute App-Connect builds
    (below), and takes their events from `SVPTipClient::OnTipDlgEvent`, filled by symbol into the client's vtable:
    events for its own tips go to the screen's UI thread and no further; App-Connect's go to its listeners as stock.
  - Every dialog, questions (Switch, Forget) too, has App-Connect's notice's property (73,
    `PO_CONFIRM_INCOMPATIBLE_DEVICE`): a touch beside the tip or a hard key closes it, as Cancel on a question and as
    OK on a notice. Questions had App-Connect's question's (77, `PO_CONFIRM_NEW_APPLE_DEVICE`), which only the tip's
    buttons close; in toptip's table the two rows differ in nothing else, and the tips look the same (the emulator's
    screenshots of the Switch tip with either were identical, 2026-12-13). OK and Cancel are App-Connect's own phrases
    (`GetVWString` 1493 and 1500), so they follow the radio's language; the lines, Switch and Forget are ours,
    translated as every text of the screen is ([Texts and languages](#texts-and-languages)).
  - A dialog's lines are its first line (the question, or what happened) and its text, wrapped at run time at 590 px
    (1.2 times the bar label): toptip cuts a line with its own "…" at about 620 px, which in the emulator lost the last
    word of most translated lines when they were wrapped at 630 px. Up to 4 lines with one button and 5 with two (toptip's templates). Text that needs more is made
    smaller, down to 0.9, and is then drawn as our own dialog, which can show it smaller; toptip draws at its own size.
  - After a button the tip is hidden by the library (toptip leaves it up, as for App-Connect's). It is hidden too when
    the screen goes, when App-Connect's main screen goes (CarPlay's video, for one: the dialog shows again with the
    screen), and when the dialog's reason goes: its phone forgotten, the phone "Switch to" asks for in use by then, the
    phone that did not answer connected after all.
  - A tip must not outlive its owner: toptip draws it over every app, and only its owner hides it after a button. In
    the emulator (2026-12-13), with property 77: App-Connect left for Media (`app-run 151 hk_start_app`, what the
    MEDIA key does) kept its main screen, so the Switch tip stayed over Media; App-Connect killed (`kill -9`) left the
    tip over everything, its buttons doing nothing, and appmgr did not start App-Connect again there. So:
    - a hard key while one of ours shows hides it as Cancel. toptip reports hard keys to every tip client
      (`SVPTipClient::OnHKEvent`, exported by `libtip.so` next to `OnTipDlgEvent`; the library fills it by symbol the
      same way and passes every key on). The keys are the ones toptip itself closes a tip for (`IsHKAvailable`): any
      key let go after a short press (state 4) but OK and the tune knob. Untested: the emulator cannot send hard keys to
      apps (`devicemgr` writes them to uinput, which the emulator's shim sends nowhere). The property (73) makes
      toptip close it on such a key by itself too;
    - a tip left by a killed App-Connect closes with a touch beside it or a hard key (property 73; neither can be
      tried in the emulator, where it stayed until App-Connect was started again);
    - while one of ours shows, its handle is in `/tmp/run/wcp/appconnect-tip`. App-Connect started again (appmgr does
      after a crash on the car) hides that tip as soon as its UI runs: toptip's `HideTipDlg` takes a handle from any
      client. Tried in the emulator: `tip 0x…, left up by App-Connect's last run, hidden`, half a second after the
      UI's first event.
  - Our own dialog, in App-Connect's style under the status bar, is drawn instead when a `libtip` or framework
    function is missing, the tip service (`svp.svc.appfw.tipdlg`) is not running (asked again after 30 s), or with
    `WCP_UI_TIPS=0` in App-Connect's environment (`wcp-init` does not pass it yet). When `ShowTipDlg` fails, or toptip
    does not report a tip up within 4 s, our own dialogs are drawn for 5 minutes and then tips are tried again (before,
    one slow answer turned tips off until App-Connect started again). A dialog drawn as our own stays so until it
    closes. The log says which: `dialog N as a system tip 0x…`, `dialog N as our own`, `tips: … our own dialogs for
    300 s, then tips again`, and `tips: trying system tips again`.
- **Pressing:** the tiles, the phone list's bins, arrows, Settings rows and our own dialog's buttons show their pressed image alone, as the
  radio's preset tiles do; the phone in use's tile too (`wcp-tile-S-P.png`). They are all made from the bar's
  Close-Connection prefab, whose state manager (`Btn_MediaBtn_StateManagers`) also lights the label cell's glow on a
  press (`CellX3Text_Node/FlowLayout_Cell`: `Mat_Left`, `Mat_Middle`, `Mat_Right`), sized for a bar label: on a tile
  it was a stray white bar around the name (car, 2026-12-12: "odd response textures"). The library hides the glow's
  three pieces on these nodes once (the state manager sets only the cell's own `Visible`). The bar's buttons keep the
  glow, as App-Connect's Info button has it, with each label's block as wide as its text so that the glow hugs it.

### The tip, as App-Connect sends it

`AppconncetPopUpMgr::OnPOAPPCONNECTIncompatibleDeviceTipShow` (0x39d70) and libtip's serialiser
(`SF::Serializer<SVPTIP::TIP_DLG_ATTRIBUTE>::serializeContents`):

| Type | Bytes | Fields |
|---|---|---|
| `TIP_DLG_ATTRIBUTE` | 44 | property id; template (`TIP_DLG_TYPE`); title (`std::string`, empty); lines (`std::vector<CONTENT_STATUS>`); buttons (`std::vector<BTN_STATUS>`); a button id (3, as its constructor leaves it); background (`TIP_DLG_BG`, 1 in every App-Connect tip) |
| `CONTENT_STATUS` | 20 | text (`std::string`); a `POSITION` (four ints, -1: the template's own) |
| `BTN_STATUS` | 32 | id (`BTN_ID`, reported back with a press); label; 1; 1; a `POSITION` (-1s) |

- The property id picks toptip's row (`GetTipProperty`, `g_TipPropTab`, 185 rows of twelve ints): priority (first),
  timeout, whether a touch beside the tip (`TipDlgTouchHandle`, ninth int) or a hard key (`TipDlgHKHandle`, tenth)
  closes it. Rows 73 and 77 are `15 1 0 0 0 0 0 0 t h 0 1`, with t and h 1 for 73 and 0 for 77.
- The template is toptip's `PopDlg<n>Txt<m>Btn`, in its `DlgTypeTab` order: 1 to 3 lines with 0 to 3 buttons are
  (lines − 1) × 4 + buttons, 4 lines with 1 to 3 buttons 12 to 14, 5 lines with 2 or 3 buttons 15 and 16
  (`ps_tip_type`). Ours: 9 (3 lines, OK), 10 (3, two buttons), 13 (4, two).
- `ShowTipDlg` returns the tip's handle (priority << 24, property << 16, a counter), -1 when it cannot. Events come
  back as `OnTipDlgEvent(handle, type, parameter)`: 1 up (`ET_SHOW`), 0 a button (`ET_BTN_CLICK`, the parameter is its
  id), 2 gone (`ET_HIDE`: closed by toptip, or hidden by its owner; in the emulator about 1.7 s after `HideTipDlg`).
  Every process's tip client gets every event (toptip publishes them over RCF); each listener compares the handle
  with its own.
  - The library keeps a handle as its own while the tip shows, and once hidden until its `ET_HIDE` or 10 s, whichever
    comes first (`ps_mine_*`): kept for ever, a number toptip gave one of App-Connect's own tips later would have had
    its events taken by the library and never reach App-Connect. The counter starts again when toptip does.
  - `ShowTipDlg` is a call into toptip that waits for its answer, on App-Connect's UI thread. With toptip stopped for
    4 minutes (emulator, `kill -STOP`), App-Connect's UI waited; after `kill -CONT` toptip drew the tip, but the call
    had still not returned 4 minutes later, and App-Connect had to be killed. App-Connect's own tips are sent the same
    way. Not changed.
- **Help topics** (Settings): three pages of our own: Pairing a phone, Troubleshooting, About (both projects'
  versions, the Bluetooth name, the number of phones, and the access point's network name, its password and the
  radio's address on it, for SSH from a laptop). About reads `WCP_SSID`, `WCP_PSK` and `WCP_IP` from
  `/tmp/run/wcp/ap.env` (what `wcp-init` brought the access point up with, written for `wcpd` at each bring-up; "-"
  before the first) each time it opens or shows again, as a Forget makes a new name and password at the next bring-up;
  they are shown, never logged, and the library's own copies of the password (About's facts, the width cache that
  measured its lines, About's labels) are cleared when About closes or the screen goes. They used to reach a card in
  `wifi.txt` only. `wcpd` lets a
  new phone pair only while the pairing window is open (Add phone, or Pair new phone while it knows none), so
  Pairing starts there, then the phone's Settings › General › CarPlay (Bluetooth on Android); Troubleshooting says
  that a phone that can no longer connect is paired again by forgetting RCD330 AIR on it, then Add phone here.

## Texts and languages

Every text the screen shows is made in `ps_model.c`, in English, under a key (`T("key", "English")`). Its translation
is row `lit:wcp:<key>` of desay-aa's sheet (`i18n/strings.csv`, group "App-Connect: Phones screen (ours)"), which
desay-aa's `libUIPublic.so` (App-Connect's phrase book in that image) gives through `aa_lang_wcp_text(key)`:

- The library looks the function up once, `dlsym(RTLD_DEFAULT, "aa_lang_wcp_text")` (`phones_screen.c`
  `ps_wcp_text`). Without it (330 Air alone), or when it answers NULL (English, the language state "off", a key or
  language without a text), the English.
- A translation is used only when its printf conversions are the English's, in the same order, flags, width and
  precision included (`ps_text_of`): `%ld:%02ld`, `%.3s %.3s`. One that differs, or brings in `%n`, `*` or a float,
  is ignored for the English.
- The function reads the language state as a phrase lookup does, and the model asks for every text each time the
  screen is drawn: every App-Connect event draws it, its page coming back from Settings too. So a language chosen in
  Settings shows when App-Connect is opened again.
- OK, Cancel and Disconnect are App-Connect's own phrases (`GetVWString` 1493, 1500 and 823), as on its own screens.
  Names stay as they are: the phones', the car's Bluetooth name, Apple CarPlay, Android Auto, iPhone, 330 Air.

Translations run longer than the English, German and Hungarian by a third. So nothing is broken into lines by hand:
each text is laid out from its measured width (Kanzi's own measure of the label font, `SkStaticTextCtrlBase::
GetTextWidth`, kept per text; estimated from its characters until the measurer answers), and wrapped where its box
has room for more lines, else made smaller, and only then cut with an ellipsis (`ps_fit`). Lines break at spaces,
between two Chinese characters (never before closing punctuation), and inside a word only when the word alone is too
wide; a smaller size is tried before a word is cut.

| Text | Box | Lines | Smallest |
|---|---|---|---|
| Heading | 640 px at 1.75 times the bar label | 1 | 1.3 |
| Under the heading | 700 px at 0.95, the second line ends above the tiles | 2 | 0.78 |
| Start-up line, No phones paired | 700 px at 1.2 | 2 | 0.9 |
| Pair screen's status line | 600 px at 1.05, beside its spinner | 1 | 0.8 |
| Tile label (ours; phones' names as before) | the tile less 16 px, at 0.88 | 1, then 2 under the divider | 0.7, then 0.58 |
| Bar button | 112 px of its 125 px slot, the label cell scaled about its middle | 1 | 0.7 |
| Settings row, help page title | 680 px at 1.35, 730 px at 1.5 | 1 | 1.0, 1.1 |
| Help page | 740 px at 0.95 (headings 1.18 times that), rows 124 to 380 | up to 12 | 0.72 |
| Dialog | 590 px at 1.2 (toptip cuts at about 620) | 4 (one button), 5 (two) | 0.9 (our own dialog only) |

The radio's Kanzi apps take their font from `SVP_FONT_PATH` (`/svp/share/fonts`, set in `/svp/etc/env_setup.sh`),
which holds only `FZHT_GB18030-Regular.ttf` and `-Light.ttf`; the app framework loads it into shared memory for each
app (`SVPApplication::LoadMemoryFont`, libUIFrame-kanzi), and no kzb carries a font of its own. So the stock texts
desay-aa translates in App-Connect (its `lit:` rows), this screen's nodes, made from App-Connect's own prefab, and
toptip's tips all draw in that font. Both files have every character of the sheet's languages (checked in their cmap:
Ukrainian, Turkish, Czech, Polish, Hungarian's ő and ű, Romanian's ș and ț in both forms, German, the Nordic
languages, Chinese, and the screen's ›, … and ·).

The inventory desay-aa's sheet is made from (key, English, element, context, width budget) comes from the code: every
`T(` call is read by its generator, which refuses a key without context or an English that differs between two calls.

## What it reads and asks

`ui-state`, from `phones::ui_state` and `phones::ui_extra` in `wcpd`; its format is
`src/wcp/fixtures/README.md` (version 1: `v=1` first, the screen's lines before the phones). The library reads the
file whole (up to 16 KiB, and says once in its log if it is larger), its lines in any order, so files from before
version 1 read too, and copies names (at most 64 bytes) without splitting a UTF-8 character:

| Line | Meaning |
|---|---|
| `phone=addr\|active\|kind\|name` | each phone, most recent first |
| `state=`, `addr=`, `kind=`, `name=` | the phone in use, connecting or connected |
| `btname=` | the name phones see (`WCP_NAME`) |
| `visible=` | the end of the pairing window `pair` opened, in CLOCK_MONOTONIC seconds |
| `pairing=addr\|code\|name`, `paired=addr` | a phone pairing in the window, and once its pairing is stored |
| `failed=addr\|noanswer` or `\|nosetup` | the phone chosen on the screen did not connect in time (45 s; 30 s after pairing) |
| `quiet=1` | Disconnect was chosen |
| `starting=1` | `wcpd`'s Bluetooth is not up yet: no phone can connect |
| `held=addr` | the car waits for this phone: only it is tried and let in (a hold, below) |
| `confirm=addr` | the phone in use waits on a question on its own screen: an iPhone asking "Use CarPlay?" after pairing |

`ui.sock` requests: `select`, `pair`, `pair-stop`, `disconnect`, `forget`; and the desay-aa shim's `aa-session`
lease (`src/wcp/fixtures/README.md`). Every request is answered at once: `wcpd` never waits for a session to stop
before it replies.

## What `wcpd` does for it (`src/wcp/src/broker.rs`, run by `ui.rs`)

The decisions are a state machine with no I/O (`broker.rs`); `ui.rs` carries out what it decides once its lock is
released. Its tests replay what was seen in the car, a scenario per finding of a review of the broker, and a random walk
checked against its rules (`cargo test`).

- **A phone paired in the pairing window takes the car:** the session in use ends without a question.
- **New pairings only in the window** (or while no phone is known): numeric comparison, or Just Works, the dongle
  visible and bondable only then (`WCP_PAIR_AT_START=1`: also for 5 minutes after each start). Outside it, a device
  the car has not paired with is refused.
- **After `disconnect`:** no phone is tried or let in, over Bluetooth or as wireless Android Auto, until one is
  chosen. The quiet survives a restart of `wcpd` (`/tmp/run/wcp/broker`), and ends when the radio has been off for
  5 s (the key out, or the radio switched off; not an engine start's dip) or restarts.
- **A phone switched away from, or disconnected,** may stay on the access point, idle. An iPhone is left there
  (hostapd's deny list is not enforced by the dongle's driver, and an iPhone sent off rejoined 0.1 s later, car
  2026-12-12), as its session has been stopped. An Android phone is sent off (hostapd `DEAUTHENTICATE`):
  left on, Android Auto waits to resume its old session and the next nudge starts nothing (car 2026-12-13). `wcpd` leaves it out wherever stations are counted, and the
  shim's lease refuses it Android Auto, until it is chosen, let in again, or forgotten.
- **Holds** (`held=`): while one lasts, only its phone is tried and let in.
  - A phone chosen on the screen holds the car for up to 10 minutes, until its session starts or another choice,
    Disconnect or Forget.
  - A session that ends by itself (the radio's brief standby as the engine starts, the phone's CarPlay or Android
    Auto stopping, a dropped link), not by the screen, holds the car for its phone for 60 s; an Android phone is
    nudged again at once. With the radio off, the 60 s start when it is on again.
- **A switch or Disconnect ends the old session at once,** before the new hold or quiet is in force for anyone else:
  the hold is set first, then the old phone's links are closed (its Android Auto session through the lease).
- **Calling the phones:** each known phone once at start, then each at most every 30 s to 5 minutes, at least 2 s
  apart (a page blocks the car's own scanning for phones that call it); a chosen phone at once, its first page 10 s
  long. A phone that called the car after two unanswered pages is not paged until it answers one (the iPhone that
  never answered the car's call, car 2026-12-12).
- **An iPhone asking its user** (`confirm=`): after pairing, an iPhone asks "Use CarPlay?" before it
  requests CarPlay, and until then the screen only said "Connecting…" (car 2026-12-13: 5.4 s for the iPhone SE). The
  car sees it: the phone's wireless CarPlay update (iAP2 0x4E0D) comes and its CarPlay request (0x4300) does not. The
  iAP2 session reports the phone as asking 1 s after the update with no request (`session::ASK_AFTER`: in every saved
  drive a known phone took at most 0.8 s, a just paired one 2.2 s and 5.4 s), and as answered at the request or the
  session's end; `confirm=` stays until AirPlay is up. The screen then says "Check your iPhone and allow CarPlay".
- **A chosen phone is reported in `failed=`:** at once when it does not answer on Bluetooth; `nosetup` for an Android
  phone that answered but never opened Android Auto's wireless setup in time (45 s; 30 s after pairing), `noanswer`
  otherwise. Its dialog (on the screen, a tip) tells an iPhone's owner to tap RCD330 AIR in the phone's Bluetooth
  settings.

## Tests

- **`emulator/wcp-test.sh`, section "the Phones screen's requests":**
  - the pairing window, and `pair-stop`;
  - `disconnect`, and the quiet after it;
  - `select` ending the quiet;
  - a chosen phone that never comes, and its failure cleared once it connects.
- **`emulator/wcp-test.sh`, section "the shim's Android Auto lease":** a lease refused after Disconnect, granted to the
  chosen Android phone, ended by a switch, and a session that ends by itself keeping the car for its phone.
- **`wcpd`'s unit tests:** the broker's scenarios from the car (`broker.rs`), and ui-state rendered byte for byte as
  the sample files (`phones.rs`).
- **`emulator/appconnect-test.sh`:** `ui FILE` writes any `ui-state`, `mono` gives the clock for `visible=`, and
  `press X Y FILE` takes a screenshot while a touch is held (a pressed look; held that long, a button may not count
  it as a tap).
  - The emulator's toptip is GL-forwarded and loses its Wayland connection on its first tip (weston: "error in client
    communication"): the tip is sent, reported up and answered in the log, but never drawn. Started again with
    `MIB2_GLFWD=0` (its own Mesa), toptip draws tips; its surface (5003) must then be parked as appmgr parks it at
    boot (one row at the bottom, opacity 0; or `visibility 0`), or it takes every touch, and App-Connect restarted, as
    its tip client subscribes to toptip's events only once. `toptip tips` does all that, `toptip boot` starts toptip
    again with appmgr's environment from boot; other apps' tip clients stay subscribed to the toptip before, so a full
    emulator restart (`emulator/stop.sh && emulator/start.sh`) is the clean way back. Tested so (2026-12-12): each
    dialog as a tip over the status bar, Cancel, OK and Switch from the tip, a tip hidden when its reason went; the
    emulator does not feed toptip's touch device, so a touch beside a tip could not be tried.
  - `kill` kills App-Connect (appmgr does not start it again here), `start` starts it, and `app ID` brings another app
    to the front as appmgr does (151, Media, with its hard key's `hk_start_app`). Tested so (2026-12-13): a Switch tip
    stayed over Media, and over everything once App-Connect was killed; started again, App-Connect hid it. Hard keys
    cannot be tried: `mcu-send.sh 4C18 <key> <state>` reaches `devicemgr` (`ProcessKeyEvent`), which writes them to
    uinput, and the emulator's shim sends uinput nowhere.
  - A lost tip can be made by starting toptip again without App-Connect (its tip client then gets no events): the tip
    is drawn, but App-Connect hears nothing, hides it after 4 s and draws its own dialogs for 5 minutes. toptip may
    then keep the input focus (`LayerManagerControl get input focus`: surface 5003), so that no tap reaches
    App-Connect; `LayerManagerControl set surfaces 3202 input focus all` gives it back.
- **`tests/c/run.sh`**, `test_ps_text`: translations by key and the conversion check; wrapping (spaces, Chinese, a
  word cut only when it must be, never half a character); every view, help page and dialog built in English, with
  made-up translations 1.6 times as long with German compound words, with ones four times too long, and in made-up
  Chinese, each line checked against its box, scale and row; and the German-like layout of a few boxes (a tile's two
  lines, the bar made smaller, a help page made smaller, About's Wi-Fi lines).
- **`tests/c/run.sh`** (on the Mac, no Docker, no emulator): the screen's model (`ps_model.c`) against every sample in
  `src/wcp/fixtures/ui-state/`, and malformed lines; the views for a held phone, quiet, the start-up and its advice
  after 90 s; "Switch to …?" and `select`; the phone in use opened only when connected; a failure shown once; the
  end of the pairing window (also under a dialog); a newly paired phone taking over; the fixed tile order; paging;
  the bar (Disconnect dimmed with no phone in use), Settings and its help topics, the phone list (rows, marks, its
  pages, bins, none while starting) and Forget from it, Disconnect, no title when nothing is in use, an iPhone asking
  its user (`confirm=`, on Phones and the Pair screen); each dialog as a tip (property, template, OK and Cancel phrases, each
  button's and toptip's close's target); the hard keys that close a tip; our tips' handles kept while shown and
  dropped at their closing event or 10 s after they were hidden, also when the table is full; a dialog closing when
  its reason goes.
