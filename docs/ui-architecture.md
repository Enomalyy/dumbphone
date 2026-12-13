# UI Architecture — Navigation Model & Key Semantics

Hardened from Eli's voice notes (25/11–26/11) + the Step-1 simulator. This is the
reference for future build sessions: what every page IS, and what every key DOES on it.
Companion diagram: `ui-map.png` (same folder) — **stale**: it predates the §12 build
and its generator script is no longer in the tree, so it was not refreshed when HOME
gained its widgets and the softkey bar became a contextual legend. Everything else in
it matches the current model. Visual reference for the main-menu layout:
`concept-art/gen-09-menu-lg-vx.png` (top strip + item list below).

## 1. Principles

1. **Stack navigation.** Every screen is a *page* pushed onto a nav stack.
   `END` always pops to **HOME** (from anywhere). A second `END` press on HOME locks the phone.
2. **Contextual keymaps.** Each page declares what SHOULDER-L/R, d-pad LEFT/RIGHT, CENTER,
   CALL, END, UP/DOWN, T9-keys do *on that page*, chosen from a standard action vocabulary.
   **Shoulder buttons and d-pad arrows are DIFFERENT controls:**
   - Defaults: **SHOULDER-L = options**, **SHOULDER-R = back to previous page** — overridable per page.
   - **D-PAD LEFT/RIGHT = navigation** (cycle categories, move between columns); UP/DOWN moves selection.
3. **One menu object ("fill in the blanks").** Every list-like page is an instance of a
   single `menu_t` structure (below). The renderer is generic; pages differ only in data.
4. **Stable frame.** Status bar pinned top, action bar pinned bottom; only content swaps.
5. **Flat pixel aesthetic.** Charcoal + green + cyan. No gradients/shadows — icons are
   whole-pixel primitives (see §7).
6. **Touch-capable, keypad-first.** Every UI element is also tappable — touch works
   everywhere; the keypad is the first design principle, touch is the universal fallback.
   **Swipes work across menus** (5-point capacitive panel + LVGL native gestures):
   scroll lists, cycle category carousels, page transitions. Nothing swipe-only —
   every swipe has a key equivalent.
   The pinned action bar's caps are a **contextual legend for the physical keys directly
   beneath them** (§12.2): each cap shows what that key does on the current screen and is
   itself tappable, firing the same action. Unbound actions leave no cap at all.
7. **Options overlay.** SHOULDER-L opens a per-page sidebar of actions that work on that
   page (`ui/ui_options.c` holds the tables). While it is open it owns the pad keys:
   UP/DOWN move, CENTER executes, SHOULDER-L or SHOULDER-R closes it without leaving the
   page, END closes it and goes home. Any navigation closes it — it can never be stranded.

## 2. Page types

| Page | How it opens | Contents / behaviour |
|---|---|---|
| **HOME** | boot / unlock / END from anywhere | Flat wallpaper + a widget row (DATE · UNREAD · BATTERY — real data only, no duplicated clock), **shortcuts** (#23): a **tap** on a T9 digit **0–9** opens the dial screen with that digit (#22), a **hold** is that digit's shortcut (a call or a page); an ASSIGNED arrow (← → ↑ ↓) fires its shortcut on a plain press and no longer navigates. The right shoulder (**back with nothing behind it**) opens the quick-actions sheet, as does a pull-down from anywhere on HOME (#42). `CALL` key goes straight to the Calls page. `CENTER` opens the main menu; `END` ×2 = lock. |
| **MAIN MENU** | CENTER (OK) from HOME | Carousel **or** grid (toggle in settings; grid = classic 3×3 app layout). Top category strip cycled with **d-pad LEFT/RIGHT arrows**: **MESSAGING · CALLS · MAPS · SETTINGS**. **Messaging is the central/default selection.** Cycling a category live-swaps the item list below it (LG-VX reference layout: strip on top, items below). Up/Down + Center open items. |
| — Messaging | | **Chats** (first option — straight into the unified WhatsApp chat-list interface from the concept art) · New Message · Others |
| — Calls | | Call History · New Call · Contacts |
| — Maps | | Search · Transit Payments · Routes · Lines · Stations |
| — Settings | | Tree of further settings categories |
| **LIST pages** (chat list etc.) | from MAIN MENU / apps | Top category carousel cycled with **d-pad LEFT/RIGHT**: ALL · FAMILY · UNREAD · FAVORITES · … · **ARCHIVED**. Up/Down moves selection, Center opens. |
| **APP GRID** | CENTER (OK) from HOME, when menu style = grid | The **alternative structure to the main menu** — a classic 3×3 app layout that
   accesses the *same underlying category pages*. Switchable in settings (carousel/grid);
   both are just two renderings of the same `menu_t` data. |
| **SETTINGS** | MAIN MENU category | Category tree; leaves are toggles/values. Includes: menu style (carousel/grid), call preference, the shortcut config. |
| — Shortcuts | from SETTINGS, or the options sidebar | ONE canonical list page over the thirteen assignable keys (← → ↑ ↓, 1–9): the live assignment in each row's meta, CENTER opens a picker ((none) / five pages / the contact book), the picker's CENTER assigns and comes back. |
| **DIAL** | a digit **tap** on HOME (#22) | The number line is the shared editor (NUM mode) over a ranked contact list: name found by its T9 key as well as by number, prefix matches first; OK and the green CALL key place the call (the honest stub until R5b); the right softkey is **back**; BACK/END delete one digit, then leave for HOME. Empty number = the contact book. |
| **LOCKED** | END×2 on HOME | Flat readout (lock glyph, live clock, date, hint) — not a list. Any keypad key unlocks to HOME; every other key is inert. PIN entry is still open. |

## 3. App consolidation

- **WhatsApp and Phone are the same app** — one unified comms surface: calls *and* SMS in
  one list. SMS entries render with a **slightly different color tone** than call entries.
- **Call preference** (settings): "Prefer WhatsApp calls" / "Prefer standard calls".
  Default rule: numbers from other countries go out over WhatsApp.
- Consequence for the menu: no separate "Messages" or "Phone" app — the Messaging category
  is the unified WhatsApp surface; Calls history/contacts live under the Calls category.
- **Maps is a first-class menu category** (not just an app): Search, Transit Payments,
  Routes, Lines, Stations — each opens its own page.

## 4. The menu object ("fill in the blanks")

```c
typedef struct {
    const char  *title;
    item_t      items[MAX_ITEMS];   // label, icon_id, action
    uint8_t     sel;                // selection index
    cat_t       cats[N_CATS];       // optional top category strip (d-pad L/R cycles)
    keymap_t    keys;               // THIS page's contextual bindings
} menu_t;

typedef struct {
    action_t shoulder_l, shoulder_r;   // options / back (defaults)
    action_t center, call, end;
    action_t up, down, left, right;    // d-pad: navigation (defaults)
    action_t t9[12];                // per-key: shortcut holds on HOME, T9 compose elsewhere
} keymap_t;
```

**Standard action vocabulary** (what a `keymap_t` slot may hold):
`ACTIVATE · OPEN_OPTIONS · GO_BACK · CYCLE_CAT_PREV · CYCLE_CAT_NEXT · MOVE_SEL_UP ·
MOVE_SEL_DOWN · NEW_ITEM · GOTO_HOME · CALL_APP · LOCK · DIAL · COMPOSE_T9 · NOOP`

A page = a filled-in `menu_t` (+ optional category strip). The shell renders and routes
keys generically — adding a page is data, not code.

## 5. Theme layer — decoupled from navigation

Themes are a **totally separate structure** from how apps navigate. A theme changes
appearance only; it never changes layout semantics or key bindings.

```c
typedef struct {
    palette_t   palette;    // bg, fg, accent-1 (green), accent-2 (cyan)
    btn_style_t buttons;    // shape/size params per key class (disc radius, cap height, corner style)
    icon_set_t  icons;      // per-icon-id drawing variant
    font_t      fonts;       // pixel font family + sizes
} theme_t;
```

- Navigation code (`menu_t` / `keymap_t`) **never references the theme** — pages declare
  structure, the renderer resolves appearance via the active theme.
- A theme may change button shapes/sizes (within tolerance) and icon theming; the **button
  set and its layout are fixed by hardware** and survive any theme.
- Default theme = the current flat pixel look (charcoal + green + cyan).

**Where the knobs actually live:** `ui/ui_theme.h` is the design-token layer as well as the
palette. Every shared measurement — panel/frame geometry, list-row metrics and columns,
category-strip offsets, grid and sidebar metrics, and the pixel size of all seven font
faces — is a named `UI_*` constant there. The renderers alias those tokens and carry no
numbers of their own, so "make all menus smaller" or "all fonts bigger" is one edit in that
file (`ui/ui_theme.c` holds the palette values).

**Swapping a theme at runtime:** pages apply their colours when they are *built*, so a new
palette needs the built pages' styles re-applied (rebuild the pages). Navigation never
references the theme, so a swap cannot break routing — but today there is no `ui_theme_apply()`
pass; adding one is the work a second theme needs.

### Text, fonts and direction

The pixel faces stay primary: **Silkscreen** for chrome/titles, **VT323** for the large
list text, **Pixelify Sans** (baked 8-bit) for the small preview/conversational text,
**Font Awesome** for icons. Real chat data is Hebrew, mixed Hebrew/English and emoji, so
every **text** face carries a runtime fallback chain (`lv_font_t.fallback`):

```
Silkscreen / VT323 / Pixelify  ->  Droid Sans Hebrew (same px)  ->  Noto Emoji subset (same px)
```

The furniture faces — `f_icon`, `f_icon_l`, `f_icon_s` and the small chrome face — are **not**
chained (#40 item 3): an icon label only ever carries a Font Awesome codepoint and a chrome
label only ASCII plus U+00B7, both of which their own face has, so a fallback could never be
reached; the chain only allocated four `tiny_ttf` instances at the icon sizes (22/26 px, which
no text role uses).

Only code points the primary face reports missing reach a fallback, so Latin never leaves the
pixel fonts. `ui/ui_text.h` is the **one** entry point for data text: `ui_text_set(label, utf8)`
sets the string and its base direction — **RTL when Hebrew/Arabic letters outnumber LTR
letters, LTR otherwise**. Chrome strings keep `lv_label_set_text()`. The rule lives in the UI
layer, not in LVGL, so it is testable without a display. Mixed strings keep their internal
runs: `LV_USE_BIDI` in `host/lv_conf.h` makes LVGL's draw pass order them; Arabic *joining*
(`LV_USE_ARABIC_PERSIAN_CHARS`) stays off because the real WhatsApp corpus has no Arabic and
no Arabic face is bundled. Fonts are loaded once in `ui_shell_init()` (no hot-path allocation).

The fonts' licences, the emoji subsetting recipe and the per-file flash cost are in
`firmware/host/assets/fonts/README.md`.

## 6. Navigation flow (see ui-map.png)

```
LOCKED ─unlock--> HOME <---END (anywhere)--- [every page]
HOME --CENTER/OK--> MAIN MENU
HOME --CALL key---> CALLS page
HOME --END x2----> LOCKED
MAIN MENU --L/R--> cycle category strip (MESSAGING | CALLS | SETTINGS)
MAIN MENU --UP/DOWN + CENTER--> open app/page
LIST pages --L/R--> cycle category strip (ALL|FAMILY|UNREAD|FAV|...|ARCHIVED)
APP/LIST/SETTINGS pages: LEFT=options, RIGHT=back (contextual), END=home
SHOULDER-L (any page) --opens--> OPTIONS sidebar --L/R/CENTER/END--> close | execute
touch: tap row = select/open · drag = scroll · sideways drag = cycle category
       tap softkey cap = the physical key beneath it (contextual legend, §12.2)
```

## 7. How icons/images are actually drawn

No image files, no GPU. The UI thread walks the object tree each frame and issues LVGL
draw primitives into the RGB565 framebuffer: filled/outlined **rects, circles, arcs,
lines**, plus **TTF glyphs rasterized at startup by tiny_ttf** (Silkscreen/VT323/FA,
with the Hebrew + emoji fallbacks described in §5). Each icon
is a handful of whole-pixel primitives in 1–2 palette colors (phone = rects + arc;
envelope = rect + two lines). Cost is trivial on the S3 (pure math, no fill-rate worries)
and crisp at ~165 PPI because everything snaps to integer pixels. This is also why the
aesthetic stays flat: gradients/shadows would burn real fill rate we don't have.

## 8. Status — what is built (desktop simulator, as of 26/11)

Everything below runs in the Tier-1 simulator today; it is not yet compiled for the S3
(the device build is still the boot scaffold — see §11).

- [x] **Shell frame:** pinned status bar + action bar, content area swaps screens; screen
      stack (END = home, END×2 on HOME = lock).
- [x] **Canonical page framework:** `menu_t` + generic renderer (`ui/ui_menu.c`), per-page
      `keymap_t` (`ui/ui_keymap.c`), design tokens + palette (`ui/ui_theme.{h,c}`).
- [x] **MAIN MENU:** 4-category carousel (MESSAGING · CALLS · MAPS · SETTINGS) with the
      icon tray + live-swapping item list; grid alternative rendering the same data,
      switched from Settings and re-synced whenever the menu is shown.
- [x] **HOME screen** (`ui/ui_home.c`): flat wallpaper (dim phone-glyph motif on the
      panel background — no photos, no gradients) + a three-card widget row (DATE,
      UNREAD from the chat list's real total, BATTERY via `ui_shell_battery_pct()`).
      Not a `menu_t`: it is a standalone page exposing `root()`/`keymap()`.
- [x] **MESSAGING / chat list** (`ui/ui_messaging.c`, reached only via the main menu):
      real WAHA chat data from `host/data/chats.json`, category strip
      ALL · FAMILY · UNREAD · FAVORITES · ARCHIVED, two-line rows with time, `[n]` unread
      badge, `You:` prefix, media markers, tappable + scrolling.
- [x] **Calls:** Call History and Contacts list pages (mock data), CALL key from HOME.
- [x] **Settings:** working toggles (menu style, call preference) + the Shortcuts
      config page and its picker (§14.19), persisted.
- [x] **Shortcuts** (#23): the four arrows and T9 1–9, each opening a page or calling
      a contact (`ui/ui_shortcuts.c`); an arrow fires on a plain press, a digit on a
      hold.
- [x] **Contextual softkey legend** (§12.2): the action bar's three caps are derived
      from the current page's `keymap_t` via `ui_keymap_label(action_t)` — left cap under
      SHOULDER-L, centre under OK, right under SHOULDER-R; unbound = absent; tappable;
      follows the options sidebar and lock screen too. Allocation-free per update.
- [x] **Options sidebar** (SHOULDER-L, per page — §1.7).
- [x] **Touch:** tap rows and action-bar caps, drag-to-scroll, sideways drag cycles
      category strips. Deterministic touch injection in the harness.
- [x] **Hebrew, RTL and emoji:** Droid Sans Hebrew and a monochrome Noto Emoji
      subset are chained behind every text face (the furniture faces carry only
      glyphs their own face has — see §11); `ui_text_set()` picks each data
      string's base direction. The chat list's Hebrew row and the 🚗 preview
      render real glyphs (`screenshots/chat-hebrew.png`, regenerated
      `screenshots/swipe-scroll.png`); every screen with no Hebrew stays
      pixel-identical.
- [x] **Golden frames:** `just shot-desktop` freezes the clock, so a frame is reproducible.
- [x] **Shell split into concern modules** (pure reorganization, every frame byte-identical):
      `ui_shell.c` keeps the frame/chrome, screen stack, request plumbing and the key
      dispatcher (the composition root); the rest moved out by concern —
      `ui_home` (the real HOME screen), `ui_messaging` (chat list),
      `ui_mainmenu` (category carousel + layout sync),
      `ui_sidebar` (the options overlay), `ui_leaf` (lock + stub),
      `ui_input` (HAL event pump → key/swipe intents). The single "paint a row" helper
      `ui_row_style()` in `ui_menu.c` is used by both the renderer and the sidebar.

**Still open (deliberately out of the UI build-out):**
- Maps pages are stub leaves; opening a conversation / composing is not wired.
- The unified WhatsApp surface is one list of chats — the SMS-vs-call colour split of §3
  needs the transport (there are no SMS entries yet).
- PIN entry on the lock screen; settings/chat persistence (state is in memory, seeded from
  `chats.json`); real call log / contacts instead of mock data.
- Emoji is monochrome and unshaped: flags are two regional-indicator letter glyphs,
  ZWJ sequences stay separate, and the few symbols Noto Emoji lacks (e.g. `✓` `✗`)
  fall to LVGL's tofu box. Arabic has bidi support but no bundled face.
- `ui/` + LVGL are not in the S3 build yet (see §11).

## 9. The messaging transport seam (BUILT, #20)

The phone **functions through WAHA directly**: incoming and outgoing messages via the
WAHA API over Wi-Fi — exactly how the real device will run. Chat info is stored locally
(in the model layer's live store); WAHA is pulled from / pushed to it, so the UI reads
local state and stays responsive offline.

**The seam.** `model/transport.h` defines a network-shaped interface the whole app
calls — `tr_start`, `tr_poll`, `tr_send`, `tr_mark_read`, `tr_status` — implemented by a
pluggable `tr_ops_t` vtable selected at startup (`tr_set_ops`). The UI thread never
touches sockets: it drains `tr_poll()` each iteration and hands events to `sync.c`
(`model/sync.c`), which applies them to the live store (`model_chats_live_*`,
`model_messages_append/ack`). Events are value types (`tr_event_t`) — chat rows,
messages, acks, status — with a `fresh` flag so replayed history never bumps unread.
Two transports exist:

- **fixture** (default) — replays `fixtures/chats.sample.json` as events; the
deterministic source for all 90 golden scenes and the sync unit tests.
- **waha** — `host/src/transport_waha.c`, a self-contained client (hand-rolled JSON
  parser, HTTP GET/POST, masked-client WebSocket; no new dependencies) against a local
  WAHA server. A background worker does the initial overview pull, then streams WS
  events (`message`, `message.any`, `message.ack`, `message.ack.group`) into a 256-slot
  ring; sends and mark-reads go through a 16-slot command ring to that worker. Dead
  server = ERROR status and a reconnect loop, never a hang.

**CLI:** `--transport fixture|waha` selects the implementation (fixture is the default,
so goldens are deterministic); `--send-test <chat_id> <text>` proves the send path
end-to-end (`tr_send` -> HTTP 201 -> WS `message.any` round trip). The WAHA API key is
read from the `WAHA_API_KEY` environment variable at runtime and never committed.

**WAHA wire facts** (gows engine, verified live): WS auth is the key in the query string
(`/ws?x-api-key=…`) — header auth gets an "Unauthorized" close. Event payloads are flat:
`{id:"{fromMe}_{chatJid}_{keyId}[_{participant}]", timestamp(seconds), from, fromMe,
body, ack, ackName}`; `message` carries others' messages, `message.any` all of them;
group acks carry the 4-segment id. Send is `POST /api/sendText {session, chatId, text}`
(the response `key.id` is the short hex id); read is
`POST /api/default/chats/:chatId/messages/read`. Jids are normalised (`.device` suffix
stripped, `@s.whatsapp.net` mapped to `@c.us`) so message ids match chat ids; a small
msg_id->chat_id table resolves acks for our own messages.

**Not built yet (later stage):** the compose box — it would move the conversation
goldens, so it lands in its own issue on top of this seam. The send path is proven via
the CLI demo flag until then.

## 10. Adding a page — the exact checklist

First settle *page* vs *application* — that boundary (and why messaging is pages, not an app) is defined in `firmware-architecture.md`, § Runtime architecture.

A page is data, and it touches exactly **one row in the page registry**
(`ui_pages[]` in `ui/ui_shell.c`, §16.3). Everything the shell does with a page —
show/hide, keymap, activate, move, swipe dispatch, the options sidebar, the
harness `--screen` names, and the list pool's size — is a loop over that table,
so there are no switches to extend. The whole list, in order:

1. **Data:** a `menu_t` (title, items with `label`/`icon`/optional `sub`/`meta`/`badge`/
   `target`, optional `cats` strip, and its own `keymap_t`) in a small `ui_<page>.{h,c}`
   module following `ui_settings.c` — the page owns its data, its `menu_t` and its keymap,
   and exposes one build call plus `page()`/`keymap()` accessors (see `ui_messaging`, `ui_settings`; `ui_mainmenu` is the data-only variant).
   **Non-list pages** (HOME, lock screen) skip this pattern: they are standalone modules
   exposing `root()`/`keymap()` — see `ui_home.c`.
   Data strings (`label`/`sub`/`meta`) are rendered through `ui_text_set()`, so Hebrew and
   emoji need no work at the call site. Row limits: `MENU_MAX_ITEMS` (33) and
   `MENU_MAX_CATS` (5) in `ui/ui_menu.h` — a page wider/taller than those is **clamped at
   build time with a printed message**, so raise the constant first.
2. **Target id:** add it to `page_id_t` in `ui/ui_menu.h` if something opens it.
3. **The row:** one line in `ui_pages[]` — name (the harness `--screen` string),
   target id, screen id, and the callbacks: `build`, `keymap`, `activate`, `cycle`,
   `options`, `on_show` (NULL where the page has none). A list page's build wrapper
   records its renderer handle in `page_lists[]` (index = row position, the `ROW_*`
   constants); a non-list page returns its root directly.
4. **The three bookkeeping constants:** a new `ui_screen_id_t` value in `ui/ui_shell.h`
   (before `UI_SCREEN_COUNT`), bump `UI_PAGE_COUNT` in `ui/ui_pages.h`, and **add its
   `.c` to `host/CMakeLists.txt`** (the desktop build lists sources explicitly —
   forgetting this is an "undefined reference", not a silent failure). A static assert
   ties `UI_PAGE_COUNT` to the table's real length, and the boot self-check in
   `ui_shell_init()` verifies every screen is exactly one row with unique names and
   targets — missing any half of that fails the build or boots loudly.
5. **Options:** a row table for it in `ui/ui_options.c` behind a per-page accessor
   (`ui_opts_<page>()`) — the sidebar reads it through the registry row.
6. **Swipe (only if it has a category strip):** `ui_list_set_gesture_cb()` on the built page
   with a handler that cycles its categories — see `chat_gesture`/`menu_gesture`.

Appearance needs no work: colours come from `ui_color(role)` (nine roles, one table per
theme in `ui/ui_theme.c` — never a literal, `just check-colours` enforces it) and text
from the three role faces (`ui_font_title/body_l/body_m` = Headers/Text/Subtext, adjustable
in Settings > Display). A new page matches the others automatically; the appearance apply
pass (`ui_appearance_on_apply`) restyles it on a theme or font change with no extra code.

## 11. Porting to the S3 — the budget to keep

The simulator hides costs the device will pay. They are known, not solved:

- **Full-frame flush — SOLVED (26/11).** The HAL contract now offers a region blit,
  `hal_display_blit_area(pixels, x, y, w, h)` (`hal/hal_display.h`; `hal_display_blit`
  is a thin full-panel wrapper over it). `display_flush_cb()` presents only the dirty
  LVGL area and owns nothing else: it validates the area against the panel, hands the
  region over, and calls `lv_display_flush_ready()`. The **shadow framebuffer belongs
  to the backend** (its blit copies the region rows before presenting; frame dumps and
  the browser viewport read it through `hal_display_framebuffer()`), so a backend with
  no shadow can still display. The host uploads one scaled window rect; on the S3 this
  becomes a partial SPI write per flush instead of a fixed 307 KB. The callback reads
  the draw buffer's real `stride` and falls back to one blit per row if a device
  `lv_conf` pads rows for cache alignment — the host's stride is packed (`w*2`).
  Flush cost is measurable: build the host with `-DFLUSH_STATS=ON`
  (`just build-desktop-stats`) for a bytes/flush-count/largest-area summary at exit.
  Measured on boot ↦ chat list ↦ d-pad move ↦ menu: 1,228,800 B full-frame vs
  639,616 B region (47.9% less), frames pixel-identical; and a region-composed window
  is pixel-identical to a full re-compose at scale 1.0 / 1.37 / 1.6 (no seams).
  **The `screenshots/window-*.png` frames are the only check on that path** (bezel,
  scaling, dst rects, held keys): the panel frames are written from the HAL's panel
  buffer and stayed AE=0 through a bug that drew the panel 10% small in the window.
- **Rows are rebuilt, not recycled.** `rebuild_rows()` deletes and recreates every row's
  LVGL objects on each category cycle / value refresh (chat list = ~33 rows × 4 labels).
  That is fine on a desktop, but it is allocation churn on the device; a fixed row pool that
  relabels and hides extras removes it.
- **Fonts cost flash and RAM (new 26/11).** The TTF bundle is 1,389,480 B total:
  Silkscreen 32,220 B, VT323 153,116 B, Font Awesome 420,332 B,
  **Droid Sans Hebrew 30,024 B**, **monochrome Noto Emoji subset 753,788 B**; plus the
  baked Pixelify Sans small body face, `font_pixelify_m.c` (64,661 B source).
  tiny_ttf keeps one instance per `(face, px)` pair — **7 TTF primaries**
  (Silkscreen 13/16/24, VT323 24, Font Awesome 13/22/26; the baked Pixelify face
  needs none) plus the fallback table's **6 instances** (3 distinct px sizes × 2
  faces: 13/16/24 — the furniture faces are unchained, #40),
  each with its own glyph cache: `LV_TINY_TTF_CACHE_GLYPH_CNT` (128) descriptors plus
  a second 128-entry bitmap cache, allocated lazily. That ceiling — 13 instances —
  is the RAM item to watch on the chip; lower the glyph count and/or drop the 13 px
  emoji instances there. On the device, ship the emoji
  face only at the sizes that carry data (18/24 px, 2 instances) and/or cut
  blocks from the subset (dropping `U+1F300-1F5FF` + `U+1F900-1F9FF` saves
  ~510 KB and keeps smileys/hearts/hands/flags). The exact `fonttools subset`
  command is in the fonts README; the emoji face is the first flash candidate
  to trim. Expected runtime noise: every glyph a *chain* face lacks makes
  tiny_ttf log `cache not allocated` (it means "no such glyph here", and the next
  face answers) — a few hundred lines per run on the chat list, not an error.
- Also still desktop-only: the draw buffer is a static full frame (307 KB) — it must become a
  partial buffer in PSRAM, and the LVGL tick/indev timers must be fed by ESP-IDF drivers.

## 12–13, 15. Moved to `decisions.md`

The dated decision record — the §12 corrections (Eli's voice note, 26/11), the §13 queue that §14
absorbed, and the Stage 0 chapter once it shipped — now lives in [`decisions.md`](decisions.md).
The spec keeps only what is still the design: §14 (the UI wave, Stages A–D) and §16 (the structural
work, R1–R5).

## 14. The big UI wave (26/11, Eli's voice note) — A, B, C, D ALL BUILT

**Status (29/11):** all four stages are in the tree. §14.9–§14.12 (A): one nine-role palette with
DARK and LIGHT, a real apply pass, Settings → Display (Theme / Font / Menu Style / Softkey bar), and
the three-role font mechanism; `just check-colours` fails the build on any colour literal outside the
palette tables. §14.1–§14.6 (B): tappable category strip, the moving carousel, one cycling Menu Style
control, larger highlight icons, centred cell text. §14.4/§14.8 (C): uniform drag-scroll and
held-down acceleration. §14.7 (D): the conversation page with bubbles, grouping, dividers, delivery
marks, RTL and emoji. §14.13 removed the settings-tree page. What is still open is not build work
but Eli's sign-off on the *design*: the typeface is selectable and none has been declared the
winner (issues #2–#5 stay open for that reason).
On 27/11 the settings-tree page was deleted (issue #15): its rows live in the main menu's
SETTINGS category — see §14.13.

Eliyahu's list, to be executed as ONE wave (relay legs), then audited as before. Ordering matters:
§14.7 depends on nothing else, but §14.1–§14.6 all land in the renderer/shell, so they must be one
coherent change, not five overlapping edits.

**14.0 The frame-rate reality that governs all of it.**
The final device will run at a LOW frame rate. Responsiveness must come from *input latency and
state change*, not from smooth motion. Animations are garnish; the UI must feel instant when a key
is pressed even if the panel updates at 15 fps. Corollary: never block input waiting for an
animation to finish — the action applies immediately and the animation is cosmetic. Exception:
scrolling *must* be as smooth as the panel allows, because a finger is dragging it and stutter
there reads as broken.

**14.1 The category strip must be tappable.**
The icons across the top (ALL / FAMILY / UNREAD / FAVORITES / ARCHIVED on Messaging, the four
categories on the main menu) are currently display-only. Each must be a tap target that selects
that category/section — the same state change the d-pad LEFT/RIGHT already produces. One code path:
the tap calls the same cycle/select function the key does; no second implementation.

**14.2 A NEW menu style: the moving carousel.**
Alongside the existing `grid` and static `carousel` styles, add a third: the whole strip translates.
Pressing RIGHT slides the strip left so the item previously to the right arrives at the centre and
becomes the highlighted selection; LEFT mirrors it. A few frames of animation (2–4), driven by the
existing renderer, not a new framework. The centred item is the only one drawn highlighted. The
style is selectable through the same menu-style setting as the others.

**14.3 "Menu style" is one cycling control, not a list of entries.**
In Settings/Options there must be a single row labelled *Menu Style* whose activation cycles
Grid → Carousel → Moving carousel → Grid…, showing the current value in the value column. Remove
the separate per-style entries if any exist.

**14.4 Swipe-to-scroll everywhere (supersedes §13.1 where they overlap).**
Vertical drag scrolls every scrollable page; horizontal drag cycles categories where categories
exist; a drag never also selects the row it started on. Add a small amount of motion so the scroll
feels connected to the finger. This is the one place where frame rate matters most: it must feel
smooth at whatever the panel can do.

**Status (27/11): BUILT.** Every scrollable surface is an LVGL scroll target under one shared
drag dead zone — `UI_SCROLL_DEADZONE_PX` (10 px), set on the indev itself in `ui_input.c` so no
widget can drift from it: the chat list, every long list page, the main menu (carousel and grid
layouts), and the options sidebar's row area (`ui_sidebar.c`). A vertical drag scrolls 1:1 with
the finger — that exact tracking *is* the motion §14.0 asks for; there is no separate scroll
animation to block input on, and a fast flick may fling (LVGL's native throw), which never runs
while the finger is down. A drag never selects or executes the row it started on (the
`press_moved` rule in `ui_menu.c` / `ui_sidebar.c`). A horizontal drag cycles categories only
where a page has them (the shell's `page_swipe`); elsewhere it does nothing. Scroll position is
per-page and survives going back and returning; it resets to the top when a category changes
(`ui_list_set_category`) — the deliberate "new list" case. Golden scenes: `swipe-scroll`,
`callhist-scroll`, `contacts-scroll`.

**14.5 Carousel icons grow when highlighted.**
The selected icon in the carousel is drawn slightly larger than the others (a design token, not a
hard-coded number), so the selection is legible at a glance without reading the label.

**14.6 Menu cells: text placement.**
Item text in the higher-level menu cells sits badly — it is not centred in its square, unlike the
chat rows which look right. Fix the cell layout so label (and icon) are optically centred in the
cell, with one shared rule for every menu type; add it to the design tokens if a margin is
involved.

**14.7 Opening a conversation — the big one.**
Selecting a chat in Messaging currently does nothing beyond selection. It must open the
conversation: message bubbles, sender grouping, timestamps, scrollback, and the reading pane the
concept art describes — see `concept-art/07-gemini-innerchat-concept.jpg` and the chat-list
reference `concept-art/gen-08-chatlist-clean.png` for the visual language (dark charcoal, flat,
green/cyan accents, no gradients). This needs a real message model — **built** (`model/messages.h`, the live store behind the
§9 transport seam) — a per-chat message source (the fixture replays it as events; WAHA
delivers it live, per §9), and a new page built on the existing `menu_t`/renderer where
possible — do not fork the renderer for it. RTL/Hebrew and emoji must work in bubbles; long
messages wrap; the page scrolls with §14.4's rules.

**14.8 Held-down acceleration while scrolling.**
Holding d-pad DOWN (or UP) continues to move the selection; after a short dwell (~400–500 ms) it
accelerates (e.g. repeat interval halving to a floor), so a long list can be traversed without
tapping repeatedly. Release stops immediately. Must not fight the long-press action already bound
to keys (§14.19's shortcuts) — decide and document which wins, and why.

**Status (27/11): BUILT.** UP/DOWN only: the first step fires on the press itself (spec §14.0),
repeats start after a 400 ms dwell (`UI_KEY_REPEAT_DWELL_MS`) at a 200 ms interval
(`UI_KEY_REPEAT_START_MS`) that halves per repeat down to a 40 ms floor
(`UI_KEY_REPEAT_MIN_MS`); release stops motion instantly. The engine lives in `ui_input.c`
(one poll-loop state machine, pure interval ladder unit-tested in `test_host.c`); the shell's
dispatch is the step action, so the sidebar's UP/DOWN accelerates through the same path.
An ASSIGNED arrow wins over implicit repeat ON HOME — there the assignment takes the arrow
(#23); on every other page the arrows keep scrolling. Golden
scene: `key-repeat` (DOWN held 1200 ms on the chat list, landing clamped on the last row).

**Acceptance for the wave (the relay charter inherits this):**
- All of §14.1–§14.8 demonstrably working in the simulator, each verified by screenshot per state.
- Golden frames regenerated; frames not intended to change are AE=0.
- `just build-desktop` zero warnings, `just build-s3` clean.
- No new frameworks, no hot-path allocation, every new visual number is a token in `ui_theme.h`.
- The perf rule of §14.0 respected: input never waits on an animation.

**14.9 Hide the softkey bar (Settings → Display).**
A toggle that removes the bottom context bar and lets the content area take that space. It is a
layout change, not a cosmetic one: `SOFTKEYS_H` becomes a runtime value, the content area resizes,
and every built page re-lays out (or is rebuilt) on the toggle. When hidden, the legend is gone —
the physical keys still do what the keymap says; that is the accepted trade. Ship it defaulting to
*shown*.

**14.10 Colour: one role table, all menus, switchable palettes.**
Every colour in the UI is a *role*, defined once and used by every page and every menu type. Pages
never name a colour — they ask for a role. A palette is a table of role → RGB565. Adding a theme is
adding one entry to the palette table; nothing else changes (Eli, 26/11).

The roles (this is the complete list — anything not here does not get its own colour):

| Role | What it paints | Palette A (today) | Palette B (light) |
|---|---|---|---|
| `GROUND` | page background | near-black charcoal | white |
| `SURFACE` | rows, cells, panels | dark slate | white / very light grey |
| `BORDER` | frames, rails, dividers | dark slate | light blue-grey |
| `TEXT` | primary text | off-white | black |
| `TEXT_DIM` | meta, timestamps, previews | muted grey-green | grey |
| `ACCENT` | icons, active tab, selection text | green | **bright orange** |
| `HIGHLIGHT` | selection fill | green fill | **bright orange fill** |
| `ACCENT_ALT` | secondary accent, category glyphs | cyan | light blue |
| `ON_HIGHLIGHT` | text drawn on a highlight fill | near-black | black |

Notes that make it usable rather than just tidy:
- `ACCENT` and `HIGHLIGHT` are distinct roles even when a palette gives them the same colour — a
  theme is allowed to make them differ, and several real themes do.
- Contrast is a palette-level obligation, checked when the palette is added, not per page:
  `TEXT` and `TEXT_DIM` must clear 4.5:1 on `GROUND` and `SURFACE`; `ON_HIGHLIGHT` must clear
  4.5:1 on `HIGHLIGHT`. (Orange text on white is 2.6:1 — that is why orange is an accent/highlight
  and never a text colour on a light ground.)
- **Enforcement, not convention:** no RGB literal may appear outside the palette table. Add a check
  to the build or a test that greps the UI for colour literals and fails if one escapes. Without
  that, drift is guaranteed within two weeks.
- **Images are assets, not colours.** The UI will draw JPEG/PNG content (wallpapers, icons, later
  photo attachments). Those carry their own pixels and are *not* recoloured by a theme — a theme
  selects *which* asset is used, it does not tint it. So the rule is: every colour the code
  *generates* comes from a role; a decoded bitmap is data and passes through untouched. Where text
  must stay legible over an image, use a scrim role (a role with alpha) rather than picking a text
  colour that happens to work on that particular picture.
- Consequently a theme owns its own wallpaper asset (or chooses none); the dark motif does not get
  reused under a light ground. For now the theme *bundles* its wallpaper — but keep the wallpaper as
  its own field in the theme struct rather than fused into a single "skin" blob, so a later
  granular control (pick any wallpaper independently of the palette) is a setting, not a refactor.


This is the reason the theme layer exists, and it closes audit §3.6 ("no runtime theme-swap pass"):
colours must stop being compile-time constants in draw code and become a palette table read through
the active-theme pointer, with a repaint pass that restyles every live object when the theme
changes. Anything that cannot be restyled live must be documented as a rebuild-on-switch page.

**14.11 Settings → Display → Themes.**
The sub-menu that selects the palette. Display becomes a parent page holding *Theme*, *Menu Style*
(§14.3) and *Softkey bar* (§14.9). Selection applies immediately (no confirm), and the choice
persists for the session; on-device persistence is still the outstanding settings-store task.

**14.12 Font choice in Settings → Display.**
A third entry under Display, beside Theme and Menu Style: *Font*, cycling the UI typeface (Eli,
26/11). The point of this entry is that **typeface and size become a preference, not a build-time
decision** — Eli tunes them himself as the design settles. So the wave ships the *mechanism* and a
sensible default, not a finely-argued opinion about which face wins.

**Face and size are two independent controls (Eli, 27/11 — issue #16).** The Font page lists the
three roles, each row drawn in its own level; CENTER opens that role's page, which has exactly two
rows: *Face* (the face ring, `ui_face_t` order) and *Size* (the role's own size list). Each keeps
the other half of the pair: advancing the face leaves the size alone and vice versa. The role page
rather than six rows on the Font page because the label column is ~138 px and a row drawn in its
own level can be 32 px — a combined "Headers Face" row cannot be drawn in the level it names,
which is the page's whole preview idea. Titles: the Font page is `FONT`, the role page carries the
role's name. The last control this replaced was a single ladder of `{face, px}` pairs; no such
ladder remains. A later pass (#12, more/clearer faces) is where faces get re-cut for their design
grid.

- **What the Headers role owns** (Eli, 27/11): page banners *and* the soft-key caps. The caps take the
  chosen family at the bar's own size (16 px) — a 32 px face cannot fit a 36 px bar without moving
  every frame. The banner takes face and size, and the header slot grows with it — the rows start
  `UI_ROWS_Y + (header px − 24)` — so a 32 px banner is never clipped and the default geometry does
  not move.
  Every list page draws its name — pages without a category strip used to draw none, which made
  Settings and Display look like the same window twice.
- Offer at least three faces and a size list per role, because size affects legibility more than
  face does at this panel density; the two are chosen separately (issue #16).
- Faces may be baked at 1bpp (crisp) or 8bpp (antialiased); both are legitimate *options* — the
  user picks what reads best — but the trade-off must be stated in the UI or README, not hidden.
  Do not remove a face from the list on the grounds that it "looks soft"; that is Eli's call to make.
- Candidates already evaluated: Pixelify Sans, Jersey 10, DotGothic16. Report the flash delta per
  face (ASCII range, two sizes) so the bundle cost is visible when adding more.
- Switching applies immediately through the same restyle pass as a theme change (§14.10), because
  both are appearance-only and both must not touch navigation.
- The selected font persists for the session alongside the theme; on-device persistence is still the
  outstanding settings-store task.

**Status of the current faces (interim, 26/11).** The tree currently has VT323 on the large body face
and an 8bpp baked Pixelify on the small one. **That split is provisional and is not a decision on
record** — it was produced by a session that then wrongly attributed it to Eliyahu. Do not treat it
as settled, and do not cite it as a rationale. It stays only until this setting exists and Eli tunes
it by hand.

**14.13 One list, one place.**
A page may not re-list another page's rows — if two screens show the same list, one of them is a
bug. Settings live in the main menu's SETTINGS category: its items carry their real targets
(Display / Shortcuts) and Call Preference toggles in place with its value on the
row; there is no settings-tree page (issue #15, 27/11).

**14.14 Brightness in Settings → Display (issue #21, re-specced 2026-12-13).**
The panel is a transmissive LCD: brightness is the **lamp**, not the pixels. Display therefore
ends in a *Brightness* row, and the row is **stroked, not cycled**: with the row selected,
d-pad LEFT/RIGHT step the lamp LINEARLY by `MODEL_SETTINGS_BRIGHT_STEP` (5 %) per stroke, clamped
to the 1 % floor .. 100 % ceiling, the value column live as you stroke and
`hal_display_set_backlight()` following every step. The stroke is consumed by the page's `key`
hook before the page keymap is consulted — the convention every press-sensitive page uses — and
the shell's repeat engine makes a held stroke keep stepping (`repeatable`). OK press and tap on
the row are **no-ops**: the quick-actions sheet (§14.18) is the touch path, so an accidental
press can never jump the lamp. Persistence is **debounced** (veto 2026-12-13): a stroke keeps the
RAM value live for label and lamp, but the flash write coalesces — at most one write per
`MODEL_SETTINGS_BRIGHT_DEBOUNCE_MS` (500 ms) of idle after the last stroke (the page's 250 ms tick
calls the model's idle flush), and row-leave, BACK, the quick sheet's close and the host's exit
path force whatever is pending regardless of the window. A yanked power mid-sweep loses at most
half a second of strokes — acceptable for brightness. There is no ladder any more —
`model_settings_brightness_inc(dir)` is the row's whole vocabulary — and the choice persists in
the settings model (`brightness=`);
the device image applies it right after `hal_display_init()`, because the backend's own default is
only a fallback for a boot without settings. The pixels are never pre-multiplied — that was #19's
bug (it bit-truncated RGB565 and dirtied the golden buffer) — which also keeps every frame
identical at the factory duty of 100 %.

**14.15 The messaging search box (issue #29).**
Messaging carries a search box **always**, directly under the banner, and it is the *same editor*
as the compose row: `ui/ui_field.c` + `ui/ui_field_view.c`, bound to a live filter instead of a
send. There is no second editor, no second caret and no second T9 state — that is the point of
P1b, and the dial screen (#22) will be the third binding.

- **One engine for the phone.** `ui/ui_typing.c` owns the `t9_t`, the base dictionary and the
  language choice, so a word accepted in the lab page is a candidate in the search box and the
  compose row. The field's overlay is the user's, not a page's.
- **The band is the field's own footprint.** A page may reserve a header band through
  `ui_list_set_head_h()`; the box reserves the text line (44 px) normally and line + ribbon
  (96 px) while a T9 word is composing, so the rows take the rest of the panel and no font or row
  token shrinks. `ui_list_head_y()` is where the band starts.
- **Focus is visible.** While the list owns the keys the caret is not drawn (the box shows its
  dim placeholder, "Search"); a tap on the line or any typing key focuses it. Keys while focused:
  digits/`0`/`1`/`*`/`#`, OK (accept a candidate), `←`/`→` (move the pill — the category strip
  keeps them while nothing is composing), BACK (backspace, then leave the box). **UP/DOWN never
  enter the box** — the row selection is the list's, always. END leaves the page as everywhere.
- **The filter is the matcher, not a second one.** `model/search.c` folds ASCII case and Hebrew
  final forms and does a substring test; chats and contacts both match through it, and #22's dial
  screen must reuse it. With a query active only hits survive: action and summary rows (New Chat,
  Archived) step aside, a contact the query names with no conversation is its own row (inert until
  #25's New Chat lands), and a category with no hit says "No matches" and echoes the query.
- **A filter never outlives the screen**: the page's `on_show` clears the box, so returning from a
  conversation never hides chats.
- Golden scenes: `search-typing` (half-typed ABC query), `search-nomatch`, `search-focused` (the
  tap), `search-ribbon` (the band growing for the ribbon), `search-contact`, `search-pad` (DOWN
  moving the list while the box holds the query).

**14.16 The compose row (issue #25).**
The conversation screen carries the phone's sending UI at the bottom of the panel, and it is the
shared editor again — `ui_field` with `ui_typing`'s one engine — with the capture controls beside
it. The sketch (`~/images/dumbphone-design/compose-screen-sketch-2026-11-28.jpg`) fixes the shape;
Eli's key-map comments on the issue fix the behaviour.

- **The page replaces the softkey strip.** A page row may set `full_height` (`ui_pages.h`); the
  shell then gives it the strip's 36 px and hides the bar (`fit_frame_to()`), so the compose row
  *is* the bottom furniture. The strip returns with any other page.
- **The bar**: the field takes the width minus the Whisper-STT tile (44 px) at the right edge, so
  the T9 ribbon's four pills are ~57 px each — a five-letter candidate stays on one line. Under the
  bar sits one short row with two tenants: the **voice note** while the field is empty, and **Send**
  once there is text (the mic has nothing to record over typed text). The T9 ribbon trades thread
  rows for itself while a word is composing, exactly as the search band does (§14.15).
- **Keys** — the issue's map, and the shell now exposes both halves of a press (`key_down` +
  `key`, `ui_input_set_down_cb`):
  | control | key | behaviour |
  |---|---|---|
  | voice note | OK | hold → record · double-press → lock · only while the field is empty |
  | Whisper STT | `*` | hold → dictate · double-press → lock; runs alongside T9 (#46) |
  | back | right shoulder | pops the conversation (the header band is its touch twin) |
  | backspace | left shoulder | deletes; **repeats while held** through §14.8's engine (the page declares the key `repeatable`) |
  | send | green key | sends |
  | T9 | the keypad | digits, `0`, `1`, `#`, OK-commit, BACK-backspace (candidate paging is LEFT/RIGHT) |
  `*` is the dictation key on this page; candidate paging is LEFT/RIGHT (#46).
- **Gestures are one state machine** (`ui/ui_capture.c`, display-free, 22 host checks): IDLE →
  RECORDING on the press; release → AWAITING for 350 ms (`UI_CAP_DOUBLE_MS`) — a press inside that
  window **locks** instead of stopping, and a press while locked stops and delivers. Touch is the
  same machine with its own lock: hold the on-screen button, swipe up while holding, then a tap
  stops it; a finger lifting without the swipe delivers at once (touch does not need the double-tap
  window, because its lock gesture is the swipe).
  Two things make that gesture real rather than aspirational, and they are the #42 fix: the tiles
  carry **`LV_OBJ_FLAG_PRESS_LOCK`**, so the drag stays the tile's for its whole length (without it
  LVGL re-searches the object under the finger, PRESSING stops arriving before the 24 px threshold,
  and the slide can never lock); and a **PRESS_LOST is not a release** — it locks the capture
  instead of delivering it, because a finger that is still down is still recording. Treating it as
  a release is how a slide produced a 0-second note the instant the finger left the tile. The lock
  is also *visible*: the tile lifts 6 px and settles back (`CMP_LOCK_BOUNCE_PX`), and the word
  becomes "Locked" with the accent border. A locked note counts to the STOP press, not to the lock:
  the length in the bubble is the whole recording.
- **Sending is a store event, not a fourth writer** (`model/compose.c`): `tr_send()` is called for
  the wire, then the message is fed back through `sync_apply()` as the very event a backend emits
  for our own message — so the bubble, the row snippet and the journal come from the same path as
  an inbound message, and the id is in sync's dedup table (the fixture now echoes a send, so
  `--send-test` and the scenes exercise a round trip; WAHA behaves the same way).
  A refused send keeps the text: `UI_MSG_ACK_FAILED` (local-only, 255) renders an attention mark in
  the delivery slot instead of ticks. A recorded voice note has no audio path yet, so it is
  `UI_MSG_ACK_LOCAL` (254): a bubble with its length and no delivery state.
- **What is honestly not built**: audio capture and transcription. The gesture, the lock, the
  stop and the bubble are; the *data* is a seam (`ui_compose_set_stt_source()`, NULL today), so the
  STT tile draws dim until a relay-side transcript exists, and it never invents text.
- Golden scenes: `compose-empty`, `compose-typing`, `compose-sent` (pending bar), `compose-failed`
  (the attention mark, `--transport none`), `compose-voice` (OK held 1600 ms → the bubble carries
  the measured 1 s), `compose-voice-stopped` (record, lock, then the press that STOPS it: the note
  is delivered — #41 B4 — and the harness's instant presses measure 0 s), `compose-locked`
  (the double-press), `compose-tap-voice` (the touch path), `compose-voice-touchlocked` (the touch
  slide-up lock: the tile highlighted and "Locked" after the anim settles). The host test
  `test_capture_lock_duration` pins the length rule — a locked note counts from the PRESS and the
  delivered note carries the whole recording. They pin `fixtures/chats.compose.json`,
  whose messages are dated *yesterday* so a sent message is always the newest whatever the hour.

**14.17 The dial screen (issue #22).**
A **tap** on a T9 digit on HOME opens the dial with that digit already typed; a **hold** is the
speed dial (#23 keeps the hold). The page is a list page over the contact book with the shared
editor as its **number line** — the field's third embedding, in a new `UI_FIELD_MODE_NUM`: digits
stay digits, `0`/`1` are part of the number, there is no ribbon, no auto-space and no learning;
`*` and `#` are reserved for #23/#24 and deliberately do nothing inside the number line (they are
still consumed, so no action fires).

- **The match is a name OR a number, ranked.** `model/dial.c` answers "which contacts do these
digits point at?" with five ranks in order: the number exactly equals the digits, the number
starts with them, the **name's T9 key** starts with them (`Mom` = 666), the number contains them,
the name's key contains them; contact order inside a rank, so the list is stable while typing. A
name is therefore found by typing the number a phone would encode it to — the point of a T9-ish
dialer.
- **OK always has a target.** When nothing matches, the typed number is one row of its own
("Not saved"), so the call action is never inert; an empty number lists the whole book.
- **The call is the honest stub.** OK and the green CALL key reach the same activate path and open the titled stub the speed dials open; the right softkey is BACK (#46). No audio, no modem, no call
written into the call log — that is R5b.
- **Keys.** UP/DOWN never enter the number line (the row selection is the list's); BACK and END
delete one digit and, on an empty number, leave for HOME (BACK pops, END goes home). Shoulder-L is
still the options sidebar (Contacts / Call History).
- **Not built, and said so in the issue:** the matched part of a row is not emphasised — the shared
row renderer has one style for the meta column, and partial emphasis would be a renderer feature,
not a dial hack. No SIM/carrier dialing and no wake-on-digit: the lock gate already unlocks on the
first key, and the dial is a tap away after that.
- Golden scenes: `dial` (empty), `dial-matches` (one digit, prefix names first), `dial-nomatch`,
`dial-selected` (DOWN moving the list) and `dial-from-home` (the HOME tap that opens it).

**14.18 The quick-actions sheet (issue #24).**
A full-panel overlay above everything — status bar and soft-key strip included, so a muted phone
says so from the bar even while the sheet is up. It is Android's quick settings at 320×480: a
"QUICK ACTIONS" header with its rule, two slider rows (brightness, volume) and a 4×2 tile grid,
one of whose tiles is real — the ringer cycle `no sound → vibration → full sound` — while the other
seven are the sketch's placeholders (FLIGHT / DATA / DND / LOCK / WIFI / TORCH / SLEEP): navigable,
inert, and labelled as such. The screen underneath is not paused or rebuilt; it is simply hidden by
the sheet, which is the last child of the stable frame.

- **Two affordances for every control.** Keys: UP/DOWN walk the four rows, LEFT/RIGHT adjust a
slider (the §14.8 repeat engine gives the sketch's increasing speed on hold) or step across a tile
row, OK picks a tile, and the sheet is modal — while open it owns every key. Touch: a press anywhere
on a slider row sets that value from the finger's position inside the track (a press that lands on
the icon or the value label only selects the row — the speaker is not a "zero" button); a tap on a
tile selects and picks it in one gesture.
- **The brightness row lives in travel space (Eliyahu, 2026-12-13).** Its percent is the
  inverse-log curve of `model_brightness_pct()` — 1 % floor at the left edge, 10 % at mid-track,
  100 % at the right — so the bottom decade gets half the track and the granular control where the
  lamp's effect is greatest. The fill tracks TRAVEL, i.e. the bar's edge IS the finger; the label
  prints the curve's percent. Keys step the curve's level table (`MODEL_BRIGHT_LEVELS`): fine 1 %
  steps through the low band, coarser above. The volume row keeps the 5 % grid and a plain fill.
- **The model is written once, on close.** A held arrow steps ~25 times a second and every settings
write is a flash write, so the live values stay local to the sheet and `ui_quick_close()` commits
them (`model_settings_set_brightness_level` / `set_volume`). The lamp itself follows the brightness
slider on every step through `hal_display_set_backlight()` — the screen dims as the finger moves.
- **The ringer is a model value, not a sheet state.** `sound=` persists in settings (factory: full
sound); the status bar polls it each iteration and repaints its own glyph slot (reserved in all
three modes, so nothing shifts), and SILENT greys out the volume row — there is nothing to turn up.
- **Opening and closing (triggers settled by Eli, 29/11 10:09 — #42).** Three ways in, and they are
context-dependent, not per-screen special cases:
  - **A downward pull.** On every screen the drag must START on the status bar's strip
    (`y0 < ui_status_h()`): a drag from a list's first row is an ordinary scroll and never pops a
    system panel. HOME is the exception that proves the rule — it has nothing that scrolls, so its
    whole surface is the strip and a pull from anywhere on it is the sheet. That is the difference
    between a 28 px target and a phone-wide one.
  - **`0`, wherever `0` is not a space — except on HOME (#46).** A page whose pad types a character
    keeps the key (a focused field, the dial); a field that merely EXISTS but is not focused (the
    messaging search box) hands `0` back, and the shell opens the sheet. On HOME `0` is a dial digit
    like 1–9 (#22). A configured shortcut still wins a hold (#23).
  - **Back where there is nothing to go back to.** The back key is the right shoulder; HOME is the
    bottom of the stack, so there the shoulder opens the sheet (its legend stays BACK).
Closed by BACK, END, `0`, a shoulder press, or an upward swipe; a lock closes it.
- **Golden scenes:** `quick` (the `0` tap), `quick-open-swipe` (the top-edge drag),
`quick-from-home` (a held `0` on HOME), `quick-home-back` / `quick-home-swipe`
(the HOME triggers #42 added; `dial-from-zero` is the `0` tap, #46), `quick-bright` / `quick-volume` (touch on a track),
`quick-tap-icon` (a press on the speaker selects, does not zero), `quick-tap-sound` /
`quick-silent` (the ringer tile), `quick-bar-vibrate` / `quick-bar-silent` (the status-bar glyph
after closing), `quick-swipe-close` (the upward drag).

**14.19 Shortcuts: one menu for the long-press actions (issue #23).**
Eli's settled key map leaves exactly the **four arrows and T9 1–9** assignable: `0` is the quick
actions sheet (#24), `*`/`#` are T9 modifiers. `model_settings_t.shortcut[13]` holds one
`{kind, value}` per slot — `NONE`, `PAGE` (one of the five shortcut pages: New Message, New Call,
Maps Search, Call History, Contacts) or `CONTACT` (a call, i.e. a speed dial). It persists as
`shortcut_<slot>=<kind>:<value>`, and a corrupt file cannot install an out-of-range page or contact
(the loader validates through the same bounds as the setter).

- **Two trigger rules, because arrows and digits differ.** An arrow has no "held" meaning to
  distinguish from navigation, so an **assigned arrow fires on a plain press from HOME** and stops
  navigating there (unassigned arrows are untouched — they still scroll). A digit **tap** must stay
  a digit (on HOME it opens the dial screen, §14.17), so a digit fires on a **hold** of
  `UI_LONG_PRESS_MS` or longer; an unassigned hold does nothing.
- **One menu, one picker.** `Settings ↦ Shortcuts` is one canonical list page: thirteen rows, the
  key in the label and the live assignment in the meta column. CENTER opens the picker — a second
  canonical page titled `ASSIGN <key>` — whose rows are `(none)`, the five pages and the contact
  book; the row that is currently assigned shows `(now)` and the `(none)` row is how a slot is
  cleared (the phone has no CLR key). CENTER in the picker assigns, saves and goes back.
- **The old two pages are gone.** Speed Dials and Held Presses were two half-registries of the same
  thing; the SETTINGS category now carries a single Shortcuts row (factory: T9-1 → Mom, T9-2 → Dad,
  arrows empty — the defaults the issue proposed).
- **Golden scenes:** `shortcuts` (the menu with the factory digit assignments), `shortcut-picker`
  (T9-1's picker, `(now)` on Mom), `shortcut-arrow` (assign New Message to ←, go HOME and press it —
  the shortcut, not navigation). The SETTINGS category losing a row moved `menu-settings`; nothing
  else moved.

**14.20 The chat list's strip is the chat GROUPS (stage 4a).** "Group" on WhatsApp is the folder
notion — a bunch of chats gathered under one name — not a group chat. The strip used to make one
cell per chat flagged as a group conversation, which is exactly the confusion this section ends.

- **A device-side model owns the groups.** `model/chat_groups.c` holds an ordered set of named
groups (`MODEL_GROUPS_MAX` = 6) and one assignment per chat, keyed by the chat's id when it has one
and by its display name otherwise. It is persisted as `chat_groups` in the user partition — a
version line, `group=<name>` in strip order, `assign=<group>:<chat key>` — and loaded once at boot
beside the settings. A data source seeds it in memory only (`--groups` installs a store file for a
golden scene, which also exercises the real load path).
- **The strip's cells, in order:** the **catch-all** ("All" — every chat, because the page lands
on it and a landing view must never hide a conversation), the named groups in their stored order,
and **Archived** as one ordinary cell reusing the archived count the chat model already carries.
Six groups + those two = `MENU_MAX_CATS`, so a full table cannot overflow the renderer.
- **A cell selects its chats.** Left/right, a swipe and a tap all run the same setter: the rows
below become that cell's chats (the catch-all shows every chat, a group only its members, Archived
the summary row). A cell's label is its name plus how many chats it holds.
- **Legibility beats fitting.** A text cell is never narrower than `UI_STRIP_TEXT_CELL_MIN_W`
(`PANEL_W / 3`), so three cells fit statically and a longer name ellipsizes inside its cell. When
the cells do not fit at that width the strip reuses **the menu's moving carousel** —
`ui_menu.c`'s `layout_strip()` (plus `strip_step_px()`/`strip_settle_cb()` and the shift in
`ui_list_set_category()`), selected by `strip_carousel()` — instead of shrinking every name into a
stub. The menu style still chooses the moving layout for tray pages that fit.
- **Golden scenes:** `chat` (an empty group table: the honest two-cell strip), `groups` (six groups
installed through `--groups`), `groups-sel` (a selected group filtering the rows), `groups-tap`
(tapping a cell), `groups-mid` (the carousel centred on a middle group) and `groups-long` (a group
name long enough to ellipsize in its cell). Every chat-page frame moved with the strip.

## 16. Structural work — folded from the outside review (26/11)

`reorg-plan.md` was an outside proposal that sat *beside* the roadmap and did not count as plan.
Eli's call (26/11 20:47): **it is part of the plan now, element by element.** This section is the
design of those elements; `ROADMAP.md` holds their place in the order. Where the review said
"proposed", read "planned". The parts it got wrong or that Stage 0 has overtaken are stated here,
not quietly dropped.

### 16.1 R1 — the safety net: golden-check and the first unit test

Stage 0 touched every layout constant and was verified by hand; Stages A–D will touch every page.
The check has to be a command, not a careful person.

- **`scenes.txt`** — the table in `screenshots/README.md` (frame name → harness flags) becomes a
  machine-readable list, one line per scene.
- **`just golden-check`** — renders every scene into a temporary directory and compares it with the
  committed PNG, failing on any difference; `just golden-update` rewrites the committed frames.
  Frames are never "updated" as a side effect of running the check.
- **Window frames are part of it.** `window-*.png` are the only check on the compose path
  (review 26b §7.1); two defects shipped invisibly to all the panel frames. A change that touches
  `host/src/hal_sdl_display.c` or `bezel.c` must be judged by them.
- **`just test-host`** stops being a stub: a C test binary, no framework beyond a main() and
  asserts unless one is already vendored. First test is `ui_text`'s direction rule (review 26b §6),
  because it is display-free by design; then `ui_geometry`'s derivations at several sizes.
- **CI**: the public repo is a *publish mirror*, so a GitHub workflow proves the mirror builds, not
  that the tree is good — a PR there cannot be merged and will be overwritten by the next publish.
  The gate is **local**. Since issue #37 it covers every build path the project ships:
  `just check` = desktop build + colour literals + **ASan/UBSan tests** + **`build-s3`** +
  **`build-web`** + golden-check + test-host (~2 min warm; `check-desktop-only` is the fast loop).
  Before #37 it was the desktop target only, and both failures that mattered — the S3 image
  overrunning `dram0` and the WebAssembly bundle no longer linking — were invisible to it.
  A mirror workflow is
  optional and, if added, is a smoke test only; the source of truth never moves.

### 16.2 R2 — the port seam (`ui_port.h`) — overtaken by Stage 0

The proposal was for `ui/` to stop owning display creation, the tick (`clock_gettime`), the clock
(`localtime_r`), font loading by path (`FONT_DIR`) and the UI-thread assertion, and for the target
to supply them through one small `ui_port.h`. Stage 0 made geometry runtime but shipped the rest as
it was; **the seam is built now** (issue #17, 28/11): `ui/ui_port.h` with
`host/src/ui_port_host.c` for the simulator, `hal/esp32s3/ui_port_esp32.c` for the chip, and
`ui/ui_port_flush.c` shared by both. Nothing in `ui/` creates a display or names a clock.

It is not lost work: the same five calls are exactly what §11's S3 port needs. It is therefore
folded into **R5** rather than run as its own stage — R5 cannot land without it, and doing it alone
would buy nothing on the desktop.

### 16.3 R3 — the page registry

Adding a page today costs the six touch points in §10 — five `switch`/`if` chains in
`ui_shell.c`, two id enums (`page_id_t`, `ui_screen_id_t`) and a hand-counted `LIST_POOL`. One
description per page replaces them:

```c
typedef struct {
    const char     *name;      /* harness --screen name, for free          */
    page_id_t       id;
    ui_screen_id_t  screen;
    lv_obj_t      (*build)(void);       /* NULL when the page has no root  */
    const keymap_t *keymap;
    void          (*activate)(void);
    void          (*cycle)(int dir);
    const opt_entry_t *(*options)(int *n);
} ui_page_t;

extern const ui_page_t ui_pages[];      /* one table, one row per page    */
```

Show / keymap / activate / move / swipe / options / `--screen` all become loops over the table;
`LIST_POOL` becomes `ARRAY_LEN(ui_pages)` (a page that is not in the table cannot be reached, so the
pool cannot be under-counted). §10 becomes "write the module, add one row". The table is the one
place that knows the app's page set, which is what makes Stages A and D cheap.

### 16.4 R4 — the model layer

Stage D needs a real message model. It is built as a `model/` layer the UI reads and the WAHA relay
later writes — chats, messages, contacts, the call log, settings — instead of the mock data and
settings state that live inside page modules today (`ui_calls.c`,
`ui_settings.c`, the slice builder in `ui_messaging.c`). `chat_model.h` is the pattern, generalised.
Settings persist through `hal_storage` (which also gives Stage A's Display preferences somewhere to
live). **This is the first half of Stage D, not a separate stage.**

### 16.5 R5 — the UI in the S3 build

`main/CMakeLists.txt` compiles only the scaffold, so "`build-s3` is clean" says nothing about the
UI. `hal`, `ui` and `model` become ESP-IDF components whose `CMakeLists.txt` also works as a plain
CMake library for the host, so the host source list stops being a hand-maintained second copy.
Also: LVGL pinned once for both builds (submodule or IDF component), the draw buffer in PSRAM (§11),
and the `ui_port.h` seam from 16.2 implemented for the chip. This is the work that turns the
simulator into a device.

**R5a built (28/11, issue #17).** Each boundary directory is registered once: one
`CMakeLists.txt` per directory drives both builds through `sources.cmake`'s `dp_boundary()`,
so the host static library and the IDF component share one source list. LVGL is a single
checkout at `vendor/lvgl` (v9.4.0, pinned by tag); the device consumes it through a thin
wrapper component (`components/lvgl`) that globs `src/` and owns the device `lv_conf.h` —
no fork, no second checkout. The seam's font source is rodata: all eight TTFs in
`host/assets/fonts/` are embedded via `EMBED_FILES`, a CMake-generated table maps face name
→ `_binary_*` symbol (there is no filesystem on the device, so embedding is the only way —
decisions §22). The draw buffer is the PSRAM shadow of §11 (`hal_display_esp32.c`,
`psram_dma_direct`). The model's own tables live in PSRAM too since issue #35
(`hal/hal_mem.h`'s `DP_BIG_BSS`): the message store alone is 228 KB, and without
that move `dram0_0_seg` overflowed by 45 KB. The app is 2.39 MB in a 4 MB OTA
slot; the 16 MB image (`partitions.csv`, carved 29/11) holds two OTA slots,
`otadata`, a 256 KB `t9_dict` partition for #34 and a 7.6 MB `littlefs` store
for #38.

### 16.6 Rules that come with the fold

- **A change that moves pixels names the frames it moves.** Golden frames stay AE=0 unless the
  commit says which ones changed and why. `just golden-check` is what makes this enforceable.
- **The mirror is a publish artifact — never a merge target.** Port PRs into the private tree;
  never make GitHub the source of truth for `firmware/`. Outside contributions are read, **every
  claim verified here before it lands**, and landed as our commits with the author credited in the
  message (`CONTRIBUTING.md` asks them for `-s`). *Decided by Eli, 26/11.* **Asher Burrows'
  `psyborg-protocols` is expected to send further reviews** — treat each as a review to audit, not a
  patch to apply: reproduce the bug it claims, check the fix, port it, and reply on the PR with the
  landing commit.
- **Two things in the mirror are not bugs:** relative doc links that resolve in the private layout,
  and references to `ESP32 phone.txt`, `relay/`, `datasheets/`, `transcripts/` — deliberately
  unpublished. Do not "fix" either.
- **Do not move docs or screenshots in the mirror**; `publish.sh` decides that layout, so a move has
  to start in the private tree.
- **Platforms: Linux (and WSL2) only, for now.** *Decided by Eli, 26/11* — other hosts are a port
  somebody can do when they need it, and it is straightforward; no work goes into supporting them
  pre-emptively. R1's gate therefore targets one host, not a matrix.
