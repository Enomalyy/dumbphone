/*
 * t9_dict.h — the base T9 dictionary as a read-only byte range (issue #34 P1a).
 *
 * The blob is built by tools/t9_dict_build.py to the layout in
 * docs/t9-keyboard-design.md §2: header, entry table sorted by T9 key, a
 * 4-digit LUT, a 1-3 digit prefix table and a NUL-terminated string pool.
 *
 * Nothing here allocates or copies the dictionary. On the device the bytes are
 * the `t9_dict` flash partition mapped with esp_partition_mmap() (0 bytes of
 * SRAM and 0 bytes of PSRAM); on the host and in the browser it is the same
 * bytes in a file image or a const array. The engine reads through these
 * accessors, so there is one code path and one set of tests.
 *
 * The accessors are bounds-checked against the (already validated) header, so
 * a corrupted blob cannot walk off the mapping.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define T9_DICT_KEY_MAX   12      /* digits per key; part of the blob format */
#define T9_DICT_PREFIX_N  (8 + 64 + 512)
#define T9_DICT_PREFIX_TOP 6
#define T9_DICT_LUT_N     4096

/* Open/verify results. 0 is success; negative values are the reasons a blob
 * is refused (the engine must never read a rejected blob). */
enum {
    T9_DICT_OK = 0,
    T9_DICT_ERR_ARG = -1,       /* NULL / not a blob */
    T9_DICT_ERR_MAGIC = -2,
    T9_DICT_ERR_VERSION = -3,
    T9_DICT_ERR_SIZE = -4,      /* header size outside [64, supplied size] */
    T9_DICT_ERR_LAYOUT = -5,    /* offset/length out of bounds or unordered */
    T9_DICT_ERR_LUT = -6,       /* LUT not monotone or beyond word_count */
    T9_DICT_ERR_ENTRY = -7,     /* keylen or pool offset out of range */
    T9_DICT_ERR_CRC = -8,       /* body checksum mismatch (verify only) */
};

typedef struct {
    const uint8_t *base;
    uint32_t size;

    uint32_t word_count;
    uint32_t entry_off;
    uint32_t lut_off;
    uint32_t pre_off;
    uint32_t pool_off;
    uint32_t pool_len;
    uint32_t lang;              /* 0 = latin, 1 = hebrew */
    uint32_t crc32;             /* body checksum, as built */

    int      status;            /* T9_DICT_OK, or the negative reason */
} t9_dict_t;

/* One entry, unpacked. `digits` holds the key's digits beyond the first four
 * (3 bits each, first continuation digit in bits 24..26) — the first four are
 * implied by the bucket the entry was found in. */
typedef struct {
    uint8_t  keylen;            /* 1..T9_DICT_KEY_MAX */
    uint8_t  rank;              /* 0 = most frequent, 255 = least */
    uint32_t pool_off;          /* into the string pool */
    uint32_t digits;            /* packed continuation, see above */
} t9_entry_t;

/* Validate the header and the structural invariants (not the checksum): every
 * offset in bounds, table order sane, LUT monotone, entries' keylen and pool
 * offsets inside their tables. Leaves `d->status` set either way. */
int t9_dict_open(t9_dict_t *d, const void *base, size_t size);

/* Walk the whole blob to check the body CRC32 written by the builder. Cheap
 * enough at boot and in tests; not on the query path. */
int t9_dict_verify(const t9_dict_t *d);

/* Entry and word access. `i` is an entry index; the pool accessor copies the
 * display word (UTF-8, NUL-terminated) into `buf` and returns its length, or
 * -1 when it does not fit. */
int t9_dict_entry(const t9_dict_t *d, uint32_t i, t9_entry_t *e);
int t9_dict_word(const t9_dict_t *d, uint32_t pool_off, char *buf, size_t buf_len);

/* First entry index of a 4-digit bucket (0..4095, digits 2..9 in base 8);
 * word_count when the bucket is empty. The bucket ends at the next code's
 * start, or word_count. */
uint32_t t9_dict_lut(const t9_dict_t *d, uint32_t code);

/* Prefix-table row: `len` is 1..3, `code` is the sequence in base 8.
 * Returns an entry index, or -1 when the slot is empty. */
int t9_dict_prefix(const t9_dict_t *d, int len, uint32_t code, int slot);

/* Map the read-only dictionary partition of the same name and open it.
 * Device: esp_partition_mmap. Host/browser: no partition — returns
 * T9_DICT_ERR_ARG and leaves *d untouched; the simulator loads a file image
 * instead (fixtures / build artefact). */
int t9_dict_open_partition(t9_dict_t *d, const char *partition_label);

/* ASCII helpers shared with the engine's tests: digit value of a keypad
 * character ('2'..'9' -> 0..7), and the key value of the first n digits. */
int t9_dict_digit_value(char c);
uint32_t t9_dict_code(const char *digits, int n);

#ifdef __cplusplus
}
#endif
