/*
 * chat_dir.h — the stable chat identity and the partitioned 512+64
 * directory (Phase 4, commit F5a; roadmap Phase 4 item 3; decisions.md §34).
 *
 * A chat is identified by a STABLE uid, never by its position in a list:
 *
 *   typedef uint32_t chat_uid_t;          // fnv1a_32(chat_id)
 *
 * Positions reorder under the user's eyes every time a message lands; a uid
 * does not. Every public API in the model layer (chat_model, messages,
 * sync, compose) and the UI (messaging list, conversation, compose) takes
 * uids; only the directory's own table slots are positional, and a slot is
 * an implementation detail no caller ever sees.
 *
 * The directory is PARTITIONED (decisions.md §34 R1):
 *
 *   [0,   UI_CHAT_MAX_WA)  WhatsApp chats   (UI_CHAT_MAX_WA  = 512)
 *   [512, UI_CHAT_MAX)     SMS chats        (UI_CHAT_MAX_SMS = 64)
 *
 * The partition is chosen by DP_CHAT_FLAG_SMS at insert time, never by
 * insertion order, and the partitions never borrow from each other: a
 * chatty WhatsApp history cannot starve the SMS slots and vice versa.
 *
 * OVERFLOW IS DEMOTION, NEVER DELETION (§34 R2): when a partition is full
 * and a new chat arrives, the least-recently-active NON-PINNED chat of that
 * same partition is demoted — its header moves to the archive (RAM list +
 * archive.idx on DP_TIER_SD) and its message data is untouched. Sending or
 * receiving for a demoted chat promotes it back (demoting the then-LRU
 * non-pinned chat if the partition is still full). Pinned chats are never
 * candidates; a partition whose every slot is pinned refuses the insert
 * (the cap is never silently exceeded, and nothing is destroyed).
 *
 * The flag byte is FROZEN (§34 R4): the bits below are declared now because
 * Phase 9's transport_sms.c depends on DP_CHAT_FLAG_SMS and dp_chat_hdr_t
 * cannot change after the Phase 4 gate.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Capacities (roadmap Phase 4 amendment; decisions.md §34 R1)         */
/* ------------------------------------------------------------------ */

#define UI_CHAT_MAX_WA   512                  /* WhatsApp partition size   */
#define UI_CHAT_MAX_SMS  64                   /* SMS partition size        */
#define UI_CHAT_MAX      (UI_CHAT_MAX_WA + UI_CHAT_MAX_SMS)   /* 576       */
#define UI_CHAT_SMS_BASE UI_CHAT_MAX_WA       /* first SMS slot            */

#define UI_CHAT_ID_LEN     64
#define UI_CHAT_NAME_LEN   64
#define UI_CHAT_TEXT_LEN   128   /* the ROW snippet width (ui_chat_t)      */
#define DP_CHAT_HDR_ID_LEN   64
#define DP_CHAT_HDR_NAME_LEN 64
#define DP_CHAT_HDR_LAST_LEN 96   /* the directory's snippet (see below)   */

/* ------------------------------------------------------------------ */
/* The frozen flag byte (§34 R4). Bits 0x00..0x0F are the Phase 4      */
/* freeze; 0x20/0x40 are row/curation state that rides the same byte;  */
/* 0x80 is RESERVED and must stay zero on the wire.                    */
/* ------------------------------------------------------------------ */

#define DP_CHAT_FLAG_SMS      0x01u  /* lives in the SMS partition         */
#define DP_CHAT_FLAG_GROUP    0x02u  /* a group chat (...@g.us)            */
#define DP_CHAT_FLAG_PINNED   0x04u  /* favourite: NEVER a demotion victim */
#define DP_CHAT_FLAG_MUTED    0x08u  /* NOTIF-6: no sound/vibration        */
#define DP_CHAT_FLAG_ARCHIVED 0x10u  /* demoted: lives in the archive      */
#define DP_CHAT_FLAG_MINE     0x20u  /* last message was ours ("You:")     */
#define DP_CHAT_FLAG_FAMILY   0x40u  /* FAMILY category curation           */
/* 0x80 reserved — declared, never set. */

/* The "no chat" uid. fnv1a_32 never yields it by construction (chat_dir
 * maps a 0 hash to 1), so 0 is a safe sentinel everywhere. */
#define DP_CHAT_UID_NONE 0u

typedef uint32_t chat_uid_t;

/* ------------------------------------------------------------------ */
/* The directory header — EXACTLY 256 bytes (static-asserted), the unit */
/* of chats.idx, archive.idx and g_chats[].                             */
/*                                                                     */
/* `last` is the directory's snippet, 95 chars + NUL: narrower than the */
/* row's UI_CHAT_TEXT_LEN so id[64] + name[64] + last + time[8] + the   */
/* scalars fit 256 B exactly. The row snapshot re-widens it.            */
/* ------------------------------------------------------------------ */

typedef struct {
    chat_uid_t uid;                          /* 0 = empty slot            */
    uint32_t   ts;                           /* newest KNOWN message ts   */
    uint32_t   seq;                          /* monotonic touch counter   */
    char       id[DP_CHAT_HDR_ID_LEN];       /* canonical chat id         */
    char       name[DP_CHAT_HDR_NAME_LEN];
    char       last[DP_CHAT_HDR_LAST_LEN];   /* snippet (95 + NUL)        */
    char       time[8];                      /* display time ("HH:MM")    */
    uint16_t   unread;
    uint8_t    flags;                        /* the frozen byte above     */
    uint8_t    reserved[9];                  /* pad to exactly 256 B      */
} dp_chat_hdr_t;

_Static_assert(sizeof(dp_chat_hdr_t) == 256,
               "dp_chat_hdr_t must be exactly 256 bytes (chats.idx slot)");

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* Zero the directory (boot / tests). Does NOT touch storage. */
void chat_dir_init(void);

/* Load chats.idx from DP_TIER_FLASH. Returns 0 when a valid file was
 * loaded, -1 when the directory degraded to empty (missing, torn, wrong
 * magic/version, or a bad CRC — nothing else on the medium is touched, and
 * the next flush rewrites the file). Call BEFORE store_init(): the journal
 * replay then updates the loaded directory. */
int chat_dir_load(void);

/* B9: reload just the archive index (archive.idx on the SD) without touching
 * the live directory. The SD mount is deferred past boot, so the archive is
 * empty until the card arrives; the SDMMC up-hook -> store_sd_reconcile()
 * calls this the moment the mount succeeds. Idempotent and safe any time the
 * card is up: a missing or torn archive yields an empty archive. */
void chat_dir_reload_archive(void);

/* fnv1a_32 over the id; the reserved uid 0 is mapped to 1. */
chat_uid_t chat_uid_of(const char *id);

/* A stable uid for a row that never enters the directory — a JSON fixture
 * chat (F5a): derived from the row's position, so a reload maps the same
 * row to the same ring. The "js" prefix space is disjoint from real chat
 * ids in practice; were a synthetic uid ever to collide with a directory
 * uid, the collision policy above applies (two rings would merge — the
 * fixture is demo data, a live chat is never displaced). */
chat_uid_t chat_uid_synthetic(int idx);

/* ------------------------------------------------------------------ */
/* Insert / find                                                       */
/* ------------------------------------------------------------------ */

/* Upsert by id. An existing chat (same id) is updated in place (a non-empty
 * name replaces the stored one) and its uid returned. An unknown id is
 * inserted into the partition its DP_CHAT_FLAG_SMS selects — demoting the
 * LRU non-pinned chat of that partition when it is full — or promoted back
 * from the archive when the id is archived. Returns the uid, or
 * DP_CHAT_UID_NONE when the partition is full of pinned chats (the insert
 * is refused; nothing is destroyed). */
chat_uid_t chat_dir_upsert(const char *id, const char *name,
                           bool group, bool sms);

/* The uid of an id in the directory (DP_CHAT_UID_NONE when absent — an
 * archived chat is NOT found here; see chat_dir_is_archived). */
chat_uid_t chat_dir_find(const char *id);

bool        chat_dir_exists(chat_uid_t uid);
const char *chat_dir_id(chat_uid_t uid);            /* "" when unknown   */
const dp_chat_hdr_t *chat_dir_get(chat_uid_t uid);  /* NULL when unknown */

/* ------------------------------------------------------------------ */
/* Row state                                                           */
/* ------------------------------------------------------------------ */

/* Snippet + display time + mine flag; ts moves the recency key (only ever
 * forward — an older backfill never lowers ts) and touches seq. */
void chat_dir_set_last(chat_uid_t uid, const char *last, const char *time,
                       bool mine, uint32_t ts);

/* Full row state from a CHAT event: snippet, time, unread and the
 * curation/row flag bits (GROUP/PINNED/MINED/MINE/FAMILY — the SMS bit is
 * the partition and is not touched here). Does NOT touch seq: a row event
 * alone never reorders same-ts chats. */
void chat_dir_set_row(chat_uid_t uid, const char *last, const char *time,
                      uint16_t unread, uint8_t row_flags);

void chat_dir_bump_unread(chat_uid_t uid);
void chat_dir_clear_unread(chat_uid_t uid);
void chat_dir_set_flag(chat_uid_t uid, uint8_t flag, bool on);
bool chat_dir_has_flag(chat_uid_t uid, uint8_t flag);

/* Recency touch: seq = the next monotonic value; ts only moves forward.
 * This is the ONLY thing that reorders same-ts chats (SYNC-4). */
void chat_dir_touch(chat_uid_t uid, uint32_t ts);

/* Move a live chat across partitions (flag + slot). Rare: sync creates
 * chats in the right partition up front. Relocation into a full target
 * partition demotes its LRU non-pinned chat (the incoming chat is never a
 * victim). */
void chat_dir_set_sms(chat_uid_t uid, bool sms);

/* ------------------------------------------------------------------ */
/* View order                                                          */
/* ------------------------------------------------------------------ */

/* Both partitions sorted together by recency: ts desc, then seq desc;
 * chats that never carried a message (ts == 0) keep insertion order and
 * sort below every chat with a message. Recomputed lazily when dirty.
 * Returns the live count; *out (UI_CHAT_MAX entries) receives the slot
 * numbers in view order. */
int chat_dir_view(uint16_t *out);

int          chat_dir_live_count(void);
chat_uid_t   chat_dir_uid_at_view(int i);       /* DP_CHAT_UID_NONE past end */
uint32_t     chat_dir_ts(chat_uid_t uid);       /* 0 when unknown          */
int          chat_dir_unread_total(void);

/* ------------------------------------------------------------------ */
/* Demotion / archive (§34 R2)                                         */
/* ------------------------------------------------------------------ */

/* The demoted-chat count (the collapsed "Older chats (N)" row) and the
 * archive's uid list (max entries; returns the count written). */
int  chat_dir_archived_count(void);
bool chat_dir_is_archived(chat_uid_t uid);
int  chat_dir_archive_list(chat_uid_t *out, int max);

/* Promote an archived chat back into its partition (demoting the then-LRU
 * non-pinned chat if the partition is full). False when the uid is not
 * archived. Its message data was never touched and stays addressable. */
bool chat_dir_promote(chat_uid_t uid);

/* Demotion stats (tests). */
uint32_t chat_dir_demotions(void);
uint32_t chat_dir_overflow_refused(void);

/* ------------------------------------------------------------------ */
/* chats.idx persistence (roadmap: debounced, Core-0, never UI thread) */
/* ------------------------------------------------------------------ */

/* Mark the directory dirty (any insert/touch/demote/promote does this). */
void chat_dir_mark_dirty(void);
bool chat_dir_dirty(void);

/* Debounce window in seconds (default 10, roadmap's "at most one write per
 * 10 s"). 0 = write on the next due check. Test seam. */
void chat_dir_set_flush_debounce_s(uint32_t s);

/* Worker-context step (the kernel's io_worker calls this every pass; the
 * WASM pump calls it from dp_io_done_poll): flushes when dirty AND the
 * debounce has elapsed. Never call it from the UI thread. */
void chat_dir_worker_step(void);

/* Force a flush now (shutdown / screen lock / tests). Returns 0 on
 * success, -1 when the write failed (the directory stays dirty). */
int chat_dir_flush(void);

/* Number of successful chats.idx writes (tests: the debounce contract). */
int chat_dir_flush_count(void);

/* Test seam: the directory's clock (defaults to time(NULL)). */
void chat_dir_set_clock(uint32_t (*fn)(void));

/* Archive file path (DP_TIER_SD) and directory file path (DP_TIER_FLASH),
 * overridable for tests (store_set_path's pattern). */
#define CHAT_DIR_IDX_PATH   "chats.idx"
#define CHAT_DIR_ARCHIVE_PATH "wa/archive.idx"
void chat_dir_set_paths(const char *idx_path, const char *archive_path);

#ifdef __cplusplus
}
#endif