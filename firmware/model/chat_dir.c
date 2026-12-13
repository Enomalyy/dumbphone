/*
 * chat_dir.c — the stable chat identity and the partitioned directory
 * (see chat_dir.h for the contract; roadmap Phase 4 item 3, decisions.md
 * §34).
 *
 * Pure model code: no LVGL, no sockets. Storage goes through hal_storage
 * only — chats.idx on DP_TIER_FLASH (debounced, written by the Core-0
 * worker), archive.idx on DP_TIER_SD (demotion/promotion are rare events,
 * so F5a writes it synchronously; F5b moves it behind the worker with the
 * rest of the paged store).
 *
 * UID COLLISION POLICY (stated, per the F5a brief): a chat_uid_t is
 * fnv1a_32(chat_id), and fnv1a_32 over 576 chats CAN collide (birthday
 * bound over 2^32). A collision is detected at insert: if a live header
 * already carries the computed uid under a DIFFERENT id, the incoming chat
 * resolves deterministically by linear probe — uid+1, uid+2, ... (skipping
 * the reserved 0 and every uid already in use) — and the resolved uid is
 * recorded in the header. Two chats with the same uid can therefore never
 * exist, and no two chats are ever silently merged: id lookups compare the
 * id string (authoritative), uid lookups compare the uid (unique by the
 * policy above). test_host proves the policy with a real colliding pair.
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#else
#include <pthread.h>   /* S3b/B5: the directory lock (see below) */
#endif

#include "hal/hal_mem.h"
#include "hal/hal_storage.h"
#include "model/chat_dir.h"

/* ------------------------------------------------------------------ */
/* Statics                                                             */
/* ------------------------------------------------------------------ */

static DP_BIG_BSS dp_chat_hdr_t g_chats[UI_CHAT_MAX];
static DP_BIG_BSS uint16_t g_view[UI_CHAT_MAX];   /* slot order, both parts */
static bool        g_order_dirty = true;
static uint32_t    g_touch = 0;        /* monotonic touch counter           */
static int         g_live = 0;         /* live headers in the directory     */

/* The archive: the demoted headers, most recent last. Bounded — the
 * directory never destroys message data, and an archive overflow drops the
 * OLDEST demoted header from the directory (its messages stay on the
 * medium); 128 is far beyond any real demotion burst. */
#define CHAT_ARCHIVE_MAX 128
static DP_BIG_BSS dp_chat_hdr_t g_archive[CHAT_ARCHIVE_MAX];
static int g_arch_n = 0;
/* S4a/M17f: demotion/promotion only mark the archive dirty; the Core-0
 * worker writes archive.idx (atomically, with a CRC) via
 * chat_dir_flush_archive(). No SD write on the UI thread, ever. */
static bool g_arch_dirty = false;

static uint32_t g_demotions;
static uint32_t g_refused;

/* Persistence state. */
static bool     g_dirty = false;
static uint32_t g_flush_debounce_s = 10;   /* roadmap: at most one / 10 s   */
static uint32_t g_last_flush_s;
static bool     g_ever_flushed = false;
static int      g_flush_count;
static uint32_t (*g_clock)(void);   /* NULL: time(NULL)                     */

static const char *g_idx_path = CHAT_DIR_IDX_PATH;
static const char *g_arch_path = CHAT_DIR_ARCHIVE_PATH;

/* S3b/B5: the directory lock + flush snapshot. g_chats[] (144 KB) is
 * mutated by the UI thread (upsert / set_row / touch / ...) while the
 * Core-0 worker's chats.idx flush hashes and writes it whole. Unlocked,
 * the flush's crc32_of() and its write can straddle a UI mutation and
 * store a CRC that does not match the bytes on the medium — which on the
 * next boot fails the load check and WIPES the directory (the B5
 * finding). Ownership: one mutex serialises every mutator and the flush;
 * chat_dir_flush copies g_chats[] under the lock, then hashes and writes
 * the COPY with the lock released (no storage I/O under it). g_dirty is
 * only ever read or cleared under the same lock, and a generation token
 * so a mutation that lands mid-flush is re-flushed, never lost. Readers
 * stay on the UI thread (the thread that mutates), so they need no lock —
 * the worker is the only cross-thread accessor and it goes through the
 * locked snapshot. */
#if defined(ESP_PLATFORM)
static SemaphoreHandle_t g_dir_lock;
static StaticSemaphore_t g_dir_lock_buf;
static void dir_lock(void)
{
    if (g_dir_lock) {
        xSemaphoreTake(g_dir_lock, portMAX_DELAY);
    }
}
static void dir_unlock(void)
{
    if (g_dir_lock) {
        xSemaphoreGive(g_dir_lock);
    }
}
#else
static pthread_mutex_t g_dir_lock = PTHREAD_MUTEX_INITIALIZER;
static void dir_lock(void)   { pthread_mutex_lock(&g_dir_lock); }
static void dir_unlock(void) { pthread_mutex_unlock(&g_dir_lock); }
#endif
/* Bumped by every mutator under the lock; chat_dir_flush clears g_dirty
 * only when it is unchanged across its write, so a late mutation is
 * re-flushed rather than lost. */
static uint32_t g_dir_gen = 0;
/* The flush snapshot — a second copy of the directory the worker hashes
 * and writes so the CRC and the bytes come from one consistent state. */
static DP_BIG_BSS dp_chat_hdr_t g_flush_buf[UI_CHAT_MAX];

/* chats.idx file layout: a 20-byte header, then 576 x 256 B slots.
 *   magic u32 | version u16 | slots u16 | slot_bytes u16 | crc u32 | rsv u32
 * The CRC covers the slot region only. A torn, short, wrong-version or
 * bad-CRC file degrades to an EMPTY directory — nothing else on the medium
 * is touched, and the next flush rewrites the file. */
#define CHAT_IDX_MAGIC   0x31435044u   /* "DPC1" */
#define CHAT_IDX_VERSION 1u
#define CHAT_IDX_HDR     20u

/* archive.idx layout: magic u32 | count u32 | count x 256 B headers. */
#define CHAT_ARCH_MAGIC  0x31415044u   /* "DPA1" */

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint32_t now_s(void)
{
    if (g_clock) {
        return g_clock();
    }
    return (uint32_t)time(NULL);
}

void chat_dir_set_clock(uint32_t (*fn)(void))
{
    g_clock = fn;
}

void chat_dir_set_paths(const char *idx_path, const char *archive_path)
{
    g_idx_path = (idx_path && idx_path[0]) ? idx_path : CHAT_DIR_IDX_PATH;
    g_arch_path = (archive_path && archive_path[0]) ? archive_path
                                                    : CHAT_DIR_ARCHIVE_PATH;
}

/* CRC-32 (IEEE) — the same polynomial model/store.c uses. */
static uint32_t crc32_of(const uint8_t *p, size_t len)
{
    static uint32_t table[256];
    static int ready = 0;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

chat_uid_t chat_uid_of(const char *id)
{
    uint32_t h = 2166136261u;
    if (!id) {
        return 1;   /* the reserved NONE maps to 1, never back to 0 */
    }
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h ? h : 1;   /* uid 0 is the NONE sentinel */
}

chat_uid_t chat_uid_synthetic(int idx)
{
    char buf[24];
    snprintf(buf, sizeof buf, "js%d", idx);
    return chat_uid_of(buf);
}

static bool slot_empty(int slot)
{
    return slot >= 0 && slot < UI_CHAT_MAX && g_chats[slot].uid == DP_CHAT_UID_NONE;
}

/* First free slot of a partition, -1 when full. */
static int free_slot_in(int base, int count)
{
    for (int i = 0; i < count; i++) {
        if (g_chats[base + i].uid == DP_CHAT_UID_NONE) {
            return base + i;
        }
    }
    return -1;
}

static int partition_base(bool sms)
{
    return sms ? UI_CHAT_SMS_BASE : 0;
}

static int partition_count(bool sms)
{
    return sms ? UI_CHAT_MAX_SMS : UI_CHAT_MAX_WA;
}

/* Is uid live in the directory? */
static int slot_of_uid(chat_uid_t uid)
{
    if (uid == DP_CHAT_UID_NONE) {
        return -1;
    }
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_chats[i].uid == uid) {
            return i;
        }
    }
    return -1;
}

static int slot_of_id(const char *id)
{
    if (!id || !id[0]) {
        return -1;
    }
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_chats[i].uid != DP_CHAT_UID_NONE &&
            strcmp(g_chats[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

void chat_dir_mark_dirty(void)
{
    dir_lock();
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
}

bool chat_dir_dirty(void)
{
    dir_lock();
    bool d = g_dirty;
    dir_unlock();
    return d;
}

/* ------------------------------------------------------------------ */
/* Init / load                                                         */
/* ------------------------------------------------------------------ */

void chat_dir_init(void)
{
#if defined(ESP_PLATFORM)
    if (!g_dir_lock) {
        g_dir_lock = xSemaphoreCreateMutexStatic(&g_dir_lock_buf);
    }
#endif
    /* S3b/B5: the reset writes state the worker reads under the lock, so
     * it takes the lock too — a re-init is never concurrent with a flush
     * in production, but the test harness re-inits between lives. */
    dir_lock();
    memset(g_chats, 0, sizeof g_chats);
    memset(g_archive, 0, sizeof g_archive);
    g_arch_n = 0;
    g_live = 0;
    g_touch = 0;
    g_order_dirty = true;
    g_dirty = false;
    g_arch_dirty = false;   /* S4a/M17f */
    g_dir_gen = 0;
    g_demotions = 0;
    g_refused = 0;
    dir_unlock();
}

/* (Re)load the archive index from the SD card — the one piece of the chat
 * directory that lives on the SD rather than in flash. B9: because the SD
 * mount is deferred two seconds past boot, the archive chat_dir_load() reaches
 * for at startup is always missing; this is the piece a late mount has to
 * refresh. Safe to call whenever the card comes up: it touches only the
 * archive (g_archive/g_arch_n), never the live directory (g_chats), and it
 * resets the count first so a re-read after an eject cannot leave stale rows
 * behind. A missing or torn archive is an empty archive — never a failure. */
static void chat_dir_load_archive(void)
{
    g_arch_n = 0;
    uint8_t ahdr[8];
    size_t got = 0;
    if (hal_storage_read_at(HAL_STORAGE_SD, g_arch_path, 0, ahdr, sizeof ahdr,
                            &got) != 0 || got != sizeof ahdr) {
        return;   /* absent/unreadable: an empty archive */
    }
    uint32_t amagic = (uint32_t)ahdr[0] | ((uint32_t)ahdr[1] << 8) |
                      ((uint32_t)ahdr[2] << 16) | ((uint32_t)ahdr[3] << 24);
    uint32_t acount = (uint32_t)ahdr[4] | ((uint32_t)ahdr[5] << 8) |
                      ((uint32_t)ahdr[6] << 16) | ((uint32_t)ahdr[7] << 24);
    if (amagic != CHAT_ARCH_MAGIC || acount == 0) {
        return;
    }
    if (acount > CHAT_ARCHIVE_MAX) {
        acount = CHAT_ARCHIVE_MAX;   /* bounded RAM: keep the head */
    }
    size_t body = (size_t)acount * sizeof(dp_chat_hdr_t);
    size_t n = 0;
    if (hal_storage_read_at(HAL_STORAGE_SD, g_arch_path, 8, g_archive,
                            body, &n) != 0 || n != body) {
        return;
    }
    /* S4a/M17f: the current format appends a CRC32 footer over the record
     * block. Verify it so a torn write degrades to an empty archive rather
     * than loading corrupt rows. A file written before this change has no
     * footer (size == 8 + body) and is accepted as-is. */
    size_t fsize = 0;
    if (hal_storage_size(HAL_STORAGE_SD, g_arch_path, &fsize) == 0 &&
        fsize == 8 + body + 4) {
        uint8_t crc[4];
        size_t cg = 0;
        if (hal_storage_read_at(HAL_STORAGE_SD, g_arch_path, 8 + body,
                                crc, 4, &cg) != 0 || cg != 4) {
            return;
        }
        uint32_t want = (uint32_t)crc[0] | ((uint32_t)crc[1] << 8) |
                        ((uint32_t)crc[2] << 16) | ((uint32_t)crc[3] << 24);
        if (crc32_of((const uint8_t *)g_archive, body) != want) {
            return;   /* torn/corrupt: an empty archive */
        }
    }
    g_arch_n = (int)acount;
}

void chat_dir_reload_archive(void)
{
    chat_dir_load_archive();
}

int chat_dir_load(void)
{
    chat_dir_init();

    uint8_t hdr[CHAT_IDX_HDR];
    size_t got = 0;
    if (hal_storage_read_at(HAL_STORAGE_USER, g_idx_path, 0, hdr, sizeof hdr,
                            &got) != 0 || got != sizeof hdr) {
        return -1;   /* missing/unreadable: an empty directory, nothing wiped */
    }
    uint32_t magic = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                     ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    uint16_t version = (uint16_t)(hdr[4] | (hdr[5] << 8));
    uint16_t slots = (uint16_t)(hdr[6] | (hdr[7] << 8));
    uint16_t slot_bytes = (uint16_t)(hdr[8] | (hdr[9] << 8));
    uint32_t crc = (uint32_t)hdr[12] | ((uint32_t)hdr[13] << 8) |
                   ((uint32_t)hdr[14] << 16) | ((uint32_t)hdr[15] << 24);
    if (magic != CHAT_IDX_MAGIC || version != CHAT_IDX_VERSION ||
        slots != UI_CHAT_MAX || slot_bytes != sizeof(dp_chat_hdr_t)) {
        return -1;   /* wrong shape: degrade, do not guess */
    }

    if (hal_storage_read_at(HAL_STORAGE_USER, g_idx_path, CHAT_IDX_HDR,
                            g_chats, sizeof g_chats, &got) != 0 ||
        got != sizeof g_chats) {
        return -1;   /* torn/short body */
    }
    if (crc32_of((const uint8_t *)g_chats, sizeof g_chats) != crc) {
        chat_dir_init();
        return -1;   /* bad CRC: the file is not ours to trust */
    }

    int live = 0;
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_chats[i].uid != DP_CHAT_UID_NONE) {
            live++;
        }
    }
    g_live = live;
    g_order_dirty = true;

    /* The archive rides along: its count feeds the collapsed row even
     * before any chat is opened. A missing archive is an empty archive. */
    chat_dir_load_archive();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Insert / find                                                       */
/* ------------------------------------------------------------------ */

/* Resolve a uid collision deterministically (the policy stated at the top
 * of this file): probe uid+1, uid+2, ... skipping 0 and any uid in use. */
static chat_uid_t resolve_uid(const char *id, chat_uid_t preferred)
{
    chat_uid_t cand = preferred;
    for (int probe = 0; probe < UI_CHAT_MAX + 8; probe++) {
        bool taken = false;
        for (int i = 0; i < UI_CHAT_MAX; i++) {
            if (g_chats[i].uid == cand &&
                strcmp(g_chats[i].id, id) != 0) {
                taken = true;   /* another chat owns this uid */
                break;
            }
        }
        /* S4a/M17c: an ARCHIVED chat still owns its uid — its .dat
         * message files live behind it, and the uid survives in the
         * archive record for the day it is promoted. A fresh chat must
         * not resolve onto it, or the two chats' message files merge
         * under one uid. */
        if (!taken) {
            for (int a = 0; a < g_arch_n; a++) {
                if (g_archive[a].uid == cand) {
                    taken = true;   /* an archived chat owns this uid */
                    break;
                }
            }
        }
        if (!taken) {
            return cand;
        }
        cand = (cand == 0xFFFFFFFFu) ? 1u : cand + 1u;
        if (cand == DP_CHAT_UID_NONE) {
            cand = 1u;
        }
    }
    return DP_CHAT_UID_NONE;   /* pathological: 576+ live collisions */
}

/* The LRU non-pinned demotion victim of a partition: the least-recently-
 * active chat. "Active" is the directory's own recency key — newest known
 * message ts, then the touch counter; a chat that never carried a message
 * is the stalest, and among those the earliest inserted. Pinned chats are
 * never candidates (§34 R2). Returns -1 when every live chat is pinned. */
static int demotion_victim(bool sms)
{
    int base = partition_base(sms);
    int count = partition_count(sms);
    int victim = -1;
    for (int i = 0; i < count; i++) {
        const dp_chat_hdr_t *c = &g_chats[base + i];
        if (c->uid == DP_CHAT_UID_NONE) {
            continue;
        }
        if (c->flags & DP_CHAT_FLAG_PINNED) {
            continue;
        }
        if (victim < 0) {
            victim = base + i;
            continue;
        }
        const dp_chat_hdr_t *v = &g_chats[victim];
        /* worse(a, b): a is the stalest candidate so far. */
        bool worse;
        if ((c->ts == 0) != (v->ts == 0)) {
            worse = (c->ts == 0);
        } else if (c->ts == 0) {
            worse = c->seq < v->seq;       /* earliest inserted */
        } else if (c->ts != v->ts) {
            worse = c->ts < v->ts;         /* oldest message     */
        } else {
            worse = c->seq < v->seq;       /* least touched      */
        }
        if (worse) {
            victim = base + i;
        }
    }
    return victim;
}

/* archive.idx is rare-event state (a demotion or a promotion): the mutator
 * only marks it dirty; the Core-0 worker writes it. An absent card degrades
 * the FILE, never the RAM list.
 *
 * S4a/M17f: the write is now (a) off the UI thread — demote/promote set
 * g_arch_dirty and chat_dir_worker_step()/chat_dir_flush() do the I/O, so a
 * 32 KB SD write never blocks the UI; (b) ATOMIC — built under a temporary
 * name and renamed in, so a power cut leaves the previous archive.idx
 * intact (the same rule model/store.c's repair and chats.idx follow); and
 * (c) CRC'd — a 4-byte CRC32 footer over the record block, verified on
 * load, so a torn write degrades to an empty archive instead of loading
 * corrupt rows. The old synchronous, un-CRC'd, in-place write was proven a
 * UI-thread SD write by instrumentation (the write happens inline in
 * demote/promote), not by a race. */
/* The staging buffer is static (32 KB + a 4-byte CRC footer — far past the
 * 2 KB stack ceiling). Only the worker writes it, and it snapshots the
 * archive into it under the lock before any I/O. */
static DP_BIG_BSS uint8_t
    g_arch_file[8 + CHAT_ARCHIVE_MAX * sizeof(dp_chat_hdr_t) + 4];

/* Write archive.idx if it is dirty: snapshot g_archive under the lock, then
 * build (header + records + CRC32) and atomically rename OUTSIDE the lock.
 * Called only from the Core-0 worker path (chat_dir_worker_step / the F5a
 * chat_dir_flush), never from the UI mutators. */
static void chat_dir_flush_archive(void)
{
    dir_lock();
    if (!g_arch_dirty) {
        dir_unlock();
        return;
    }
    /* Clear now: a mutation during the write re-sets the flag and the next
     * pass rewrites (failed writes re-dirty rather than drop). */
    g_arch_dirty = false;
    int n = g_arch_n;
    if (n > CHAT_ARCHIVE_MAX) {
        n = CHAT_ARCHIVE_MAX;
    }
    uint8_t *file = g_arch_file;
    if (n > 0) {
        memcpy(file + 8, g_archive, (size_t)n * sizeof(dp_chat_hdr_t));
    }
    dir_unlock();

    file[0] = (uint8_t)(CHAT_ARCH_MAGIC & 0xFF);
    file[1] = (uint8_t)((CHAT_ARCH_MAGIC >> 8) & 0xFF);
    file[2] = (uint8_t)((CHAT_ARCH_MAGIC >> 16) & 0xFF);
    file[3] = (uint8_t)((CHAT_ARCH_MAGIC >> 24) & 0xFF);
    file[4] = (uint8_t)(n & 0xFF);
    file[5] = (uint8_t)((n >> 8) & 0xFF);
    file[6] = (uint8_t)((n >> 16) & 0xFF);
    file[7] = (uint8_t)((n >> 24) & 0xFF);
    size_t body = (size_t)n * sizeof(dp_chat_hdr_t);
    uint32_t crc = crc32_of(file + 8, body);
    size_t o = 8 + body;
    file[o++] = (uint8_t)(crc & 0xFF);
    file[o++] = (uint8_t)((crc >> 8) & 0xFF);
    file[o++] = (uint8_t)((crc >> 16) & 0xFF);
    file[o++] = (uint8_t)((crc >> 24) & 0xFF);

    /* S7b/N7: the tmp+rename pattern is ONE HAL call now. The atomic
     * write stages "<path>.tmp" and swaps it in through the replace
     * primitive — semantics that hold on FatFs too, whose f_rename
     * refuses to overwrite (FR_EXIST -> EEXIST): the old inline rename
     * here failed on every archive update after the first, and the ext4
     * host never showed it. On failure the helper removes its stage and
     * leaves the previous archive.idx intact. */
    if (hal_storage_write_file_atomic(HAL_STORAGE_SD, g_arch_path, file, o)
        != 0) {
        dir_lock();          /* keep it dirty: the next pass retries */
        g_arch_dirty = true;
        dir_unlock();
    }
}

/* Move one live header into the archive (RAM list + archive.idx) and free
 * its slot. Message data is NEVER touched here: the ring/records live
 * behind the uid, and the uid survives in the archive record. */
static void demote_slot(int slot)
{
    dp_chat_hdr_t rec = g_chats[slot];
    rec.flags |= DP_CHAT_FLAG_ARCHIVED;
    /* S4a/M17a: keep DP_CHAT_FLAG_SMS. The archive is one list, but the
     * flag is the chat's partition IDENTITY: promotion reads it to pick
     * the target partition. Clearing it here made every demoted SMS
     * chat promote back into the WhatsApp partition, losing its SMS
     * identity. */

    if (g_arch_n >= CHAT_ARCHIVE_MAX) {
        /* Bounded RAM: drop the OLDEST demoted header to make room. Its
         * messages are untouched; only its directory presence is lost. */
        memmove(&g_archive[0], &g_archive[1],
                (size_t)(CHAT_ARCHIVE_MAX - 1) * sizeof g_archive[0]);
        g_arch_n = CHAT_ARCHIVE_MAX - 1;
    }
    g_archive[g_arch_n++] = rec;

    memset(&g_chats[slot], 0, sizeof g_chats[slot]);
    g_live--;
    g_order_dirty = true;
    g_demotions++;
    g_dirty = true;
    g_arch_dirty = true;   /* S4a/M17f: the worker writes archive.idx */
}

chat_uid_t chat_dir_upsert(const char *id, const char *name,
                           bool group, bool sms)
{
    dir_lock();
    if (!id || !id[0]) {
        dir_unlock();
        return DP_CHAT_UID_NONE;
    }

    /* An existing chat: update in place. */
    int slot = slot_of_id(id);
    if (slot >= 0) {
        if (name && name[0]) {
            snprintf(g_chats[slot].name, sizeof g_chats[slot].name, "%s",
                     name);
        }
        if (group) {
            g_chats[slot].flags |= DP_CHAT_FLAG_GROUP;
        } else {
            g_chats[slot].flags &= (uint8_t)~DP_CHAT_FLAG_GROUP;
        }
        g_dirty = true;
        g_dir_gen++;
        chat_uid_t uid = g_chats[slot].uid;   /* read under the lock */
        dir_unlock();
        return uid;
    }

    /* An archived chat coming back: promotion IS the upsert (a send or a
     * receive for a demoted chat promotes it back, §34 R2). */
    chat_uid_t want = chat_uid_of(id);
    for (int i = 0; i < g_arch_n; i++) {
        if (strcmp(g_archive[i].id, id) == 0) {
            dp_chat_hdr_t rec = g_archive[i];
            bool rec_sms = (rec.flags & DP_CHAT_FLAG_SMS) != 0;
            int target = free_slot_in(partition_base(rec_sms),
                                      partition_count(rec_sms));
            if (target < 0) {
                int victim = demotion_victim(rec_sms);
                if (victim < 0) {
                    /* Every slot pinned: refuse and leave the archive
                     * record exactly where it is. */
                    g_refused++;
                    dir_unlock();
                    return DP_CHAT_UID_NONE;
                }
                /* S4a/M17d: remove the archive record BEFORE demoting.
                 * demote_slot() drops the OLDEST entry when the archive
                 * is full (g_arch_n == CHAT_ARCHIVE_MAX), which shifts
                 * g_archive[] and invalidates `i`; demoting first and
                 * removing after then removed the WRONG record. */
                memmove(&g_archive[i], &g_archive[i + 1],
                        (size_t)(g_arch_n - i - 1) * sizeof g_archive[0]);
                g_arch_n--;
                demote_slot(victim);
                target = victim;
            } else {
                /* Remove the archive record, then insert. */
                memmove(&g_archive[i], &g_archive[i + 1],
                        (size_t)(g_arch_n - i - 1) * sizeof g_archive[0]);
                g_arch_n--;
            }
            rec.flags &= (uint8_t)~DP_CHAT_FLAG_ARCHIVED;
            /* S4a/M17b: keep rec.uid — the archived uid IS the chat's
             * stable, collision-resolved uid. The old `rec.uid = want`
             * overwrote it with the un-probed hash, breaking
             * collision-resolved uids and creating a duplicate live uid
             * when the hash collided with another chat. */
            g_chats[target] = rec;
            if (name && name[0]) {
                snprintf(g_chats[target].name, sizeof g_chats[target].name,
                         "%s", name);
            }
            g_live++;
            g_order_dirty = true;
            g_dirty = true;
            g_dir_gen++;
            /* S4a/M17f: archive.idx is written by the Core-0 worker, not
             * here — the old synchronous SD write (up to 32 KB) blocked
             * the UI thread on every demoted chat returning. */
            g_arch_dirty = true;
            chat_uid_t uid = rec.uid;   /* rec is a local copy */
            dir_unlock();
            return uid;
        }
    }

    /* A fresh chat: find its slot, demoting only when the partition is
     * full. The partitions never borrow (§34 R1). */
    int base = partition_base(sms);
    int target = free_slot_in(base, partition_count(sms));
    if (target < 0) {
        int victim = demotion_victim(sms);
        if (victim < 0) {
            g_refused++;   /* every slot pinned: refuse, destroy nothing */
            dir_unlock();
            return DP_CHAT_UID_NONE;
        }
        demote_slot(victim);
        target = victim;
    }

    chat_uid_t uid = resolve_uid(id, want);
    if (uid == DP_CHAT_UID_NONE) {
        g_refused++;
        dir_unlock();
        return DP_CHAT_UID_NONE;
    }
    memset(&g_chats[target], 0, sizeof g_chats[target]);
    g_chats[target].uid = uid;
    snprintf(g_chats[target].id, sizeof g_chats[target].id, "%s", id);
    if (name && name[0]) {
        snprintf(g_chats[target].name, sizeof g_chats[target].name, "%s",
                 name);
    }
    g_chats[target].seq = ++g_touch;   /* insertion order inside ts == 0 */
    if (group) {
        g_chats[target].flags |= DP_CHAT_FLAG_GROUP;
    }
    if (sms) {
        g_chats[target].flags |= DP_CHAT_FLAG_SMS;
    }
    g_live++;
    g_order_dirty = true;
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
    return uid;
}

chat_uid_t chat_dir_find(const char *id)
{
    int slot = slot_of_id(id);
    return slot >= 0 ? g_chats[slot].uid : DP_CHAT_UID_NONE;
}

bool chat_dir_exists(chat_uid_t uid)
{
    return slot_of_uid(uid) >= 0;
}

const char *chat_dir_id(chat_uid_t uid)
{
    int slot = slot_of_uid(uid);
    return slot >= 0 ? g_chats[slot].id : "";
}

const dp_chat_hdr_t *chat_dir_get(chat_uid_t uid)
{
    int slot = slot_of_uid(uid);
    return slot >= 0 ? &g_chats[slot] : NULL;
}

/* ------------------------------------------------------------------ */
/* Row state                                                           */
/* ------------------------------------------------------------------ */

void chat_dir_set_last(chat_uid_t uid, const char *last, const char *time,
                       bool mine, uint32_t ts)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot < 0) {
        dir_unlock();
        return;
    }
    dp_chat_hdr_t *c = &g_chats[slot];
    snprintf(c->last, sizeof c->last, "%.*s",
             (int)sizeof c->last - 1, last ? last : "");
    snprintf(c->time, sizeof c->time, "%.*s",
             (int)sizeof c->time - 1, time ? time : "");
    if (mine) {
        c->flags |= DP_CHAT_FLAG_MINE;
    } else {
        c->flags &= (uint8_t)~DP_CHAT_FLAG_MINE;
    }
    if (ts > c->ts) {
        c->ts = ts;   /* recency only moves forward */
    }
    c->seq = ++g_touch;
    g_order_dirty = true;
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
}

void chat_dir_set_row(chat_uid_t uid, const char *last, const char *time,
                      uint16_t unread, uint8_t row_flags)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot < 0) {
        dir_unlock();
        return;
    }
    dp_chat_hdr_t *c = &g_chats[slot];
    snprintf(c->last, sizeof c->last, "%.*s",
             (int)sizeof c->last - 1, last ? last : "");
    snprintf(c->time, sizeof c->time, "%.*s",
             (int)sizeof c->time - 1, time ? time : "");
    c->unread = unread;
    /* Row/curation bits ride the same byte; the partition (SMS), group
     * identity (N16: owned by chat_dir_upsert), and archive state are NOT
     * row state and are never touched here. */
    c->flags = (uint8_t)((c->flags & ~(DP_CHAT_FLAG_PINNED |
                                       DP_CHAT_FLAG_MUTED | DP_CHAT_FLAG_MINE |
                                       DP_CHAT_FLAG_FAMILY)) |
                         (row_flags & (DP_CHAT_FLAG_PINNED |
                                       DP_CHAT_FLAG_MUTED | DP_CHAT_FLAG_MINE |
                                       DP_CHAT_FLAG_FAMILY)));
    /* No seq bump: a row event alone never reorders same-ts chats. */
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
}

void chat_dir_bump_unread(chat_uid_t uid)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot >= 0 && g_chats[slot].unread < 9999) {
        g_chats[slot].unread++;
        g_dirty = true;
        g_dir_gen++;
    }
    dir_unlock();
}

void chat_dir_clear_unread(chat_uid_t uid)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot >= 0) {
        g_chats[slot].unread = 0;
        g_dirty = true;
        g_dir_gen++;
    }
    dir_unlock();
}

void chat_dir_set_flag(chat_uid_t uid, uint8_t flag, bool on)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot < 0) {
        dir_unlock();
        return;
    }
    if (on) {
        g_chats[slot].flags |= flag;
    } else {
        g_chats[slot].flags &= (uint8_t)~flag;
    }
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
}

bool chat_dir_has_flag(chat_uid_t uid, uint8_t flag)
{
    int slot = slot_of_uid(uid);
    return slot >= 0 && (g_chats[slot].flags & flag) != 0;
}

void chat_dir_touch(chat_uid_t uid, uint32_t ts)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot < 0) {
        dir_unlock();
        return;
    }
    if (ts > g_chats[slot].ts) {
        g_chats[slot].ts = ts;
    }
    g_chats[slot].seq = ++g_touch;
    g_order_dirty = true;
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
}

void chat_dir_set_sms(chat_uid_t uid, bool sms)
{
    dir_lock();
    int slot = slot_of_uid(uid);
    if (slot < 0) {
        dir_unlock();
        return;
    }
    bool now_sms = (g_chats[slot].flags & DP_CHAT_FLAG_SMS) != 0;
    if (now_sms == sms) {
        dir_unlock();
        return;
    }
    dp_chat_hdr_t rec = g_chats[slot];
    if (sms) {
        rec.flags |= DP_CHAT_FLAG_SMS;
    } else {
        rec.flags &= (uint8_t)~DP_CHAT_FLAG_SMS;
    }
    int target = free_slot_in(partition_base(sms), partition_count(sms));
    if (target < 0) {
        int victim = demotion_victim(sms);
        if (victim < 0) {
            dir_unlock();
            return;   /* every target slot pinned: the chat stays put */
        }
        demote_slot(victim);
        target = victim;
    }
    memset(&g_chats[slot], 0, sizeof g_chats[slot]);
    g_chats[target] = rec;
    g_order_dirty = true;
    g_dirty = true;
    g_dir_gen++;
    dir_unlock();
}

/* ------------------------------------------------------------------ */
/* View order                                                          */
/* ------------------------------------------------------------------ */

/* a sorts BEFORE b: ts desc, then seq desc; never-active chats (ts == 0)
 * keep insertion order (seq asc) and sit below every chat with a message —
 * the old "a fresh chat appends to the end" behaviour, per partition. */
static bool view_before(const dp_chat_hdr_t *a, const dp_chat_hdr_t *b)
{
    if (a->ts != b->ts) {
        return a->ts > b->ts;
    }
    if (a->ts == 0) {
        return a->seq < b->seq;
    }
    return a->seq > b->seq;
}

static void resort(void)
{
    if (!g_order_dirty) {
        return;
    }
    int n = 0;
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_chats[i].uid != DP_CHAT_UID_NONE) {
            g_view[n++] = (uint16_t)i;
        }
    }
    /* Insertion sort: n <= 576 and the list is nearly sorted between
     * message bursts, so this is cheap and needs no scratch. */
    for (int i = 1; i < n; i++) {
        uint16_t key = g_view[i];
        int j = i - 1;
        while (j >= 0 && view_before(&g_chats[key], &g_chats[g_view[j]])) {
            g_view[j + 1] = g_view[j];
            j--;
        }
        g_view[j + 1] = key;
    }
    g_order_dirty = false;
}

int chat_dir_view(uint16_t *out)
{
    resort();
    if (out) {
        for (int i = 0; i < g_live; i++) {
            out[i] = g_view[i];
        }
    }
    return g_live;
}

int chat_dir_live_count(void)
{
    return g_live;
}

chat_uid_t chat_dir_uid_at_view(int i)
{
    resort();
    if (i < 0 || i >= g_live) {
        return DP_CHAT_UID_NONE;
    }
    return g_chats[g_view[i]].uid;
}

uint32_t chat_dir_ts(chat_uid_t uid)
{
    int slot = slot_of_uid(uid);
    return slot >= 0 ? g_chats[slot].ts : 0;
}

int chat_dir_unread_total(void)
{
    int total = 0;
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_chats[i].uid != DP_CHAT_UID_NONE) {
            total += g_chats[i].unread;
        }
    }
    return total;
}

/* ------------------------------------------------------------------ */
/* Archive access                                                      */
/* ------------------------------------------------------------------ */

int chat_dir_archived_count(void)
{
    return g_arch_n;
}

bool chat_dir_is_archived(chat_uid_t uid)
{
    for (int i = 0; i < g_arch_n; i++) {
        if (g_archive[i].uid == uid) {
            return true;
        }
    }
    return false;
}

int chat_dir_archive_list(chat_uid_t *out, int max)
{
    int n = g_arch_n < max ? g_arch_n : max;
    for (int i = 0; i < n; i++) {
        out[i] = g_archive[i].uid;
    }
    return n;
}

bool chat_dir_promote(chat_uid_t uid)
{
    for (int i = 0; i < g_arch_n; i++) {
        if (g_archive[i].uid != uid) {
            continue;
        }
        dp_chat_hdr_t rec = g_archive[i];
        bool rec_sms = (rec.flags & DP_CHAT_FLAG_SMS) != 0;
        int target = free_slot_in(partition_base(rec_sms),
                                  partition_count(rec_sms));
        if (target < 0) {
            int victim = demotion_victim(rec_sms);
            if (victim < 0) {
                /* S4a/M17e: every slot pinned — REFUSE before touching
                 * the archive. The old code removed the record from
                 * g_archive[] first, so this early return LOST the
                 * archived chat (in neither the archive nor live). */
                g_refused++;
                return false;
            }
            /* S4a/M17d: remove the record BEFORE demoting — demote_slot()
             * may shift g_archive[] when the archive is full. */
            memmove(&g_archive[i], &g_archive[i + 1],
                    (size_t)(g_arch_n - i - 1) * sizeof g_archive[0]);
            g_arch_n--;
            demote_slot(victim);
            target = victim;
        } else {
            memmove(&g_archive[i], &g_archive[i + 1],
                    (size_t)(g_arch_n - i - 1) * sizeof g_archive[0]);
            g_arch_n--;
        }
        rec.flags &= (uint8_t)~DP_CHAT_FLAG_ARCHIVED;
        g_chats[target] = rec;
        g_live++;
        g_order_dirty = true;
        g_dirty = true;
        /* S4a/M17e: mark archive.idx dirty — the old code never updated
         * it here, so a promoted chat kept showing in the on-disk
         * archive. S4a/M17f: the worker writes it. */
        g_arch_dirty = true;
        return true;
    }
    return false;
}

uint32_t chat_dir_demotions(void)
{
    return g_demotions;
}

uint32_t chat_dir_overflow_refused(void)
{
    return g_refused;
}

/* ------------------------------------------------------------------ */
/* chats.idx persistence                                               */
/* ------------------------------------------------------------------ */

void chat_dir_set_flush_debounce_s(uint32_t s)
{
    g_flush_debounce_s = s;
}

int chat_dir_flush_count(void)
{
    dir_lock();
    int n = g_flush_count;
    dir_unlock();
    return n;
}

int chat_dir_flush(void)
{
    /* S3b/B5: snapshot the directory under the lock, then hash and write
     * the snapshot with the lock released, so the CRC and the bytes come
     * from one consistent state and no UI mutation can straddle them
     * (the CRC-mismatch-wipes-the-directory finding). */
    uint32_t gen;
    dir_lock();
    gen = g_dir_gen;
    memcpy(g_flush_buf, g_chats, sizeof g_chats);
    dir_unlock();

    uint8_t hdr[CHAT_IDX_HDR];
    hdr[0] = (uint8_t)(CHAT_IDX_MAGIC & 0xFF);
    hdr[1] = (uint8_t)((CHAT_IDX_MAGIC >> 8) & 0xFF);
    hdr[2] = (uint8_t)((CHAT_IDX_MAGIC >> 16) & 0xFF);
    hdr[3] = (uint8_t)((CHAT_IDX_MAGIC >> 24) & 0xFF);
    hdr[4] = (uint8_t)(CHAT_IDX_VERSION & 0xFF);
    hdr[5] = (uint8_t)((CHAT_IDX_VERSION >> 8) & 0xFF);
    hdr[6] = (uint8_t)(UI_CHAT_MAX & 0xFF);
    hdr[7] = (uint8_t)((UI_CHAT_MAX >> 8) & 0xFF);
    hdr[8] = (uint8_t)(sizeof(dp_chat_hdr_t) & 0xFF);
    hdr[9] = (uint8_t)((sizeof(dp_chat_hdr_t) >> 8) & 0xFF);
    /* reserved[9] completes the 256-byte slot: 4+4+4+64+64+96+8+2+1+9. */
    uint32_t crc = crc32_of((const uint8_t *)g_flush_buf, sizeof g_flush_buf);
    hdr[12] = (uint8_t)(crc & 0xFF);
    hdr[13] = (uint8_t)((crc >> 8) & 0xFF);
    hdr[14] = (uint8_t)((crc >> 16) & 0xFF);
    hdr[15] = (uint8_t)((crc >> 24) & 0xFF);
    /* M31: hdr[10..11] are reserved but were never assigned — stack
     * garbage reached media. Define them so the header is deterministic. */
    hdr[10] = hdr[11] = 0;
    hdr[16] = hdr[17] = hdr[18] = hdr[19] = 0;

    /* Built under a temporary name and renamed in: a power cut leaves the
     * previous file (and the medium's other files) intact — the same
     * rule model/store.c's repair follows.
     *
     * S7b/N7: this caller keeps its two-part staged write (20 B header +
     * the 576-slot DP_BIG_BSS array) instead of routing through
     * hal_storage_write_file_atomic: a single-buffer call would need a
     * second ~144 KB contiguous staging copy for zero correctness gain.
     * The atomicity contract lives in the RENAME, and that is replace-
     * safe on every backend now — hal_storage_rename goes through
     * dp_posix_replace_path (FatFs included), locked by
     * tools/check-fs-guards.py and the n7 host tests. */
    char tmp[80];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_idx_path);
    if (hal_storage_write_at(HAL_STORAGE_USER, tmp, 0, hdr, sizeof hdr) != 0 ||
        hal_storage_write_at(HAL_STORAGE_USER, tmp, CHAT_IDX_HDR, g_flush_buf,
                             sizeof g_flush_buf) != 0) {
        hal_storage_remove(HAL_STORAGE_USER, tmp);
        return -1;
    }
    if (hal_storage_rename(HAL_STORAGE_USER, tmp, g_idx_path) != 0) {
        hal_storage_remove(HAL_STORAGE_USER, tmp);
        return -1;
    }
    dir_lock();
    /* Clear dirty only if nothing mutated the directory during the write;
     * otherwise leave it set so the next pass re-flushes (gen guard). */
    if (g_dir_gen == gen) {
        g_dirty = false;
    }
    g_ever_flushed = true;
    g_last_flush_s = now_s();
    g_flush_count++;
    dir_unlock();
    /* S4a/M17f: a forced flush also lands any dirty archive.idx (atomic,
     * CRC'd, off the UI thread). Idempotent — it no-ops when clean. */
    chat_dir_flush_archive();
    return 0;
}

void chat_dir_worker_step(void)
{
    uint32_t now = now_s();
    dir_lock();
    bool dirty = g_dirty;
    bool arch_dirty = g_arch_dirty;
    bool debounce = g_ever_flushed &&
                    (now - g_last_flush_s) < g_flush_debounce_s;
    dir_unlock();
    /* S4a/M17f: archive.idx rides the same worker window — demotion and
     * promotion are rare, so at most one atomic, CRC'd write per window. */
    if (arch_dirty && !debounce) {
        chat_dir_flush_archive();
    }
    if (!dirty || debounce) {
        return;   /* clean, or debounced: at most one write per window */
    }
    chat_dir_flush();
}