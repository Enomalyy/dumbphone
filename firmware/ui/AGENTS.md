# ui/ — the LVGL phone shell

The whole UI lives here. Conventions below are binding; design authority: `../ui-architecture.md` (§10 add-a-page checklist · §5 theme layer · §6 navigation flow).

- **One renderer.** Every list page is a `menu_t` on `ui_menu.c`'s single renderer; `ui_row_style()` is the one shared row paint. New list page = new module + registry row, never a second renderer.
- **Page modules.** One `ui_<page>.c/.h` per page; it owns its build/keymap/options and reads data from `model/`, never stores a copy.
- **Page registry.** `ui_pages.h` (`ui_page_t`) + the `ui_pages[]` table in `ui_shell.c`: one row per page (name, id, screen, callbacks). A page not in the table cannot be reached; the list pool is sized from its length (spec §16.3).
- **Keymaps.** Per-page `keymap_t`; softkey-cap labels come from `ui_keymap.c`'s one action-label table — an unbound action leaves no cap.
- **Palette roles only.** No colour literals in this tree — palette roles from `ui_theme.c` (DARK/LIGHT); `just check-colours` enforces it. Metrics/fonts are tokens in `ui_theme.h`; geometry derives from `ui_geometry.c`.
- **Text.** Every string through `ui_text_set()` (data text RTL, chrome LTR — spec §5).
- **Typing.** One editor: `ui_field.c` (state machine, no LVGL calls) + `ui_field_view.c` (text line, caret, placeholder, ribbon), one engine for the phone (`ui_typing.c` — the engine, the base dictionary and the language are shared, so a learned word is a candidate everywhere). Pages that type embed the field; `ui_fieldlab.c` is its harness page (`--screen field`), the messaging search box (#29) is the first real embedding, the compose row (#25) the second and the dial's number line (#22, NUM mode) the third. A page with a live field declares the `key` hook in its registry row (raw digits/OK/arrows/BACK-as-backspace before the action layer). Keep the state machine free of `lv_*` calls — `just test-host` links it without the shell.
- **Header band.** A page with one widget between the banner and the rows reserves it with `ui_list_set_head_h()` and builds the widget at `ui_list_head_y()` (the search box does; `head_h == 0` is the plain layout).

`ui_shell.c` = frame + screen stack + key dispatch · `ui_input.c` = HAL event pump · `ui_sidebar.c` = SHOULDER-L options overlay · `ui_messaging.c` = chat list · `ui_chat_view.c` = open conversation.
- **Fast UI edit loop:** iterate with `just build-desktop && just shot-desktop <scene>` (inspect PNG before/after), then run `just test-asan` (and `golden.sh update` only for explicitly changed scenes). Keep changes small (1 visual tweak per run).
