# Decisions — the dated record

Why the project looks the way it does. Each entry is a decision, when it was made, and what it
changed. The design itself lives in [`ui-architecture.md`](ui-architecture.md); the work queue lives
in [`ROADMAP.md`](ROADMAP.md). Nothing here is a plan — it is the reason behind one.

Sections keep the numbers they had in the spec (§12, §13, §15), so older references still resolve.
§14 and §16 stay in the spec: they are still the design.

---

## 12. Design corrections (Eli's voice note, 26/11 11:52) — **BUILT (26/11)**

Two corrections to §1/§2/§6. Both are implemented in the Tier-1 simulator; the S3 port is
unaffected (no new HAL surface). Verified end-to-end in the simulator and by golden frames.

**12.1 The HOME screen is missing — the chat list is not home. — BUILT.**
The WhatsApp/SMS chat list is now **Messaging**, reached only from the main menu's Messaging
category. A dedicated HOME screen exists (`ui/ui_home.c`):
- **Wallpaper:** flat and cheap by design — a dim phone-glyph motif (the FA `IPHONE` glyph at
  theme scale, tinted `text_dim`) on the plain panel background. No photos, no gradients
  (§1.5); every measurement is a token in `ui_theme.h` (`UI_HOME_*`).
- **Widgets:** one row of three cards — DATE (from the shell clock tick), UNREAD (the chat
  list's real total via `ui_messaging_unread_total()`), BATTERY (`ui_shell_battery_pct()`, one
  honest value shared by the status bar and the widget). No duplicated clock, no fake data.
- **Keymap:** CENTER opens the main menu; CALL opens Calls; T9 1–9 = speed dials (moved off the
  chat list); SHOULDER-L = options; END ×2 = lock (the shell arms the lock when an END *lands*
  on HOME, so "END ×2" holds from any page).
- **Navigation baseline:** `LOCK ↦ HOME ↦ menu ↦ category ↦ page`. Boot and unlock land on
  HOME; `UI_SCREEN_HOME` is the stack base; END returns to HOME from anywhere. The harness
  gained `--screen home|chat` so both are drivable independently.
- The old chat-list module was renamed `ui_home` ↦ `ui_messaging` (functions, keymap, options
  table), and `ui_options.c` now keeps separate `opts_home`/`opts_messaging` tables.

**12.2 The softkey bar must be a legend for the physical keys, and it must be contextual. — BUILT.**
The hardcoded `CALLS | OPEN | OPTIONS` bar in `build_softkey_bar()` is gone. The action bar now
holds up to three caps — left under SHOULDER-L, centre under OK, right under SHOULDER-R — each
labelled from the current page's `keymap_t` through one table,
`ui_keymap_label(action_t)` in `ui/ui_keymap.c` (`ACTIVATE`↔OPEN, `OPEN_OPTIONS`↔OPTIONS,
`GO_BACK`↔BACK, `GOTO_HOME`↔HOME, `CALL_APP`↔CALLS, `DIAL`↔DIAL, `UNLOCK`↔UNLOCK; anything
else = no cap). An unbound action leaves **no cap** (the object is hidden, so it is absent,
not blank-but-tappable). Caps are tappable and route through the same `on_key()` path as the
physical key. The legend refreshes on every screen change — including the options sidebar open
(legend follows the sidebar's keymap) and its close — and costs no allocations per update
(static label text, fixed cap objects). Geometry tokens: `UI_SK_CAP_*` in `ui_theme.h`.

**Verification (26/11):** `just build-desktop` zero warnings; `just build-s3` clean. Drove the
full loop headlessly — boot ↦ lock (END×2) ↦ unlock ↦ HOME ↦ menu ↦ each of the four
categories ↦ END back to HOME — plus per-page cap checks for HOME, Messaging, a menu page,
Calls, Settings, options sidebar open and the lock screen (all match their keymaps). Golden
frames regenerated with the documented recipes; every diff is confined to the softkey bar
except the intentional re-points (`home.png` new; `options-home`, `lock-from-chat`,
`speeddial-mom`, `call-key` gained the HOME context); browser viewport re-captured live.

---

## 13. Queued UI improvements (26/11, after §12)

**13.1 Swipe-to-scroll must be uniform.**
Drag-scrolling works where the surface happens to be an LVGL scroll target (the list page, the
sidebar) but it is not a *rule* yet: settings, speed dials, call history, contacts and the grid view
all have pages longer than the content area, and whether a drag scrolls them depends on how that
page happened to be built. Make it a contract:

- Every page whose content can exceed the content area is a scroll target and drag-scrolls with one
  finger, at the same threshold and the same feel on every page.
- A vertical drag scrolls and must never also select a row on release (the `press_moved` rule in
  `ui_menu.c` is the pattern — apply it everywhere).
- A horizontal drag cycles the category strip only on pages that have categories; elsewhere it does
  nothing rather than half-scrolling.
- The scroll position is per-page and survives going back and returning, or is deliberately reset to
  the top when a page is entered fresh — pick one and document it.
- Verify with the touch harness (`--tap`/`--swipe`), one screenshot per page at the scrolled position.

## 15. STAGE 0 (alpha) — runtime resolution selector — DO THIS BEFORE §14

Eli's call (26/11): the panel is not chosen yet. The UI must be *written* to render at a
resolution rather than assuming one, and the simulator must let us switch resolution from outside
the phone UI. This lands before any of §14, because every other visual decision inherits from it.

**15.1 Dimensions become runtime values.**
`PANEL_W`/`PANEL_H` stop being compile-time constants that leak into layout, buffers, HAL and the
frame server. There is one source of truth for the current panel geometry (a `ui_screen_t` or
equivalent), set at init and changeable at runtime. Compile-time defaults remain the 3.5" dev board:
**320×480**.

**15.2 A resolution picker outside the phone UI.**
A developer control in the host harness — *not* a page inside the phone — offering aspect ratios and
resolutions, at minimum:

| Resolution | Aspect | Why |
|---|---|---|
| 320×480 | 2:3 | the dev board (default) |
| 240×320 | 3:4 | small cheap QVGA panels |
| 240×400 | 3:5 | common phone-ish |
| 320×240 | 4:3 | landscape sanity check |
| 480×800 | 3:5 | larger phone panel |
| 480×640 | 3:4 | VGA |
| 1280×720 | 16:9 | gross-out test, not a target |

Plus a free-form width×height entry, and the value shown in the harness (not on the phone screen).

**15.3 What must actually adapt.**
- LVGL display size + draw buffers sized from the geometry (no fixed 307 KB assumptions).
- The stable frame: status bar height, softkey bar height and the content area derived from tokens;
  decide and document whether the chrome heights are fixed px or proportional.
- Page layout: row heights, column widths, the category strip, the menu grid and carousel all
  recompute. Text may wrap or clip differently — that is expected and acceptable.
- The bezel mock in the host window scales to the panel; the browser viewport sends the new size and
  the page rescales its canvas.
- Shot mode takes a geometry argument so golden frames can be produced per resolution.

**15.4 The standard this stage is held to — deliberately lower.**
"Attempts to render, legibly, without crashing or drawing outside the panel." Not pixel-perfect,
not beautiful at every size. Once a real panel is chosen we go back and tune against that one.

**15.5 Why it is worth the effort.**
It forces the constants out of the layout while the code is still small, and it makes the screen
choice a data point we can look at instead of a guess. It is also the cheapest possible time to do
it: after §14 there will be far more layout code to unpick.

---

## 16. Stage C — touch feel (27/11): the scroll contract and key-repeat rules

**16.1 The §14.4 scroll contract (BUILT).**
- Every scrollable surface is an LVGL scroll target: the chat list, every long list page,
  the main menu (carousel and grid), and — new in this stage — the options sidebar's row
  area (`ui_sidebar.c`). They all sit under ONE shared drag dead zone,
  `UI_SCROLL_DEADZONE_PX` (10 px), set on the indev itself in `ui_input.c`. The dead zone is
  a property of the input device, not of any widget, so no page can have a different feel.
- A vertical drag scrolls 1:1 with the finger. That exact tracking is the "motion" §14.0
  asks for — there is no separate scroll animation, so nothing can block or delay input.
  LVGL's native fling may run after a fast flick; it never runs while the finger is down,
  and the harness's slow drags decay to zero velocity before release, so frames stay
  reproducible.
- A drag never selects or executes the row it started on: the `press_moved` rule
  (`ui_menu.c`'s `on_row_tap`, `ui_sidebar.c`'s `on_side_row_tap`). The tap guard from
  `f20dd67b` is untouched.
- A horizontal drag cycles categories only where a page has them (the shell's
  `page_swipe` hands to the page's gesture callback); on pages without categories it does
  nothing rather than half-scrolling.
- Scroll position rule (the "pick one and document it" item from §13.1): **per-page,
  survives going back and returning; resets to the top when a category changes**
  (`ui_list_set_category` — a new list is a new view). No persistence across app restarts;
  that comes with the model layer (spec §16.4) if it ever matters.
- The sidebar's row area is a scroll target even though no page's option table is long
  enough to overflow today: the contract must hold for any table size, and making it one
  costs nothing (same flat styling as the list pages' rows box).

**16.2 The §14.8 key-repeat rules (BUILT).**
- UP/DOWN are the only keys that repeat. LEFT/RIGHT stay single-step: they cycle a handful
  of categories, and repeating them would race the user's intent.
- The first step fires on the PRESS, not the release (spec §14.0: the selection moves on
  the input event). Repeats then start after a 400 ms dwell (`UI_KEY_REPEAT_DWELL_MS`),
  at a 200 ms interval (`UI_KEY_REPEAT_START_MS`) that halves per repeat down to a 40 ms
  floor (`UI_KEY_REPEAT_MIN_MS`). Release stops the repeats instantly — the state machine
  lives in `ui_input.c`'s poll loop and is cleared on KEY_UP.
- Long-press conflict (the "decide which wins" item): **a configured held-press binding
  wins.** If UP/DOWN has a target in Settings ↦ Held Presses, holding it performs only the
  custom action (on release, as today) and never moves the selection; a short press of a
  configured key still moves the selection. Reason: an explicit user setting must not be
  silently overridden by implicit behaviour — the held-press page exists precisely so Eli
  can assign these keys, and the shell asks `ui_heldpress_target()` before arming repeat.
  (SHOULDER-L is seeded with a preset target — New Chat — which is why this rule had to be
  decided at all.)
- The sidebar's UP/DOWN accelerates too: it routes through the same press-time dispatch as
  every other page, so one engine covers both.

---

## 17. AGENTS.md tree with hard token budgets (Eli's call, 27/11)

The project docs are split into one AGENTS.md per scope, each under a measured budget:
root ≦900 tokens, `firmware/` ≦900, `firmware/ui/` ≦400, `firmware/model/` ≦300,
`tools/` ≦350, `reports/` ≦80. The rule that keeps them from growing back: **an
AGENTS.md may contain only what a session working in that folder must know before
reading anything; decisions go to decisions.md, plans to ROADMAP/issues, status to
git.** History (relay legs, audits, commit ranges, build narratives) belongs in this
file, ROADMAP and git — never in an AGENTS.md.

---

## 18. The settings tree is deleted — one list, one place (27/11, issue #15)

Eli reported the duplicate three times: from the main menu, pressing *Display* opened the
settings tree — the same four rows — with one pre-selected, so a second press was needed to
reach Display. The fix is structural, not cosmetic: each SETTINGS-category item carries its
**real** target (Display / Speed Dials / Held Presses), **Call Preference** is a value that
toggles in place through `ui_settings_activate()` with its state on the row's `meta` column,
and the tree screen itself (`PAGE_SETTINGS`, `UI_SCREEN_SETTINGS`, its registry row) is
deleted — while it exists, the duplicate can always come back. The sidebar's "Settings"
entries now switch the menu to the SETTINGS category (a new `OPT_ACTION_SETTINGS_CAT`).
The rule is written into spec §14.13: *a page may not re-list another page's rows — if two
screens show the same list, one of them is a bug.*

---

## 19. Font: face and size are two controls, on a per-role page (27/11, issue #16)

Eli's sign-off on Stage A: *"Face and size should be separated, and down the line we will
have a pass adding more/clearer fonts."* This is the separation; the new faces are #12's
pass, not this one.

- **Two rings, not one ladder.** `ui_font_face_next()` steps the face (the `ui_face_t`
  ring, all five faces reachable for every role) and keeps the pixel size;
  `ui_font_size_next()` steps the role's size list and keeps the face. The sizes are per
  role — Headers {24, 32}, Text {24, 20, 28}, Subtext {16, 20} — entry 0 always the shipped
  default, so a fresh install reproduces the goldens. A stored value outside a ring starts
  that ring at 0 on the next press instead of jumping somewhere arbitrary.
- **Where the rows live: the role page.** `FONT` lists Headers / Text / Subtext, each row
  drawn in the level it names (the Stage A preview, kept). CENTER opens that role's page —
  *Face* and *Size* as two rows, also drawn in the role's level. Six rows on one page was
  rejected: the label column is ~138 px and a row at the 32 px header size cannot fit
  "Headers Face", which would have forced the preview off the page that exists to show it.
  The role page is one page whose title and rows follow the selected role
  (`ui_settings_font_open()` before navigating, the same shape as `ui_chatview_open()`),
  not three near-identical page modules.
- **A size change moves the rows.** `rows_y()` already followed the header preference, but
  the rows box was only repositioned on a full relayout, so a banner growth overlapped row 1
  until the next softkey toggle. `ui_menu_restyle()` now repositions the box in the same
  pass, and re-reads a data-driven page title (the role page's name); category pages' titles
  stay owned by the category switch.
- **Harness:** `--font role:face[:px][,...]` replaces `--font role:N`. Faces by short name
  (`vt323|silk|pixel|jersey|goth`); a spec without px keeps the role's current size. Two new
  scenes: `settings-font-sizes` (Headers 32 + Text 20, both Silkscreen — #16's acceptance
  frame) and `settings-font-role` (the role page itself).
- **Flash cost** stays in the per-face table (`host/assets/fonts/README.md`, spec §5); adding
  faces is #12's job and must re-read that table before it lands.

## 20. Soft-key caps are derived from the panel width (27/11, issue #14)

The bar was the last surface with fixed 320-px geometry: 98 px caps at a 104 px pitch put
the third cap off a 240 px panel. Cap width is now `(W − 2·inset − 2·gap) / 3` with inset 6
and gap 6, pitch = cap + gap; at 320 this is exactly the old 98/104, so the default frames
did not move, and 240 / 200 / 480 / 1280 all keep three caps inside the bar. The cap label
also steps down when the cap is narrower than "OPTIONS" needs (never at 320 or 240), so the
text cannot spill over its border. Frames that moved: every non-320 geometry scene
(`*-240x320`, `*-240x400`, `*-480x800`, `*-480x640`, `*-1280x720`, `*-200x350`,
`window-home-480x800`, `window-chat-digit-5-240x320`).

## 21. Conversations group by side again (27/11, audit)

`build_chain()` took the between-groups gap for every pair and, on the first message, read
`msgs[-1]` inside a branch that could never be right. The gap is now chosen by side — same side
3 px (`UI_BUBBLE_GAP_SAME`), a change of side 8 px (`UI_BUBBLE_GAP_GROUP`) — and a meaningful
time gap still draws its divider. The six `conv-*` frames were re-shot for it; this is the
first frame move since R1 that the spec already described but the code did not do.

## 22. The S3 embeds all eight faces as rodata (28/11, issue #17)

The device has no assets filesystem — the app is a single factory image on 16 MB flash,
and nothing on the board mounts a volume — so the seam's font source reads from flash:
every TTF in `host/assets/fonts/` is embedded via IDF's `EMBED_FILES`, and a
CMake-generated table (`dp_font_table.c`, built by `components/dp_hal/CMakeLists.txt`) maps
face name → `_binary_*` symbol. The directory stays the single source of truth: add or drop
a file there and the next build carries exactly that set.

- **The sizes are literals, not pointer differences.** Pointer arithmetic between two
distinct extern objects is not a constant expression, and `g_fonts[]` is static — so the
generator writes each face's byte size (from `file(SIZE)`) into the entry. The `_end`
symbols are not declared at all.
- **The cost is 1,605,400 B (~1.53 MB) of flash for all eight faces**, on top of the baked
  Pixelify 16 px bitmap (~40 KiB rodata, a UI source file). The app image is 2.35 MB in a
  4 MB factory partition (`partitions.csv`) — 44% headroom. Nothing was pruned this round;
  the per-face table in `host/assets/fonts/README.md` is unchanged and remains the reference
  when pruning does happen. NotoEmoji-Subset (753 KB) is by far the largest single asset and
  the first cut if the partition gets tight — the README lists the exact subset ranges to
drop.
- **The CMake that generates the table is list-hostile.** Three separate traps, all hit in
  this work: adjacent quoted arguments in one `set()` become `;`-joined list elements;
a string element *ending* in `;` loses it to the separator; and `string(JOIN)` splits its
  input on semicolons. The table is therefore built with `string(APPEND)` only, one quoted
  argument per call.

## 23. The T9 base dictionary is one mmap'd blob, and here is its byte layout (29/11, issue #34 P1a)

`docs/t9-keyboard-design.md` §2/§3 is the agreement; this entry records what the implementation
settled that the note left open, so the next agent does not re-derive it from the code.

- **The blob is a file format, not an API.** `tools/t9_dict_build.py` writes: 64-byte header
  (magic `T9D1`, counts, five table offsets, language, CRC32 of the body), an 8-byte entry table
  sorted by T9 key then by frequency, a 4096-entry `u32` LUT of 4-digit bucket starts, a 584-row
  prefix table (`u16[6]` per 1-3 digit sequence, `0xFFFF` empty), and the NUL-terminated string
  pool. `model/t9_dict.c` validates every offset, the LUT's monotonicity and every entry before
  any read; a rejected blob reports a status and no accessor touches it.
- **Entries are 8 bytes:** `keylen:4 | rank:8 | pool_off:20` in the first word, and the digits
  after the fourth packed 3 bits each in the second — **left-aligned**, first continuation digit
  in bits 21..23. Getting that alignment wrong is invisible in the 4-digit tests and breaks every
  5+ digit query; it cost one debugging round and is now pinned by `43556 -> hello`.
- **The prefix table mixes exact matches and completions on purpose.** Up to four exact-length
  entries by rank, then completions by rank, six per row. The engine's Slot-1 lock (exact before
  completion) is therefore satisfied from the first press, without a scan.
- **The rank byte is inverted log-frequency: 0 = most frequent** (255 = least). The first build
  had it the other way round and every "most likely word" came out last.
- **Language is a 8-key table with finals folded** (22 Hebrew letters + 5 finals → the same
  `8^4` space): `2 אבג · 3 דהו · 4 זחט · 5 יכלך · 6 מנסם · 7 עפצף · 8 קרשץ · 9 ת`.
  `t9_key_from_word()` is the single place that mapping lives.
- **Spelling validation is not a whitelist of the spelling list.** Subtitle counts are full of
  initials (`ba`, `cb`, `aa`) that `dict(1)` accepts; one- and two-letter tokens come from a
  curated list instead, and unambiguous contractions get their apostrophe back for display
  (`dont` → `don't`, key 3668) while the key never carries it.
- **Two dictionary partitions, not one**, because English (~500 KB at 30k words) and Hebrew
  (1.5-2 MB of surface forms) have different sizes and are selected by language:
  `t9_dict` 576 KB at 0x820000 and `t9_dict_he` 2 MB at 0x8B0000, `littlefs` now 5.3 MB.
  The built English blob is 500,447 B — inside the note's predicted 480-520 KB.
- **Engine ranking:** exact-length first, then score = base rank minus 12 per acceptance boost
  (user-typed words start at -400 and outrank stock words outright). Dedupe by word after
  ranking, so a learned stock word keeps one candidate with both flags.
- **The overlay is fixed-size in RAM** (512 user words, 256 boosts) and exports as text lines
  (`t9u`/`t9b`); persistence is the store's job (#38), not the engine's.

## 24. Hebrew ships a real surface-form list, and peeling is the fallback (29/11, #34 P1a, continued)

- **Two dictionaries, one format.** `t9_dict_he` (2 MB partition) holds 45,871 Hebrew
  surface forms built from the OpenSubtitles Hebrew list (924,437 B — the note's 1.5-2 MB
  estimate was for a larger list; the partition leaves room to grow). The English blob is
  500,447 B in `t9_dict`.
- **One-letter Hebrew words are curated, not counted.** The raw list's most frequent
  one-letter token is a bare `ג` (508k) — initials, not words. Only the function letters
  `ו ב ל ה ש מ כ` survive, the same policy as the Latin one/two-letter lists.
- **Peeling runs only when the query has no exact match**, so a surface form always wins.
  A leading `ו/ב/ל/כ/מ/ש/ה` or a trailing `ים/ות/נו/ך/י` is stripped, the remainder is
  queried, and the word is rebuilt for display with `T9_CAND_PEELED` and a +24 score
  penalty. Digits that can be two letters (`3` = ה or ו, `5` = כ or ל) produce one candidate
  per letter, which is what the keypad actually means.
- **The keyboard language is `model_settings.keyboard_lang`**, persisted with the rest of
  the settings (`keyboard_lang=0|1`); the engine's `t9_lang_t` is numerically identical and
  the UI casts at the boundary, like every other settings enum.

## 25. The icon pre-bake is blocked on a pixel mismatch, and the chrome chain is gone (29/11, #40)

**Measured before deciding anything.** `lv_font_conv` 1.5.3 is available (`npx lv_font_conv`,
1.5.3) and bakes FA-Solid fine, but its output is **not** the face the UI draws today. Bake
FA-Solid at 22 px / 8 bpp / `--no-prefilter` / `--autohint-off` for the 27 codepoints in
`ui_icons.h`, then compare each glyph against `lv_tiny_ttf` at the same size:

| | tiny_ttf (what ships) | baked (lv_font_conv) |
|---|---|---|
| `line_height` / `base_line` | 22 / 3 | 24 / 4 |
| every glyph's box | e.g. 23×21 | 22×20 (one pixel smaller, every glyph) |
| `adv_w` | ASCII-consistent | same, except U+F276: **28 vs 14** |

So all 27 glyphs differ in box size and one in advance: the frames would move even though the
art is identical. The charter (and the issue's own acceptance line) fixes goldens at AE=0 for a
re-bake, so **the pre-bake is not landable tonight** — it needs a human decision (accept a 1 px
glyph shift and re-shoot the affected goldens, or pay for a baker that uses stb_truetype, the
same rasteriser `lv_tiny_ttf` uses). Both are recorded on the issue.

**What the bake would buy, measured** (x86-64 object `.rodata`, glyph data only, so it carries
to the S3): 13 px 4,544 B + 22 px 11,680 B + 26 px 15,872 B = **32,096 B**, `.data`/`.bss`
empty — against `FA-Solid.ttf`'s **420,332 B** in the image, i.e. ~388 KiB of flash back. The
chrome bake buys **no flash** while `Silkscreen-Regular.ttf` must stay (it is also the default
HEADER role face at 24 px): 2 sizes cost 13,664 B; it only removes two `tiny_ttf` instances.
And the chrome set is **not ASCII**: `"OK: MENU · END: LOCK"` uses U+00B7, which Silkscreen
carries (`-r 32-126,183`). A bake that used `-r 32-126` would drop that glyph.

**Landed instead — the part of #40 that is pixel-free:** `ui_shell_init()` no longer chains the
Hebrew/emoji fallbacks onto `f_chrome`, `f_chrome_s`, `f_icon`, `f_icon_l`, `f_icon_s`. An icon
label only ever carries a Font Awesome codepoint and a chrome label only ASCII + the middle
dot, so no glyph can reach a fallback; the chain was creating four `tiny_ttf` instances that
existed only at the icon sizes (22 and 26 px, never a text size), each with three 128-entry LRU
caches. Goldens: all 91 AE=0, unchanged.

## 26. The QEMU smoke boot dies in the host process as our app starts (29/11, #37)

**What was tried.** `just run-qemu` (`idf.py qemu`, qemu-xtensa `esp_develop_9.2.2`,
`-M esp32s3 -m 32M`, 16 MB `qemu_flash.bin`). The guest gets all the way through the
2nd-stage bootloader — and that alone is worth knowing: it **parses the new 16 MB partition
table** (nvs 0x9000 · phy_init 0x19000 · otadata 0x1A000 · ota_0 0x20000 4 MB · ota_1
0x420000 4 MB · `t9_dict` 0x820000 576 KB · `t9_dict_he` 0x8B0000 2 MB · littlefs 0xAB0000
5.3 MB), finds no factory app, takes `ota_0`, and loads all six image segments. Then the
**QEMU process itself segfaults** (rc 139) before a single app log line — no `cpu_start`,
nothing from `app_main`.

**Controls that rule out the obvious causes.**
- A stock `hello_world` (2 MB flash, no PSRAM) boots and runs in the same QEMU binary.
- `hello_world` rebuilt with the image's memory configuration — 16 MB flash, `CONFIG_SPIRAM=y`,
  `CONFIG_SPIRAM_MODE_OCT=y`, `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` — also boots.
- `hello_world` plus a 2 MB `EXT_RAM_BSS_ATTR` array (the same PSRAM-BSS shape as our model
  tables) also boots.
- Console config is identical in both images (UART0, USB-JTAG secondary), so it is not a
  console-routing artifact.

So the trigger is inside our image, and it is a **host-side crash, not a guest fault**: a
guest fault would print a panic and the `-d unimp,guest_errors` log would show it (it shows
only flash-file chatter). The last executed guest PCs before the crash, from `-d exec`, are
ROM addresses (0x4004a089 / 0x40043a3e), i.e. the app never reached its own first log.
No host `gdb` on this machine and the core-file limit cannot be raised, so there is no
backtrace; `xtensa-esp-elf-gdb` would only see the guest.

**Consequence.** Nothing about the device image's runtime behaviour can be asserted from
QEMU today, so the smoke-boot item in #37 is **not done**, and it cannot be claimed as
"just needs a board". The most useful next steps, in order: (1) reproduce with a QEMU build
whose host crash has a backtrace (or `ulimit -c` permitted) — that names the broken subsystem;
(2) bisect by loading our `qemu_flash.bin` with the app *replaced* by a hello-world app on the
same partition table (isolates app code vs. table/layout); (3) only then decide whether the
image needs to change or QEMU does. The guest-side evidence that **does** hold: the new
partition table is valid enough for the IDF bootloader to select OTA 0.

**Update (30/11, the backtrace): it is QEMU's PSRAM model, and the fix is already
upstream — nothing in the image has to change.** Core files are hard-blocked here
(`ulimit -Hc` is 0), but the espressif qemu binary ships **with debug_info**, so an
`LD_PRELOAD` SIGSEGV tracer (glibc `backtrace()` + `eu-addr2line`, no gdb needed) named the
frames with source lines: `psram_quad_read` inlined in `psram_transfer`
(`hw/misc/ssi_psram.c:440`) ← `ssi_transfer` ← `esp32s3_spi_txrx_buffer`
(`esp32s3_spi.c:149`) ← `esp32s3_spi_perform_transaction` ← `esp32s3_spi_write`
(`:387/:368`) ← `memory_region_write_accessor` ← … ← `do_st4_mmu` (`cputlb.c`). So a guest
32-bit store to the SPI controller register ends in the PSRAM device model; the host
dies there.

The registers and the device state say exactly what happened. The faulting instruction
is `movzbl (%rdx,%r12,1),%eax` — `ptr[s->addr + s->byte_count]` — with RDX = the base of
the 32 MB PSRAM RAM block and R12 = **-1**, i.e. a read one byte *before* the block
(`SEGV_MAPERR` at base-1). The `SsiPsramState` dump at that moment: `size_mbytes`=32,
`command`=0x0000 (**OCT_READ_SYNC**), `addr`=0xFFFFFFFF, `byte_count`=1, `state`=7
(`ST_PROCESSING`), octal emulation active. The pre-fix code is a signed comparison —
`int addr`, `off_t destination = s->addr + offset; if (destination < size_bytes)` — so a
32-bit address with bit 31 set (here four 0xFF address bytes shifted into the int) is
negative, passes the bound check, and indexes the RAM block at -1. Spurious bytes reach
the PSRAM at all because `esp32s3_spi_perform_transaction()` asserts CS0 and CS1
together, so a flash command on SPI1 is fed to the PSRAM model as well.

**The bisect that separates app from layout.** `hello_world` (rebuilt with this image's
exact sdkconfig — 16 MB flash, `SPIRAM_MODE_OCT`, `EXT_RAM_BSS`, `esp_psram` linked in)
loaded on the **same 16 MB OTA partition table** dies identically: same RIP
(`psram_transfer+0x490`), same R12=-1, same PSRAM state (command 0, addr -1, state 7).
The same `hello_world` on a 16 MB **factory** table (same flash size, same PSRAM config,
`-m 32M`) boots to `Hello world!` and prints its heap. Our own image on the same old QEMU
also boots to `app_main` when given `-m 8M` — and SIGSEGVs at `-m 4M`, `16M` and `32M`.
So the trigger is neither our app nor the 16 MB size nor the PSRAM-BSS shape: it is the
**OTA partition table** — the 2nd-stage bootloader's otadata write — with octal PSRAM
emulation on; `-m 8M` merely lets the out-of-bounds host read land in a mapped page
instead of faulting, which is not a fix. The earlier controls were all 2 MB/factory
layouts, which is why they never exercised this and why the record wrongly localised the
trigger "inside our image".

**The fix is upstream, and it postdates the pinned tool.** espressif/qemu commit
**013462106a, 2026-10-12**, "hw/misc/ssi_psram: wrap PSRAM addresses at the size of the
part" (PR #197) makes `addr` `uint32_t` and wraps every access with
`psram_wrap_addr()` modulo the part size (`psram_cs()` also dirties the whole region when
a burst crosses the end). Its message describes this crash exactly, including that the
bootloader's otadata write is enough to cause it. The installed
`esp_develop_9.2.2_20260417` — the version IDF 5.5.6's `tools.json` pins — predates the
fix by six months. Verified end-to-end: the released prebuilt
**esp-develop-9.2.2-20261109** (9/11) runs our unmodified `qemu_flash.bin` all the way to
`cpu_start` → `Found 32MB PSRAM` → `main_task: Calling app_main()` →
`dumbphone: dumbphone boot (esp32s3 image)`. No firmware or config change was made or is
needed.

**Consequence.** #37's smoke boot is blocked on the **tool**, not on the image: install
the 20261109 qemu prebuilt under `~/.espressif/tools/qemu-xtensa/` (`env.sh`'s glob picks
the newest by name; it needs no library the existing local libslirp path does not already
provide) and `just run-qemu` boots. Two side notes for whoever touches the harness next:
`idf.py qemu` hardcodes `-m 32M` (our N16R8 board has 8 MB PSRAM; `--qemu-extra-args`
cannot override it because QEMU keeps the first `-m`), and at `-m 32M` the fixed build
boots but warns `Virtual address not enough for PSRAM, map as much as we can. 29MB is
mapped` and the storage backend's `esp_mmu_map` fails — `-m 8M` gives a clean boot and is
the board-true value, but it is not what unblocks the item.

## 27. The modem is a VoLTE-only Cat.1, and the risk to retire first is the IMS profile (29/11, #39)

The research note is `docs/cellular-design.md`; this entry is only the consequential choices in it.

**Israel has no CS path left.** The MoC's revised outline (14/12/2025) freed 800/900 MHz on
1/2/2026, kept only an emergency-only 2G net to end-2028, and Partner ended 2G service 30/4/2026.
So a new device's voice is VoLTE or nothing, its SMS arrives over LTE (NAS or IMS), and the
LTE-M/NB-IoT parts the carriers recommend for M2M are excluded on principle: they cannot call.
The band question is then trivial — every Israeli network's 4G is B1/B3/B7.

**Module: Quectel EG915U-EU.** Cat.1 (10/5 Mbps is more than we need), B1/3/5/7/8/20/28, VoLTE a
listed series feature, analog audio pins (a handset with no codec chip) plus PCM/I²C if the S3
ever takes the audio, LGA at 23.6×19.9 mm, 1.2–1.5 mA in LTE sleep. Rejected: M65 (2G, dead),
SIM7080G (no voice), A7670E (half the price but voice/VoLTE unconfirmed across near-identical
variant names — needs written confirmation before a board), SIM7600E-H (**bought for the bench**:
Cat.4 we don't need, but it is `esp_modem`'s best-supported model and proves audio + VoLTE in an
afternoon). EC200U-EU is the second source if Quectel's IMS baseline matters.

**The real risk is the operator IMS profile, not the silicon.** Quectel certifies VoLTE per
operator, and Israel is not a typical Quectel IoT market; the plausible failure is attach + SMS
working while `ATD` returns `NO CARRIER`. That is retired with a HAT, three prepaid SIMs (one per
network) and one evening, **before any PCB** — §4 of the note is the checklist. If a network fails,
the order is: carrier IMS image → EC200U-EU → a decision with Eli, never a guess.

**VoLTE and SGs-SMS cannot coexist on this module when the operator lacks SMS-over-IP.** A Quectel
forum report shows `AT+CMGS` stalling the AT port for 1–3 minutes while the module tries SMS-over-IMS
and falls back; `AT+QIMS="DISABLE"` fixes SMS and kills VoLTE, and Quectel's answer is that this is
by design. Consequence: SMS send is asynchronous on the modem task with a 180 s timeout and one AT
command in flight, never on the UI task. §5.

**Power: 3.8 V, 3 A, droop ≤ 400 mV.** Quectel's own number ("supply sufficient current of 3.0 A at
least"), with a 100 µF low-ESR + MLCC array at the pins, star routing, and no reliance on a USB
port: 500 mA against a 2 A burst is a mid-PDU reset. The device therefore runs from the battery and
USB only charges it (power-path charger), the cell must be ≥ 2500 mAh at ≥ 0.8 C, and the bulk cap
covers ~200 µs at 2 A (Q = C·ΔV, 1000 µF × 0.4 V) — the cell and regulator must answer inside that.
The module's real burst profile is **not published** (the HD table is TBD), so the first bench task
is a scope and a shunt.

**No LTE data in v0.** Wi-Fi already carries the relay; PPP costs ~30–40 mA plus the 2400 MHz-Wi-Fi
vs B7-uplink-2500–2570 MHz coexistence problem, for a feature nobody sees until the phone leaves the
house. The radios alternate instead: Wi-Fi with the screen, modem for SMS/voice, Wi-Fi off in a call.

**`hal_modem.h` must stop being a poll API.** `hal_modem_sms_read()` contradicts the event contract
(`firmware-architecture.md`, `tr_poll`); §6 of the note gives the replacement shape — a state enum
with `IMS` in it, an event queue, `hal_modem_sms_send()`, `hal_modem_call_dial()`, and a status
snapshot — plus `model/sms_pdu.c` as pure, host-testable code (the `model/t9.c` pattern) and
`transport_sms.c` emitting the same `TR_EV_MESSAGE` events as WAHA so the store never learns where a
message came from. That is #38's work, not this leg's.

## 28. The offline store is a journalled event log, and the model's own capacities bound it (29/11, #38)

The issue asks for a LittleFS cache of chats + SMS with store-first boot, bounded and power-safe.
The part that can be built and proven without the board is the store itself, so that is what landed;
the backend and the SMS transport are recorded as remaining (below).

**The record is the event, not the row.** `model/store.c` journals the `tr_event_t` that
`model/sync.c` just applied — CHAT, MESSAGE, ACK — and replays it through the same `sync_apply()` at
boot. Two consequences worth keeping: the journal and the live model cannot disagree about what a
message is, and an SMS needs no separate path (it arrives as the same event, so it caches the same
way, with no relay in the loop — the issue's point 1). Replay runs with a guard so it never journals
itself; the test asserts the log does not grow on a reboot.

**Row state that changes without an event is journalled as a row.** A fresh message raises the unread
badge and opening the chat clears it — neither is a transport event. `store_journal_row()` writes the
live row as a CHAT record for exactly those two calls (sync.c after a bump, `ui_shell.c` after a
read), otherwise a reboot would resurrect a cleared badge. Rejected: carrying an unread delta on the
MESSAGE record — it replays the bumps but not the clears, and the failure is invisible until a user
reads a chat and reboots.

**Power safety is framing, not fsync.** Each record is `magic | kind | len | CRC32 | payload`; replay
stops at the first record that does not check out and trims the file to the valid prefix. One
`hal_storage_append()` call is one write, so a cut can only shorten the tail. Compaction writes a
snapshot to `<journal>.tmp` and renames it into place (`hal_storage_rename`), so a cut either keeps
the old journal or swaps in a complete new one — never a half-written cache.

**The bound is the model, and compaction preserves list order.** A snapshot cannot exceed the model's
capacities (32 chats × 24 messages × ≤256 B ≈ 270 KB against a 512 KB journal cap), so compaction
always fits; the eviction path (drop the oldest conversation first, per the issue) is a two-pass
safety net that only decides anything if those limits are ever raised. Pass 1 picks the keep-set by
recency, pass 2 emits in **model order** — a compaction must never reshuffle the list the user is
looking at, only ever shrink it.

**Flat file name, and `hal_storage` grew three calls.** The journal is `offline.log` in
`HAL_STORAGE_USER`: the host backend does not create directories and an NVS key truncates at 15
characters, so a nested path would work on neither. `hal_storage.h` gained `append`, `rename` and
`size`; the NVS implementation of append is read-grow-write against its 4 KB blob cap, i.e. explicitly
a stopgap — the 5.3 MB `littlefs` partition in `partitions.csv` is where this file is meant to live.

**Evidence on the host.** `--transport none --data <empty json>` boots the simulator with no
transport and no chat source; with the journal present the chat screen and a conversation are
**pixel-identical** to the fixture-driven render, and with the journal moved away the frame changes.
That is the issue's acceptance criterion ("boot with Wi-Fi and the modem off") as far as a host can
show it. 296 host tests, 91 goldens AE=0, `build-s3` links.

**Remaining from #38** (needs the board, or a build dependency that is not present): the LittleFS
backend behind `hal_storage` (an `esp_littlefs` managed component, not in the tree); `model/sms_pdu.c`
+ host tests (hardware-free, specified in `docs/cellular-design.md` §6/§13); `transport_sms.c`
against `hal_modem.h`; and the SMS compose/send path, which waits on #25's compose row.

## 29. The SMS codec is pure, strict, and it refuses rather than guesses (29/11, #38)

`model/sms_pdu.c` + `sms_pdu.h` is the whole PDU layer: TP-DELIVER decode (GSM-7, UCS2,
8-bit), TP-STATUS-REPORT decode, and TP-SUBMIT encode with concatenation. No HAL, no LVGL,
no transport, so it is tested on the host exactly like `model/t9.c` — the point is that
`hal_modem.c` on the board has no encoding decisions left to make. 70 host checks, 366 total,
91 goldens AE=0, `build-s3` links.

**Scope is the codec, not the modem.** AT commands, the state machine, `hal_modem.h`'s
replacement and `transport_sms.c` stay where `docs/cellular-design.md` §6 puts them. The codec
answers one question — bytes in, fields out — which is the only part of the cellular path that
can be finished and proven before the HAT exists (§13 M0).

**Every submit asks for a status report (TP-SRR = 1).** The store's ack scale
(`PENDING → SERVER → DEVICE`) is driven by the TP-ST report; `+CMGS: <mr>` only proves the
modem accepted the PDU. A report with `TP-ST < 0x20` is delivered, anything else is a failure
the transport logs. `sms_pdu_decode_report()` hands back `mr`, so the report is matched to the
submit the modem gave that reference to.

**No TP-VP field (VPF = 00).** The operator default is a sane validity period and the app has
no "send later" feature; one less field to get wrong also means every submit PDU is 1 octet
shorter, which is why `tpdu_len` for a 10-character message is 22.

**Encoding choice is per message and never mixed.** GSM 03.38 when every character is in the
alphabet, UCS2 as soon as one is not — a Hebrew word costs 2 bytes a character, so the whole
message rides UCS2 (§10). Extension characters (`€ { } [ ] \ ~ ^ |` and form feed) cost **two**
septets, so a euro-laden message segments sooner; that is the wire cost, not a bug. Splitting is
153 septets / 67 UTF-16 units per part with an **8-bit** concat reference (0x00, ref, total, seq)
— 255 parts is six times the send cap, and 16-bit references are decoded but never generated.
An astral character is never split across parts.

**8-bit DCS is decoded as Latin-1.** It is lossless for text and cannot fail; a WAP/OTA push will
render as mojibake rather than crash, which is the honest behaviour for "we do not implement a
push parser". A compressed DCS (bit 5) is **refused** with `SMS_PDU_EDCS` — decompressing is not
implemented and guessing is worse than an error.

**Failure is a return code, and text is never silently cut.** `sms_deliver_t.truncated` flags a
text that hit the 512-byte buffer; the encoder returns `SMS_PDU_ETEXT` instead of truncating, so
the send path can add its own marker (§10: "longer text truncates with an explicit marker"). The
caller keeps the raw hex for `SMS_PDU_EHEX/ELEN/EDCS/EENCODING` and renders "undecodable SMS".

**Two lengths that are easy to get wrong, and how they are pinned.** (a) With a 6-octet UDH the
text starts at bit 49, not 48 — both directions use one bit cursor, and the `0x90` fill-bit vector
in the tests is the guard. (b) The SCTS timezone sign lives in bit 3 of the seventh octet, i.e.
inside the tens-digit nibble; it is cleared before the digits are read, and the result is converted
to unix seconds here so rendering stays the UI's job. `SMS_PDU_HEX_MAX` is 352 because a 12-octet
SMSC plus a 159-octet TPDU is 172 octets — the full-size 7-bit concat part test caught a 320-byte
buffer being one octet short.

**Not yet written, deliberately:** `transport_sms.c` (needs `hal_modem.h`'s event contract on the
board), the SMS compose/send seam (waits on #25's compose row), and reassembly policy — the codec
reports `ref/total/seq`, the store decides what to do with parts that never complete.

---

## 27b. The frames stop reading this machine's chats.json (29/11, issue #47)

`firmware/host/data/chats.json` is git-ignored, holds Eli's **real** WAHA list (12 chats), and until
now every scene with no `--data` rendered from it (`CHAT_DATA_PATH` in `host/CMakeLists.txt`). Two
consequences, both bad: the committed `chat`/`home`/`unread` and panel-size frames were pictures of
his correspondence — **published with the repo** — and from a clone the same scenes render the
committed sample fixture instead, so 47 frames could not be reproduced and the gate was only green
in this worktree (leg 25's finding).

The cure (leg 26 started it before it was cut off): **`golden.sh` pins
`fixtures/chats.sample.json`** for any recipe that names no `--data` — one place, so a new scene
cannot quietly depend on this disk — and the recipes that read chat data say so themselves, because
a line in `scenes.txt` is a promise about how its frame is made. `chat-hebrew` gets its own invented
fixture (`fixtures/chats.hebrew.json`), so the RTL frame stops coming from real Hebrew messages.
33 frames are re-shot from the sample data; that is a legitimate frame move (the data source is the
change) and they are named in the commit.

Rejected: passing `--data` on every recipe and no default (the belt is what makes the next recipe
safe); and committing a "gate copy" of the real list (still his chats, still published).

Measured: the tree renders identically with `host/data/chats.json` deleted; from a clean
`git archive HEAD` checkout `just check` is 129 goldens AE=0 + 744 tests. Four dead scene lines
(`speeddials`, `heldpress` and their `-cycled` variants) were dropped in the same commit: their pages
left the registry with #23's slice and the lines had no committed frame, so they had been counting
two permanent failures.

---

## 28b. Privacy of the published screenshots — closed (Eli, 30/11 10:15)

Eli: *"You can drop privacy concern risks for now. A couple chat names in a screenshot is okay."*

Context: #47 sanitised the gate so committed frames are rendered from the invented fixture rather than
`host/data/chats.json`, and this morning's audit and my notes still carried an open item — whether the older
commits on the public mirror (which do contain frames shot from his real chat list) should be rewritten.

**Decision: no history rewrite.** The gate stays strict — a scene must never read the machine's real chats,
because that also makes the frames unreproducible — but a chat name or two surviving in an old screenshot is
acceptable and not worth rewriting published history over. Do not re-raise this as a blocker; do keep writing
new frames from fixtures, and keep gh-pages frozen (a separate, unchanged rule).

---

## 29b. Phase 0 gate: the LVGL kerning cache is off, and the appearance pass now covers
every page that holds a role face (1/12, leg 3 of the roadmap relay)

Writing `test_mem_budget_and_font_lru` (roadmap §4 Work Item 7/Gate) — 23 screens, then every
face × size the Settings rings offer, then the three invariants — surfaced two bugs the app could
not reach by hand and would have reached on the device.

**A. LVGL 9.4.0's tiny_ttf kerning cache corrupts its own red-black tree.** `lv_cache_compare_res_t`
is `int8_t`, and `tiny_ttf_kerning_cache_compare_cb()` returns *glyph-index differences* rather than a
sign. Any pair whose indices differ by more than 127 is ordered wrongly (`300 - 100 = 200` → `-56`), and
a difference of exactly 256 compares *equal*, so `lv_rb_find()` can miss a node that is in the tree.
`lv_cache`'s add path then evicts forever: `remove_cb()` cannot find the victim, so `cache->size` never
drops, `get_victim_cb()` hands back the same entry, its `free_cb` runs again — the host test hung after
256 kerning pairs and drowned in double frees. Diagnosed by sampling the live process (`eu-stack`
showed `cache_add_internal_no_lock` → `remove_cb` → `lv_rb_find`), then by patching the comparator to a
sign in the local vendor clone (hang gone, and the frame deltas below proved the cache had been returning
*wrong* kerning entries). `firmware/vendor/lvgl/` is a gitignored clone, so a patch there would not
survive a fresh clone.

**Decision: `LV_TINY_TTF_CACHE_KERNING_CNT 0` in both tracked `lv_conf.h` files** (host and device) — the
cache is not built at all, and `ttf_get_glyph_pair_kerning_width()` takes its own uncached branch, which
runs the *same* `stbtt_GetGlyphKernAdvance` math. Consequences: correct widths for every pair (three
frames moved and are named below), no rb tree to corrupt, and ~21 KB of LVGL heap per cached face
reclaimed (256 entries × entry+node+rb node) — which is what brings the peak under the 512 KB ceiling
(435,330 B with 8 faces live). Cost: a kern lookup per adjacent glyph pair per text layout instead of a
hash hit; stb_truetype's kerning lookup is a short binary search, and the device's text layout is not hot
enough for that to matter. Rejected: shrinking the kerning count (still truncates), patching the vendor
clone (not reproducible from a clone), and leaving `max_size` at 256 with a bigger LVGL ceiling (hides
the bug and spends the whole budget).

**B. `appearance_apply()` skipped two pages that hold role faces.** `ui_compose_restyle()` and
`ui_flavourtext_restyle()` existed but were never called, so after a font change the composer's TEXT/
ICON labels and the flavour line's CHROME_S labels kept the *old* face pointer. Once the 8-slot LRU
evicted and `lv_tiny_ttf_destroy()`ed that face, those labels pointed into freed memory — the test
segfaulted on the next draw. Both calls are now in the pass, in module order after `ui_quick_restyle()`.
This is a live bug on the device, not a test artifact: change a font in Settings, cycle enough faces to
evict, open the composer → use-after-free.

**Frames moved (both are the kerning fix, verified by rebuilding with the cache re-enabled: `menu-grid-maps`
returns byte-identical at 256):** `menu-grid-maps` (272 px, a 20×23 box at 41,99 — the maps pin rasterises
at a corrected advance), `quick-tap-sound` and `quick-silent` (153 px each, a 26×20 box at 265,166 — the
speaker/× icon pair). All three rewritten through `golden.sh update`; the other 148 frames re-shot
byte-identical, so the move is exactly these three. `dp_lv_malloc()` stays PSRAM-tagged per roadmap §4
item 7, which is why the internal-SRAM assertion reads 0 on the host model.

Measured: `just check` green — test-host 1465 passed (1343 in the ASan build, where this full-app test is
excluded like the other view tests), test-waha 23, `budget_check` PASS (SRAM +20,173 B, PSRAM +2,386,912 B),
151 goldens OK, qemu boot `internal_sram_free >= 65536`, S3 + web builds clean.

---

## 30. Phase 1: `g_list_pool[3]`, `g_modal_stack[4]`, and generic LIST `.menu()` dispatch are deliberately DEFERRED
(1/12, leg 27 of the roadmap relay — Phase 1 audit major M2)

Leg 7 (`288d282c`) implemented the Phase 1 registry (per-page exported `const ui_page_t`, `ui_pages[]` indexed by
`ui_screen_id_t`, kind dispatch for PREVIEW/EDITOR/APP_VIEW, lazy page construction, row pooling, bubble pooling)
but deferred three of the roadmap's F2 work-item-2 items:

1. **Shared 3-slot `list_page_t` pool (`g_list_pool[3]`)** — `firmware/ui/ui_menu.c:80,130` still defines
   `#define LIST_POOL UI_PAGE_COUNT` (23) with a static `g_pool[23]` of 4.24 KB each
   (`286,948 B` in `.ext_ram.bss`, the second-largest symbol in the image). List pages are still built and cached
   per page, not through a shared pool.
2. **`g_modal_stack[4]`** — no modal stack exists (`grep -rn g_modal_stack firmware/` is empty). LOCK / QUICK_SHEET /
   SIDEBAR and future modal pickers are not backed by an input stack, so background keys can leak through a modal.
3. **Generic `UI_PAGE_KIND_LIST` `.menu()` dispatch** — `firmware/ui/ui_shell.c:977` only self-checks that LIST pages
   expose `.menu()`/`.list`; the shell never auto-binds a `pg->menu()` to a pool slot. List-page key routing,
   activation, and category-strip cycling stay per-page (wrapped through the page's `activate`/`cycle` callbacks),
   which is what the 151-scene golden gate verifies today.

**Trigger:** `docs/audits/phase1-audit-2026-12-01-carbon.md` M2 ("Deferred Phase 1 items ... remain claimed as
delivered in `docs/roadmap-v1.md` (incl. D-04 & Phases 5/7) with no Phase 1 `decisions.md` entry", confirmed at
`58262e06`; zero `g_modal_stack` or `g_list_pool` symbols).

**Why (honest cost/benefit, not "later"):** the code is the reality — the registry, lazy build, row/bubble pooling,
and editor BACK dispatch are all shipped and green. Shrinking the pool to 3 slots saves ~227 KB of static `.ext_ram.bss`
(23 slots → 3) and is real work: with per-page `build` callbacks kept, ~120 KB of the Phase 1 win is already banked
at boot (`lvgl_boot_kb = 142`, 2 boot pages, both asserted). The deferral is deliberate because (a) Phase 5's
`UI_SCREEN_FORWARD_PICK` (`kind = UI_PAGE_KIND_MODAL`, reusing `g_list_pool[2]` over `chats.idx`) is the only
planned consumer of the 3-slot pool, so the 3-slot boundary has never been exercised by a failing test — the
honest cost of deferring it is one extra static pool of 20 unused slots (`~227 KB`), not correctness; and (b) a
modal input stack is genuinely new input-routing code that can only be validated against a real modal page — there
is none yet, and Phase 5 is the right place to build it rather than speculating against a pool nothing uses.

**What must be re-checked before Phase 5 and Phase 7 depend on it:**

- Phase 5's Forward picker (`ui_forward_pick.c`) needs the `UI_PAGE_KIND_MODAL` dispatch and a real modal stack —
  build both there (do not reuse the 3-slot pool claim). Phase 5's `chats.idx` lookup should route through the
  LIST dispatch or an explicitly pooled slot; the `g_list_pool[2]` reference in the roadmap is stale until the
  modal work lands.
- Phase 7's Transit arrivals rendering relies on `g_list_pool[0]` — same stale reference; Phase 7 must implement
  the 3-slot pool (or a pool slot assignment) before claiming it.
- Phase 5's preconditions must add `UI_PAGE_KIND_MODAL` as an explicit dependency (it currently lists it as
  "landed"); update the precondition line when the deferral is closed.
- Until then, Spare-Lane Stage 5 (Connectivity submenus) must be re-scoped: the "0 LVGL widgets at boot, 0 wrapper
  functions" claim only holds via the shared 3-slot pool, which does not exist yet. Stage 5's honest cost is one
  per-page `list_page_t` static buffer per new page (~4.24 KB each) plus a wrapper.

**Status of the roadmap's three claims:** recorded here as deferred/deliberate; `docs/roadmap-v1.md` is amended to
match (Phase 1 work items 2–3, the Gate, D-04, Spare-Lane Stage 5, Phase 5 preconditions, Phase 7 item 1).

---

## 31. Phase 1 audit major M4: LVGL heap ceiling is `614,400 B` payload, and the `rec_hdr_t` overhead is a named, bounded cost
(1/12, leg 27 of the roadmap relay)

**Trigger:** `docs/audits/phase1-audit-2026-12-01-carbon.md` M4 — `bf3b2ec4` raised `constraints.json:lvgl_heap_max_bytes`
to `614,400 B` (measured peak `590,648 B`; `test_host.c` enforces through generated `dp_constraints.h`) without
amending `docs/roadmap-v1.md` (still `540,672 B` in lines ~101 and ~125), and `dp_mem_budget.c` counts only the
**requested payload** size (`live_bytes[region] += size` in `track_alloc()`, `dp_mem_budget.c:64-78`), omitting the
32-B `rec_hdr_t` (`sizeof(rec_hdr_t) == 32`, `dp_mem_budget.c:31`) that is allocated alongside every block
(`total = sizeof(rec_hdr_t) + size`, `dp_mem_budget.c:93`). Real LVGL SPIRAM liveness therefore exceeds
`lvgl_heap_max_bytes` by `32 B × live block count`.

**Decision — the ceiling measures payload, and the header cost is named and bounded, not silently absorbed:**

- `docs/constraints.json` is the single authority (roadmap Rule 3); `lvgl_heap_max_bytes = 614,400 B` (600 KB) is
  the enforced ceiling, set at `58262e06` from a measured peak of `590,648 B` — leave the number, do **not**
  raise it in this leg.
- The ceiling does NOT include `rec_hdr_t` headers. Headers are bounded by design: `32 B` × live blocks. At the
  measured gate peak (~1,900 live LVGL blocks per audit M4) that is **~60 KB**; the live block count is the exact
  instrument (`lv_mem_monitor_core()` in `dp_mem_budget.c` reports it via `mon_p->used_cnt`), so a future leg can
  reconcile the excess by measuring it directly. The audit's own numbers: `590,648 B` payload + ~60 KB headers
  ≈ ~650 KB real LVGL liveness at gate peak — the ceiling deliberately leaves ~23 KB of payload headroom
  (614,400 - 590,648) and does NOT absorb headers.
- **Do not** count headers into `live_bytes`/`peak_bytes` in this leg: that would silently change every ceiling
  and every test reading `dp_mem_peak_bytes()`, and it would make the Phase 0 "measured peak" numbers in
  `docs/constraints.json` unfalsifiable against their own history. If a future leg wants headers counted, it must
  name the measured block count and re-prove every ceiling in the same commit (roadmap Rule 3).
- Roadmap's Phase 0 gate line, D-04 row, and the Phase 2/3 exit-evidence lines are amended to point at
  `docs/constraints.json` (Rule 3), not to a hardcoded number.

**Cost of reversal:** low — re-checking depends on one measured value and one documentation edit.

## 32. The frame-alloc gate measures two things per scene, and judges every pass (2/12, audit B3 + M5-R2)

The round-2 audit (`docs/audits/phase1-audit-round2-2026-12-01-carbon.md`, **B3**) proved the Phase 1 gate was
decorative: a planted `lv_malloc(64)` in `rebuild_rows()` and in `build_chain()` both passed all 151 scenes, a scene
that printed no `[frame-allocs]` line passed silently (`if [ -n "$steady" ]`), and a two-pass render was judged on
`tail -1` only. **M5-R2** is the governance half: `docs/roadmap-v1.md` still demanded `steady_state_max_frame_allocs: 0`
and a global `dp_mem_frame_allocs() == 0`, while `docs/constraints.json` had already ratcheted to per-scene totals with
no decision record. Both are closed here.

**What is measured.** Every tracked allocation is classified by *call context*, not by subsys tag:

- **render** — made inside the LVGL render call. `ui_shell_run_iteration()` brackets `lv_timer_handler()` with
  `dp_mem_enter_render()`/`dp_mem_exit_render()`, and the four vendor classes that also allocate outside it
  (tiny_ttf glyph fills, `lv_label_refr_text` measurement, object-local and shared style prop-array growth) are
  bracketed by `vendor/local-patches/*.patch`, applied by `just patch-local-lvgl`. That is the *complete* deviation
  from the pinned LVGL v9.4.0 tree — nothing else in `vendor/` differs, and `vendor/` itself stays gitignored.
- **app** — everything else. This is the contract: app-side steady-state allocations are the leak class the gate
  exists to catch, and LVGL's draw-time churn must never be able to hide one (or to be mistaken for one).

**Why per-scene, not one global zero.** LVGL's own draw-time allocation is not zero and never will be: a scene's
first paint fills the glyph cache and grows style prop arrays. Those numbers move per scene (59 → 3,132 at this HEAD)
and are bounded per scene in `steady_state_max_frame_allocs_by_scene`. The app side is the honest zero: 94 of the
151 scenes measure **exactly 0** app allocations across every steady tick and must stay there. The other 57 change
label text or grow a list on a steady tick (a sidebar open, a typing echo, a slider caption, a settings list reaching
its 33rd row), and
`lv_label_set_text` always re-copies into a fresh buffer, so they carry a numbered app ceiling in
`steady_state_max_app_allocs_by_scene` — the number of text writes the scene legitimately performs, nothing more.
The alternative (a global `== 0`) is not met at this HEAD by any honest measurement, and the previous gate only
passed because it armed after the injected input and looked at idle ticks.

**What is excluded, and only this.** Two things, both page *construction*: the tick that builds a first-visit lazy
page (`ui_shell_built_page_count()` rises across it), and boot ticks (excluded by the arm point, which is the
one-time-init boundary). **The tick immediately after a build is measured** — the audit found the old
`g_just_built_page` grace hiding ~500 allocations on `Tick T+1`. Every render pass of a scene is judged, not the last
one, and the marker line is mandatory: a scene that prints none, or a malformed one, fails naming the scene.

**How to tighten, and how not to.** The app table is a ratchet, not a budget: the target is 0 everywhere. The path to
it is to stop the text-write allocation itself — a fixed-size per-label text pool (or `lv_label_set_text_static`
against a stable buffer) so a text change stops allocating — then move each scene that reaches 0 to 0 in the
`docs/constraints.json` table, in the commit that proves it (Rule 3). Raising a number requires the same proof.
`DP_ALLOC_BASELINE=1 ./golden.sh check` re-derives the table (it judges nothing and writes nothing), and
`DP_APP_ALLOC_TRACE=1` names every steady-state app allocation with a resolved backtrace.

**Rejected:** (d) pre-creating every `MENU_MAX_ITEMS` (33) row slot at list build time to keep the 10 settings/menu
scenes at an app count of `0`: it is the obvious fix and it works on the app side, but it costs ~1 MB of LVGL live
widget memory — `test_mem_budget_and_font_lru` measured 1,651,790 B against the 614,400 B ceiling (592,832 B with the
pre-create removed). Budgets are not opinions, so the 10 scenes carry a 70-allocation ceiling instead, and the real
fix stays the bounded row pool (`decisions.md` §30).
(a) keeping a single global `== 0` and letting the gate stay red — it would have blocked every later
phase on a number the tree cannot honestly meet; (b) exempting input ticks — that is exactly what B3 attacked;
(c) counting only `dp_mem_frame_allocs()` and treating render churn as app churn — it makes a 2-allocation app leak
invisible inside a 1,000-allocation render scene, which is the original defect.

**Cost of reversal:** low for the code (one counter split in `dp_mem_budget.c`, one bracket in `ui_shell.c`, one
table in `docs/constraints.json`), high for the vendor story — removing the bracket patches means the split must be
re-derived another way, and re-tagging LVGL invalidates all four patch files. Reversing the *table* alone is cheap:
it is generated by `DP_ALLOC_BASELINE=1 ./golden.sh check`.

**Leg 35 (2026-12-02): the frame-alloc gate's render window narrowed to the draw call.** Audit B2-R3 found
that `ui/ui_shell.c` wrapped the *entire* `lv_timer_handler()` call in `dp_mem_enter_render()`/`exit_render()`,
so everything LVGL dispatches inside that call — touch callbacks (`on_row_tap`, `arrow_tap_cb`,
`on_tile_tap`), key handlers and app periodic timers (`cmp_timer_cb`) — was booked as `render_allocs` and
`app_allocs` was permanently 0. The whole B3 gate was a coincidental pass.

**Fix:** the render window is now exactly the display refresh. `ui_shell_init()` re-points the display's own
refr timer callback (`lv_display_get_refr_timer()` / `lv_timer_set_cb()`) to a local `ui_shell_refr_cb` that
brackets `lv_display_refr_timer()` in `dp_mem_enter_render()`/`dp_mem_exit_render()`; the per-iteration
`lv_timer_handler()` call is left dispatch-only — no bracket — so touch/key/timers happen outside the window
and every app-side steady allocation is visible again. LVGL's animation node (`lv_anim_start`, reached from
the scroll throw animation and the compose lock-lift) is LVGL's own draw-time machinery, so a fifth
vendor/local-patches patch brackets it render-side too. `dp_mem_enter_render`/`dp_mem_exit_render` are no longer
in `model/dp_mem_budget.h`: app modules must not call them; they live in the internal `model/dp_mem_render_window.h`
(not included by any app module; the vendor patches keep their own externs). The frame-alloc bracket is
`_Thread_local` so a worker thread cannot inherit the flag.

**Cost of this change:** four scenes that were 0 in the app table (swipe-scroll, callhist-scroll, contacts-scroll,
conv-scrolled, compose-voice, quick-bright, quick-volume) now pass because the steady-state churn was in
`lv_label_set_text` (which reallocates the text buffer on every call) inside paint paths; those paths now poll
the unchanged text out before setting it (`set_label_if_changed` in ui_compose.c, ui_home.c, ui_leaf.c, ui_shell.c,
and the existing one in ui_quick.c, now used consistently). Four scenes are not fixed by that — they record genuine
per-interaction repaints, and carry a raised ceiling with the measured count: `compose-tap-voice` 1→2,
`compose-voice-touchlocked` 0→2, `quick-tap-sound` 5→6, `wallpaper-select-tap` 0→2 (a tap or swipe flips the mic/ringer
word, the candidate name or the home hint, which is the interaction's own work). Everything else stays at its slot.

**Proof this works:** two new fault injections land and are correctly failing (`lv_malloc(64)` inside `on_row_tap`
and inside a timer callback) — see the leg 35 commit body and the session log; the prior injections still fail;
the clean tree is green. Per-scene counts that moved: swipe-scroll, callhist-scroll, contacts-scroll, conv-scrolled,
compose-voice, quick-bright, quick-volume all went 0→0 with the scenes now passing (their previous 0-app laundering
is what they revealed); compose-voice-touchlocked, compose-tap-voice, quick-tap-sound, wallpaper-select-tap carry
their new measured counts.

**Leg 40 (2026-12-02) — governance correction (M5-R3), appended, not rewritten.**

The two scene counts recorded in this section's earlier text are both stale at HEAD (`cef4be94`) and do not match
the enforced table in `docs/constraints.json`: "104 scenes" (roadmap) was an early, pre-leg-35 figure that was
never re-measured; "94 of the 151 scenes are at exact 0" (this section and `constraints.json` line ~201) was the
leg-31 measurement, before leg 35's render-window narrowing and the four raised ceilings (`compose-tap-voice`,
`compose-voice-touchlocked`, `quick-tap-sound`, `wallpaper-select-tap` — 0→2/0→2/5→6/0→2). The measured table at
HEAD: **92 scenes at exact 0 / 59 scenes non-zero / max committed ceiling 129** (`compose-scrolled`; measured 128
this run — `DP_ALLOC_BASELINE=1 ./golden.sh check`). The 59 non-zero scenes carry the number of label-text writes
and lazy row-slot creations the scene legitimately performs on steady ticks — not "only text writes" as the old
rationale claimed; the 10 settings/menu scenes carry a 70-allocation ceiling (10 new rows x 7 child widgets, the
lazy growth the pre-create-33-rows alternative would have paid for at 1,651,790 B LVGL peak vs the 614,400 B
ceiling — see option (d) above). Also corrected: `constraints.json`'s `steady_state_max_frame_allocs_by_scene`
rationale still said every steady-state allocation was `lv_refr`/`lv_draw` — the honest statement is that
steady-state totals are LVGL render/show classes plus app-side allocations (counted separately against the app
table). Nothing enforced changed in this leg: the 92/59/129 table in `docs/constraints.json` is untouched.

**Leg 42 (2026-12-02) — m4-R3 wallpaper canvas lifecycle: release when NONE, re-create on demand.**

Audit m4-R3 found that the 267,520 B wallpaper canvas + buffer was allocated on the first `show_candidate()` of
any design and retained forever — even with the design kept at NONE, where the home screen's render path
(`ui_home_restyle` → `ui_wallpaper_hide`) would be a no-op. Measured: the canvas is
`320 x 480 x 2 B` (RGB565) = **307,200 B** on the S3 page-buf path, sitting in ext-RAM on the real device; the
static ceiling is 3,407,872 B (`psram_static_bss_max_bytes`) and the remaining headroom today is +2,117,408 B,
so the retention would consume ~9 % of the static budget for zero benefit when no design is shown. It also kept
the Z-order bug at the gate headline: the candidate `g_overlay` (the OK/Cancel buttons) was never lifted above
the mask the canvas applied, so picking the currently-shown wallpaper behind the overlay left the buttons
covered.

**Fix:** `ui_wallpaper_hide()` now deletes the canvas and frees the buffer when the design is NONE — the
home screen with no wallpaper allocates nothing at rest. Reduced canvas to none; re-created on the first
`show_candidate()` for the resumed design (the wrap scene's one-time preview re-create, measured 5 app allocs
vs the ceiling of 2 it carried, so `wallpaper-select-wrap` is bumped to 5 in
`docs/constraints.json` with this reason). The Z-order fix is in the same place: `show_candidate()` now calls
`lv_obj_move_foreground(g_overlay)` after `ui_home_restyle()`, so the OK/Cancel overlay is never hidden behind
the canvas or the home hint. Alternative considered and rejected: keep retention for "allocations are free at
steady state" — that is true for the app-side counter (1 alloc per tick, measured constant) but it is a lie
for the *static* byte budget on the device, where the canvas would sit in ext-RAM unowned by any visible
feature, indefinitely. Release-on-NONE is the only option that makes the audit's "release and document"
sentence true.

**Cost of this change:** the first preview tick after a release pays a real allocation (~307 kB canvas +
267,520 B page-buf-side buffer, one lv_img_create + one lv_draw) instead of a no-op — deliberately, so the
release path is never measured as a free lunch. The wrap scene's per-scene app ceiling carries the new number
(2 → 5, the 3 app allocations that re-create the canvas + the 2 lazy-create `lv_obj_create` children that the
first preview tick also performs). Re-templating the 10-app ceiling is deliberately not done for the OTHER
wallpaper-select scenes (tap, none, city): their ceilings (2, 0, 0) are measured 2, 2, 0 and are unchanged.

**m1-R3 + m5-R3 — the compose bottom row must re-anchor to the field height, and the field must tell its owner.**
`on_line_tap`/`on_pill_tap` collapse the ribbon (`f->candidate_count = 0` + `set_ribbon(false)`) in
`ui_field_view.c` but never informed `ui_compose.c`, so the compose box was stranded 34 px above Send. Fix:
the field now fires a `change_cb` (`ui_field_set_change_cb`) whenever the line actually changes height
(picker path in `field_sync`, and the end of `field_sync`), and `ui_compose.c` wires
`on_field_change` → `on_compose_change` → `layout_page()` → `ui_compose_anchor(height)` — bottom-anchored
geometry, re-derived on every meaningful change. The new headless test (`test_compose_reanchors_after_pill_tap`)
pins the regression: type "4663", take `(h, y)` before the pill tap, commit + refresh (the pill-tap sequence),
assert the ribbon collapsed and `y_after > y_before` (the box moved DOWN to the page bottom edge). The hold-#
golden frame moved (the intended commit-on-toggle behavior — see the commit body).

**m2-R3 — toggle keyboard language mid-composition.** (a) `toggle_keyboard_lang()` (`ui_shell.c`) now commits
the pending composition (`ui_field_commit_pending`) and refreshes the field *before* flipping the language —
the committed text is visible and no raw digit-string (e.g. "46635" untranslated) leaks into the text.
(b) the learned-word user overlay is now filtered by script in `model/t9.c`: a Latin word learned under the
Latin engine (e.g. "dulen" 38536) is never served under the Hebrew engine — `word_is_hebrew()` classifies the
word, `want_hebrew = lang != LATIN`, and the overlay is skipped when the two disagree. Test:
`test_field_lang_toggle_mid_composition` (toggle commits + no raw garbage + pure-Hebrew new composition) and
`test_t9_user_overlay_script_filter` (Latin word hidden under Hebrew; `השלום` survives; no mixed-script
candidates anywhere in the filtered list). Alternative rejected: tag learned words with their language in the
`t9_user_word_t` struct — would mean a schema change in `t9_dict_build.py` and a new export/import format
(`"t9u <word> <uses>\n"` carries no tag today); the script filter closes the defect with no schema change.

**m3-R3 — virgin-tree build order.** `build-web` in `justfile` now carries `vendor` as a prerequisite (and
`t9-sample` starts with `mkdir -p build-host`); `build-s3` now carries `vendor` + `patch-local-lvgl`. The
fresh-clone failure mode (`build-web` on a virgin checkout: `t9_sample.base` FileNotFoundError because
`build-host/` did not exist, with `vendor` run separately and skipped) is fixed. Fresh-clone proof:
`git archive HEAD` → /tmp (no vendor/, no build-host/, no build-web/) → `just build-web` → rc=0, web/dist
written with all four artifacts.

## 33. Phase 3 — CONNECT: the `hal_ws.h` seam, one `transport_relay.c`, no duplicated bubbles (3/12, closing leg)

Phase 3 (commits `ee680fcf` → `9cd2a59c`) unified the relay transport across desktop (POSIX), the
WASM browser build, and ESP32-S3 behind one non-blocking `hal_ws.h` seam and one
`model/transport_relay.c`, while retiring the 1,677-LoC `transport_waha.c`, fixing the four relay-side
protocol bugs, and wiring Stage 4b opportunistic group sync. This entry records the choices.

**What was chosen, and why.**

- **The `hal_ws.h` seam** — `hal_ws_connect` / `hal_ws_send_text` / `hal_ws_poll_frame` / `hal_ws_close`
  behind one header, with three backends: `host/src/hal_ws_posix.c` (RFC 6455 over non-blocking POSIX
  sockets), `host/src/hal_ws_web.c` (the page-driven `web_relay_feed`/`web_relay_take_command` ring for
  Emscripten) and `hal/esp32s3/hal_ws_esp32.c` (ESP-IDF `esp_websocket_client`). Rationale: one opcodeable,
  non-blocking socket seam makes the transport target-independent; the alternative (per-target clients)
  is exactly the duplication we are unwinding.
- **One `model/transport_relay.c`** (moved from `firmware/host/src/transport_relay_web.c` into
  `model/`, added to `firmware/sources.cmake`) for all three targets — the desktop wires
  `tr_relay_host_ops`, the WASM build the `web_hooks` seam, the device `tr_esp_ops`.
- **16-slot command ring with `ci` correlation** — replaces the 1-slot `r_cmd_kind`. Every outbound
  `send` carries `"ci":"relay-<seq>"`; the `{"s":<seq>,"sent":{"c":...,"i":...,"ci":"relay-<seq>"}}`
  reply is parsed and emitted as `TR_EV_SENT_ID` (`ev.msg_id = "relay-<seq>"`, `ev.server_id =
  "<waha_id>"`).
- **`TR_EV_SENT_ID` in-place rekey** — `model_messages_rekey_id()` rewrites the pending `relay-<seq>` id
  to the server id in place, so a sent message becomes exactly one bubble (no duplicate `"relay-1"`/
  `"3EBF1A2C"` pair before/after rekey).
- **`TR_EV_RESET` clears only the seen ring** — the message store is deliberately *not* touched on
  reset; a real reset must not wipe user history. The `sync.c` TR_EV_RESET path resets the dedup ring
  only.
- **Persisted `relay_cursor.bin`** — the cursor is flushed to `HAL_STORAGE_USER` (and reloaded on
  start) so reconnects resume from `l: <cursor>` instead of `0`.
- **Server-side digest gating** — `relay_core.py` caches `last_chat_digest[chat_id] = (last_ts,
  unread_count, last_msg_id)` from `list_chats()` and only calls `list_messages` when a digest changed:
  1 `list_chats()` GET per 2 s instead of the 51-GETs storm (1 chat-list + N per-chat messages).
- **Bounded 4,096-pair `(chat_id, msg_id)` LRU** — `seen_msg_ids` stops the same-second and
  new-chat message drops: a message with `t >= last_seen_ts[chat]` and `(chat_id, id)` not in the LRU
  is emitted, and a brand-new chat's messages are emitted instead of `continue`d.
- **`ack` frames and `ci` echo** — `{"ack":{"c","i","a"}}` frames are emitted when WAHA reports a higher
  ack for an outgoing message; `relay_server.py` echoes `"ci"` in the `sent` reply.
- **Stage 4b group sync as a 6-bit mask store with v1→v2 upgrade** — `relay_groups.json` gains a `gm`
  bitmask (v2); the v1 file (name list) is upgraded opportunistically on start; WAHA labels are read
  opportunistically as group names when the connected account exposes them (WhatsApp Business).

**What was rejected and why.**

- **Keeping `transport_waha.c`.** 1,677 LoC of parallel client (HTTP + WS-to-WAHA) with its own status
  machine and rekey path. Retired in `9cd2a59c` so the relay is the single transport — one parser, one
  correlation rule, one status truth.
- **Raising the message queue into internal SRAM.** The relay's bounded stores (cursor/seen rings,
  16-slot command ring, group masks) live in PSRAM (`DP_BIG_BSS`), never in internal SRAM; raising the
  queue on the S3 path would have put it in the same 16 KB-allocation-starved internal region the
  Phase 0 work eliminated — and internal SRAM is never required for the queue at all.
- **Deleting the message store on reset.** A real reset must not wipe user history — the store
  deliberately survives a gap reset; only the seen ring is cleared.
- **A per-chat `list_messages()` poll (the N+1 storm).** The digest gate (above) drops idle WAHA traffic
  from 51 GETs/2 s to 1 GET/2 s; the LRU makes the remaining chats correct.

**Cost to reverse.** Replacing the `hal_ws.h` seam means re-implementing the RFC 6455 client per
target (a 150-LoC POSIX socket, a page-driven Emscripten feed, an ESP-IDF `esp_websocket_client`
wrapper) — the three backends stay correct only as thin shims over one protocol state machine. The
`gm` bitmask is now in the persisted group file (v2), so reverting to single-group assignment needs a
migration, not just a code flip.

**Live exit evidence — not clean.** `dumbphone-desktop` on `--transport waha` (the explicit-URL alias
for `relay`) handshakes the relay (`101 Switching Protocols`) but never sends the `auth` frame: the
host path in `transport_relay.c` never calls `tr_relay_auth_frame()` (only the WASM page path
(`web_hooks.c`) does), so the relay never sends `hello` and the desktop never reaches `relay: live`.
A second, independent server-side finding: the WAHA session is WORKING but was started without `NOWEB
store` enabled, so the relay's poll loop logs HTTP 400 (`Enable NOWEB store ...`) every 2 s and answers
`waha_down: true`. Neither blocks `test_host`/`just check` (the loopback gate and `pytest relay/
test_relay.py` are the actual gate); both are recorded in `docs/audits/phase3-exit-evidence-2026-12-03.md`.
The roadmap is updated to carry both as open items.

## 34. Phase 4 — KERNEL & STREAM: 512+64 chat partitions, demotion-not-deletion overflow, body spill side object, frozen flag byte (3/12, amending the Phase 4 format freeze)

Eliyahu has ruled on four design points that must be fixed **before** Phase 4 freezes `dp_msg_rec_t` / `dp_chat_hdr_t`. This entry records them; the roadmap's Phase 4 section carries the same four rulings as amendments. The division of labor is exact: the roadmap owns the gate wording, this entry owns the reasoning and the cost-to-reverse.

**What was chosen, and why.**

- **512 WhatsApp + 64 SMS partitions** — `UI_CHAT_MAX_WA = 512`, `UI_CHAT_MAX_SMS = 64`, `UI_CHAT_MAX = 576`, partitioned by `DP_CHAT_FLAG_SMS` (never insertion order) and never borrowing across partitions. Eliyahu's real WhatsApp history exceeds the old 256 cap, and SMS volume (cellular-network-heavy usage, OTP/carrier noise) needs a protected 64-slot budget — a single shared 256-slot list would let one chatty WhatsApp history starve SMS slots (and vice versa). One `uint16_t g_view_order[576]` sorts both partitions together by recency, so WhatsApp and SMS interleave in one messaging list; the port requires SMS and WhatsApp in the same menus. Headers grow 65,536 B → 147,456 B (`+81,920 B`); `chats.idx` grows to `147,456 B` (144 KB).
- **Demotion, never deletion, as the only overflow behaviour** — a full partition demotes its least-recently-active **non-pinned** chat: its `dp_chat_hdr_t` moves to `/sdcard/wa/archive.idx` (append-updated index file on `DP_TIER_SD`), and its messages in `/sdcard/wa/chat_<uid8>.dat` are left completely untouched. A demoted chat renders as a single collapsed row `Older chats (N)`; opening it lists the demoted chats, opening one loads its history normally (paging handles it), and sending to one promotes it back into its partition (demoting the then-LRU non-pinned chat). Pinned/starred chats are never demotion candidates. No message is ever destroyed by the directory and the cap is never silently exceeded. Cost to reverse: an `archive.idx` migration on a layout change.
- **Long bodies spill to a per-message side object** — `dp_msg_rec_t.body[216]` stays the inline fast path. A UTF-8 body exceeding inline capacity (notably a 3-part SMS: 459 GSM-7 chars, or ~201 Hebrew chars ≈ 400 UTF-8 bytes) stores the first part inline plus `DP_MSG_FLAG_BODY_SPILL` and `media_size_bytes` = the spill length, with the full text written as a side object on `DP_TIER_SD` at `/sdcard/wa/body_<uid8>_<seq>.txt`. One side object per spilled message (header-indicated), not a single packed blob — Phase 6 media will reuse the same `dp_stream` side-object pattern (`/sdcard/wa/media_<uid8>_<seq>.bin`), so there is one mechanism, not two. Reading a spilled body goes through `dp_stream` like media will; a missing SD card degrades to the inline prefix plus an explicit `[…truncated]` marker rather than a lie or a crash. Nothing is silently cut — the "long messages wrap, never truncate" rule is preserved (the marker is explicit, not silent). Cost to reverse: spilling must be implemented for both text AND (later) media; a future blob-file consolidation would need an index migration.
- **The flag byte is frozen in Phase 4** — `dp_chat_hdr_t.flags` is a single byte, bits declared NOW (`DP_CHAT_FLAG_SMS`, `DP_CHAT_FLAG_GROUP`, `DP_CHAT_FLAG_PINNED`, `DP_CHAT_FLAG_MUTED`, `DP_CHAT_FLAG_ARCHIVED`, plus reserved bits), because Phase 9's `transport_sms.c` depends on `dp_chat_hdr_t.flags & DP_CHAT_FLAG_SMS` and the header cannot change after the Phase 4 gate.
- **SMS noise/spam classification is explicitly DEFERRED** — unknown-sender bucket and OTP expiry are NOT part of this design (added to `docs/roadmap-v1.md` §3.2 as open item 11).

**What was rejected and why.**

- **A single `UI_CHAT_MAX = 256` list shared by both channels** — lets WhatsApp history starve SMS slots and vice versa, and does not match Eliyahu's real usage (>256 WA chats + ongoing SMS volume).
- **Deleting the LRU chat on overflow (or silently capping)** — destroys messages; violates the two-tier durability contract.
- **A single packed spill blob file** — would force a second index format and diverge from the `dp_stream` side-object pattern Phase 6 media will reuse.
- **Keeping 256 chats + deferred body spill** — the header cannot change after the format freezes, and body spill is load-bearing for SMS 3-part concatenation, which depends on the partition + flag byte being frozen.

**Cost to reverse.** A `chats.idx` layout change (147,456 B, partitioned) is an SD-side archive.idx + header-format migration; the side-object spill requires re-implementing spill for text and media; the flag byte is a permanent header change once Phase 4 lands.

**Timing.** This lands BEFORE the Phase 4 format freeze — which is why it is cheap. After the freeze, all four rulings become schema migrations.

## 35. Proving the NOTIF-1 badge without a second WhatsApp account — the sanctioned route is the in-process relay seam plus a rendered frame (Dec 2026, §4 messaging leg)

Spec §4 requires NOTIF-1: an incoming message badges its chat row, moves it to the top of the list, and lights the status-bar dot. Proving that *end-to-end over the network* needs a second WhatsApp account to send from. There is none on this machine: both WAHA instances (`:3000` "default" and `:3002` "relay") are logged into the **same** account — the relay's own — so every message either one sends is `fromMe:true`. `model/sync.c` badges only on `ev->fresh && !ev->mine`, so a self-sent message can never produce an unread badge; this was confirmed empirically twice (two self-sent probes, both `fromMe`, neither yielding an unread badge). Nor can a fake inbound frame be injected: `relay_server.py` / `relay_core.py` have no inject/test/debug path, and `_handle_device_frame()` accepts only `send`, `group_set`, and `read`.

**What was chosen, and why.** The requirement is proven through the **real relay frame path** without the network: the host test `test_notif_relay_badge_proof()` feeds genuine relay JSON frames (`hello` → LIVE, two chats, an incoming `msg` with `F:1,o:0`) through `tr_relay_feed()` — the same entry point the device's websocket feed calls — and drains them with `r_poll()` into `sync_apply()` (exactly what `ui_shell_run_iteration()` does on the device). It then asserts through the **real widget tree**: `ui_list_row_badge()`, `model_chat_index_by_id()`, `model_chats_unread_total_live()`, `hal_notify_log_count()`, `ui_shell_screen()`. The fixture orders Alpha before Bravo so Bravo's move to index 0 is a genuine reorder, not an append. Two rendered frames (LVGL's own draw buffer → PPM, gated behind `DP_NOTIF_SHOT_DIR` so `just check` stays clean and allocation-free) are the visual evidence: the badged list with the status dot lit, and the same list after the chat is opened with the badge and dot cleared. `r_start()` opens no socket, so the test needs no network and leaves no state behind.

**What was rejected and why.**
- **A live WAHA send as the proof** — impossible without a second account (single account ⇒ every message is `fromMe` ⇒ never badges). An infrastructure limit, not a code gap.
- **Raw-WebSocket `msg` injection into the relay** — the relay has no inject/test path, and the device-frame handler accepts only `send`/`group_set`/`read`.

**Cost to reverse.** None — this is a test route, not a product decision. A future leg that has a second WhatsApp account can add a network-level proof alongside this one; the in-process proof stays as the fast, dependency-free gate.

## 36. The UI-1 mode-readout slot is 70 px — measured chrome-font widths beat the diagnosed 64–66 px band (Dec 2026, messaging leg)

`docs/pending-fixes-2026-12-02.md` §1 diagnosed the clipped status-bar readout ("En/T9" → "En/T")
and recommended widening the label to 64–66 px, with 4 px of headroom before the ringer glyph slot
at `SB_SOUND_X = 162`. Measured instead of estimated (`lv_text_get_size`, chrome font, 320 px):
`En/T9` and `עב/T9` = 56 px, `En/123` and `עב/123` = 68 px, `En/ABC` and `עב/ABC` = **70 px**. The
diagnosed band cannot hold the longest readout, and a 70 px slot at the old x = 92 lands exactly on
the ringer slot — the headroom the diagnosis assumed does not exist.

**What was chosen, and why.** Widen the slot to `UI_SB_MODE_W = 70` (a named constant in
`ui_shell.h` that the `_Static_assert`, the runtime build warning and the test all read) and move
the label left to `SB_TRANSPORT_X + 24 = 82`, shrinking the transport label's box 30 → 24 so a live
backend name can never reach the readout. NOTIF-4's unseen dot loses the 16 px gap it lived in and
is pinned off the ringer (`SB_DOT_X = SB_SOUND_X - SB_DOT_S`), not off the readout box, so it cannot
ride the widening. The right cluster (ringer, battery, %, clock) keeps its shipped x; nothing else
moves. `test_shell_mode_readout_fits` proves all six lang/mode combinations measure inside the slot.

**What was rejected and why.**
- **The diagnosed 64–66 px slot** — too narrow by 4 px for `En/ABC`; it would clip the worst case,
  which is the defect being fixed.
- **A smaller font for the readout (chrome_s / Silkscreen 13)** — would fit, but the status bar's
  other text is chrome 16; a mixed-size bar reads as a rendering bug, and the slot is free once the
  transport box shrinks.
- **Shorter readout text (e.g. dropping the mode suffix)** — the readout exists to say the typing
  state; abbreviating it trades the defect for a new one.
- **Moving the right cluster right** — buys 4 px at the cost of churning every right-aligned widget
  and the battery/clock goldens for no product gain.

**Cost to reverse.** The slot is one constant and one x offset; reverting means re-measuring and
re-pinning the dot. The 142 regenerated goldens move only in the status-bar band (and, for 19
frames, the compose/field content — that is T9-1, not this).

## 37. Phase 4 — KERNEL & STREAM closed: a dynamic arena, a byte ack, WAL-before-staging, a 16-chat hot tail, a demotion ring, and a UI that allocates nothing (6/12, closing leg)

Phase 4 landed in `5c595d52 → c66ca907` (15 commits: F4 contract + kernel + shell wiring, F3 two-tier
storage + 1 MB page cache + stream API, F5a identity/directory, F5b the paged store, F5c the Visible
Degradation Contract, F7 the import tool + load harness). §34 records the four *design* rulings Eliyahu
made before the freeze; this entry records what the legs actually had to choose while building it, and
what it costs to undo. Exit evidence: `docs/audits/phase4-exit-evidence-2026-12-04.md`.

**What was chosen, and why.**

- **The 2 MB arena and the 32 KB SRAM pool are taken at first launch, not declared static.** The roadmap
  asks for `static DP_BIG_BSS uint8_t g_app_arena[2 * 1024 * 1024]`. At `5c595d52` that overruns
  `psram_static_bss_max_bytes` (3,407,872 B) by **208,836 B** — `.ext_ram.bss` was 1,519,556 B and F5's
  757,888 B reclamation had not landed yet — and a static `g_app_sram[32768]` overruns the **9,748 B**
  of internal-SRAM headroom by ~23 KB. Both regions are therefore taken from `dp_mem_budget`'s tracked
  allocator at first launch (`dp_psram_alloc(DP_MEM_SUBSYS_APP, 2 MB)`, `dp_sram_alloc(..., 32 KB)`,
  `kernel/dp_kernel.c:308,316`): identical contracts, charged to the liveness ceilings instead of the
  static ceiling, and never a silent breach of Rule 3. After F5's reclamation landed the device still
  has `psram_free = 5,138,404 B` at boot, so nothing is lost by the indirection.
- **`dp_msg_rec_t` is 340 B packed with the ack as a full BYTE, not the roadmap's `ack:1`.** The local
  ack scale runs to 254 (`UI_MSG_ACK_LOCAL`) and 255 (`UI_MSG_ACK_FAILED`) — `test_msg_rec_freeze`
  asserts both values survive the record as-is. A 1-bit field cannot carry a scale whose whole point is
  the top two codes, and the record is CRC'd over bytes 0..335, so a bitfield would have needed a second
  lossless channel for the same information. The deviation is called out in the test, not hidden.
- **WAL before staging.** Every append is journalled to the circular `/flash/wal.log` (128 × 512 B =
  64 KB, RAM-mirrored) *before* it lands in a staging page, and boot replay restores `msg_seq`s,
  dedups against SD pages only, and skips torn slots by CRC rather than guessing. The alternative —
  stage first, journal on seal — makes a power cut lose a whole 12-record page; this order loses at most
  the record being written, and `test_msg_store_5k` walks all 5,000 records back after a raw reboot.
- **A 16-chat hot tail, not 576.** `/flash/tail_<uid8>.dat` mirrors the newest 12 messages of the **16
  most recently active chats** (`DP_MSG_STAGE_SLOTS = 16`, 64 KB total, correct eviction for the 17th).
  Mirroring every chat would cost 2.3 MB of the 5.31 MB littlefs area for a case that never happens;
  16 is the working set the UI actually pages through, and Rule D4 falls back to it cleanly.
- **A detached 4-entry eviction ring for F7's eviction loss.** `g_evict[4]` (`DP_BIG_BSS`,
  budget-checked) holds pages detached at eviction time and is drained by `flush_pass` step 2b; ring-full
  falls back to the CLAIMED protocol — the append refuses `EBUSY` and the worker retries. Never drop,
  never fabricate. See "the two bugs" below.
- **Body spill is per-message side objects, not a blob.** `/sdcard/wa/body_<uid8>_<seq>.txt`, one per
  spilled message, header-indicated by `DP_MSG_FLAG_BODY_SPILL` + `media_size_bytes`; SD absent degrades
  to the inline prefix plus an explicit `[…truncated]` marker. §34 R3 owns the reasoning; the build kept
  it (queue of 32, `DP_MSG_SPILL_MAX` 1024, `ENOROOM` above it rather than a silent cut).
- **The UI keeps zero app allocations.** Every F5c widget is built once and rebound in place, styles
  pre-populated at build time, static text via `lv_label_set_text_static`, no spinner, no
  `lv_obj_create/delete` churn. `test_f5c_skeleton_in_place` asserts `dp_mem_frame_allocs_app() == 0`
  across the whole LOADING→resolved transition, and PROFILE 1 asserts `steady_app_allocs=0` at the
  scene ceiling. This is what keeps the 92 zero-ceiling scenes at zero.

**What was rejected and why.**

- **Static arenas today.** Overruns both ceilings by the numbers above (208,836 B PSRAM, ~23 KB SRAM).
  It may become correct later — see cost to reverse.
- **A packed 1-bit ack.** Cannot represent 254/255; would need a parallel lossless channel and would
  freeze a lossy format.
- **A single global stage buffer.** The store stages 16 chats at once; one shared buffer would serialise
  every chat's appends behind one page and make the eviction loss (below) unfixable, because a second
  chat's staging would have to overwrite the first's partial page. 16 slots cost 131,520 B on PSRAM.
- **Blocking reads in the window API.** `msg_store_acquire_window()` never blocks: a cold page posts a
  fetch and the window reports `DP_WIN_LOADING` with whatever is resident. A blocking variant would put
  SDMMC latency on the UI thread — exactly the stall the F5c contract and the sim-clock gate exist to
  prevent (`peak_ui_stall_us=0` in all 151 scenes).

**The two store bugs F7 found, and how they were fixed.** The load harness earned its place immediately:

1. **Eviction loss.** An evicted chat's partial last page was folded into the slot's own seal buffer and
   the slot freed immediately, so the next `init` wiped the queued seal before the worker saw it: **84 of
   100 backfill chats' last pages silently lost.** Fixed by the detached eviction ring above — the page
   leaves the slot's ownership at eviction time and is flushed from the ring, and a slot with a seal still
   queued stays CLAIMED (`flush_pass` step 3 refuses to free it while `seal_state != SEAL_FREE`).
2. **Page clobber.** Re-staging an evicted chat whose partial last page was already on the SD built a
   zeroed active buffer, so the next seal destroyed records on the card (seq 49/50 clobbered by 51).
   Fixed by having `stage_ensure` pre-load the tail page — except during WAL replay, where pre-loading let
   id-dedup skip records without advancing `next_seq` (that is what the 5k reboot test caught). The
   harness now carries a permanent guard for it: append seq 52..61 to force a re-seal, then assert 49/50
   are still there.

**Cost to reverse.**

- **The record format is frozen.** `dp_msg_rec_t` at 340 B with a byte ack, 12 per 4 KB page, CRC over
  0..335 — changing it is a migration of every `chat_<uid8>.dat` on the card **plus** `chats.idx`
  (147,456 B) and `archive.idx`. Phase 5's multi-select and reply depend on `(chat_uid_t, msg_seq)` being
  stable across that migration.
- **The arena being dynamic means a static arena is not free later.** Converting to
  `static DP_BIG_BSS g_app_arena[2 MB]` requires re-proving `psram_static_bss_max_bytes` after F5's
  757,888 B reclamation *and* re-running `budget-check` in the same commit (Rule 3), plus the internal-SRAM
  pool question separately — 9,748 B of headroom does not grow by itself.
- **The WAL slot size (512 B) and the 16-chat tail width** are both on-disk/flash-layout constants; either
  is a migration of `wal.log` and the `tail_*.dat` set, not just a `#define`.
- **The eviction ring's depth (4)** is a throughput knob, not a format: deepening it costs 4 KB per entry
  in PSRAM and needs no migration.

**Phase 4 commit range:** `5c595d52` (F4 contract headers + kernel build boundary + HAL drain seam) →
`c66ca907` (F7 import tool + 4-profile load harness, two store bugs fixed). Gate: `just check` rc=0 —
test-host 3784/0, ASan 3401/0, harness 60/0 standalone and in-suite with identical metrics, goldens
151/151 AE=0, budget SRAM +15,420 B / PSRAM +566,980 B / stack max +400 B, QEMU boot PASS, relay 74/74.
