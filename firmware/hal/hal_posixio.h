/*
 * hal_posixio.h — ONE positional-I/O implementation for every
 * filesystem-backed storage backend (audit S1 / B1).
 *
 * The S3 littlefs USER tier, the S3 SDMMC SD tier and the host's
 * hal_stubs all speak the same hal_storage.h positional contract
 * (read_at / write_at with gap zero-fill). They used to each carry
 * their own copy of the open-seek-fill-write logic, and the copies
 * drifted: the device backends measured a file's end with ftello()
 * right after fopen("r+b") — which sits at offset 0 — so every write
 * at offset > 0 zero-filled bytes 0..offset-1 (audit B1). The host
 * backend never zero-filled at all (sparse files read back as zeros),
 * which is why 3 784 green host checks never saw the defect.
 *
 * This file is the single implementation all three backends call, so
 * the host test suite exercises the device's exact positional-write
 * code. The contract (hal/hal_storage.h, stated):
 *   - write_at() writes `len` bytes at `offset`, creating the file when
 *     absent; a write past end-of-file zero-fills the gap.
 *   - read_at() reads UP TO `len` bytes at `offset`; a short read at
 *     end-of-file is SUCCESS (*out_len is the count).
 *
 * Stack discipline: the gap fill and the payload move stage through a
 * caller-provided scratch buffer (the SDMMC backend's DMA bounce, the
 * littlefs backend's 256 B stack chunk, the host's static buffer), so
 * no frame here carries a page-sized local.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Create every missing PARENT directory of `path` (the final component is
 * the file, never a directory). `path` is a WRITABLE NUL-terminated buffer
 * holding the full path; separators are restored before returning (the
 * buffer is temporarily NUL-split). mkdir(EEXIST) is not an error. Needed
 * because fopen("w+b") cannot create intermediate directories: /sdcard/wa/
 * and the host's nested simulated paths depend on this. */
void dp_posix_mkdir_p(char *path);

/* Positional write over an OPEN stream. Zero-fills the gap between the
 * file's true end (SEEK_END — not wherever the stream happens to sit)
 * and `offset` through `scratch`, then writes `len` bytes at `offset`
 * in scratch-sized chunks. Returns 0, or -1 on a bad seek, short write
 * or I/O error. */
int dp_posix_write_at(FILE *f, uint64_t offset, const void *buf, size_t len,
                      uint8_t *scratch, size_t scratch_len);

/* Positional read over an OPEN stream: reads up to `len` bytes at
 * `offset` through `scratch`, in scratch-sized chunks. A short read at
 * end-of-file is SUCCESS (*out_len is the count). Returns 0, or -1 on
 * a bad seek or I/O error. */
int dp_posix_read_at(FILE *f, uint64_t offset, void *buf, size_t len,
                     uint8_t *scratch, size_t scratch_len, size_t *out_len);

/* The open-and-go wrappers the backends call.
 *
 * dp_posix_write_at_path(): opens `path` for read/write, creating it
 * (and its parent directories, via dp_posix_mkdir_p) when absent, then
 * dp_posix_write_at(). `path` is a WRITABLE buffer (the mkdir step
 * NUL-splits it temporarily). Returns 0 or -1.
 *
 * dp_posix_read_at_path(): opens `path` read-only and
 * dp_posix_read_at(). A missing file is a hard failure (-1), per the
 * hal_storage contract; nothing is created. Returns 0 or -1. */
int dp_posix_write_at_path(char *path, uint64_t offset, const void *buf,
                           size_t len, uint8_t *scratch,
                           size_t scratch_len);
int dp_posix_read_at_path(const char *path, uint64_t offset, void *buf,
                          size_t len, size_t *out_len);

/* fopen that creates missing PARENT directories first (S7b/N7 part 1).
 *
 * fopen cannot create directories: a whole-file write into wa/ on a
 * fresh card fails ENOENT because wa/ does not exist — on the device
 * (FatFs/littlefs through the VFS) and on the host alike. This tries the
 * open, and on failure creates the parent chain with dp_posix_mkdir_p()
 * and retries once (mkdir(EEXIST/ENOENT) is ignored, so the retry is
 * cheap when the directories were already there). `path` is a WRITABLE
 * buffer (the mkdir step NUL-splits it temporarily). Returns the stream,
 * or NULL with errno from the last attempt. */
FILE *dp_posix_fopen_parented(char *path, const char *mode);

/* Replace `new_path` with the file at `old_path` — with overwrite
 * semantics that hold on EVERY backend (S7b/N7 part 2).
 *
 * After a successful return, `new_path` holds the old file's content and
 * `old_path` is gone, even when `new_path` already existed. POSIX and
 * littlefs rename() replaces silently and atomically; FatFs f_rename()
 * REFUSES to overwrite (FR_EXIST, mapped to EEXIST by the IDF VFS) —
 * which is why archive.idx updates failed on every write after the
 * first, invisibly on the ext4 host.
 *
 * Strategy: try the renaming first — where the filesystem replaces,
 * that IS the atomic replace and costs nothing. Only on EEXIST do we
 * unlink the destination and rename once more. The unlink+rename window
 * therefore exists on FatFs only, and only when replacing; a power cut
 * inside it can leave `new_path` missing while the COMPLETE new content
 * sits at `old_path` (callers stage the tmp fully before swapping),
 * which every reader here treats as "index missing — rebuild/empty".
 *
 * `rename_fn` is injectable so the host test can exercise the FatFs
 * refusal path on a POSIX box; pass NULL for the real rename().
 * Returns 0 on success, -1 on failure (errno set). */
int dp_posix_replace_path_ex(const char *old_path, const char *new_path,
                             int (*rename_fn)(const char *, const char *));
int dp_posix_replace_path(const char *old_path, const char *new_path);