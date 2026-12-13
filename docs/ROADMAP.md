# Roadmap

> **Superseded.** This is the legacy planning table, kept for history. The governing
> document is `docs/roadmap-v1.md` (in the private repo; not mirrored) — where the two
> disagree, roadmap-v1 wins and this file is amended. Live per-item status is on
> <https://github.com/Enomalyy/dumbphone/issues>.

Where the project is going, in the order it will actually happen. The design detail lives in
[`ui-architecture.md`](ui-architecture.md); this file is the index.

The GitHub issues are the live status: <https://github.com/Enomalyy/dumbphone/issues>. Every item now has its issue.

## Three vocabularies, one plan

Three sets of labels are in play. They are not alternatives to each other, and nothing here is a
fourth roadmap:

- **Stages 0, A–D** — *what the phone will do*, in the order it gets built.
- **§14, §15, §16 …** — *where an item's plan is written down*. Chapter numbers inside
  `ui-architecture.md`. §14 is the big UI chapter (14.1–14.12 are individual behaviours that Stages
  A–D consume), §16 is the structural work below; the dated decisions (§12, §13, §15) live in
  `decisions.md`. Nothing gets built "as §14" — a
  stage gets built, and it cites the §'s that describe it.
- **R1–R5** — *what the code needs* for those stages to be cheap and safe, from the outside review.
  Since 26/11 they are part of the plan (spec §16), not a proposal beside it.

Mapping: Stage A = §14.9–14.12 · B = §14.1–14.3, 14.5, 14.6 · C = §14.4, 14.8 · D = §14.7 ·
Stage 0 = decisions §15 · R1, R3, R5 = §16.1, §16.3, §16.5 · R4 = §16.4 (first half of D) · R2 = §16.2
(folded into R5).

## The order

| # | Item | What it delivers | Spec | Issue |
|---|---|---|---|---|
| 1 | **Stage 0** ✅ *done 26/11* | Runtime panel geometry: `ui/ui_geometry.c` is the single source of truth (identity at 320×480); `--geom WxH` and the harness picker; bezel, buffers and browser viewport follow it. | §15 | [#1](https://github.com/Enomalyy/dumbphone/issues/1) *(open — Eli's sign-off)* |
| 2 | **R1** — safety net | `scenes.txt`, `just golden-check` / `golden-update`, `just test-host` with real tests (`ui_text` direction, then `ui_geometry` derivations), one `just check` = build + frames + tests. Local gate: the public repo is a publish mirror, so a GitHub workflow there is a smoke test at most. | §16.1 | [#7](https://github.com/Enomalyy/dumbphone/issues/7) |
| 3 | **R3** — page registry | One `ui_page_t` per page in one table; show/keymap/activate/move/swipe/options/`--screen` become loops; `LIST_POOL` becomes the table length; §10 shrinks to "write the module, add a row". | §16.3 | [#8](https://github.com/Enomalyy/dumbphone/issues/8) |
| 4 | **Stage A** — appearance plumbing | **Built 27/11** (issue stays open for Eli's sign-off): nine-role palette, dark + light palettes as data, `just check-colours` build gate, Settings → Display (Theme / Font / Menu Style / Softkey bar) with a real apply pass, the three-role font mechanism (Headers / Text / Subtext, face + size, each Font row previews its own level), and the runtime softkey bar. Typeface choice stays provisional — five faces shipped, none declared the winner. | §14.9–14.12 | [#2](https://github.com/Enomalyy/dumbphone/issues/2) |
| 5 | **Stage B** — menu feel ✅ *built 27/11* (open for sign-off) | Tappable category strip, the moving-carousel menu style, one cycling Menu Style control, larger highlight icons, centred cell text. | §14.1–14.3, 14.5, 14.6 | [#3](https://github.com/Enomalyy/dumbphone/issues/3) |
| 6 | **Stage C** — touch feel ✅ *built 27/11* (open for sign-off) | Uniform drag-scroll everywhere, and held-down acceleration through long lists. | §14.4, 14.8 | [#4](https://github.com/Enomalyy/dumbphone/issues/4) |
| 7 | **R4** — model layer ✅ *built 27/11* | `model/` for chats, messages, contacts, call log and settings; `chat_model.h` generalised; settings persist through `hal_storage`. | §16.4 | folded into #5 |
| 8 | **Stage D** — conversations ✅ *built 28/11* (open for sign-off) | A real message model and a conversation page: bubbles, grouping, timestamps, scrollback, delivery marks, RTL and emoji. The biggest stage. | §14.7 | [#5](https://github.com/Enomalyy/dumbphone/issues/5) |
| 9 | **R5** — UI in the S3 build ✅ *built 28–29/11* | `hal`/`ui`/`model` as ESP-IDF components that also build as plain CMake libraries; LVGL pinned once; draw buffer and the model's tables in PSRAM; the `ui_port.h` seam implemented for the chip. `just build-s3` links the full UI (issue #17). | §16.5, §16.2 | [#9](https://github.com/Enomalyy/dumbphone/issues/9) |
| 10 | **Stage E, packet P1 — the T9 keyboard** ◐ *P1a+P1b built 29/11* | `docs/t9-keyboard-design.md` is the authority. **P1a** (built): the dictionary generator, the mmap'd base blob, `model/t9_dict.c`, the engine `model/t9.c` (candidates, exact-vs-completion split, user overlay, boosts), host tests and the `t9_dict`/`t9_dict_he` partitions. **P1b** (built): `ui/ui_field.c` (state machine) + `ui/ui_field_view.c` (text line, caret, 4-pill ribbon) — Slot 1 locked to the exact group, dimmed prefix completions, `+ ADD`, `0`/`*`/`1`/`#`, HOLD `#` spelling, ABC123 multi-tap with a same-key timeout, backspace re-hydration; harness page `ui_fieldlab.c` with 8 golden scenes and 50 host checks. Not yet: the per-digit letter-picker grid behind `+ ADD`, horizontal scrolling of a long line, a Hebrew/RTL caret check. First embedding **built 29/11**: the messaging search box (#29) — the same field over a live filter, one shared engine (`ui/ui_typing.c`), six golden scenes. **#25 the compose row built 29/11**: the same field over `model/compose.c` (send → `tr_send` → back through `sync_apply`, so a sent bubble is journalled and deduped), the `ui_capture` gesture machine (hold / release / double-press lock / touch swipe-up lock), an attention mark for a refused send, `full_height` pages that replace the softkey strip, and seven golden scenes. Not yet: real audio capture and the transcript source. **#22 the dial screen built 29/11**: a digit tap on HOME opens `ui/ui_dial.c` — the same field in a new NUM mode as the number line, the ranked contact matcher `model/dial.c` (number or name-by-T9-key, prefix first, the typed number as the fallback row), five golden scenes. **#42 hardened 29/11**: the quick sheet's three triggers settled by Eli (a pull-down that starts on the status bar on every screen — the whole surface on HOME, which does not scroll — `0` wherever it is not a space, HOME included, and back where there is nothing behind it, i.e. HOME's right shoulder), and the touch capture made real (`LV_OBJ_FLAG_PRESS_LOCK` on the mic/STT tiles, PRESS_LOST locks instead of delivering, the lock's lift-and-settle, a locked note counting to the stop press) — four golden scenes and `test_capture_lock_duration`. **#43 the typing bar built 29/11**: while a text field is focused the softkey strip is replaced by the typing bar — left = the input mode (`T9`/`ABC`/`123`), right = the keyboard language (`En`/`עברית`); `#` tapped cycles the mode (`T9 → ABC → 123`, so one tap is still the old multi-tap step), `#` held toggles the language, and a held `#` on an unresolved word still spells it; both halves are tappable, the Hebrew label is RTL through `ui_text_set()`, and the labels are read from the field + settings on every sync (no second copy of the state). `123` is a real mode — literal digits, no ribbon, no auto-space. Thirteen typing-bar frames re-shot; the four dedicated #43 scenes wait on `scenes.txt`. | §7 of the T9 note | [#34](https://github.com/Enomalyy/dumbphone/issues/34) |
| 11 | **Cellular design note** ✅ *written 29/11, design only* | `docs/cellular-design.md`: VoLTE-only Israel, the required band set (B1/B3/B7), EG915U-EU as the module with the SIM7600E-H on the bench, the 3.8 V / 3 A power path, the IMS-profile and SMS-over-IP risks with a bench plan to retire them, and the AT/state-machine contract `hal_modem.h` must become. No code. | §6 of the note | [#39](https://github.com/Enomalyy/dumbphone/issues/39) |
| 12 | **Offline store** ◐ *core built 29/11* | `model/store.c`: the events `sync.c` applied are journalled (framed, CRC'd, append-only) and replayed into the model at boot, with atomic compaction. Covers SMS identically — it is the same `TR_EV_MESSAGE` — and `--transport none` proves a cache-only boot on the host. **PDU codec built 29/11** (`model/sms_pdu.c`: deliver/report decode, submit encode, concat, 70 host checks). Remaining: LittleFS backend, `transport_sms.c`. | §9, §16.4 | [#38](https://github.com/Enomalyy/dumbphone/issues/38) |

**Why this order.** R1 first because every later item moves pixels and the only current check is a
person. R3 before A because A adds pages, and the registry is what makes adding one cheap. R4 is the
first half of D rather than a stage of its own. R5 waits for the board (9–18/12) and absorbs R2 —
the port seam Stage 0 was meant to carry and did not.

## The rule governing all of it

**Responsiveness comes from input latency, not from motion.** The device will be slow; the action
must take effect the instant a key is pressed, and animation is garnish on top. The one exception is
drag-scrolling, which has to be as smooth as the panel allows because a stutter there reads as broken.

## After the board arrives (9–18/12)

- R5 — **the UI already compiles and links for the chip** (28–29/11); what is left is bring-up:
  the panel pins/timing on the real board, the backlight curve, touch calibration, and the first
  frame on glass.
- Integrate cellular, battery, and the physical keypad — `docs/cellular-design.md` has the
  module, the power path and the bench plan that must come before a PCB (issue #39).
- ~~Move the messaging backbone onto WAHA (spec §9)~~ **DONE (28/11, #20)** — the
  `tr_*` seam + WAHA transport are built and proven live; the UI runs on WAHA via
  `--transport waha` (fixture remains the deterministic default).
