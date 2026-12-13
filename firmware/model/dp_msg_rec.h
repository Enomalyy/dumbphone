/*
 * dp_msg_rec.h — the frozen 340-byte message record and the 4 KB chat
 * page format (Phase 4, commit F5b; roadmap Phase 4 item 3; decisions.md
 * §34).
 *
 * ONE MESSAGE, ONE RECORD:
 *
 *   ts:4 | msg_seq:4 | id[24] | reply_to_id[24] | reply_preview[40] |
 *   from[16] | body[216] | ack:1 | flags:1 | media_dur_sec:2 |
 *   media_size_bytes:4 | crc32:4
 *
 * `msg_seq` is the per-chat monotonic sequence that identifies a message
 * ACROSS pages — it replaces array position as the store's identity key
 * (the window API addresses messages by (chat_uid, msg_seq), never by
 * index). 1-based: seq 1..12 live on page 0, 13..24 on page 1, ...
 *
 * DEVIATION FROM THE ROADMAP'S BITFIELD, FLAGGED (F5b report): the
 * roadmap sketches `ack:1`, but the store's ack scale carries the two
 * LOCAL-ONLY states above the wire scale (UI_MSG_ACK_LOCAL = 254,
 * UI_MSG_ACK_FAILED = 255 — messages.h). A 1-bit field cannot represent
 * them, and dropping them would lose the failed-send mark (MSG-6) and
 * the voice-note LOCAL state. The record therefore carries `ack` as a
 * full byte; the layout still totals exactly 340 B and every other
 * field keeps the roadmap's width. The freeze holds: 340 B, 12 per
 * page, CRC32-protected.
 *
 * CRC32 covers bytes 0..335 (the whole record except the crc field
 * itself). A record whose CRC does not check out is DROPPED, never
 * guessed at — the same rule the journal's framing has always used.
 *
 * PAGE FORMAT (4,096 B):
 *
 *   16 B page header (magic, page_no, version, count, crc over the
 *   record area) + 12 x 340 B records = 4,096 B.
 *
 * Files live at /sdcard/wa/chat_<uid8>.dat on DP_TIER_SD; the flash
 * hot-tail mirror (/flash/tail_<uid8>.dat) is one such page per chat.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DP_MSG_ID_LEN          24
#define DP_MSG_REPLY_PREVIEW   40
#define DP_MSG_FROM_LEN        16
#define DP_MSG_BODY_INLINE     216   /* inline body bytes incl. NUL room  */

/* Record flags (the flags byte). */
#define DP_MSG_FLAG_MINE        0x01u  /* outgoing bubble                  */
#define DP_MSG_FLAG_BODY_SPILL  0x02u  /* body spilled to a side object    */
                                       /* (§34 R3): media_size_bytes = the  */
                                       /* FULL UTF-8 length; body[] holds   */
                                       /* the inline prefix (a UTF-8-safe    */
                                       /* cut, never mid-codepoint).         */
/* 0x04..0xFF reserved — declared, never set (Phase 4 freeze). */

/* The record — EXACTLY 340 bytes (static-asserted below). */
typedef struct {
    uint32_t ts;                /* unix seconds                            */
    uint32_t msg_seq;           /* per-chat monotonic sequence, 1-based    */
    char     id[DP_MSG_ID_LEN];
    char     reply_to_id[DP_MSG_ID_LEN];
    char     reply_preview[DP_MSG_REPLY_PREVIEW];
    char     from[DP_MSG_FROM_LEN];
    char     body[DP_MSG_BODY_INLINE];
    uint8_t  ack;               /* UI_MSG_ACK_* scale (incl. 254/255 locals)*/
    uint8_t  flags;             /* DP_MSG_FLAG_*                           */
    uint16_t media_dur_sec;     /* media duration (Phase 6); 0 = none      */
    uint32_t media_size_bytes;  /* spill length when BODY_SPILL; else size */
    uint32_t crc32;             /* over bytes 0..335                       */
} dp_msg_rec_t;

_Static_assert(sizeof(dp_msg_rec_t) == 340,
               "dp_msg_rec_t must be exactly 340 bytes (roadmap Phase 4)");

/* The chat page: 16 B header + 12 records. */
#define DP_MSG_PAGE_BYTES   4096u
#define DP_MSG_REC_PER_PAGE 12u
#define DP_MSG_PAGE_HDR     16u

#define DP_MSG_PAGE_MAGIC   0x47504D44u   /* "DMPG" file order */
#define DP_MSG_PAGE_VERSION 1u

typedef struct {
    uint32_t magic;      /* DP_MSG_PAGE_MAGIC                          */
    uint32_t page_no;    /* 0-based; seq (msg_seq-1)/12 lives here     */
    uint16_t version;    /* DP_MSG_PAGE_VERSION                        */
    uint16_t count;      /* valid records on the page (<= 12)          */
    uint32_t crc32;      /* over the 4,080 B record area               */
    uint8_t  reserved[0];
} dp_chat_page_hdr_t;

_Static_assert(sizeof(dp_chat_page_hdr_t) == DP_MSG_PAGE_HDR,
               "chat page header must be exactly 16 bytes");

/* ------------------------------------------------------------------ */
/* CRC-32 (IEEE 842, reflected 0xEDB88320 — the same polynomial the    */
/* journal and t9_dict_build.py use). Table-free: the record is 340 B, */
/* so the bit-serial loop costs ~2.7k operations and adds no statics.  */
/* ------------------------------------------------------------------ */

static inline uint32_t dp_crc32(const uint8_t *p, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Compute and store the record's CRC (call after every field write,
 * before the record joins a page or the WAL). */
static inline void dp_msg_rec_seal(dp_msg_rec_t *r)
{
    if (!r) {
        return;
    }
    r->crc32 = dp_crc32((const uint8_t *)r,
                        sizeof(dp_msg_rec_t) - sizeof(r->crc32));
}

/* True when the record's CRC checks out. A zeroed record (never
 * written) fails: its crc field is 0 while the CRC of 336 zero bytes
 * is not — an empty page slot is therefore never mistaken for data. */
static inline bool dp_msg_rec_ok(const dp_msg_rec_t *r)
{
    if (!r) {
        return false;
    }
    return dp_crc32((const uint8_t *)r,
                    sizeof(dp_msg_rec_t) - sizeof(r->crc32)) == r->crc32;
}

/* The page header's CRC over the record area (12 x 340 B). */
static inline uint32_t dp_chat_page_crc(const uint8_t *page)
{
    return dp_crc32(page + DP_MSG_PAGE_HDR,
                    DP_MSG_PAGE_BYTES - DP_MSG_PAGE_HDR);
}

/* Seal a page image in place: zero it, write the header, stamp the
 * record-area CRC. `count` is the number of valid records already
 * packed at the head of the record area. Header fields go through
 * memcpy (the buffer may be any alignment; ASan/UBSan builds must not
 * see unaligned casts — the same rule store.c's framing follows). */
static inline void dp_chat_page_seal(uint8_t *page, uint32_t page_no,
                                     uint16_t count)
{
    dp_chat_page_hdr_t h = {
        .magic    = DP_MSG_PAGE_MAGIC,
        .page_no  = page_no,
        .version  = DP_MSG_PAGE_VERSION,
        .count    = count,
        .crc32    = 0,
    };
    /* NOTE: the record area is NOT zeroed here. Every caller seals a
     * LIVE staging buffer (seal flush, eviction flush, tail mirror);
     * a memset would destroy the very records the page carries (F5b
     * bug: wiped pages read back empty). Readers honour `count`, and
     * the CRC below covers whatever bytes are in the area. */
    memcpy(page, &h, sizeof h);
    uint32_t crc = dp_chat_page_crc(page);
    memcpy(page + offsetof(dp_chat_page_hdr_t, crc32), &crc, sizeof crc);
}

/* M31: True when `page` is a valid, sealed page image. Validates the
 * header a reader is about to trust: magic and version, the record
 * count (never more than fit on a page), and the record-area CRC. When
 * `expect_page_no` is not DP_MSG_PAGE_NO_ANY the page number must also
 * match — SD pages are indexed by position, so a misplaced or stale
 * page is rejected instead of parsed. The flash tail mirror passes
 * DP_MSG_PAGE_NO_ANY: it holds the newest page, whose number need not
 * equal the page a caller asked for. */
#define DP_MSG_PAGE_NO_ANY 0xFFFFFFFFu
static inline bool dp_chat_page_ok(const uint8_t *page,
                                   uint32_t expect_page_no)
{
    dp_chat_page_hdr_t h;
    memcpy(&h, page, sizeof h);
    if (h.magic != DP_MSG_PAGE_MAGIC ||
        h.version != DP_MSG_PAGE_VERSION ||
        h.count > DP_MSG_REC_PER_PAGE) {
        return false;
    }
    if (expect_page_no != DP_MSG_PAGE_NO_ANY &&
        h.page_no != expect_page_no) {
        return false;
    }
    return dp_chat_page_crc(page) == h.crc32;
}

#ifdef __cplusplus
}
#endif