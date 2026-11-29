/*
 * t9_dict.c — header validation and accessors for the T9 dictionary blob.
 *
 * Layout (little-endian), produced by tools/t9_dict_build.py:
 *
 *   0   magic "T9D1"            4   u16 version
 *   6   u16 flags               8   u32 total_size
 *   12  u32 word_count          16  u32 entry_off
 *   20  u32 lut_off             24  u32 pre_off
 *   28  u32 pool_off            32  u32 pool_len
 *   36  u32 lang                40  u32 body_crc32
 *   44..63 reserved
 *   entry table: 8 bytes —
 *       w0 = keylen:4 | rank:8 <<4 | pool_off:20 <<12
 *       w1 = continuation digits (digits 5..12), 3 bits each, first in bits 24..26
 *   4-digit LUT: 4096 x u32 entry indices, non-decreasing
 *   prefix table: 584 rows x 6 x u16 entry indices (0xFFFF = empty);
 *       rows 0..7 = one digit, 8..71 = two, 72..583 = three
 *   string pool: NUL-terminated display words
 *
 * open() checks everything a corrupted or truncated blob would violate; a
 * rejected blob reports a negative status and no accessor will read from it.
 */
#include "model/t9_dict.h"

#include <string.h>

#include "hal/hal_flash.h"

#define HDR_LEN        64
#define ENTRY_LEN      8
#define PRE_STRIDE     (2 * T9_DICT_PREFIX_TOP)

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

int t9_dict_digit_value(char c)
{
    if (c < '2' || c > '9') {
        return -1;
    }
    return c - '2';
}

uint32_t t9_dict_code(const char *digits, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        int d = t9_dict_digit_value(digits[i]);
        v = (v << 3) | (uint32_t)(d < 0 ? 0 : d);
    }
    return v;
}

static uint32_t crc32_body(const uint8_t *p, size_t len)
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

int t9_dict_open(t9_dict_t *d, const void *base, size_t size)
{
    if (!d) {
        return T9_DICT_ERR_ARG;
    }
    memset(d, 0, sizeof *d);
    if (!base || size < HDR_LEN) {
        d->status = T9_DICT_ERR_ARG;
        return d->status;
    }
    const uint8_t *p = (const uint8_t *)base;
    if (memcmp(p, "T9D1", 4) != 0) {
        d->status = T9_DICT_ERR_MAGIC;
        return d->status;
    }
    uint16_t version = rd_u16(p + 4);
    if (version != 1) {
        d->status = T9_DICT_ERR_VERSION;
        return d->status;
    }
    d->base = p;
    d->size = rd_u32(p + 8);
    d->word_count = rd_u32(p + 12);
    d->entry_off = rd_u32(p + 16);
    d->lut_off = rd_u32(p + 20);
    d->pre_off = rd_u32(p + 24);
    d->pool_off = rd_u32(p + 28);
    d->pool_len = rd_u32(p + 32);
    d->lang = rd_u32(p + 36);
    d->crc32 = rd_u32(p + 40);

    /* The blob may sit in a larger, aligned container: on the chip the
     * partition is 64 KB-aligned and bigger than the built blob. Accept any
     * supplied size at least as big as the header claims, never smaller. */
    if (d->size < HDR_LEN || d->size > size) {
        d->status = T9_DICT_ERR_SIZE;
        return d->status;
    }
    /* Ordered, aligned, in bounds — with no overflow in the arithmetic. */
    uint64_t entry_end = (uint64_t)d->entry_off + (uint64_t)ENTRY_LEN * d->word_count;
    uint64_t lut_end = (uint64_t)d->lut_off + 4ull * T9_DICT_LUT_N;
    uint64_t pre_end = (uint64_t)d->pre_off + (uint64_t)PRE_STRIDE * T9_DICT_PREFIX_N;
    uint64_t pool_end = (uint64_t)d->pool_off + d->pool_len;
    if (d->word_count == 0 || d->entry_off < HDR_LEN ||
        !(d->entry_off <= d->lut_off && lut_end <= d->pre_off && pre_end <= d->pool_off) ||
        entry_end > d->lut_off || pool_end > d->size ||
        d->pool_len == 0) {
        d->status = T9_DICT_ERR_LAYOUT;
        return d->status;
    }
    /* The pool is a run of C strings: the last byte must terminate one. */
    if (p[d->pool_off + d->pool_len - 1] != 0) {
        d->status = T9_DICT_ERR_LAYOUT;
        return d->status;
    }
    /* LUT: non-decreasing and inside the entry table. */
    uint32_t prev = 0;
    for (uint32_t i = 0; i < T9_DICT_LUT_N; i++) {
        uint32_t v = rd_u32(p + d->lut_off + 4 * i);
        if (v < prev || v > d->word_count) {
            d->status = T9_DICT_ERR_LUT;
            return d->status;
        }
        prev = v;
    }
    /* Every entry's keylen and pool offset (a truncated or shifted blob shows
     * up here). Also every prefix slot either empty or pointing at an entry. */
    for (uint32_t i = 0; i < d->word_count; i++) {
        uint32_t w0 = rd_u32(p + d->entry_off + ENTRY_LEN * i);
        uint32_t keylen = w0 & 0xF;
        uint32_t pool_off = (w0 >> 12) & 0xFFFFF;
        if (keylen == 0 || keylen > T9_DICT_KEY_MAX || pool_off >= d->pool_len) {
            d->status = T9_DICT_ERR_ENTRY;
            return d->status;
        }
    }
    for (int r = 0; r < T9_DICT_PREFIX_N; r++) {
        const uint8_t *row = p + d->pre_off + PRE_STRIDE * r;
        for (int s = 0; s < T9_DICT_PREFIX_TOP; s++) {
            uint16_t idx = rd_u16(row + 2 * s);
            if (idx != 0xFFFF && idx >= d->word_count) {
                d->status = T9_DICT_ERR_ENTRY;
                return d->status;
            }
        }
    }
    d->status = T9_DICT_OK;
    return T9_DICT_OK;
}

int t9_dict_verify(const t9_dict_t *d)
{
    if (!d || d->status != T9_DICT_OK) {
        return T9_DICT_ERR_ARG;
    }
    uint32_t got = crc32_body(d->base + HDR_LEN, d->size - HDR_LEN);
    return got == d->crc32 ? T9_DICT_OK : T9_DICT_ERR_CRC;
}

int t9_dict_entry(const t9_dict_t *d, uint32_t i, t9_entry_t *e)
{
    if (!d || d->status != T9_DICT_OK || !e || i >= d->word_count) {
        return -1;
    }
    const uint8_t *q = d->base + d->entry_off + ENTRY_LEN * i;
    uint32_t w0 = rd_u32(q);
    uint32_t w1 = rd_u32(q + 4);
    e->keylen = (uint8_t)(w0 & 0xF);
    e->rank = (uint8_t)((w0 >> 4) & 0xFF);
    e->pool_off = (w0 >> 12) & 0xFFFFF;
    e->digits = w1 & 0xFFFFFF;
    return 0;
}

int t9_dict_word(const t9_dict_t *d, uint32_t pool_off, char *buf, size_t buf_len)
{
    if (!d || d->status != T9_DICT_OK || !buf || buf_len == 0 ||
        pool_off >= d->pool_len) {
        return -1;
    }
    const char *s = (const char *)(d->base + d->pool_off + pool_off);
    size_t max = d->pool_len - pool_off;
    size_t n = 0;
    while (n < max && s[n] != 0) {
        n++;
    }
    if (n >= max || n + 1 > buf_len) {
        return -1;
    }
    memcpy(buf, s, n + 1);
    return (int)n;
}

uint32_t t9_dict_lut(const t9_dict_t *d, uint32_t code)
{
    if (!d || d->status != T9_DICT_OK || code >= T9_DICT_LUT_N) {
        return 0;
    }
    return rd_u32(d->base + d->lut_off + 4 * code);
}

int t9_dict_prefix(const t9_dict_t *d, int len, uint32_t code, int slot)
{
    static const int base[4] = {0, 0, 8, 72};
    if (!d || d->status != T9_DICT_OK || len < 1 || len > 3 ||
        slot < 0 || slot >= T9_DICT_PREFIX_TOP) {
        return -1;
    }
    uint32_t nseq = 1u << (3 * len);
    if (code >= nseq) {
        return -1;
    }
    uint32_t row = (uint32_t)base[len] + code;
    uint16_t idx = rd_u16(d->base + d->pre_off + PRE_STRIDE * row + 2 * slot);
    return idx == 0xFFFF ? -1 : (int)idx;
}

int t9_dict_open_partition(t9_dict_t *d, const char *partition_label)
{
    size_t len = 0;
    const void *p = hal_flash_map_ro(partition_label, &len);
    if (!p) {
        return T9_DICT_ERR_ARG;
    }
    return t9_dict_open(d, p, len);
}
