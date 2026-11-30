# model/ — the data layer (spec §16.4)

Owns chats, contacts, call log, settings and the chat groups (`chat_model`, `chat_groups`, `contacts`, `call_log`, `settings`), the T9 engine and its read-only dictionary (`t9.c`, `t9_dict.c`), and the SMS PDU codec (`sms_pdu.c`). The UI reads it; pages are readers only — no page module keeps a copy of its data.

- **Dependency direction:** model includes `hal/` and plain C only; never `ui/` or LVGL. The UI casts at the boundary (enums numerically identical by design).
- **The chat list's strip is `chat_groups` (stage 4a, `../ui-architecture.md` §14.20):** an ordered set of named chat GROUPS with one assignment per chat, persisted as the `chat_groups` file (mutators are in memory; `model_groups_save()` writes, and a data source seeds without saving). `model_groups_strip()` builds the strip's cells — catch-all, the groups, Archived — with their counts; the UI never recounts or reorders them.
- **Persistence:** every settings setter writes through `hal_storage` immediately; load once at startup (`model_settings_load()` in `host/src/main.c`). Format: one text file `settings` in the user partition — versioned first line, `key=value` per line, parsed leniently.
- **Offline store (`store.c`):** `sync.c` journals every applied transport event into `offline.log` in `HAL_STORAGE_USER` and `store_init()` replays it at boot, so a phone with no network renders its last chats instead of a blank list. SMS is the same event kind, so it caches the same way. `store_journal_row(idx)` exists for state the UI changes itself (a read badge). Records are CRC-framed, append-only, compacted atomically — never call `hal_storage_write_file` on the journal by hand.
- **Fixture format:** `../fixtures/chats.sample.json` (schema in its `_comment`; loader `host/src/chat_source_json.c`). The simulator reads `host/data/chats.json` (real data, git-ignored) first, then the fixture.

Full details: `README.md` here.
