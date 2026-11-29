/*
 * sms_pdu.h — the SMS PDU codec (issue #38's hardware-free slice, M0 in
 * docs/cellular-design.md §13).
 *
 * Pure C: no HAL, no LVGL, no transport. It is the one piece of the cellular
 * path that can be finished and proven before the modem exists, so it is
 * written to be tested like model/t9.c — the whole point is that the AT state
 * machine in hal_modem.c has nothing left to get wrong about SMS encoding.
 *
 * Covered (3GPP TS 23.040):
 *   - TP-DELIVER decode: originating address (international, national and
 *     alphanumeric), TP-PID, TP-DCS (GSM 7-bit, UCS2, 8-bit, and the
 *     message-waiting groups 0xC0-0xDF/0xE0-0xEF and the data
 *     coding/message class group 0xF0-0xFF), TP-SCTS to unix
 *     seconds, TP-UD with a user-data header and concatenation (IE 0x00 and
 *     0x08);
 *   - TP-STATUS-REPORT decode: TP-MR, TP-RA, TP-SCTS, TP-ST — the ack side of
 *     the store's PENDING -> SENT scale (docs/cellular-design.md §10);
 *   - TP-SUBMIT encode: GSM 7-bit when every character is in the GSM 03.38
 *     alphabet (extension characters included), UCS2 otherwise, split into
 *     concatenated parts with the 6-octet UDH, and the TP-UD octet count that
 *     `AT+CMGS=<len>` wants (design §11 B).
 *
 * Not covered, deliberately:
 *   - any AT command or modem state (hal_modem.c owns that);
 *   - TP-STATUS-REPORT generation, TP-COMMAND, WAP/OTA pushes (a binary push
 *     decodes as Latin-1 mojibake rather than crashing — design §12);
 *   - compressed DCGs (rejected with SMS_PDU_EDCS, never guessed at).
 *
 * Failure is a return code, never a crash: the caller keeps the raw hex and
 * renders "undecodable SMS" (docs/cellular-design.md §12).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SMS_PDU_HEX_MAX     352   /* one PDU as hex: 12-octet SMSC +
                                     a full 159-octet TPDU            */
#define SMS_PDU_OCTET_MAX   176   /* the same PDU as octets                    */
#define SMS_PDU_NUMBER_LEN  32    /* decoded address, "+" included             */
#define SMS_PDU_TEXT_MAX    512   /* decoded UTF-8: 160 septets are <= 320 B   */
#define SMS_PDU_MAX_PARTS   4     /* the send cap (UI_MSG_BODY_LEN = 256)      */

/* Result codes. 0 is success; every failure is negative and maps to a
 * strerror string for the log line. */
typedef enum {
    SMS_PDU_OK         = 0,
    SMS_PDU_EARG       = -1,  /* NULL / empty / a number with no digits    */
    SMS_PDU_EHEX       = -2,  /* not hex, or an odd number of hex digits   */
    SMS_PDU_ELEN       = -3,  /* truncated or self-contradicting lengths   */
    SMS_PDU_ETYPE      = -4,  /* not the PDU type the decoder asked for    */
    SMS_PDU_EDCS       = -5,  /* a data coding scheme we do not implement  */
    SMS_PDU_ETEXT      = -6,  /* the text does not fit the given part cap  */
    SMS_PDU_EENCODING  = -7,  /* malformed UTF-8 / UCS2 (odd, lone pair)   */
} sms_pdu_err_t;

typedef enum {
    SMS_PDU_GSM7 = 0,   /* GSM 03.38, 7-bit packed        */
    SMS_PDU_UCS2,       /* UTF-16BE, 2 bytes per unit     */
    SMS_PDU_8BIT,       /* 8-bit data, decoded as Latin-1 */
} sms_pdu_alpha_t;

/* One decoded TP-DELIVER. `text` is UTF-8 and always NUL-terminated;
 * `text_len` is its byte length. `ts` is unix seconds, the store's own scale
 * (model/messages.h) — 0 when the SCTS was absent or unrepresentable, and
 * `ts_valid` says which. A concat message arrives one part per call: `ref`,
 * `total` and `seq` let the caller reassemble, and `seq` is 1-based. */
typedef struct {
    char            number[SMS_PDU_NUMBER_LEN];  /* sender, "+" when intl  */
    char            text[SMS_PDU_TEXT_MAX];
    uint16_t        text_len;
    uint32_t        ts;
    bool            ts_valid;
    bool            udh;        /* a user-data header was present         */
    bool            concat;     /* ... and it carries a concat IE          */
    bool            truncated;  /* the text hit SMS_PDU_TEXT_MAX           */
    uint8_t         ref;        /* concat reference (low octet of a 16-bit) */
    uint8_t         total;      /* parts expected, 1 when not concatenated  */
    uint8_t         seq;        /* this part, 1-based                      */
    uint8_t         dcs;        /* raw TP-DCS, for the log                 */
    sms_pdu_alpha_t alphabet;
} sms_deliver_t;

/* One decoded TP-STATUS-REPORT. TP-ST < 0x20 means the message reached the
 * handset; anything else is a failure code the transport logs. */
typedef struct {
    char     number[SMS_PDU_NUMBER_LEN];
    uint32_t ts;
    bool     ts_valid;
    uint8_t  mr;      /* TP-MR: matches the submit the modem gave a ref   */
    uint8_t  st;      /* raw TP-ST                                       */
} sms_report_t;

/* One encoded TP-SUBMIT part. `tpdu_len` counts the TPDU octets *after* the
 * SMSC field — exactly the argument of `AT+CMGS=<len>` (design §11 B). */
typedef struct {
    char     pdu[SMS_PDU_HEX_MAX];  /* full PDU hex, SMSC field included    */
    uint16_t tpdu_len;
} sms_pdu_part_t;

/* Decode one TP-DELIVER PDU (`hex` may be upper- or lower-case).
 * Returns SMS_PDU_OK, or a negative sms_pdu_err_t. A PDU of another type is
 * SMS_PDU_ETYPE, not a guess. */
int sms_pdu_decode_deliver(const char *hex, sms_deliver_t *out);

/* Decode one TP-STATUS-REPORT PDU. Same contract. */
int sms_pdu_decode_report(const char *hex, sms_report_t *out);

/* Encode `text_utf8` to `number` as one or more TP-SUBMIT parts, best first.
 * The number may be written with '+', spaces, dashes or brackets; a leading
 * '+' or "00" makes it international (TON=1), otherwise national (TON=0).
 *
 * Encoding: GSM 7-bit when the whole text is representable (extension
 * characters cost 2 septets), UCS2 otherwise. A message longer than one part
 * is split at 153 septets / 67 UTF-16 units per part with an 8-bit concat
 * reference, and every part reports the same `ref` so the receiver can
 * reassemble. TP-SRR is set: the store's ack scale wants the TP-ST report
 * (design §10). No TP-VP field is sent (operator default).
 *
 * Returns the number of parts written (1..max_parts), or a negative
 * sms_pdu_err_t. The text is never silently truncated: a text that does not
 * fit `max_parts` is SMS_PDU_ETEXT and nothing is written. `ref` and `mr`
 * are the caller's counters (one MN/MR per message); `parts` must hold
 * max_parts entries. Not thread-safe by itself — it keeps no state. */
int sms_pdu_encode_submit(const char *number, const char *text_utf8,
                          uint8_t ref, uint8_t mr,
                          sms_pdu_part_t *parts, int max_parts);

/* A short, stable description of a result code (for one log line). */
const char *sms_pdu_strerror(int err);

#ifdef __cplusplus
}
#endif
