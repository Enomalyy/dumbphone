/*
 * store.h — the on-device offline store (issue #38, spec §9).
 *
 * The live chat/message model is RAM: it starts empty, so a phone with no
 * network would boot to a blank list. This is the durable half — an
 * append-only journal of the events model/sync.c applied, replayed into the
 * model at boot before the transport exists. Offline then means "stale but
 * complete", never blank, and it covers SMS exactly as it covers WhatsApp:
 * an SMS arrives as the same TR_EV_MESSAGE event, so it is journalled the
 * same way and never depends on the relay.
 *
 * Shape (the issue's "bounded and power-safe"):
 *   - one file, framed records, each with its own magic/kind/length/CRC32,
 *     so a torn tail from a power cut is dropped instead of misread;
 *   - append-only writes; the file stays bounded by compacting a snapshot
 *     of the live model into a temporary file and renaming it into place
 *     (rename is atomic, so a cut leaves the old log intact);
 *   - the same rule for the boot repair of a torn tail (#41 B7): the trimmed
 *     copy is built under the temporary name and renamed in, so no code path
 *     ever truncates the journal before its replacement exists;
 *   - a journal longer than the cap is replayed as far as it fits and then
 *     rewritten as a snapshot — never deleted — and a backend that cannot
 *     hold the journal at all is refused at boot rather than used halfway;
 *   - the model's own capacities bound a snapshot (UI_CHAT_MAX chats,
 *     UI_MSG_MAX_PER_CHAT messages), so compaction always fits; if the
 *     limits were ever raised past the file cap, the snapshot keeps the
 *     most recent conversations and drops the oldest — the issue's eviction
 *     rule, applied to the cache only.
 *
 * No LVGL, no sockets, no transport implementation: this module only knows
 * tr_event_t (the seam's event) and hal_storage.h (the filesystem).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model/transport.h"   /* tr_event_t: the record payload */

#ifdef __cplusplus
extern "C" {
#endif

/* Where the journal lives, inside HAL_STORAGE_USER. A flat name: the host
 * backend does not create directories, and an NVS key truncates at 15. */
#define STORE_PATH      "offline.log"
/* Compaction builds "<journal>.tmp" first, then renames over it. */

/* Boot: read the journal and replay it into the live model. Safe to call
 * when the file does not exist (a fresh device): the model stays empty and
 * the caller falls back to its own source exactly as before. Returns the
 * number of chats restored, STORE_INIT_BACKEND when the backend itself failed,
 * or STORE_INIT_NO_ROOM when the medium cannot hold the journal (the store
 * stays off; the caller keeps running — it is a cache, not a dependency). */
int store_init(void);

/* True once store_init() has run and the backend answered. Journalling is a
 * no-op before that, which is also what keeps host unit tests that never
 * call store_init() from touching disk. */
bool store_ready(void);

/* Append one event that model/sync.c has just applied. Returns 0 on append,
 * 1 when the event carries no durable state (STATUS/ERROR) and was skipped,
 * <0 on a write failure (the live model is untouched — the event is simply
 * not cached; the next compaction will rewrite the file anyway). */
int store_journal(const tr_event_t *ev);

/* Journal live row `idx` as it now stands (a CHAT record). Some state changes
 * happen without a transport event — a fresh message bumps the badge, opening
 * the chat clears it — and those must be durable too or the badge comes back
 * after a reboot. sync.c and the chat-list page call this after they change
 * the row themselves. No-op before store_init() or when the row is gone. */
int store_journal_row(int idx);

/* Rewrite the journal as a snapshot of the live model and swap it in.
 * Called automatically when the journal would exceed its cap. */
int store_compact(void);

/* Bytes in the journal now (0 when absent) — tests and the status/diagnostics
 * path. */
int store_log_size(size_t *out_len);

/* How many times a record could not be journalled at all. */
uint32_t store_errors(void);

/* Chats/history a bounded compaction had to drop to stay under the cap
 * (0 in normal operation — the model's capacities fit). */
uint32_t store_evicted(void);

/* Test seam (like ui_chat_source_set_path): point the journal at another
 * path before store_init(), so tests never touch the simulator's cache.
 * NULL restores STORE_PATH. */
void store_set_path(const char *path);

/* Cap on the journal, in bytes. Compaction triggers at this size. The store
 * lowers it to hal_storage_capacity() when the backend reports less (#41 B7).
 */
#define STORE_MAX_BYTES (512u * 1024u)

/* The smallest journal the store will start on. Below this the backend is not
 * a filesystem: hal_storage_capacity() reports what it can hold *and replace*,
 * and a key-value store (NVS) comes back far under this once both copies of a
 * replace are accounted for. The store then refuses — see STORE_INIT_NO_ROOM. */
#define STORE_MIN_BYTES (48u * 1024u)

/* store_init() results other than "chats restored" (>= 0). */
#define STORE_INIT_BACKEND (-1)   /* the backend failed to read/answer */
#define STORE_INIT_NO_ROOM (-2)   /* the medium cannot hold the journal */

#ifdef __cplusplus
}
#endif
