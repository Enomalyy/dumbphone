/*
 * msg_store.c — 2-tier paged message store (Stage 3 simplification).
 *
 * Replaces the 3,719-line 7-tier / 6-lock store with a single-lock 2-tier
 * design (~1,050 lines):
 *
 *   Tier 1 — Circular Flash WAL (/flash/wal.log, 128 x 512 B = 64 KB):
 *            Every append, ack, rekey, and store.c CHAT record is journalled
 *            in RAM and drained to LittleFS by the Core-0 io_worker.
 *   Tier 2 — Per-chat paged files on SD (/sdcard/wa/chat_<uid8>.dat, 4 KB
 *            pages of 12 x 340 B dp_msg_rec_t) + body spill side-objects
 *            (/sdcard/wa/body_<uid8>_<seq>.txt).
 *   RAM    — Unified 2-table staging (g_stage[32] active pages + g_pending[16]
 *            dirty/full/evicted pages awaiting SD write), searched by ONE
 *            helper (find_ram_page_locked) so reads, dedup, ack, rekey, and
 *            reclaim can never disagree.
 *   Read   — Non-blocking window API: serves resident pages from RAM and
 *            older pages through the read-only dp_page_cache / dp_stream.
 *
 * Locking invariant: ONE mutex (g_lock). Never held across storage I/O,
 * dp_stream / dp_page_cache calls, or the apply_chat recovery callback.
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hal/hal_mem.h"
#include "hal/hal_storage.h"
#include "model/chat_dir.h"
#include "model/chat_model.h"
#include "model/dp_msg_rec.h"
#include "model/dp_page_cache.h"
#include "model/dp_stream.h"
#include "model/messages.h"
#include "model/msg_store.h"

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;
static void lock_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
}
static void store_lock(void)   { lock_init(); xSemaphoreTake(s_lock, portMAX_DELAY); }
static void store_unlock(void) { xSemaphoreGive(s_lock); }
#elif defined(__EMSCRIPTEN__)
static void lock_init(void)    {}
static void store_lock(void)   {}
static void store_unlock(void) {}
#else
#include <pthread.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_init(void)    {}
static void store_lock(void)   { pthread_mutex_lock(&s_lock); }
static void store_unlock(void) { pthread_mutex_unlock(&s_lock); }
#endif

/* ------------------------------------------------------------------ */
/* Constants & data structures                                         */
/* ------------------------------------------------------------------ */

#define DP_MSG_FLUSH_IDLE_MS   500u
#define DP_MSG_FLUSH_PERIOD_S  10u

#define DP_MSG_STAGE_SLOTS     16u    /* active newest page per chat (64 KB) */
#define DP_MSG_PENDING_SLOTS   16u    /* full/evicted pages awaiting SD (64 KB) */
#define DP_MSG_WAL_SLOTS       128u   /* circular WAL: 128 x 512 B = 64 KB */
#define DP_MSG_WAL_SLOT        512u
#define DP_MSG_WAL_PAYLOAD_MAX (DP_MSG_WAL_SLOT - 16u)
#define DP_MSG_SPILL_QUEUE     16u
#define DP_MSG_SD_UPD_QUEUE    8u     /* ack/rekey for pages already on SD */
#define DP_WAL_MAGIC           0x31574C44u   /* "DLW1" */
#define DP_BODY_MAGIC          0x31425044u   /* "DPB1" */

typedef struct {
    uint32_t magic;
    uint32_t total_len;
    uint32_t reserved0;
    uint32_t reserved1;
} dp_body_hdr_t;

typedef struct {
    chat_uid_t uid;
    uint32_t   page_no;
    uint16_t   count;
    bool       dirty;
    uint32_t   gen;
    uint32_t   lru;
    uint8_t    buf[DP_MSG_PAGE_BYTES];
} stage_ent_t;

typedef struct {
    bool       busy;
    chat_uid_t uid;
    uint32_t   page_no;
    uint16_t   count;
    uint32_t   gen;
    uint8_t    buf[DP_MSG_PAGE_BYTES];
} pending_ent_t;

typedef struct {
    chat_uid_t uid;
    uint32_t   next_seq;    /* 1-based */
    uint32_t   last_ts;
} meta_ent_t;

typedef struct {
    bool       in_use;
    chat_uid_t uid;
    uint32_t   sid;
    uint32_t   lru;
} stream_ent_t;

typedef struct {
    bool       busy;
    chat_uid_t uid;
    uint32_t   seq;
    uint16_t   len;
    char       data[DP_MSG_SPILL_MAX];
} spill_ent_t;

typedef struct {
    bool       busy;
    bool       is_rekey;
    chat_uid_t uid;
    uint8_t    ack;
    char       old_id[DP_MSG_ID_LEN];
    char       new_id[DP_MSG_ID_LEN];
} sd_upd_ent_t;

/* ------------------------------------------------------------------ */
/* Static PSRAM state (DP_BIG_BSS)                                     */
/* ------------------------------------------------------------------ */

static DP_BIG_BSS stage_ent_t   g_stage[DP_MSG_STAGE_SLOTS];
static DP_BIG_BSS pending_ent_t g_pending[DP_MSG_PENDING_SLOTS];
static DP_BIG_BSS meta_ent_t    g_meta[UI_CHAT_MAX];
static DP_BIG_BSS spill_ent_t   g_spill[DP_MSG_SPILL_QUEUE];
static DP_BIG_BSS sd_upd_ent_t  g_sd_upd[DP_MSG_SD_UPD_QUEUE];
static DP_BIG_BSS uint8_t       g_wal[DP_MSG_WAL_SLOTS * DP_MSG_WAL_SLOT];
static DP_BIG_BSS bool          g_wal_dirty[DP_MSG_WAL_SLOTS];

/* Single-owner worker flush snapshots (never on stack). */
static DP_BIG_BSS uint8_t       g_snap_page[DP_MSG_PAGE_BYTES];
static DP_BIG_BSS uint8_t       g_snap_wal[DP_MSG_WAL_SLOT];
static DP_BIG_BSS char          g_snap_spill[DP_MSG_SPILL_MAX];
static DP_BIG_BSS uint8_t       g_scratch[DP_MSG_PAGE_BYTES];
static DP_BIG_BSS char          g_recover_body[DP_MSG_SPILL_MAX + 1];

/* Test-isolation file tracker (delete_files=true in msg_store_reset). */
static DP_BIG_BSS char          g_files[256][48];
static int                      g_file_count;

static stream_ent_t             g_strm[DP_STREAM_MAX];
static uint32_t                 g_lru_clock;
static uint32_t                 g_gen_clock;
static uint32_t                 g_wal_seq;

static _Atomic bool             g_up;
static _Atomic bool             g_flushing;
static bool                     g_forced;
static bool                     g_force_loading;
static bool                     g_wal_replaying;
static bool                     g_journaling = true;
static bool                     g_ever_flushed;
static uint32_t                 g_last_write_s;
static msg_store_stats_t        g_stats;

static char g_wa_dir[32]  = MSG_STORE_WA_DIR;
static char g_wal_path[48] = MSG_STORE_WAL_PATH;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint32_t now_s(void) { return (uint32_t)time(NULL); }
static hal_storage_part_t flash_part(void) { return hal_storage_part_of_tier(DP_TIER_FLASH); }
static hal_storage_part_t sd_part(void)    { return HAL_STORAGE_SD; }

static void chat_path(char *out, size_t cap, chat_uid_t uid)
{
    snprintf(out, cap, "%s/chat_%08x.dat", g_wa_dir, (unsigned)uid);
}

static void body_path(char *out, size_t cap, chat_uid_t uid, uint32_t seq)
{
    snprintf(out, cap, "%s/body_%08x_%u.txt", g_wa_dir, (unsigned)uid, (unsigned)seq);
}

static uint64_t fnv64_str(const char *s)
{
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void stream_body_path(char *out, size_t cap, const char *msg_id)
{
    uint64_t h = fnv64_str(msg_id);
    snprintf(out, cap, "%s/b_%08x%08x.txt", g_wa_dir,
             (unsigned)(h >> 32), (unsigned)(h & 0xFFFFFFFFu));
}

static size_t file_size(hal_storage_part_t part, const char *path)
{
    size_t len = 0;
    return hal_storage_size(part, path, &len) == 0 ? len : 0;
}

static void register_file_locked(const char *path)
{
    for (int i = 0; i < g_file_count; i++) {
        if (strcmp(g_files[i], path) == 0) return;
    }
    if (g_file_count < 256) {
        snprintf(g_files[g_file_count++], sizeof g_files[0], "%s", path);
    }
}

#if !defined(ESP_PLATFORM) && !defined(__EMSCRIPTEN__)
/* Host sim-clock hook: counts any accidental write on the UI thread (M33). */
__attribute__((weak)) bool dp_sim_clock_ui_thread_active(void);
#endif

static bool do_write_at(hal_storage_part_t part, const char *path,
                        uint64_t off, const void *buf, size_t len)
{
    if (!hal_storage_present(part)) return false;
    if (hal_storage_write_at(part, path, off, buf, len) != 0) return false;
    store_lock();
    g_stats.worker_writes++;
#if !defined(ESP_PLATFORM) && !defined(__EMSCRIPTEN__)
    if (dp_sim_clock_ui_thread_active && dp_sim_clock_ui_thread_active()) {
        g_stats.ui_thread_writes++;
    }
#endif
    register_file_locked(path);
    store_unlock();
    return true;
}

static bool read_page_sd(chat_uid_t uid, uint32_t page_no, uint8_t *dst)
{
    if (!hal_storage_present(sd_part())) return false;
    char p[64];
    chat_path(p, sizeof p, uid);
    size_t got = 0;
    if (hal_storage_read_at(sd_part(), p, (uint64_t)page_no * DP_MSG_PAGE_BYTES,
                            dst, DP_MSG_PAGE_BYTES, &got) != 0 ||
        got != DP_MSG_PAGE_BYTES) {
        return false;
    }
    return dp_chat_page_ok(dst, page_no);
}

/* UTF-8 safe prefix copy: never splits a multi-byte codepoint. */
static size_t utf8_safe_prefix(char *dst, size_t cap, const char *src, size_t len)
{
    if (cap == 0) return 0;
    size_t n = len < cap - 1 ? len : cap - 1;
    while (n > 0 && ((unsigned char)src[n] & 0xC0u) == 0x80u) {
        n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
    return n;
}

static uint16_t page_hdr_count(const uint8_t *page)
{
    dp_chat_page_hdr_t h;
    memcpy(&h, page, sizeof h);
    return h.count <= DP_MSG_REC_PER_PAGE ? h.count : (uint16_t)DP_MSG_REC_PER_PAGE;
}

static void page_rec_read(const uint8_t *page, uint16_t idx, dp_msg_rec_t *out)
{
    memcpy(out, page + DP_MSG_PAGE_HDR + (size_t)idx * sizeof(dp_msg_rec_t),
           sizeof(dp_msg_rec_t));
}

static void page_rec_write(uint8_t *page, uint16_t idx, const dp_msg_rec_t *r)
{
    memcpy(page + DP_MSG_PAGE_HDR + (size_t)idx * sizeof(dp_msg_rec_t),
           r, sizeof(dp_msg_rec_t));
}

static int page_find_id(const uint8_t *page, uint16_t count, const char *id)
{
    if (!id || !id[0]) return -1;
    for (uint16_t i = 0; i < count; i++) {
        dp_msg_rec_t r;
        page_rec_read(page, i, &r);
        if (r.id[0] && strncmp(r.id, id, DP_MSG_ID_LEN) == 0) return (int)i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Stream registry (read-only dp_page_cache handles)                   */
/* ------------------------------------------------------------------ */

static uint32_t stream_find_locked(chat_uid_t uid)
{
    for (int i = 0; i < (int)DP_STREAM_MAX; i++) {
        if (g_strm[i].in_use && g_strm[i].uid == uid) {
            g_strm[i].lru = ++g_lru_clock;
            return g_strm[i].sid;
        }
    }
    return 0;
}

static uint32_t ensure_stream(chat_uid_t uid)
{
    store_lock();
    uint32_t sid = stream_find_locked(uid);
    if (sid != 0) {
        store_unlock();
        return sid;
    }
    int slot = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    for (int i = 0; i < (int)DP_STREAM_MAX; i++) {
        if (!g_strm[i].in_use) { slot = i; break; }
        if (g_strm[i].lru < oldest) { oldest = g_strm[i].lru; slot = i; }
    }
    uint32_t evict_sid = 0;
    if (slot >= 0 && g_strm[slot].in_use) {
        evict_sid = g_strm[slot].sid;
        g_strm[slot].in_use = false;
        g_strm[slot].sid = 0;
    }
    store_unlock();

    if (evict_sid != 0) {
        dp_stream_close(evict_sid);
    }

    dp_stream_desc_t desc;
    memset(&desc, 0, sizeof desc);
    desc.tier = DP_TIER_SD;
    desc.owner_app = DP_MSG_STORE_APP;
    chat_path(desc.path, sizeof desc.path, uid);
    uint32_t new_sid = 0;
    if (dp_stream_open(&desc, &new_sid) != 0 || new_sid == 0) {
        return 0;
    }

    store_lock();
    /* Another thread may have raced us to open uid. */
    uint32_t existing = stream_find_locked(uid);
    if (existing != 0) {
        store_unlock();
        dp_stream_close(new_sid);
        return existing;
    }
    int put = -1;
    for (int i = 0; i < (int)DP_STREAM_MAX; i++) {
        if (!g_strm[i].in_use) { put = i; break; }
    }
    if (put < 0) {
        store_unlock();
        dp_stream_close(new_sid);
        return 0;
    }
    g_strm[put].in_use = true;
    g_strm[put].uid = uid;
    g_strm[put].sid = new_sid;
    g_strm[put].lru = ++g_lru_clock;
    store_unlock();
    return new_sid;
}

static void invalidate_cache_page(chat_uid_t uid, uint32_t page_no)
{
    store_lock();
    uint32_t sid = stream_find_locked(uid);
    store_unlock();
    if (sid != 0) {
        dp_page_cache_invalidate(sid, page_no);
    }
}

/* ------------------------------------------------------------------ */
/* Metadata & unified RAM page lookup                                  */
/* ------------------------------------------------------------------ */

static meta_ent_t *meta_find_locked(chat_uid_t uid)
{
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_meta[i].uid == uid) return &g_meta[i];
    }
    return NULL;
}

static meta_ent_t *meta_ensure_locked(chat_uid_t uid)
{
    meta_ent_t *m = meta_find_locked(uid);
    if (m) return m;
    for (int i = 0; i < UI_CHAT_MAX; i++) {
        if (g_meta[i].uid == 0) {
            g_meta[i].uid = uid;
            g_meta[i].next_seq = 1;
            g_meta[i].last_ts = 0;
            return &g_meta[i];
        }
    }
    return NULL;
}

static DP_BIG_BSS uint8_t g_cold_buf[DP_MSG_PAGE_BYTES];
static _Atomic bool       g_cold_busy;

static void derive_cold_from_sd(chat_uid_t uid)
{
    store_lock();
    bool have = (meta_find_locked(uid) != NULL);
    store_unlock();
    if (have || !hal_storage_present(sd_part())) return;

    char p[64];
    chat_path(p, sizeof p, uid);
    size_t sz = file_size(sd_part(), p);
    uint32_t npages = (uint32_t)(sz / DP_MSG_PAGE_BYTES);
    if (npages == 0) return;

    if (atomic_exchange_explicit(&g_cold_busy, true, memory_order_acq_rel)) {
        return;
    }
    uint32_t last_pg = npages - 1u;
    uint32_t next_seq = 1;
    uint32_t last_ts = 0;
    if (read_page_sd(uid, last_pg, g_cold_buf)) {
        uint16_t cnt = page_hdr_count(g_cold_buf);
        if (cnt > 0) {
            dp_msg_rec_t last_r;
            page_rec_read(g_cold_buf, (uint16_t)(cnt - 1u), &last_r);
            if (dp_msg_rec_ok(&last_r)) {
                next_seq = last_r.msg_seq + 1u;
                last_ts = last_r.ts;
            }
        }
    }
    atomic_store_explicit(&g_cold_busy, false, memory_order_release);

    if (next_seq > 1) {
        store_lock();
        meta_ent_t *m = meta_ensure_locked(uid);
        if (m && m->next_seq < next_seq) {
            m->next_seq = next_seq;
            if (last_ts > m->last_ts) m->last_ts = last_ts;
        }
        store_unlock();
    }
}

/* THE single RAM lookup: checks BOTH g_stage[] and g_pending[]. */
static uint8_t *find_ram_page_locked(chat_uid_t uid, uint32_t page_no,
                                     uint16_t *out_count, uint8_t *out_src)
{
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
        if (g_stage[i].uid == uid && g_stage[i].page_no == page_no) {
            g_stage[i].lru = ++g_lru_clock;
            if (out_count) *out_count = g_stage[i].count;
            if (out_src) *out_src = 0;
            return g_stage[i].buf;
        }
    }
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (g_pending[i].busy && g_pending[i].uid == uid &&
            g_pending[i].page_no == page_no) {
            if (out_count) *out_count = g_pending[i].count;
            if (out_src) *out_src = 1;
            return g_pending[i].buf;
        }
    }
    return NULL;
}

static bool enqueue_pending_locked(chat_uid_t uid, uint32_t page_no,
                                   uint16_t count, const uint8_t *buf)
{
    /* Update existing pending slot for (uid, page_no) if already queued. */
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (g_pending[i].busy && g_pending[i].uid == uid &&
            g_pending[i].page_no == page_no) {
            memcpy(g_pending[i].buf, buf, DP_MSG_PAGE_BYTES);
            g_pending[i].count = count;
            g_pending[i].gen = ++g_gen_clock;
            dp_chat_page_seal(g_pending[i].buf, page_no, count);
            return true;
        }
    }
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (!g_pending[i].busy) {
            g_pending[i].busy = true;
            g_pending[i].uid = uid;
            g_pending[i].page_no = page_no;
            g_pending[i].count = count;
            g_pending[i].gen = ++g_gen_clock;
            memcpy(g_pending[i].buf, buf, DP_MSG_PAGE_BYTES);
            dp_chat_page_seal(g_pending[i].buf, page_no, count);
            return true;
        }
    }
    return false;
}

static stage_ent_t *stage_find_locked(chat_uid_t uid)
{
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
        if (g_stage[i].uid == uid) {
            g_stage[i].lru = ++g_lru_clock;
            return &g_stage[i];
        }
    }
    return NULL;
}

/* Ensure uid has a staging slot for `want_page`. Returns NULL on EBUSY. */
static stage_ent_t *stage_ensure_locked(chat_uid_t uid, uint32_t want_page,
                                        const uint8_t *seed_page, uint16_t seed_cnt)
{
    stage_ent_t *e = stage_find_locked(uid);
    if (e) return e;

    int slot = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
        if (g_stage[i].uid == 0) { slot = i; break; }
        if (g_stage[i].lru < oldest) { oldest = g_stage[i].lru; slot = i; }
    }
    if (slot < 0) return NULL;

    /* Evict LRU slot if occupied and dirty. */
    if (g_stage[slot].uid != 0 && g_stage[slot].dirty && g_stage[slot].count > 0) {
        if (!enqueue_pending_locked(g_stage[slot].uid, g_stage[slot].page_no,
                                    g_stage[slot].count, g_stage[slot].buf)) {
            return NULL;   /* g_pending full -> DP_MSG_EBUSY */
        }
    }

    e = &g_stage[slot];
    memset(e, 0, sizeof *e);
    e->uid = uid;
    e->page_no = want_page;
    e->lru = ++g_lru_clock;
    e->gen = ++g_gen_clock;

    /* Reclaim from g_pending if this exact page is still awaiting SD write! */
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (g_pending[i].busy && g_pending[i].uid == uid &&
            g_pending[i].page_no == want_page) {
            memcpy(e->buf, g_pending[i].buf, DP_MSG_PAGE_BYTES);
            e->count = g_pending[i].count;
            e->dirty = true;
            g_pending[i].busy = false;
            g_stats.evict_reclaims++;
            return e;
        }
    }
    if (seed_page && seed_cnt > 0) {
        memcpy(e->buf, seed_page, DP_MSG_PAGE_BYTES);
        e->count = seed_cnt;
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* WAL helpers (Tier 1: circular 128 x 512 B in PSRAM -> /flash/wal)   */
/* ------------------------------------------------------------------ */

/* M31: CRC over header bytes [4..11] (seq+kind+len) + payload [16..16+len]. */
static uint32_t wal_slot_crc(const uint8_t *slot_buf, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 4; i < 12; i++) {
        crc ^= slot_buf[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
        }
    }
    for (size_t i = 16; i < 16 + len; i++) {
        crc ^= slot_buf[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static int wal_append_locked(uint16_t kind, const void *payload, size_t len)
{
    if (!g_journaling || g_wal_replaying) return 0;
    if (!payload || len == 0 || len > DP_MSG_WAL_PAYLOAD_MAX) return -1;

    uint32_t seq = g_wal_seq;
    uint32_t slot = seq % DP_MSG_WAL_SLOTS;
    /* M14b: never overwrite an undrained WAL slot. */
    if (g_wal_dirty[slot]) {
        g_stats.wal_drops++;
        return -1;
    }
    g_wal_seq = seq + 1u;
    uint8_t *dst = g_wal + (size_t)slot * DP_MSG_WAL_SLOT;
    memset(dst, 0, DP_MSG_WAL_SLOT);

    uint32_t magic = DP_WAL_MAGIC;
    uint16_t k16 = kind;
    uint16_t l16 = (uint16_t)len;
    memcpy(dst + 0,  &magic, 4);
    memcpy(dst + 4,  &seq,   4);
    memcpy(dst + 8,  &k16,   2);
    memcpy(dst + 10, &l16,   2);
    memcpy(dst + 16, payload, len);
    uint32_t crc = wal_slot_crc(dst, len);
    memcpy(dst + 12, &crc,   4);

    g_wal_dirty[slot] = true;
    g_stats.wal_appends++;
    return 0;
}

int msg_store_wal_append(uint16_t kind, const void *payload, size_t len)
{
    store_lock();
    int rc = wal_append_locked(kind, payload, len);
    store_unlock();
    return rc;
}

/* ------------------------------------------------------------------ */
/* Write path (UI thread — RAM + WAL mirror only, never storage I/O)   */
/* ------------------------------------------------------------------ */

static bool id_resident_locked(chat_uid_t uid, const char *id)
{
    if (!id || !id[0]) return false;
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
        if (g_stage[i].uid == uid &&
            page_find_id(g_stage[i].buf, g_stage[i].count, id) >= 0) {
            return true;
        }
    }
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (g_pending[i].busy && g_pending[i].uid == uid &&
            page_find_id(g_pending[i].buf, g_pending[i].count, id) >= 0) {
            return true;
        }
    }
    return false;
}

bool msg_store_id_resident(chat_uid_t uid, const char *id)
{
    if (uid == DP_CHAT_UID_NONE || !id || !id[0]) return false;
    store_lock();
    bool hit = id_resident_locked(uid, id);
    store_unlock();
    return hit;
}

static int append_internal(chat_uid_t uid, const dp_msg_in_t *in,
                           uint32_t *out_seq, uint32_t forced_seq)
{
    if (uid == DP_CHAT_UID_NONE || !in || !in->body) return DP_MSG_EBADARG;
    size_t blen = strlen(in->body);
    if (blen > DP_MSG_SPILL_MAX) return DP_MSG_ENOROOM;

    if (!atomic_load_explicit(&g_up, memory_order_acquire)) {
        msg_store_init();
    }
    derive_cold_from_sd(uid);

    /* If uid is not staged and its active page already exists on SD, read
     * that partial page outside g_lock (only during cold recovery or first
     * append to a cold chat). */
    bool need_sd_seed = false;
    uint32_t seed_pg = 0;
    store_lock();
    if (!stage_find_locked(uid)) {
        meta_ent_t *m = meta_find_locked(uid);
        uint32_t seq_hint = forced_seq ? forced_seq : (m ? m->next_seq : 1u);
        uint32_t pg = (seq_hint - 1u) / DP_MSG_REC_PER_PAGE;
        uint16_t pcnt = 0;
        if (!find_ram_page_locked(uid, pg, &pcnt, NULL) && (seq_hint - 1u) % DP_MSG_REC_PER_PAGE != 0) {
            need_sd_seed = true;
            seed_pg = pg;
        }
    }
    store_unlock();

    uint16_t seed_cnt = 0;
    bool have_seed = false;
    if (need_sd_seed && !atomic_exchange_explicit(&g_cold_busy, true, memory_order_acq_rel)) {
        if (read_page_sd(uid, seed_pg, g_cold_buf)) {
            seed_cnt = page_hdr_count(g_cold_buf);
            have_seed = (seed_cnt > 0 && seed_cnt < DP_MSG_REC_PER_PAGE);
        }
        atomic_store_explicit(&g_cold_busy, false, memory_order_release);
    }

    store_lock();
    if (in->id[0] && id_resident_locked(uid, in->id)) {
        g_stats.dupes++;
        store_unlock();
        return DP_MSG_EDUP;
    }

    meta_ent_t *m = meta_ensure_locked(uid);
    if (!m) {
        store_unlock();
        return DP_MSG_ENOROOM;
    }

    uint32_t seq = forced_seq ? forced_seq : m->next_seq;
    if (seq == 0) seq = 1;
    uint32_t want_pg = (seq - 1u) / DP_MSG_REC_PER_PAGE;

    stage_ent_t *e = stage_ensure_locked(uid, want_pg,
                                         have_seed ? g_cold_buf : NULL, seed_cnt);
    if (!e) {
        g_stats.busy_refusals++;
        store_unlock();
        return DP_MSG_EBUSY;
    }

    /* If active page is full or belongs to an earlier page, seal & hand to g_pending. */
    if (e->page_no != want_pg || e->count >= DP_MSG_REC_PER_PAGE) {
        if (e->dirty && e->count > 0) {
            if (!enqueue_pending_locked(e->uid, e->page_no, e->count, e->buf)) {
                g_stats.busy_refusals++;
                store_unlock();
                return DP_MSG_EBUSY;
            }
        }
        memset(e->buf, 0, DP_MSG_PAGE_BYTES);
        e->page_no = want_pg;
        e->count = 0;
        e->dirty = false;
        e->gen = ++g_gen_clock;
    }

    bool extern_stream = (in->media_size_bytes > blen);
    bool spilled = extern_stream || (blen >= DP_MSG_BODY_INLINE);
    int spill_slot = -1;
    if (spilled && !extern_stream) {
        for (int i = 0; i < (int)DP_MSG_SPILL_QUEUE; i++) {
            if (!g_spill[i].busy) { spill_slot = i; break; }
        }
        if (spill_slot < 0) {
            g_stats.busy_refusals++;
            store_unlock();
            return DP_MSG_EBUSY;
        }
    }

    dp_msg_rec_t r;
    memset(&r, 0, sizeof r);
    r.ts = in->ts;
    r.msg_seq = seq;
    snprintf(r.id, sizeof r.id, "%s", in->id);
    snprintf(r.reply_to_id, sizeof r.reply_to_id, "%s", in->reply_to_id);
    snprintf(r.reply_preview, sizeof r.reply_preview, "%s", in->reply_preview);
    snprintf(r.from, sizeof r.from, "%s", in->from);
    utf8_safe_prefix(r.body, sizeof r.body, in->body, blen);
    r.ack = in->ack;
    r.flags = (in->mine ? DP_MSG_FLAG_MINE : 0u) |
              (spilled ? DP_MSG_FLAG_BODY_SPILL : 0u);
    r.media_dur_sec = in->media_dur_sec;
    r.media_size_bytes = extern_stream ? in->media_size_bytes
                       : (spilled ? (uint32_t)blen : in->media_size_bytes);
    dp_msg_rec_seal(&r);

    if (spill_slot >= 0) {
        g_spill[spill_slot].busy = true;
        g_spill[spill_slot].uid = uid;
        g_spill[spill_slot].seq = seq;
        g_spill[spill_slot].len = (uint16_t)blen;
        memcpy(g_spill[spill_slot].data, in->body, blen);
    }

    uint16_t idx = (uint16_t)((seq - 1u) % DP_MSG_REC_PER_PAGE);
    if (idx > e->count) idx = e->count;
    page_rec_write(e->buf, idx, &r);
    if (idx >= e->count) e->count = (uint16_t)(idx + 1u);
    dp_chat_page_seal(e->buf, e->page_no, e->count);
    e->dirty = true;
    e->gen = ++g_gen_clock;
    e->lru = ++g_lru_clock;

    if (seq >= m->next_seq) m->next_seq = seq + 1u;
    if (in->ts > m->last_ts) m->last_ts = in->ts;
    g_stats.appends++;

    /* Journal to Tier 1 WAL (uid:4 + dp_msg_rec_t:340 = 344 B <= 496 B). */
    uint8_t wbuf[4 + sizeof(dp_msg_rec_t)];
    uint32_t u32 = (uint32_t)uid;
    memcpy(wbuf, &u32, 4);
    memcpy(wbuf + 4, &r, sizeof r);
    (void)wal_append_locked(DP_WAL_KIND_MSG, wbuf, sizeof wbuf);

    if (out_seq) *out_seq = seq;
    store_unlock();
    return DP_MSG_OK;
}

int msg_store_append(chat_uid_t uid, const dp_msg_in_t *in, uint32_t *out_seq)
{
    return append_internal(uid, in, out_seq, 0);
}

/* Update a record in-place in RAM (checks BOTH g_stage and g_pending).
 * Returns: 1 updated, 0 found in RAM but refused (e.g. ack regression or
 * FAILED/LOCAL), -1 not found in RAM. */
static int update_ram_rec_locked(chat_uid_t uid, const char *msg_id,
                                 uint8_t new_ack, bool do_ack,
                                 const char *new_id, bool do_rekey)
{
    /* Search g_stage */
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
        if (g_stage[i].uid != uid) continue;
        int idx = page_find_id(g_stage[i].buf, g_stage[i].count, msg_id);
        if (idx < 0) continue;
        dp_msg_rec_t r;
        page_rec_read(g_stage[i].buf, (uint16_t)idx, &r);
        bool changed = false;
        if (do_ack && new_ack > r.ack &&
            r.ack != UI_MSG_ACK_FAILED && r.ack != UI_MSG_ACK_LOCAL) {
            r.ack = new_ack;
            changed = true;
        }
        if (do_rekey && new_id && new_id[0]) {
            snprintf(r.id, sizeof r.id, "%s", new_id);
            changed = true;
        }
        if (!changed) return 0;
        dp_msg_rec_seal(&r);
        page_rec_write(g_stage[i].buf, (uint16_t)idx, &r);
        dp_chat_page_seal(g_stage[i].buf, g_stage[i].page_no, g_stage[i].count);
        g_stage[i].dirty = true;
        g_stage[i].gen = ++g_gen_clock;
        return 1;
    }
    /* Search g_pending */
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (!g_pending[i].busy || g_pending[i].uid != uid) continue;
        int idx = page_find_id(g_pending[i].buf, g_pending[i].count, msg_id);
        if (idx < 0) continue;
        dp_msg_rec_t r;
        page_rec_read(g_pending[i].buf, (uint16_t)idx, &r);
        bool changed = false;
        if (do_ack && new_ack > r.ack &&
            r.ack != UI_MSG_ACK_FAILED && r.ack != UI_MSG_ACK_LOCAL) {
            r.ack = new_ack;
            changed = true;
        }
        if (do_rekey && new_id && new_id[0]) {
            snprintf(r.id, sizeof r.id, "%s", new_id);
            changed = true;
        }
        if (!changed) return 0;
        dp_msg_rec_seal(&r);
        page_rec_write(g_pending[i].buf, (uint16_t)idx, &r);
        dp_chat_page_seal(g_pending[i].buf, g_pending[i].page_no, g_pending[i].count);
        g_pending[i].gen = ++g_gen_clock;
        return 1;
    }
    return -1;
}

static bool queue_sd_upd_locked(chat_uid_t uid, bool is_rekey, uint8_t ack,
                                const char *old_id, const char *new_id)
{
    for (int i = 0; i < (int)DP_MSG_SD_UPD_QUEUE; i++) {
        if (!g_sd_upd[i].busy) {
            g_sd_upd[i].busy = true;
            g_sd_upd[i].is_rekey = is_rekey;
            g_sd_upd[i].uid = uid;
            g_sd_upd[i].ack = ack;
            snprintf(g_sd_upd[i].old_id, sizeof g_sd_upd[i].old_id, "%s", old_id ? old_id : "");
            snprintf(g_sd_upd[i].new_id, sizeof g_sd_upd[i].new_id, "%s", new_id ? new_id : "");
            g_stats.patches_queued++;
            return true;
        }
    }
    g_stats.patches_dropped++;
    return false;
}

int msg_store_ack(chat_uid_t uid, const char *msg_id, uint8_t ack)
{
    if (uid == DP_CHAT_UID_NONE || !msg_id || !msg_id[0]) return 0;
    store_lock();
    int r = update_ram_rec_locked(uid, msg_id, ack, true, NULL, false);
    bool ok = (r == 1);
    if (r < 0) {
        meta_ent_t *m = meta_find_locked(uid);
        /* Only queue an SD patch if this chat actually has older pages on SD. */
        if (m && m->next_seq > DP_MSG_REC_PER_PAGE + 1u) {
            ok = queue_sd_upd_locked(uid, false, ack, msg_id, NULL);
        }
    }
    if (ok) {
        uint8_t wbuf[4 + DP_MSG_ID_LEN + 1];
        memset(wbuf, 0, sizeof wbuf);
        uint32_t u32 = (uint32_t)uid;
        memcpy(wbuf, &u32, 4);
        snprintf((char *)(wbuf + 4), DP_MSG_ID_LEN, "%s", msg_id);
        wbuf[4 + DP_MSG_ID_LEN] = ack;
        (void)wal_append_locked(DP_WAL_KIND_ACK, wbuf, sizeof wbuf);
    }
    store_unlock();
    return ok ? 1 : 0;
}

int msg_store_rekey(chat_uid_t uid, const char *old_id, const char *new_id)
{
    if (uid == DP_CHAT_UID_NONE || !old_id || !old_id[0] || !new_id || !new_id[0])
        return 0;
    store_lock();
    int r = update_ram_rec_locked(uid, old_id, 0, false, new_id, true);
    bool ok = (r == 1);
    if (r < 0) {
        meta_ent_t *m = meta_find_locked(uid);
        if (m && m->next_seq > DP_MSG_REC_PER_PAGE + 1u) {
            ok = queue_sd_upd_locked(uid, true, 0, old_id, new_id);
        }
    }
    if (ok) {
        uint8_t wbuf[4 + 2 * DP_MSG_ID_LEN];
        memset(wbuf, 0, sizeof wbuf);
        uint32_t u32 = (uint32_t)uid;
        memcpy(wbuf, &u32, 4);
        snprintf((char *)(wbuf + 4), DP_MSG_ID_LEN, "%s", old_id);
        snprintf((char *)(wbuf + 4 + DP_MSG_ID_LEN), DP_MSG_ID_LEN, "%s", new_id);
        (void)wal_append_locked(DP_WAL_KIND_REKEY, wbuf, sizeof wbuf);
    }
    store_unlock();
    return ok ? 1 : 0;
}

int msg_store_expire_pending(chat_uid_t uid, uint32_t now, uint32_t timeout_s,
                             char *out_id, size_t cap)
{
    if (uid == DP_CHAT_UID_NONE) return 0;
    store_lock();
    stage_ent_t *e = stage_find_locked(uid);
    if (e) {
        for (uint16_t i = 0; i < e->count; i++) {
            dp_msg_rec_t r;
            page_rec_read(e->buf, i, &r);
            if ((r.flags & DP_MSG_FLAG_MINE) && r.ack == UI_MSG_ACK_PENDING &&
                now >= r.ts && (now - r.ts) > timeout_s) {
                r.ack = UI_MSG_ACK_FAILED;
                dp_msg_rec_seal(&r);
                page_rec_write(e->buf, i, &r);
                dp_chat_page_seal(e->buf, e->page_no, e->count);
                e->dirty = true;
                e->gen = ++g_gen_clock;
                if (out_id && cap > 0) snprintf(out_id, cap, "%s", r.id);
                uint8_t wbuf[4 + DP_MSG_ID_LEN + 1];
                memset(wbuf, 0, sizeof wbuf);
                uint32_t u32 = (uint32_t)uid;
                memcpy(wbuf, &u32, 4);
                snprintf((char *)(wbuf + 4), DP_MSG_ID_LEN, "%s", r.id);
                wbuf[4 + DP_MSG_ID_LEN] = UI_MSG_ACK_FAILED;
                (void)wal_append_locked(DP_WAL_KIND_ACK, wbuf, sizeof wbuf);
                store_unlock();
                return 1;
            }
        }
    }
    store_unlock();
    return 0;
}

int msg_store_consume_echo(chat_uid_t uid, uint32_t ts, const char *body,
                           const char *new_id, uint8_t ack)
{
    if (uid == DP_CHAT_UID_NONE || !body || !new_id || !new_id[0]) return 0;
    store_lock();
    stage_ent_t *e = stage_find_locked(uid);
    if (e) {
        for (uint16_t i = 0; i < e->count; i++) {
            dp_msg_rec_t r;
            page_rec_read(e->buf, i, &r);
            if ((r.flags & DP_MSG_FLAG_MINE) && r.ack == UI_MSG_ACK_PENDING &&
                strncmp(r.id, new_id, DP_MSG_ID_LEN) != 0 &&
                (r.ts == ts || (ts >= r.ts && ts - r.ts <= 5u) ||
                 (r.ts >= ts && r.ts - ts <= 5u)) &&
                strncmp(r.body, body, DP_MSG_BODY_INLINE - 1) == 0) {
                char old_id[DP_MSG_ID_LEN];
                snprintf(old_id, sizeof old_id, "%s", r.id);
                snprintf(r.id, sizeof r.id, "%s", new_id);
                if (ack > r.ack) r.ack = ack;
                dp_msg_rec_seal(&r);
                page_rec_write(e->buf, i, &r);
                dp_chat_page_seal(e->buf, e->page_no, e->count);
                e->dirty = true;
                e->gen = ++g_gen_clock;

                uint8_t rbuf[4 + 2 * DP_MSG_ID_LEN];
                memset(rbuf, 0, sizeof rbuf);
                uint32_t u32 = (uint32_t)uid;
                memcpy(rbuf, &u32, 4);
                snprintf((char *)(rbuf + 4), DP_MSG_ID_LEN, "%s", old_id);
                snprintf((char *)(rbuf + 4 + DP_MSG_ID_LEN), DP_MSG_ID_LEN, "%s", new_id);
                (void)wal_append_locked(DP_WAL_KIND_REKEY, rbuf, sizeof rbuf);

                uint8_t abuf[4 + DP_MSG_ID_LEN + 1];
                memset(abuf, 0, sizeof abuf);
                memcpy(abuf, &u32, 4);
                snprintf((char *)(abuf + 4), DP_MSG_ID_LEN, "%s", new_id);
                abuf[4 + DP_MSG_ID_LEN] = r.ack;
                (void)wal_append_locked(DP_WAL_KIND_ACK, abuf, sizeof abuf);

                store_unlock();
                return 1;
            }
        }
    }
    store_unlock();
    return 0;
}

uint32_t msg_store_last_ts(chat_uid_t uid)
{
    if (uid == DP_CHAT_UID_NONE) return 0;
    derive_cold_from_sd(uid);
    store_lock();
    meta_ent_t *m = meta_find_locked(uid);
    uint32_t ts = m ? m->last_ts : 0;
    store_unlock();
    return ts;
}

uint32_t msg_store_last_seq(chat_uid_t uid)
{
    if (uid == DP_CHAT_UID_NONE) return 0;
    derive_cold_from_sd(uid);
    store_lock();
    meta_ent_t *m = meta_find_locked(uid);
    uint32_t seq = (m && m->next_seq > 1) ? (m->next_seq - 1u) : 0;
    store_unlock();
    return seq;
}

/* ------------------------------------------------------------------ */
/* Read path — non-blocking window API                                 */
/* ------------------------------------------------------------------ */

dp_win_status_t msg_store_acquire_window(chat_uid_t uid, uint32_t before_seq,
                                         int count, dp_msg_window_t *out)
{
    if (!out || uid == DP_CHAT_UID_NONE || count <= 0 || count > DP_MSG_WINDOW_MAX) {
        if (out) { memset(out, 0, sizeof *out); out->status = DP_WIN_EBADARG; }
        return DP_WIN_EBADARG;
    }
    memset(out, 0, sizeof *out);
    out->uid = uid;

    if (g_force_loading) {
        out->status = DP_WIN_LOADING;
        return DP_WIN_LOADING;
    }

    derive_cold_from_sd(uid);
    store_lock();
    meta_ent_t *m = meta_find_locked(uid);
    uint32_t total = (m && m->next_seq > 1) ? (m->next_seq - 1u) : 0;
    store_unlock();

    if (total == 0) {
        if (!hal_storage_present(sd_part()) && before_seq > 0) {
            out->status = DP_WIN_MEDIA_ABSENT;
            return DP_WIN_MEDIA_ABSENT;
        }
        out->status = DP_WIN_EMPTY;
        return DP_WIN_EMPTY;
    }

    uint32_t hi = (before_seq == 0 || before_seq > total + 1u) ? total : (before_seq - 1u);
    if (hi == 0) {
        out->status = DP_WIN_EMPTY;
        return DP_WIN_EMPTY;
    }
    uint32_t lo = (hi >= (uint32_t)count) ? (hi - (uint32_t)count + 1u) : 1u;
    uint32_t first_pg = (lo - 1u) / DP_MSG_REC_PER_PAGE;
    uint32_t last_pg  = (hi - 1u) / DP_MSG_REC_PER_PAGE;

    bool any_loading = false;
    bool any_absent = false;
    uint32_t sid = 0;

    for (uint32_t pg = first_pg; pg <= last_pg && out->n_pages < DP_MSG_WINDOW_MAX_PAGES; pg++) {
        uint16_t pcnt = 0;
        uint8_t psrc = 0;
        uint8_t page_copy_ok = 0;

        /* Check unified RAM layer (g_stage + g_pending) first. */
        store_lock();
        uint8_t *ram = find_ram_page_locked(uid, pg, &pcnt, &psrc);
        if (ram) {
            for (uint16_t i = 0; i < pcnt && out->count < count; i++) {
                dp_msg_rec_t r;
                page_rec_read(ram, i, &r);
                if (dp_msg_rec_ok(&r) && r.msg_seq >= lo && r.msg_seq <= hi) {
                    out->recs[out->count++] = r;
                }
            }
            page_copy_ok = 1;
        }
        store_unlock();

        if (page_copy_ok) {
            out->page_no[out->n_pages] = pg;
            out->page_src[out->n_pages] = psrc;
            out->handles[out->n_pages] = 0;
            out->n_pages++;
            continue;
        }

        if (!hal_storage_present(sd_part())) {
            any_absent = true;
            continue;
        }

        if (sid == 0) sid = ensure_stream(uid);
        if (sid == 0) {
            any_absent = true;
            continue;
        }

        uint32_t h = 0;
        const void *vptr = NULL;
        dp_page_status_t rc = dp_stream_acquire_page(sid, pg, 0, &vptr, &h);
        const uint8_t *ptr = (const uint8_t *)vptr;
        if (rc == DP_PAGE_LOADING) {
            any_loading = true;
            if (h != 0) dp_stream_release_page(h);
            continue;
        }
        if (rc != DP_PAGE_OK || !ptr || !dp_chat_page_ok(ptr, pg)) {
            if (h != 0) dp_stream_release_page(h);
            any_absent = true;
            continue;
        }

        uint16_t cnt = page_hdr_count(ptr);
        for (uint16_t i = 0; i < cnt && out->count < count; i++) {
            dp_msg_rec_t r;
            page_rec_read(ptr, i, &r);
            if (dp_msg_rec_ok(&r) && r.msg_seq >= lo && r.msg_seq <= hi) {
                out->recs[out->count++] = r;
            }
        }
        out->page_no[out->n_pages] = pg;
        out->page_src[out->n_pages] = 2;
        out->handles[out->n_pages] = h;
        out->n_pages++;
    }

    if (out->count > 0) {
        out->first_seq = out->recs[0].msg_seq;
        out->last_seq  = out->recs[out->count - 1].msg_seq;
    }

    if (any_loading)      out->status = DP_WIN_LOADING;
    else if (any_absent)  out->status = DP_WIN_MEDIA_ABSENT;
    else if (out->count == 0) out->status = DP_WIN_EMPTY;
    else                  out->status = DP_WIN_OK;
    return out->status;
}

void msg_store_release_window(dp_msg_window_t *out)
{
    if (!out) return;
    for (uint8_t i = 0; i < out->n_pages && i < DP_MSG_WINDOW_MAX_PAGES; i++) {
        if (out->handles[i] != 0) {
            dp_stream_release_page(out->handles[i]);
            out->handles[i] = 0;
        }
    }
    out->n_pages = 0;
}

int msg_store_load_recent(chat_uid_t uid, dp_msg_rec_t *out, int max, int *count)
{
    if (!out || max <= 0 || !count || uid == DP_CHAT_UID_NONE) return -1;
    *count = 0;
    if (max > DP_MSG_WINDOW_MAX) max = DP_MSG_WINDOW_MAX;

    derive_cold_from_sd(uid);
    store_lock();
    meta_ent_t *m = meta_find_locked(uid);
    uint32_t total = (m && m->next_seq > 1) ? (m->next_seq - 1u) : 0;
    store_unlock();
    if (total == 0) return 0;

    uint32_t lo = (total >= (uint32_t)max) ? (total - (uint32_t)max + 1u) : 1u;
    uint32_t first_pg = (lo - 1u) / DP_MSG_REC_PER_PAGE;
    uint32_t last_pg  = (total - 1u) / DP_MSG_REC_PER_PAGE;

    for (uint32_t pg = first_pg; pg <= last_pg && *count < max; pg++) {
        uint16_t pcnt = 0;
        bool got_ram = false;
        store_lock();
        uint8_t *ram = find_ram_page_locked(uid, pg, &pcnt, NULL);
        if (ram) {
            for (uint16_t i = 0; i < pcnt && *count < max; i++) {
                dp_msg_rec_t r;
                page_rec_read(ram, i, &r);
                if (dp_msg_rec_ok(&r) && r.msg_seq >= lo && r.msg_seq <= total) {
                    out[(*count)++] = r;
                }
            }
            got_ram = true;
        }
        store_unlock();
        if (got_ram) continue;

        if (!atomic_exchange_explicit(&g_cold_busy, true, memory_order_acq_rel)) {
            if (read_page_sd(uid, pg, g_cold_buf)) {
                uint16_t cnt = page_hdr_count(g_cold_buf);
                for (uint16_t i = 0; i < cnt && *count < max; i++) {
                    dp_msg_rec_t r;
                    page_rec_read(g_cold_buf, i, &r);
                    if (dp_msg_rec_ok(&r) && r.msg_seq >= lo && r.msg_seq <= total) {
                        out[(*count)++] = r;
                    }
                }
            }
            atomic_store_explicit(&g_cold_busy, false, memory_order_release);
        }
    }
    /* Stable insertion sort by ts so backfill + live records render oldest-first. */
    for (int i = 1; i < *count; i++) {
        dp_msg_rec_t key = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].ts > key.ts) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = key;
    }
    return *count;
}

int msg_store_stream_body_chunk(const char *msg_id, uint32_t offset,
                                const char *data, size_t len, bool done)
{
    if (!msg_id || !msg_id[0]) return DP_MSG_EBADARG;
    if (len > 0 && !data) return DP_MSG_EBADARG;
    if (offset > DP_MSG_BODY_STREAM_MAX || len > DP_MSG_BODY_STREAM_MAX - offset) {
        return DP_MSG_ENOROOM;
    }
    if (!hal_storage_present(sd_part())) return -1;

    char bp[64];
    stream_body_path(bp, sizeof bp, msg_id);

    if (offset == 0) {
        dp_body_hdr_t zero_hdr;
        memset(&zero_hdr, 0, sizeof zero_hdr);
        if (!do_write_at(sd_part(), bp, 0, &zero_hdr, sizeof zero_hdr)) {
            return -1;
        }
    }
    if (len > 0) {
        if (!do_write_at(sd_part(), bp, sizeof(dp_body_hdr_t) + (uint64_t)offset,
                         data, len)) {
            return -1;
        }
    }
    if (done) {
        dp_body_hdr_t hdr;
        memset(&hdr, 0, sizeof hdr);
        hdr.magic = DP_BODY_MAGIC;
        hdr.total_len = offset + (uint32_t)len;
        if (!do_write_at(sd_part(), bp, 0, &hdr, sizeof hdr)) {
            return -1;
        }
    }
    return DP_MSG_OK;
}

static bool lookup_rec_for_seq(chat_uid_t uid, uint32_t seq, dp_msg_rec_t *out)
{
    uint32_t pg = (seq - 1u) / DP_MSG_REC_PER_PAGE;
    uint16_t idx = (uint16_t)((seq - 1u) % DP_MSG_REC_PER_PAGE);
    store_lock();
    uint16_t pcnt = 0;
    uint8_t *ram = find_ram_page_locked(uid, pg, &pcnt, NULL);
    if (ram && idx < pcnt) {
        dp_msg_rec_t r;
        page_rec_read(ram, idx, &r);
        if (dp_msg_rec_ok(&r) && r.msg_seq == seq) {
            *out = r;
            store_unlock();
            return true;
        }
    }
    store_unlock();

    if (hal_storage_present(sd_part()) &&
        !atomic_exchange_explicit(&g_cold_busy, true, memory_order_acq_rel)) {
        bool ok = false;
        if (read_page_sd(uid, pg, g_cold_buf) && idx < page_hdr_count(g_cold_buf)) {
            dp_msg_rec_t r;
            page_rec_read(g_cold_buf, idx, &r);
            if (dp_msg_rec_ok(&r) && r.msg_seq == seq) {
                *out = r;
                ok = true;
            }
        }
        atomic_store_explicit(&g_cold_busy, false, memory_order_release);
        if (ok) return true;
    }
    return false;
}

int msg_store_read_body_range(chat_uid_t uid, uint32_t seq, uint32_t offset,
                              char *buf, size_t cap, uint32_t *out_total,
                              bool *truncated)
{
    if (truncated) *truncated = false;
    if (out_total) *out_total = 0;
    if (uid == DP_CHAT_UID_NONE || seq == 0 || !buf || cap == 0) return -1;

    /* 1. Check in-RAM spill queue first (not yet flushed to SD). */
    store_lock();
    for (int i = 0; i < (int)DP_MSG_SPILL_QUEUE; i++) {
        if (g_spill[i].busy && g_spill[i].uid == uid && g_spill[i].seq == seq) {
            uint32_t total = g_spill[i].len;
            if (out_total) *out_total = total;
            if (offset >= total) {
                buf[0] = '\0';
                store_unlock();
                return 0;
            }
            size_t avail = total - offset;
            size_t n = avail < cap - 1 ? avail : cap - 1;
            memcpy(buf, g_spill[i].data + offset, n);
            buf[n] = '\0';
            if (truncated) *truncated = (offset + n < total);
            store_unlock();
            return (int)n;
        }
    }
    store_unlock();

    /* 2. Read direct-append side object from SD (/wa/body_<uid8>_<seq>.txt). */
    if (hal_storage_present(sd_part())) {
        char bp[64];
        body_path(bp, sizeof bp, uid, seq);
        size_t sz = file_size(sd_part(), bp);
        if (sz > 0) {
            if (out_total) *out_total = (uint32_t)sz;
            if (offset >= sz) {
                buf[0] = '\0';
                return 0;
            }
            size_t avail = sz - offset;
            size_t want = avail < cap - 1 ? avail : cap - 1;
            size_t got = 0;
            if (hal_storage_read_at(sd_part(), bp, offset, buf, want, &got) == 0 && got > 0) {
                buf[got] = '\0';
                if (truncated) *truncated = (offset + got < sz);
                return (int)got;
            }
        }
    }

    /* 3. Look up the record so we can check its streamed SD body file
     *    (/wa/b_<fnv64(rec.id)>.txt) or fall back to its inline prefix. */
    dp_msg_rec_t r;
    bool have_rec = lookup_rec_for_seq(uid, seq, &r);
    if (have_rec && r.id[0] && hal_storage_present(sd_part())) {
        char sp[64];
        stream_body_path(sp, sizeof sp, r.id);
        dp_body_hdr_t hdr;
        size_t hgot = 0;
        if (hal_storage_read_at(sd_part(), sp, 0, &hdr, sizeof hdr, &hgot) == 0 &&
            hgot == sizeof hdr && hdr.magic == DP_BODY_MAGIC &&
            hdr.total_len > 0 && hdr.total_len <= DP_MSG_BODY_STREAM_MAX) {
            if (out_total) *out_total = hdr.total_len;
            if (offset >= hdr.total_len) {
                buf[0] = '\0';
                return 0;
            }
            size_t avail = hdr.total_len - offset;
            size_t want = avail < cap - 1 ? avail : cap - 1;
            size_t got = 0;
            if (hal_storage_read_at(sd_part(), sp,
                                    sizeof(dp_body_hdr_t) + (uint64_t)offset,
                                    buf, want, &got) == 0 && got > 0) {
                buf[got] = '\0';
                if (truncated) *truncated = (offset + got < hdr.total_len);
                return (int)got;
            }
        }
    }

    /* 4. SD absent or side object missing/corrupt: return inline prefix with *truncated = true. */
    if (!hal_storage_present(sd_part())) {
        store_lock();
        g_stats.spill_absent++;
        store_unlock();
    }
    if (have_rec) {
        size_t full_inline = strlen(r.body);
        if (out_total) *out_total = (uint32_t)full_inline;
        if (offset >= full_inline) {
            buf[0] = '\0';
            if (truncated) *truncated = ((r.flags & DP_MSG_FLAG_BODY_SPILL) != 0);
            return 0;
        }
        size_t avail = full_inline - offset;
        size_t n = avail < cap - 1 ? avail : cap - 1;
        memcpy(buf, r.body + offset, n);
        buf[n] = '\0';
        if (truncated) {
            *truncated = (offset + n < full_inline) ||
                         ((r.flags & DP_MSG_FLAG_BODY_SPILL) != 0);
        }
        return (int)n;
    }
    return -1;
}

int msg_store_read_body(chat_uid_t uid, uint32_t seq, char *buf,
                        size_t cap, bool *truncated)
{
    return msg_store_read_body_range(uid, seq, 0, buf, cap, NULL, truncated);
}

int msg_store_chat_ts_list(chat_uid_t *out_uid, uint32_t *out_ts, int max)
{
    if (!out_uid || !out_ts || max <= 0) return 0;
    store_lock();
    int n = 0;
    for (int i = 0; i < UI_CHAT_MAX && n < max; i++) {
        if (g_meta[i].uid != 0 && g_meta[i].next_seq > 1) {
            out_uid[n] = g_meta[i].uid;
            out_ts[n]  = g_meta[i].last_ts;
            n++;
        }
    }
    store_unlock();
    return n;
}

uint32_t msg_store_stale_cutoff_ts(chat_uid_t uid)
{
    if (uid == DP_CHAT_UID_NONE) return 0;
    store_lock();
    meta_ent_t *m = meta_find_locked(uid);
    uint32_t total = (m && m->next_seq > 1) ? (m->next_seq - 1u) : 0;
    if (total < DP_MSG_WINDOW_MAX) {
        store_unlock();
        return 0;
    }
    uint32_t oldest_ts = 0;
    stage_ent_t *e = stage_find_locked(uid);
    if (e && e->count > 0) {
        dp_msg_rec_t r;
        page_rec_read(e->buf, 0, &r);
        if (dp_msg_rec_ok(&r)) oldest_ts = r.ts;
    }
    store_unlock();
    return oldest_ts;
}

/* ------------------------------------------------------------------ */
/* Background worker flush pass (single owner of all storage writes)   */
/* ------------------------------------------------------------------ */

static bool work_pending_locked(bool *out_pressure)
{
    bool pressure = false;
    bool work = false;
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        if (g_pending[i].busy) { pressure = true; work = true; break; }
    }
    if (!work) {
        for (int i = 0; i < (int)DP_MSG_WAL_SLOTS; i++) {
            if (g_wal_dirty[i]) { work = true; break; }
        }
    }
    if (!work) {
        for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
            if (g_stage[i].uid != 0 && g_stage[i].dirty && g_stage[i].count > 0) {
                work = true;
                break;
            }
        }
    }
    if (!work) {
        for (int i = 0; i < (int)DP_MSG_SPILL_QUEUE; i++) {
            if (g_spill[i].busy) { work = true; break; }
        }
    }
    if (!work) {
        for (int i = 0; i < (int)DP_MSG_SD_UPD_QUEUE; i++) {
            if (g_sd_upd[i].busy) { work = true; break; }
        }
    }
    if (out_pressure) *out_pressure = pressure;
    return work;
}

static bool apply_sd_upd_file(const sd_upd_ent_t *u)
{
    if (!hal_storage_present(sd_part())) return false;
    char p[64];
    chat_path(p, sizeof p, u->uid);
    size_t sz = file_size(sd_part(), p);
    uint32_t npages = (uint32_t)(sz / DP_MSG_PAGE_BYTES);
    for (uint32_t pg = npages; pg > 0; pg--) {
        uint32_t page_no = pg - 1u;
        if (!read_page_sd(u->uid, page_no, g_snap_page)) continue;
        uint16_t cnt = page_hdr_count(g_snap_page);
        int idx = page_find_id(g_snap_page, cnt, u->old_id);
        if (idx < 0) continue;
        dp_msg_rec_t r;
        page_rec_read(g_snap_page, (uint16_t)idx, &r);
        bool changed = false;
        if (!u->is_rekey && u->ack > r.ack && r.ack != UI_MSG_ACK_FAILED) {
            r.ack = u->ack;
            changed = true;
        } else if (u->is_rekey && u->new_id[0]) {
            snprintf(r.id, sizeof r.id, "%s", u->new_id);
            changed = true;
        }
        if (changed) {
            dp_msg_rec_seal(&r);
            page_rec_write(g_snap_page, (uint16_t)idx, &r);
            dp_chat_page_seal(g_snap_page, page_no, cnt);
            if (!do_write_at(sd_part(), p, (uint64_t)page_no * DP_MSG_PAGE_BYTES,
                             g_snap_page, DP_MSG_PAGE_BYTES)) {
                return false;
            }
            invalidate_cache_page(u->uid, page_no);
        }
        return true;
    }
    return true;
}

static void flush_pass(void)
{
    if (atomic_exchange_explicit(&g_flushing, true, memory_order_acq_rel)) {
        return;
    }

    /* 1. Drain dirty WAL slots -> /flash/wal.log.
     * Write-ahead discipline: if a WAL write fails/cuts, stop this pass
     * before writing un-journalled pages to SD! */
    bool wal_failed = false;
    for (int i = 0; i < (int)DP_MSG_WAL_SLOTS; i++) {
        bool dirty = false;
        store_lock();
        if (g_wal_dirty[i]) {
            memcpy(g_snap_wal, g_wal + (size_t)i * DP_MSG_WAL_SLOT, DP_MSG_WAL_SLOT);
            g_wal_dirty[i] = false;
            dirty = true;
        }
        store_unlock();
        if (!dirty) continue;
        if (!do_write_at(flash_part(), g_wal_path,
                         (uint64_t)i * DP_MSG_WAL_SLOT,
                         g_snap_wal, DP_MSG_WAL_SLOT)) {
            store_lock();
            g_wal_dirty[i] = true;
            store_unlock();
            wal_failed = true;
        }
    }
    if (wal_failed) {
        atomic_store_explicit(&g_flushing, false, memory_order_release);
        return;
    }

    /* 2. Drain pending (full/evicted) pages -> /sdcard/wa/chat_<uid8>.dat */
    for (int i = 0; i < (int)DP_MSG_PENDING_SLOTS; i++) {
        chat_uid_t uid = 0;
        uint32_t pg = 0, gen = 0;
        store_lock();
        if (g_pending[i].busy) {
            uid = g_pending[i].uid;
            pg  = g_pending[i].page_no;
            gen = g_pending[i].gen;
            memcpy(g_snap_page, g_pending[i].buf, DP_MSG_PAGE_BYTES);
        }
        store_unlock();
        if (uid == 0) continue;

        char p[64];
        chat_path(p, sizeof p, uid);
        if (do_write_at(sd_part(), p, (uint64_t)pg * DP_MSG_PAGE_BYTES,
                        g_snap_page, DP_MSG_PAGE_BYTES)) {
            invalidate_cache_page(uid, pg);
            store_lock();
            if (g_pending[i].busy && g_pending[i].uid == uid &&
                g_pending[i].page_no == pg && g_pending[i].gen == gen) {
                g_pending[i].busy = false;
            }
            g_stats.page_flushes++;
            store_unlock();
        }
    }

    /* 3. Flush dirty active staging pages -> /sdcard/wa/chat_<uid8>.dat */
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS; i++) {
        chat_uid_t uid = 0;
        uint32_t pg = 0, gen = 0;
        store_lock();
        if (g_stage[i].uid != 0 && g_stage[i].dirty && g_stage[i].count > 0) {
            uid = g_stage[i].uid;
            pg  = g_stage[i].page_no;
            gen = g_stage[i].gen;
            memcpy(g_snap_page, g_stage[i].buf, DP_MSG_PAGE_BYTES);
        }
        store_unlock();
        if (uid == 0) continue;

        char p[64];
        chat_path(p, sizeof p, uid);
        if (do_write_at(sd_part(), p, (uint64_t)pg * DP_MSG_PAGE_BYTES,
                        g_snap_page, DP_MSG_PAGE_BYTES)) {
            invalidate_cache_page(uid, pg);
            store_lock();
            if (g_stage[i].uid == uid && g_stage[i].page_no == pg &&
                g_stage[i].gen == gen) {
                g_stage[i].dirty = false;
            }
            g_stats.page_flushes++;
            store_unlock();
        }
    }

    /* 4. Drain body spill side-objects -> /sdcard/wa/body_<uid8>_<seq>.txt */
    for (int i = 0; i < (int)DP_MSG_SPILL_QUEUE; i++) {
        chat_uid_t uid = 0;
        uint32_t seq = 0;
        uint16_t len = 0;
        store_lock();
        if (g_spill[i].busy) {
            uid = g_spill[i].uid;
            seq = g_spill[i].seq;
            len = g_spill[i].len;
            memcpy(g_snap_spill, g_spill[i].data, len);
        }
        store_unlock();
        if (uid == 0) continue;

        char bp[64];
        body_path(bp, sizeof bp, uid, seq);
        if (do_write_at(sd_part(), bp, 0, g_snap_spill, len)) {
            store_lock();
            if (g_spill[i].busy && g_spill[i].uid == uid && g_spill[i].seq == seq) {
                g_spill[i].busy = false;
            }
            g_stats.spill_writes++;
            store_unlock();
        }
    }

    /* 5. Drain ack/rekey updates for already-flushed SD pages (M16). */
    for (int i = 0; i < (int)DP_MSG_SD_UPD_QUEUE; i++) {
        sd_upd_ent_t u;
        memset(&u, 0, sizeof u);
        store_lock();
        if (g_sd_upd[i].busy) u = g_sd_upd[i];
        store_unlock();
        if (!u.busy) continue;
        if (apply_sd_upd_file(&u)) {
            store_lock();
            g_sd_upd[i].busy = false;
            g_stats.patches_applied++;
            store_unlock();
        }
    }

    atomic_store_explicit(&g_flushing, false, memory_order_release);
}

void msg_store_worker_step(uint32_t idle_ms)
{
    if (!atomic_load_explicit(&g_up, memory_order_acquire)) return;

    bool forced = false, pressure = false, work = false;
    store_lock();
    forced = g_forced;
    g_forced = false;
    work = work_pending_locked(&pressure);
    store_unlock();

    if (!work) return;
    if (!forced && idle_ms < DP_MSG_FLUSH_IDLE_MS) return;

    if (!forced && !pressure) {
        uint32_t now = now_s();
        store_lock();
        bool capped = g_ever_flushed && (now - g_last_write_s < DP_MSG_FLUSH_PERIOD_S);
        store_unlock();
        if (capped) return;
    }

    flush_pass();
    store_lock();
    g_last_write_s = now_s();
    g_ever_flushed = true;
    store_unlock();
}

void msg_store_flush_request(void)
{
    store_lock();
    g_forced = true;
    store_unlock();
}

void msg_store_service_sync(void)
{
    if (!atomic_load_explicit(&g_up, memory_order_acquire)) return;
    store_lock();
    g_forced = false;
    store_unlock();
    flush_pass();
    store_lock();
    g_last_write_s = now_s();
    g_ever_flushed = true;
    store_unlock();
}

/* ------------------------------------------------------------------ */
/* Boot WAL recovery                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t       wal_seq;
    uint16_t       kind;
    uint16_t       len;
    uint16_t       slot;
    const uint8_t *pl;
} wal_rec_t;

int msg_store_wal_recover(int (*apply_chat)(const uint8_t *payload, size_t len),
                          void *ud)
{
    (void)ud;
    if (!atomic_load_explicit(&g_up, memory_order_acquire)) {
        msg_store_init();
    }

    size_t sz = file_size(flash_part(), g_wal_path);
    if (sz == 0) return 0;
    if (sz > sizeof g_wal) sz = sizeof g_wal;

    memset(g_wal, 0, sizeof g_wal);
    size_t got = 0;
    if (hal_storage_read_at(flash_part(), g_wal_path, 0, g_wal, sz, &got) != 0 ||
        got == 0) {
        return 0;
    }

    static DP_BIG_BSS wal_rec_t recs[DP_MSG_WAL_SLOTS];
    int nrec = 0;
    bool torn = ((got % DP_MSG_WAL_SLOT) != 0);
    bool scrubbed = false;
    uint32_t max_seq = 0;
    bool have_seq = false;

    uint32_t nslots = (uint32_t)(got / DP_MSG_WAL_SLOT);
    if (torn && nslots < DP_MSG_WAL_SLOTS) {
        memset(g_wal + (size_t)nslots * DP_MSG_WAL_SLOT, 0, DP_MSG_WAL_SLOT);
    }
    for (uint32_t s = 0; s < nslots && s < DP_MSG_WAL_SLOTS; s++) {
        uint8_t *p = g_wal + (size_t)s * DP_MSG_WAL_SLOT;
        uint32_t magic = 0, seq = 0, crc = 0;
        uint16_t kind = 0, len = 0;
        memcpy(&magic, p + 0,  4);
        memcpy(&seq,   p + 4,  4);
        memcpy(&kind,  p + 8,  2);
        memcpy(&len,   p + 10, 2);
        memcpy(&crc,   p + 12, 4);

        if (magic == 0 && seq == 0 && kind == 0 && len == 0) continue;
        if (magic != DP_WAL_MAGIC || len == 0 ||
            len > DP_MSG_WAL_PAYLOAD_MAX || wal_slot_crc(p, len) != crc) {
            memset(p, 0, DP_MSG_WAL_SLOT);
            torn = true;
            continue;
        }
        if (!have_seq || seq >= max_seq) { max_seq = seq + 1u; have_seq = true; }
        recs[nrec].wal_seq = seq;
        recs[nrec].kind = kind;
        recs[nrec].len = len;
        recs[nrec].slot = (uint16_t)s;
        recs[nrec].pl = p + 16;
        nrec++;
    }

    /* Insertion sort by wal_seq (nrec <= 128). */
    for (int i = 1; i < nrec; i++) {
        wal_rec_t key = recs[i];
        int j = i - 1;
        while (j >= 0 && recs[j].wal_seq > key.wal_seq) {
            recs[j + 1] = recs[j];
            j--;
        }
        recs[j + 1] = key;
    }

    store_lock();
    if (max_seq > g_wal_seq) g_wal_seq = max_seq;
    g_wal_replaying = true;
    store_unlock();

    int applied = 0;
    for (int i = 0; i < nrec; i++) {
        if (recs[i].kind == DP_WAL_KIND_MSG &&
            recs[i].len >= 4 + sizeof(dp_msg_rec_t)) {
            uint32_t u32 = 0;
            dp_msg_rec_t r;
            memcpy(&u32, recs[i].pl, 4);
            memcpy(&r, recs[i].pl + 4, sizeof r);
            chat_uid_t uid = (chat_uid_t)u32;
            if (!dp_msg_rec_ok(&r) || r.msg_seq == 0) continue;

            /* Fixture-era foreign record scrub (M10 / store-foreign). */
            if (r.id[0] == 'f' && r.id[1] == 'x' &&
                r.id[2] >= '0' && r.id[2] <= '9') {
                memset(g_wal + (size_t)recs[i].slot * DP_MSG_WAL_SLOT, 0,
                       DP_MSG_WAL_SLOT);
                scrubbed = true;
                store_lock();
                g_stats.recovered_foreign++;
                store_unlock();
                continue;
            }

            /* Dedup against durable SD page if already flushed, while still
             * restoring g_meta (next_seq, last_ts) so chat recency order
             * (sync5) survives reboot. */
            uint32_t rec_pg = (r.msg_seq - 1u) / DP_MSG_REC_PER_PAGE;
            if (read_page_sd(uid, rec_pg, g_scratch) &&
                r.id[0] && page_find_id(g_scratch, page_hdr_count(g_scratch), r.id) >= 0) {
                store_lock();
                meta_ent_t *m = meta_ensure_locked(uid);
                if (m) {
                    if (r.msg_seq >= m->next_seq) m->next_seq = r.msg_seq + 1u;
                    if (r.ts > m->last_ts) m->last_ts = r.ts;
                }
                g_stats.recovered_dupes++;
                store_unlock();
                continue;
            }

            dp_msg_in_t in;
            memset(&in, 0, sizeof in);
            in.ts = r.ts;
            snprintf(in.id, sizeof in.id, "%s", r.id);
            snprintf(in.reply_to_id, sizeof in.reply_to_id, "%s", r.reply_to_id);
            snprintf(in.reply_preview, sizeof in.reply_preview, "%s", r.reply_preview);
            snprintf(in.from, sizeof in.from, "%s", r.from);
            const char *body_ptr = r.body;
            if (r.flags & DP_MSG_FLAG_BODY_SPILL) {
                char bp[64];
                body_path(bp, sizeof bp, uid, r.msg_seq);
                size_t bsz = file_size(sd_part(), bp);
                if (bsz > 0 && bsz < sizeof g_recover_body) {
                    size_t bgot = 0;
                    if (hal_storage_read_at(sd_part(), bp, 0, g_recover_body, bsz, &bgot) == 0 &&
                        bgot == bsz) {
                        g_recover_body[bgot] = '\0';
                        body_ptr = g_recover_body;
                    }
                }
            }
            in.body = body_ptr;
            in.ack = r.ack;
            in.mine = (r.flags & DP_MSG_FLAG_MINE) != 0;
            in.media_dur_sec = r.media_dur_sec;
            in.media_size_bytes = r.media_size_bytes;

            uint32_t seq_out = 0;
            int arc = append_internal(uid, &in, &seq_out, r.msg_seq);
            if (arc == DP_MSG_EBUSY) {
                flush_pass();
                arc = append_internal(uid, &in, &seq_out, r.msg_seq);
            }
            if (arc == DP_MSG_OK) applied++;
        } else if (recs[i].kind == DP_WAL_KIND_ACK &&
                   recs[i].len >= 4 + DP_MSG_ID_LEN + 1) {
            uint32_t u32 = 0;
            char id[DP_MSG_ID_LEN];
            memcpy(&u32, recs[i].pl, 4);
            memcpy(id, recs[i].pl + 4, DP_MSG_ID_LEN);
            id[DP_MSG_ID_LEN - 1] = '\0';
            uint8_t ack = recs[i].pl[4 + DP_MSG_ID_LEN];
            if (msg_store_ack((chat_uid_t)u32, id, ack)) applied++;
        } else if (recs[i].kind == DP_WAL_KIND_REKEY &&
                   recs[i].len >= 4 + 2 * DP_MSG_ID_LEN) {
            uint32_t u32 = 0;
            char old_id[DP_MSG_ID_LEN], new_id[DP_MSG_ID_LEN];
            memcpy(&u32, recs[i].pl, 4);
            memcpy(old_id, recs[i].pl + 4, DP_MSG_ID_LEN);
            memcpy(new_id, recs[i].pl + 4 + DP_MSG_ID_LEN, DP_MSG_ID_LEN);
            old_id[DP_MSG_ID_LEN - 1] = '\0';
            new_id[DP_MSG_ID_LEN - 1] = '\0';
            if (msg_store_rekey((chat_uid_t)u32, old_id, new_id)) applied++;
        } else if (recs[i].kind == DP_WAL_KIND_CHAT && apply_chat) {
            if (apply_chat(recs[i].pl, recs[i].len)) {
                applied++;
            } else {
                memset(g_wal + (size_t)recs[i].slot * DP_MSG_WAL_SLOT, 0,
                       DP_MSG_WAL_SLOT);
                scrubbed = true;
                store_lock();
                g_stats.recovered_foreign++;
                store_unlock();
            }
        }
    }

    store_lock();
    g_wal_replaying = false;
    g_stats.recovered += (uint32_t)applied;
    store_unlock();

    if (torn || scrubbed) {
        (void)hal_storage_write_file_atomic(flash_part(), g_wal_path, g_wal,
                                            sizeof g_wal);
    }
    return applied;
}

/* ------------------------------------------------------------------ */
/* Lifecycle, stats, and test seams                                    */
/* ------------------------------------------------------------------ */

int msg_store_init(void)
{
    lock_init();
    if (!dp_page_cache_is_up()) {
        if (dp_page_cache_init() != 0) return -1;
    }
    if (!dp_stream_is_up()) {
        if (dp_stream_init() != 0) return -1;
    }
    dp_page_cache_set_quota(DP_MSG_STORE_APP, 128, "messaging");
    atomic_store_explicit(&g_up, true, memory_order_release);
    return 0;
}

void msg_store_reset(bool delete_files)
{
    /* Wait for any in-flight flush pass to finish. */
    while (atomic_load_explicit(&g_flushing, memory_order_acquire)) {}

    uint32_t sids[DP_STREAM_MAX];
    int nsids = 0;
    static DP_BIG_BSS char files[256][48];
    int nfiles = 0;

    store_lock();
    for (int i = 0; i < (int)DP_STREAM_MAX; i++) {
        if (g_strm[i].in_use && g_strm[i].sid != 0) {
            sids[nsids++] = g_strm[i].sid;
        }
        g_strm[i].in_use = false;
        g_strm[i].sid = 0;
        g_strm[i].uid = 0;
    }
    if (delete_files) {
        nfiles = g_file_count;
        if (nfiles > 256) nfiles = 256;
        for (int i = 0; i < nfiles; i++) {
            memcpy(files[i], g_files[i], sizeof files[0]);
            files[i][sizeof files[0] - 1] = '\0';
        }
        g_file_count = 0;
    }
    memset(g_stage, 0, sizeof g_stage);
    memset(g_pending, 0, sizeof g_pending);
    memset(g_meta, 0, sizeof g_meta);
    memset(g_spill, 0, sizeof g_spill);
    memset(g_sd_upd, 0, sizeof g_sd_upd);
    memset(g_wal, 0, sizeof g_wal);
    memset(g_wal_dirty, 0, sizeof g_wal_dirty);
    g_wal_seq = 0;
    g_forced = false;
    g_force_loading = false;
    g_ever_flushed = false;
    g_last_write_s = 0;
    memset(&g_stats, 0, sizeof g_stats);
    store_unlock();

    for (int i = 0; i < nsids; i++) {
        dp_stream_close(sids[i]);
    }
    dp_page_cache_app_reset(DP_MSG_STORE_APP);

    if (delete_files) {
        for (int i = 0; i < nfiles; i++) {
            hal_storage_remove(sd_part(), files[i]);
            hal_storage_remove(flash_part(), files[i]);
        }
        hal_storage_remove(flash_part(), g_wal_path);
    }
}

void msg_store_clear_staging(void)
{
    store_lock();
    memset(g_stage, 0, sizeof g_stage);
    memset(g_pending, 0, sizeof g_pending);
    memset(g_meta, 0, sizeof g_meta);
    store_unlock();
}

void msg_store_stats(msg_store_stats_t *out)
{
    if (!out) return;
    store_lock();
    *out = g_stats;
    store_unlock();
}

void msg_store_reset_stats(void)
{
    store_lock();
    memset(&g_stats, 0, sizeof g_stats);
    store_unlock();
}

int msg_store_tail_list(chat_uid_t *out, int max)
{
    if (!out || max <= 0) return 0;
    store_lock();
    int n = 0;
    for (int i = 0; i < (int)DP_MSG_STAGE_SLOTS && n < max; i++) {
        if (g_stage[i].uid != 0) out[n++] = g_stage[i].uid;
    }
    store_unlock();
    return n;
}

void msg_store_test_force_loading(bool on)
{
    g_force_loading = on;
}

int msg_store_log_size(size_t *out_len)
{
    size_t sz = file_size(flash_part(), g_wal_path);
    if (out_len) *out_len = sz;
    return 0;
}

void msg_store_set_journaling(bool enabled)
{
    store_lock();
    g_journaling = enabled;
    store_unlock();
}

void msg_store_set_paths(const char *wal_path, const char *wa_dir)
{
    store_lock();
    if (wal_path && wal_path[0]) snprintf(g_wal_path, sizeof g_wal_path, "%s", wal_path);
    if (wa_dir && wa_dir[0])     snprintf(g_wa_dir, sizeof g_wa_dir, "%s", wa_dir);
    store_unlock();
}
