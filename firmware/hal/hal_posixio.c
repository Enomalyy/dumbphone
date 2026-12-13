/*
 * hal_posixio.c — the one positional-I/O implementation (hal_posixio.h).
 * See the header for why this exists (audit S1 / B1: three backends,
 * three drifting copies of the same open-seek-fill-write logic).
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "hal/hal_posixio.h"

/* N23: guard against silent truncation when casting uint64_t to off_t
 * (32-bit signed on ESP32-S3 newlib and wasm32). */
static bool off_t_fits(uint64_t v)
{
    if (sizeof(off_t) <= 4) return v <= (uint64_t)INT32_MAX;
    return v <= (uint64_t)INT64_MAX;
}

void dp_posix_mkdir_p(char *path)
{
    if (!path || !path[0]) return;
    /* Create every PARENT directory of `path`. The final component is the
     * file itself, not a directory, so it is never mkdir'd — doing that
     * would turn the file into a directory and the following fopen("w+b")
     * would fail with EISDIR. */
    for (char *p = path + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(path, 0777);   /* ENOENT/EEXIST: ignore */
            *p = '/';
        }
    }
}

int dp_posix_write_at(FILE *f, uint64_t offset, const void *buf, size_t len,
                      uint8_t *scratch, size_t scratch_len)
{
    if (!f || (!buf && len != 0) || !scratch || scratch_len == 0) return -1;
    if (!off_t_fits(offset) || (uint64_t)len > UINT64_MAX - offset ||
        !off_t_fits(offset + (uint64_t)len)) {
        errno = EOVERFLOW;
        return -1;
    }

    /* The gap is measured from the file's TRUE end (SEEK_END), never from
     * wherever the stream happens to sit: fopen("r+b") lands at offset 0,
     * and measuring from there zero-filled every earlier page of the file
     * (audit B1). Seek to the end, fill the gap, then seek back. */
    if (fseeko(f, 0, SEEK_END) != 0) return -1;
    off_t cur = ftello(f);
    if (cur < 0) return -1;
    uint64_t have = (uint64_t)cur;
    if (offset > have) {
        uint64_t gap = offset - have;
        while (gap > 0) {
            size_t chunk = gap > scratch_len ? scratch_len : (size_t)gap;
            memset(scratch, 0, chunk);
            if (fwrite(scratch, 1, chunk, f) != chunk) return -1;
            gap -= chunk;
        }
    }

    if (fseeko(f, (off_t)offset, SEEK_SET) != 0) return -1;

    size_t put = 0;
    while (put < len) {
        size_t chunk = len - put;
        if (chunk > scratch_len) chunk = scratch_len;
        memcpy(scratch, (const uint8_t *)buf + put, chunk);
        if (fwrite(scratch, 1, chunk, f) != chunk) return -1;
        put += chunk;
    }
    return ferror(f) ? -1 : 0;
}

int dp_posix_read_at(FILE *f, uint64_t offset, void *buf, size_t len,
                     uint8_t *scratch, size_t scratch_len, size_t *out_len)
{
    if (!f || (!buf && len != 0) || !scratch || scratch_len == 0) return -1;
    if (!off_t_fits(offset)) {
        errno = EOVERFLOW;
        return -1;
    }
    if (fseeko(f, (off_t)offset, SEEK_SET) != 0) return -1;

    size_t got = 0;
    while (got < len) {
        size_t chunk = len - got;
        if (chunk > scratch_len) chunk = scratch_len;
        size_t n = fread(scratch, 1, chunk, f);
        if (n == 0) break;                 /* EOF or error — ferror says which */
        memcpy((uint8_t *)buf + got, scratch, n);
        got += n;
        if (n < chunk) break;              /* short read: end of file */
    }
    if (ferror(f)) return -1;
    if (out_len) *out_len = got;
    return 0;
}

int dp_posix_write_at_path(char *path, uint64_t offset, const void *buf,
                           size_t len, uint8_t *scratch, size_t scratch_len)
{
    /* N25: validate all arguments before creating or opening the file. */
    if (!path || !path[0] || (!buf && len != 0) || !scratch || scratch_len == 0)
        return -1;

    /* N8: open(O_RDWR | O_CREAT) creates a missing file without ever
     * truncating an existing file on a transient open error (unlike
     * falling back to fopen("w+b")). On ENOENT create parent dirs once. */
    int fd = open(path, O_RDWR | O_CREAT, 0666);
    if (fd < 0 && errno == ENOENT) {
        dp_posix_mkdir_p(path);
        fd = open(path, O_RDWR | O_CREAT, 0666);
    }
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "r+b");
    if (!f) {
        close(fd);
        return -1;
    }
    int rc = dp_posix_write_at(f, offset, buf, len, scratch, scratch_len);
    int cerr = fclose(f);
    if (cerr) return -1;
    return rc;
}

int dp_posix_read_at_path(const char *path, uint64_t offset, void *buf,
                          size_t len, size_t *out_len)
{
    if (!path || (!buf && len != 0)) return -1;

    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t scratch[256];
    int rc = dp_posix_read_at(f, offset, buf, len, scratch, sizeof scratch,
                              out_len);
    fclose(f);
    return rc;
}

FILE *dp_posix_fopen_parented(char *path, const char *mode)
{
    if (!path || !mode) { errno = EINVAL; return NULL; }

    FILE *f = fopen(path, mode);
    if (f) return f;

    /* fopen cannot create the PARENT directories (S7b/N7 part 1): a write
     * into wa/ on a fresh card fails ENOENT because wa/ does not exist.
     * Create the chain and retry once. dp_posix_mkdir_p ignores
     * EEXIST/ENOENT, so when the failure was something else (ENOSPC,
     * EACCES) the retry simply fails the same cheap way. */
    dp_posix_mkdir_p(path);
    return fopen(path, mode);
}

static int replace_rename_real(const char *a, const char *b)
{
    return rename(a, b);
}

int dp_posix_replace_path_ex(const char *old_path, const char *new_path,
                             int (*rename_fn)(const char *, const char *))
{
    if (!old_path || !new_path) { errno = EINVAL; return -1; }
    if (!rename_fn) rename_fn = replace_rename_real;

    /* Try the replace-rename first: on POSIX and littlefs that IS the
     * atomic replace, and it costs nothing. */
    if (rename_fn(old_path, new_path) == 0) return 0;

    /* S7b blocker fix: ONLY fall back to unlink+rename when the failure was
     * EEXIST (FatFs f_rename -> FR_EXIST). On any other error (ENOSPC,
     * EACCES, EIO, ENOENT on old_path), leave new_path intact! */
    int saved = errno;
    if (saved != EEXIST) {
        errno = saved;
        return -1;
    }
    if (unlink(new_path) != 0 && errno != ENOENT) return -1;
    return rename_fn(old_path, new_path);
}

int dp_posix_replace_path(const char *old_path, const char *new_path)
{
    return dp_posix_replace_path_ex(old_path, new_path, NULL);
}