# model/ — the data layer (spec §16.4)

Owns chats, contacts, call log, settings and the chat groups (`chat_model`, `chat_groups`, `contacts`, `call_log`, `settings`), the T9 engine and its read-only dictionary (`t9.c`, `t9_dict.c`), and the SMS PDU codec (`sms_pdu.c`). The UI reads it; pages are readers only — no page module keeps a copy of its data.

- **Dependency direction:** model includes `hal/` and plain C only; never `ui/` or LVGL. The UI casts at the boundary (enums numerically identical by design).
- **The chat list's strip is `chat_groups` (stage 4a, `../ui-architecture.md` §14.20):** an ordered set of named chat GROUPS with one assignment per chat, persisted as the `chat_groups` file (mutators are in memory; `model_groups_save()` writes, and a data source seeds without saving). `model_groups_strip()` builds the strip's cells — catch-all, the groups, Archived — with their counts; the UI never recounts or reorders them.
- **Persistence:** every settings setter writes through `hal_storage` immediately; load once at startup (`model_settings_load()` in `host/src/main.c`). Format: one text file `settings` in the user partition — versioned first line, `key=value` per line, parsed leniently.
- **Message & chat persistence (`msg_store.c`, `chat_dir.c`, `store.c`):** 2-tier, single-lock (`g_lock`) architecture. `chat_dir.c` persists the chat list/metadata to `chats.idx`; `msg_store.c` journals appends/acks/rekeys/chat rows to a circular Flash WAL (`/flash/wal.log`, 128 × 512 B, M31 header+payload CRC) and drains per-chat 4 KB pages to SD (`/sdcard/wa/chat_<uid8>.dat`, 12 × 340 B `dp_msg_rec_t`) + body spills (`wa/body_<uid8>_<seq>.txt`). In-RAM staging (`g_stage[16]` + `g_pending[16]`) is searched by one helper (`find_ram_page_locked`); reads of older pages use the read-only `dp_page_cache` / `dp_stream`. All storage writes happen on the Core-0 worker (`dp_workers.c`), never on the UI thread.
- **Relay transport (`transport_relay.c`):** unified `hal_ws` driver shared by desktop and ESP32-S3 (`r_ws_*`); WASM uses the page-driven feed seam (`tr_relay_feed`).
- **Fixture format:** `../fixtures/chats.sample.json` (schema in its `_comment`; loader `host/src/chat_source_json.c`). The simulator reads `host/data/chats.json` (real data, git-ignored) first, then the fixture.

Full details: `README.md` here.
