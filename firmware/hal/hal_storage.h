/*
 * hal_storage.h — persistent filesystem for app data, settings and caches.
 * Declarations only. Backends later: SPIFFS/FAT on the S3 partition table;
 * a plain host directory (or tmpfs) in the native simulator.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HAL_STORAGE_SYSTEM = 0,  /* read-only-ish system partition */
    HAL_STORAGE_USER,        /* user data, app state */
    HAL_STORAGE_SD,          /* the SD card (ejected = absent) */
} hal_storage_part_t;

/* The two storage TIERS (Phase 4, F3; docs/simulation-and-memory.md §5).
 *
 *   DP_TIER_FLASH — the internal littlefs partition: /flash on the S3
 *                   (the 5.31 MB `littlefs` area of partitions.csv),
 *                   data/user/ in the simulator. Hot tier: settings, the chat
 *                   directory, the WAL and the message hot tail.
 *   DP_TIER_SD    — the microSD card: /sdcard on the S3 (1-bit SDMMC,
 *                   docs/board-bringup.md §2.5), data/sd/ in the
 *                   simulator. Bulk tier: paged chat history, side
 *                   objects, media.
 *
 * dp_tier_t lives here (not in the sim clock's private header) because
 * the shared model layer (dp_stream / dp_page_cache) speaks tiers and
 * the host simulator's latency clock models exactly these two. The
 * values are the sim clock's DP_TIER_* ones by construction. */
typedef enum {
    DP_TIER_FLASH = 0,
    DP_TIER_SD    = 1,
} dp_tier_t;

/* The part a tier is served by on every backend: DP_TIER_FLASH ->
 * HAL_STORAGE_USER, DP_TIER_SD -> HAL_STORAGE_SD. One place, so the
 * page cache and the store cannot disagree with a backend. */
hal_storage_part_t hal_storage_part_of_tier(dp_tier_t tier);

int  hal_storage_init(void);

/* Is the medium for `part` present RIGHT NOW? Rule D4 (storage absence
 * is a first-class state): an ejected SD card reports false; the flash
 * partitions report true once hal_storage_init() has mounted them.
 * Readers/writers still police absence themselves — this is the cheap
 * pre-check the page cache makes before posting a fetch. */
bool hal_storage_present(hal_storage_part_t part);

/* Whole-file helpers (paths are absolute within the partition). */
int  hal_storage_read_file(hal_storage_part_t part, const char *path,
                           void *buf, size_t buf_len, size_t *out_len);

/* Read at most `buf_len` bytes from the start of `path`; *out_len gets how
 * many were read. Returns 0 when the file exists, -1 otherwise.
 *
 * read_file() refuses a buffer smaller than the file (model/settings.c reads a
 * short answer as corrupt data), so a backend that cannot stream must reject
 * it. A caller that keeps a bounded copy of a possibly larger file —
 * model/store.c's journal cap — needs the head instead, so it can replay what
 * fits rather than deleting the file it could not size. */
int  hal_storage_read_head(hal_storage_part_t part, const char *path,
                           void *buf, size_t buf_len, size_t *out_len);
int  hal_storage_write_file(hal_storage_part_t part, const char *path,
                            const void *buf, size_t len);
int  hal_storage_remove(hal_storage_part_t part, const char *path);

/* Whole-file write that REPLACES `path` safely (S7b/N7 part 2): stages
 * the bytes at "<path>.tmp" on the same tier, then swaps them in through
 * the replace-rename primitive (dp_posix_replace_path) — so the swap
 * works on every backend, FatFs included (its f_rename refuses to
 * overwrite: FR_EXIST -> EEXIST, which made archive.idx updates fail on
 * every write after the first). The tmp holds the COMPLETE new content
 * before the swap starts; on failure the tmp is removed and `path` is
 * untouched. Power-cut cost: on a filesystem whose rename cannot
 * replace (FatFs), the swap is unlink+rename — a cut inside that window
 * can leave `path` missing while the complete new content sits at
 * "<path>.tmp"; every reader here treats a missing index as empty or
 * rebuilds it, which is the documented contract for chats.idx and
 * archive.idx. On POSIX/littlefs the rename replaces atomically and the
 * window does not exist.
 *
 * HAL_STORAGE_SYSTEM (NVS): blobs commit transactionally per value
 * (write-then-drop), so this is nvs_write_file() itself. */
int  hal_storage_write_file_atomic(hal_storage_part_t part, const char *path,
                                   const void *buf, size_t len);

/* Positional I/O — the page cache's currency (Phase 4, F3).
 *
 * Contract (stated, per the F3 brief):
 *   - read_at() reads UP TO `len` bytes starting at byte `offset`.
 *     A short read at end-of-file is SUCCESS: *out_len gets the count
 *     and the return is 0. Only a hard failure (no file, medium absent,
 *     seek error) returns -1. Callers page-granular today (dp_stream
 *     reads whole 4096 B pages) but the contract is byte-granular.
 *   - write_at() writes `len` bytes at byte `offset`, creating the file
 *     when absent. A write past end-of-file zero-fills the gap (the
 *     backends' own file semantics), so a 4 KB page write at page N of
 *     a sparse stream never fails for want of pages 0..N-1.
 *   - Both charge the sim clock's tier latency (host) exactly like the
 *     whole-file calls, and both refuse a medium that is absent.
 *   - offset is uint64_t: the SD tier is 32 GB and a 32-bit offset
 *     would wrap on the browser build. */
int  hal_storage_read_at(hal_storage_part_t part, const char *path,
                         uint64_t offset, void *buf, size_t len,
                         size_t *out_len);
int  hal_storage_write_at(hal_storage_part_t part, const char *path,
                          uint64_t offset, const void *buf, size_t len);

/* Append `len` bytes to the end of `path`, creating the file when absent.
 * A caller that appends framed records (model/store.c) relies on one call
 * being one write: a power cut may shorten the tail, never reorder it. */
int  hal_storage_append(hal_storage_part_t part, const char *path,
                        const void *buf, size_t len);

/* Rename within a partition: the new name appears whole or not at all, so
 * a writer can build a file under a temporary name and swap it in.
 * Replace semantics hold on EVERY backend (S7b/N7 part 2): when `to`
 * exists, the rename goes through dp_posix_replace_path — POSIX and
 * littlefs replace atomically; FatFs (which refuses with EEXIST) gets
 * unlink+rename, with the power-cut window documented on
 * hal_storage_write_file_atomic(). */
int  hal_storage_rename(hal_storage_part_t part, const char *from,
                        const char *to);

/* Size of a file in bytes; 0 when it does not exist. */
int  hal_storage_size(hal_storage_part_t part, const char *path,
                      size_t *out_len);

/* Free/total bytes in the partition. For HAL_STORAGE_SD an ejected card
 * reports zeros and returns -1: the card is gone, not empty.
 *
 * uint64_t on purpose: the SD tier is 32 GB, and a 32-bit size_t truncates
 * it on the browser build (the WebAssembly target). */
int  hal_storage_info(hal_storage_part_t part, uint64_t *free_bytes, uint64_t *total_bytes);

/* Largest file this backend can hold *and replace atomically*, in bytes;
 * 0 means "no known limit" (a real directory filesystem).
 *
 * The bound is the replacement, not the read: this project's writers build a
 * new copy under a temporary name and rename it over the old one (see the
 * rename contract above and model/store.c's compaction), so the old and the
 * new copy have to fit at once. A key-value backend pays for both copies of
 * the same value, which is why NVS reports far less than its capacity.
 *
 * The budget is computed from what is actually on the device right now —
 * foreign files included, not just the store's own journal: (capacity - used)
 * / 2, the half that leaves room for the new copy beside whatever is there.
 * An ejected SD card reports -1 (nothing to hold).
 *
 * A caller whose own cap must be honoured by the medium (the journal) lowers
 * its cap to this figure and refuses to start when it is too small to be
 * useful, instead of writing until the backend fails mid-journal. */
int  hal_storage_capacity(hal_storage_part_t part, uint64_t *max_file_bytes);

#ifdef __cplusplus
}
#endif
