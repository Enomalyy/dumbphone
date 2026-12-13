/*
 * store.h — the on-device offline store (issue #38, spec §9; F5b).
 *
 * The live chat/message model is RAM: it starts empty, so a phone with no
 * network would boot to a blank list. This is the durable half — the
 * journal of the state model/sync.c applied, replayed into the model at
 * boot before the transport exists. Offline then means "stale but
 * complete", never blank, and it covers SMS exactly as it covers WhatsApp.
 *
 * F5b shape (the paged store took the journal over):
 *   - MESSAGE and ACK durability is the message store's circular
 *     /flash/wal.log (msg_store.h): CRC-framed 512 B slots, journalled
 *     before the staging page, recovered at boot with id-dedup against
 *     the SD pages; torn slots dropped by CRC, the valid records renamed
 *     in as the repaired file (#41 B7's rename-atomic repair).
 *   - CHAT-row durability is the WAL's CHAT records (the enc_chat blob
 *     the old journal wrote, byte for byte), replayed through the same
 *     sync_apply() path the live events take. The chat directory's
 *     chats.idx (F5a) is the live row truth; the WAL CHAT records are
 *     the boot-replay half.
 *   - No compaction, no 512 KB buffer, no file journal: the WAL is
 *     circular by construction and the SD pages hold the history, so
 *     there is nothing to bound and nothing to snapshot. 757,888 B of
 *     PSRAM reclaimed (g_buf + the message rings).
 *
 * No LVGL, no sockets, no transport implementation: this module only knows
 * tr_event_t (the seam's event) and msg_store.h (the WAL).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model/chat_dir.h"    /* chat_uid_t: the row's stable identity (F5a) */
#include "model/transport.h"   /* tr_event_t: the record payload */

#ifdef __cplusplus
extern "C" {
#endif

/* The journal IS the WAL (msg_store): the circular /flash/wal.log. The
 * old file-journal path is gone; STORE_PATH is kept only as a name the
 * diagnostics HUD can quote. */
#define STORE_PATH      "wal.log"

/* Boot: read the journal and replay it into the live model. Safe to call
 * when the file does not exist (a fresh device): the model stays empty and
 * the caller falls back to its own source exactly as before. Returns the
 * number of chats restored, or STORE_INIT_BACKEND when the WAL could not be
 * brought up (the store stays off; the caller keeps running — it is a cache,
 * not a dependency). */
int store_init(void);   /* F5b: brings the WAL up and recovers it */

/* B9: the model's answer to "the SD card just came up". hal_storage_init()
 * defers the SD mount two seconds after boot so a sick or absent card cannot
 * delay app_main, which means chat_dir_load() and the WAL recovery below all
 * run with the card missing. The SD-backed state — above all the chat archive
 * index — is therefore empty at boot. The SDMMC up-hook calls this the moment
 * a mount succeeds so that state is reloaded. It runs on the mount task: it
 * must be quick and must not block. */
void store_sd_reconcile(void);

/* True once store_init() has run and the backend answered. Journalling is a
 * no-op before that, which is also what keeps host unit tests that never
 * call store_init() from touching disk. */
bool store_ready(void);

/* True while store_init() replays the journal into the model. sync uses it
 * to keep replay honest: the fresh bit reproduces the chat-ORDER bumps
 * (SYNC-5), but the unread badge comes from the ROW records, never from a
 * replayed message (a torn ROW record must not invent a badge — f12-d2). */
bool store_replaying(void);

/* Append one event that model/sync.c has just applied. Returns 0 on append,
 * 1 when the event carries no durable state (STATUS/ERROR) and was skipped,
 * <0 on a write failure (the live model is untouched — the event is simply
 * not cached; the next compaction will rewrite the file anyway). */
int store_journal(const tr_event_t *ev);

/* Journal live row `uid` as it now stands (a CHAT record). Some state changes
 * happen without a transport event — a fresh message bumps the badge, opening
 * the chat clears it — and those must be durable too or the badge comes back
 * after a reboot. sync.c and the chat-list page call this after they change
 * the row themselves. No-op before store_init() or when the row is gone. */
int store_journal_row(chat_uid_t uid);

/* Bytes in the journal now (0 when absent) — tests and the status/diagnostics
 * path. */
int store_log_size(size_t *out_len);

/* How many times a record could not be journalled at all. */
uint32_t store_errors(void);

/* Chats/history a bounded compaction had to drop to stay under the cap
 * (0 in normal operation — the model's capacities fit). */
uint32_t store_evicted(void);

/* Records the last boot refused to replay because their chat id only the
 * fixture transport can produce ("fx<i>"). They are the invented demo chats
 * of an earlier build: replay skips them and compacts them out of the file.
 * Non-zero means the journal WAS polluted (it is clean after that boot). */
uint32_t store_foreign_records(void);

/* Test seam (like ui_chat_source_set_path): point the journal at another
 * path before store_init(), so tests never touch the simulator's cache.
 * NULL restores STORE_PATH. */
void store_set_path(const char *path);

/* Disable (or re-enable) journaling of applied state. The fixture transport
 * calls this with false at start: the demo/golden/web paths replay invented
 * chats, and those must never reach the user journal — the journal is the
 * live device's offline cache. Default: true (everything that is not the
 * fixture transport caches). */
void store_set_journaling(bool enabled);

/* store_init() result other than "chats restored" (>= 0). F5b: the WAL is
 * circular and the SD pages hold the history, so there is no NO_ROOM state
 * any more — the backend failing is the only refusal left. */
#define STORE_INIT_BACKEND (-1)   /* the WAL could not be brought up */

#ifdef __cplusplus
}
#endif
