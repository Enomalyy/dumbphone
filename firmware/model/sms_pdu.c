/*
 * sms_pdu.c — the SMS PDU codec (issue #38's hardware-free slice).
 *
 * The whole file is a pure function over bytes: nothing here knows about the
 * modem, the store or the screen, and every length in the PDU is checked
 * against what is actually there. Design and scope: model/sms_pdu.h and
 * docs/cellular-design.md §6, §10, §12, §13.
 *
 * Two shapes are decoded and one is encoded:
 *
 *   TP-DELIVER      SMSC | FO | OA | PID | DCS | SCTS | UDL | UD
 *   TP-REPORT       SMSC | FO | MR | RA  | SCTS | DT  | ST
 *   TP-SUBMIT (enc) SMSC=00 | FO | MR | DA | PID | DCS | UDL | UD
 *
 * The two traps worth naming, because both are silent when wrong:
 *
 *   - 7-bit packing is a bit stream, not a byte stream. With a UDH the text
 *     starts at the next septet boundary after the header — 6 header octets
 *     are 48 bits, so one fill bit is inserted and the text begins at bit 49
 *     (septet 7). A decoder that forgets the fill bit produces a message
 *     shifted by one character, which looks like a corrupt SMS rather than a
 *     bug. Both directions here use one bit-cursor helper.
 *
 *   - TP-SCTS is *local* time plus an offset in quarters of an hour, in
 *     swapped semi-octets. The sign lives in bit 3 of the seventh octet, i.e.
 *     inside the tens-digit nibble (TS 23.040 §9.2.3.11), so it must be
 *     cleared before the digits are read. Timestamps are converted to unix
 *     seconds here and never formatted: rendering is the UI's job
 *     (model/messages.h).
 */
#include "model/sms_pdu.h"

#include <string.h>

/* ---- GSM 03.38: septet -> Unicode code point ------------------------- */

/* 0x1B is the escape to the extension table, handled before the lookup. */
static const uint16_t gsm7_cp[128] = {
    0x0040, 0x00A3, 0x0024, 0x00A5, 0x00E8, 0x00E9, 0x00F9, 0x00EC,  /* @ £ $ ¥ è é ù ì */
    0x00F2, 0x00C7, 0x000A, 0x00D8, 0x00F8, 0x000D, 0x00C5, 0x00E5,  /* ò Ç \n Ø ø \r Å å */
    0x0394, 0x005F, 0x03A6, 0x0393, 0x039B, 0x03A9, 0x03A0, 0x03A8,  /* Δ _ Φ Γ Λ Ω Π Ψ */
    0x03A3, 0x0398, 0x039E, 0x001B, 0x00C6, 0x00E6, 0x00DF, 0x00C9,  /* Σ Θ Ξ esc Æ æ ß É */
    0x0020, 0x0021, 0x0022, 0x0023, 0x00A4, 0x0025, 0x0026, 0x0027,  /*   ! " # ¤ % & '   */
    0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,  /* ( ) * + , - . /   */
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,  /* 0 1 2 3 4 5 6 7   */
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,  /* 8 9 : ; < = > ?   */
    0x00A1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,  /* ¡ A B C D E F G   */
    0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,  /* H I J K L M N O   */
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,  /* P Q R S T U V W   */
    0x0058, 0x0059, 0x005A, 0x00C4, 0x00D6, 0x00D1, 0x00DC, 0x00A7,  /* X Y Z Ä Ö Ñ Ü §   */
    0x00BF, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,  /* ¿ a b c d e f g   */
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,  /* h i j k l m n o   */
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,  /* p q r s t u v w   */
    0x0078, 0x0079, 0x007A, 0x00E4, 0x00F6, 0x00F1, 0x00FC, 0x00E0,  /* x y z ä ö ñ ü à   */
};

/* The extension table: escape + septet. Each costs two septets on the wire. */
static const struct { uint16_t cp; uint8_t septet; } gsm7_ext[] = {
    { 0x000C, 0x0A },  /* form feed */
    { 0x005E, 0x14 },  /* ^ */
    { 0x007B, 0x28 },  /* { */
    { 0x007D, 0x29 },  /* } */
    { 0x005C, 0x2F },  /* \ */
    { 0x005B, 0x3C },  /* [ */
    { 0x007E, 0x3D },  /* ~ */
    { 0x005D, 0x3E },  /* ] */
    { 0x007C, 0x40 },  /* | */
    { 0x20AC, 0x65 },  /* € */
};

/* 1 or 2 septets written to `out`, or 0 when the character is not in the
 * GSM 03.38 alphabet (the caller then falls back to UCS2). */
static int gsm7_encode_cp(uint32_t cp, uint8_t *out)
{
    for (int i = 0; i < 128; i++) {
        if (i != 0x1B && gsm7_cp[i] == cp) {
            out[0] = (uint8_t)i;
            return 1;
        }
    }
    for (size_t i = 0; i < sizeof gsm7_ext / sizeof gsm7_ext[0]; i++) {
        if (gsm7_ext[i].cp == cp) {
            out[0] = 0x1B;
            out[1] = gsm7_ext[i].septet;
            return 2;
        }
    }
    return 0;
}

/* Code point for an extension septet; '?' when the network sends one we do
 * not know (never a crash, never a silent byte). */
static uint32_t gsm7_ext_cp(uint8_t septet)
{
    for (size_t i = 0; i < sizeof gsm7_ext / sizeof gsm7_ext[0]; i++) {
        if (gsm7_ext[i].septet == septet) {
            return gsm7_ext[i].cp;
        }
    }
    return 0x003F;
}

/* ---- UTF-8 ----------------------------------------------------------- */

/* Bytes consumed (>= 1), 0 at the end, -1 on a malformed sequence. */
static int utf8_decode(const unsigned char *s, size_t avail, uint32_t *cp)
{
    if (avail == 0) {
        return 0;
    }
    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    }
    int n;
    uint32_t v;
    if ((s[0] & 0xE0) == 0xC0) {
        n = 2;
        v = s[0] & 0x1F;
    } else if ((s[0] & 0xF0) == 0xE0) {
        n = 3;
        v = s[0] & 0x0F;
    } else if ((s[0] & 0xF8) == 0xF0) {
        n = 4;
        v = s[0] & 0x07;
    } else {
        return -1;
    }
    if (avail < (size_t)n) {
        return -1;
    }
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            return -1;
        }
        v = (v << 6) | (uint32_t)(s[i] & 0x3F);
    }
    *cp = v;
    return n;
}

/* Bytes written (1..4), or 0 when the code point is not encodable
 * (a surrogate or out of range). */
static int utf8_encode(uint32_t cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp >= 0xD800 && cp <= 0xDFFF) {
        return 0;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

/* ---- hex and bit cursors --------------------------------------------- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Returns the octet count, SMS_PDU_EHEX for bad/empty/odd input, or
 * SMS_PDU_ELEN when it does not fit `cap`. */
static int hex_to_octets(const char *hex, uint8_t *out, size_t cap)
{
    if (!hex) {
        return SMS_PDU_EHEX;
    }
    size_t n = 0;
    for (size_t i = 0; hex[i]; i += 2) {
        int hi = hex_val(hex[i]);
        int lo = hex[i + 1] ? hex_val(hex[i + 1]) : -1;
        if (hi < 0 || lo < 0) {
            return SMS_PDU_EHEX;
        }
        if (n >= cap) {
            return SMS_PDU_ELEN;
        }
        out[n++] = (uint8_t)((hi << 4) | lo);
    }
    return n > 0 ? (int)n : SMS_PDU_EHEX;
}

static void hex_write(char *out, const uint8_t *v, size_t n)
{
    static const char digits[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = digits[v[i] >> 4];
        out[2 * i + 1] = digits[v[i] & 0x0F];
    }
    out[2 * n] = '\0';
}

/* Septet `index` read from `bytes`, starting at bit `bit_base` (LSB first —
 * 7-bit packing is little-endian across the bit stream). */
static uint8_t get_septet(const uint8_t *bytes, size_t n, int bit_base, int index)
{
    size_t bit = (size_t)bit_base + (size_t)index * 7;
    uint8_t v = 0;
    for (int k = 0; k < 7; k++) {
        size_t b = bit + (size_t)k;
        if (b / 8 < n && ((bytes[b / 8] >> (b % 8)) & 1u)) {
            v |= (uint8_t)(1u << k);
        }
    }
    return v;
}

static void put_septet(uint8_t *bytes, size_t n, int bit_base, int index, uint8_t v)
{
    size_t bit = (size_t)bit_base + (size_t)index * 7;
    for (int k = 0; k < 7; k++) {
        size_t b = bit + (size_t)k;
        if (b / 8 >= n) {
            return;
        }
        if ((v >> k) & 1u) {
            bytes[b / 8] |= (uint8_t)(1u << (b % 8));
        } else {
            bytes[b / 8] &= (uint8_t)~(1u << (b % 8));
        }
    }
}

/* ---- GSM 7-bit text <-> UTF-8 ---------------------------------------- */

/* Decode `septets` septets from `bytes` starting at `bit_base` into UTF-8.
 * Stops (and sets *truncated) rather than writing past out_max. */
static void gsm7_to_utf8(const uint8_t *bytes, size_t n, int bit_base, int septets,
                         char *out, size_t out_max, uint16_t *out_len, bool *truncated)
{
    size_t w = 0;
    for (int s = 0; s < septets; s++) {
        uint32_t cp;
        uint8_t v = get_septet(bytes, n, bit_base, s);
        if (v == 0x1B) {
            if (s + 1 >= septets) {
                break;  /* a trailing escape has no second septet */
            }
            s++;
            cp = gsm7_ext_cp(get_septet(bytes, n, bit_base, s));
        } else {
            cp = gsm7_cp[v];
        }
        char tmp[4];
        int nb = utf8_encode(cp, tmp);
        if (nb == 0) {
            continue;
        }
        if (w + (size_t)nb >= out_max) {
            *truncated = true;
            break;
        }
        memcpy(out + w, tmp, (size_t)nb);
        w += (size_t)nb;
    }
    out[w] = '\0';
    *out_len = (uint16_t)w;
}

/* ---- addresses ------------------------------------------------------- */

static char semi_octet_char(uint8_t nib)
{
    if (nib <= 9) return (char)('0' + nib);
    switch (nib) {
    case 0x0A: return '*';
    case 0x0B: return '#';
    case 0x0C: return 'a';
    case 0x0D: return 'b';
    case 0x0E: return 'c';
    default:   return '\0';   /* 0xF filler */
    }
}

/* Decode TP-OA / TP-DA / TP-RA at p[0..avail). Writes a display string
 * ("+" for an international number, GSM-7 text for an alphanumeric sender)
 * and returns the octets consumed, or a negative sms_pdu_err_t. */
static int decode_address(const uint8_t *p, size_t avail, char *out, size_t out_max)
{
    if (avail < 1) {
        return SMS_PDU_ELEN;
    }
    out[0] = '\0';
    uint8_t ndigits = p[0];
    if (ndigits == 0) {
        /* TS 23.040 §9.1.2.5: Address-Length 0 still carries the one-octet
         * Type-of-Address, so an empty address is two octets. Consuming one
         * shifted PID/DCS/SCTS/UDL/UD by a byte (#41 B6). */
        return avail < 2 ? SMS_PDU_ELEN : 2;
    }
    if (avail < 2) {
        return SMS_PDU_ELEN;
    }
    int ton = (p[1] >> 4) & 0x07;
    size_t nbytes = ((size_t)ndigits + 1) / 2;
    if (avail < 2 + nbytes) {
        return SMS_PDU_ELEN;
    }

    if (ton == 0x05) {                  /* alphanumeric: GSM-7 packed */
        /* The septet count is what the ADDRESS LENGTH counts: `ndigits` is
         * the useful semi-octets, ceil(chars * 7 / 4), so chars =
         * (ndigits * 4) / 7. Using the octet count instead added the padding
         * septet — GSM-7 0x00 = '@' — to every 7-character sender (#41 B6). */
        int septets = ((int)ndigits * 4) / 7;
        uint16_t len = 0;
        bool trunc = false;
        gsm7_to_utf8(p + 2, nbytes, 0, septets, out, out_max, &len, &trunc);
        (void)trunc;                    /* a name that does not fit is cut */
        return (int)(2 + nbytes);
    }

    size_t w = 0;
    if (ton == 0x01 && w + 1 < out_max) {
        out[w++] = '+';
    }
    for (size_t d = 0; d < ndigits && w + 1 < out_max; d++) {
        uint8_t octet = p[2 + d / 2];
        uint8_t nib = (d % 2 == 0) ? (octet & 0x0F) : (octet >> 4);
        char c = semi_octet_char(nib);
        if (c != '\0') {
            out[w++] = c;
        }
    }
    out[w] = '\0';
    return (int)(2 + nbytes);
}

/* ---- time ------------------------------------------------------------ */

/* Days since 1970-01-01 for a proleptic Gregorian date (Hinnant's
 * days_from_civil), so the codec needs no <time.h> and no locale. */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    int mm = m + (m > 2 ? -3 : 9);
    unsigned doy = (unsigned)((153 * mm + 2) / 5 + d - 1);
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* TP-SCTS (7 octets, swapped semi-octets, offset in quarters of an hour with
 * the sign in bit 3 of the last octet) to unix seconds. */
static bool decode_scts(const uint8_t *p, uint32_t *ts_out)
{
    int year  = 2000 + (p[0] & 0x0F) * 10 + (p[0] >> 4);
    int month = (p[1] & 0x0F) * 10 + (p[1] >> 4);
    int day   = (p[2] & 0x0F) * 10 + (p[2] >> 4);
    int hour  = (p[3] & 0x0F) * 10 + (p[3] >> 4);
    int min   = (p[4] & 0x0F) * 10 + (p[4] >> 4);
    int sec   = (p[5] & 0x0F) * 10 + (p[5] >> 4);
    int tz_q  = (p[6] & 0x07) * 10 + (p[6] >> 4);
    bool neg  = (p[6] & 0x08) != 0;

    if (month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || min > 59 || sec > 59) {
        return false;
    }
    int64_t days = days_from_civil(year, month, day);
    int64_t secs = days * 86400 + hour * 3600 + min * 60 + sec;
    secs -= (int64_t)tz_q * 900 * (neg ? -1 : 1);
    if (secs < 0) {
        return false;
    }
    *ts_out = (uint32_t)secs;
    return true;
}

/* ---- TP-DCS ---------------------------------------------------------- */

static int dcs_alphabet(uint8_t dcs, sms_pdu_alpha_t *out)
{
    /* General data coding (bits 7-6 = 00): compression and the alphabet. */
    if ((dcs & 0x80) == 0x00) {
        if (dcs & 0x20) {
            return SMS_PDU_EDCS;        /* compressed: not implemented */
        }
        switch ((dcs >> 2) & 0x03) {
        case 0: *out = SMS_PDU_GSM7; return SMS_PDU_OK;
        case 1: *out = SMS_PDU_8BIT; return SMS_PDU_OK;
        case 2: *out = SMS_PDU_UCS2; return SMS_PDU_OK;
        default: return SMS_PDU_EDCS;
        }
    }
    /* Data coding / message class (1111 xxxx): bit 3 is reserved and bit 2
     * alone picks the alphabet; the message class is in bits 1..0. Reading
     * bits 3..2 as the general alphabet (as this once did) made the 8-bit
     * class codes 0xF4-0xF7 decode as UCS2 and let the reserved 0xF8-0xFF
     * through as if they were valid. */
    if ((dcs & 0xF0) == 0xF0) {
        if (dcs & 0x08) {
            return SMS_PDU_EDCS;        /* reserved bit set: malformed     */
        }
        *out = (dcs & 0x04) ? SMS_PDU_8BIT : SMS_PDU_GSM7;
        return SMS_PDU_OK;
    }
    /* Message-waiting groups. The alphabet is fixed by the group, not by a
     * bit: 1100 discard and 1101 store carry GSM 7-bit text (bits 1..0 say
     * what is waiting — voicemail, fax, email, other), and 1110 store carries
     * UCS2. 0xD0-0xDF is what carriers actually send for voicemail. */
    if ((dcs & 0xF0) == 0xC0 || (dcs & 0xF0) == 0xD0) {
        *out = SMS_PDU_GSM7;
        return SMS_PDU_OK;
    }
    if ((dcs & 0xF0) == 0xE0) {
        *out = SMS_PDU_UCS2;
        return SMS_PDU_OK;
    }
    return SMS_PDU_EDCS;                /* 0x80-0xBF is reserved */
}

/* ---- TP-DELIVER ------------------------------------------------------ */

int sms_pdu_decode_deliver(const char *hex, sms_deliver_t *out)
{
    if (!hex || !out) {
        return SMS_PDU_EARG;
    }
    memset(out, 0, sizeof *out);
    out->alphabet = SMS_PDU_GSM7;
    out->total = 1;
    out->seq = 1;

    uint8_t p[SMS_PDU_OCTET_MAX];
    int n = hex_to_octets(hex, p, sizeof p);
    if (n < 0) {
        return n;
    }

    /* SMSC: a length octet and that many octets (0 = the modem's default;
     * the value is not used — the SMSC is the network's business). */
    size_t i = 1 + (size_t)p[0];
    if (i + 1 > (size_t)n) {
        return SMS_PDU_ELEN;
    }
    uint8_t fo = p[i++];
    if ((fo & 0x03) != 0x00) {
        return SMS_PDU_ETYPE;
    }
    bool udhi = (fo & 0x40) != 0;

    int used = decode_address(p + i, (size_t)n - i, out->number, sizeof out->number);
    if (used < 0) {
        return used;
    }
    i += (size_t)used;

    if (i + 2 + 7 + 1 > (size_t)n) {     /* PID, DCS, SCTS, UDL */
        return SMS_PDU_ELEN;
    }
    i++;                                 /* TP-PID: not surfaced, no meaning
                                            the app acts on */
    out->dcs = p[i++];
    int rc = dcs_alphabet(out->dcs, &out->alphabet);
    if (rc != SMS_PDU_OK) {
        return rc;
    }
    out->ts_valid = decode_scts(p + i, &out->ts);
    i += 7;

    uint8_t udl = p[i++];
    size_t avail_ud = (size_t)n - i;
    const uint8_t *ud = p + i;

    int udh_octets = 0;
    if (udhi) {
        if (udl == 0 || avail_ud < 1) {
            return SMS_PDU_ELEN;
        }
        udh_octets = (int)ud[0] + 1;
        if ((size_t)udh_octets > avail_ud) {
            return SMS_PDU_ELEN;
        }
        out->udh = true;
        for (size_t ie = 1; ie + 1 < (size_t)udh_octets; ) {
            uint8_t iei = ud[ie];
            uint8_t iel = ud[ie + 1];
            if (ie + 2 + iel > (size_t)udh_octets) {
                return SMS_PDU_ELEN;
            }
            const uint8_t *v = ud + ie + 2;
            if (iei == 0x00 && iel == 3) {           /* 8-bit reference */
                out->ref   = v[0];
                out->total = v[1];
                out->seq   = v[2];
                out->concat = true;
            } else if (iei == 0x08 && iel == 4) {    /* 16-bit reference */
                out->ref   = v[1];
                out->total = v[2];
                out->seq   = v[3];
                out->concat = true;
            }
            ie += 2 + (size_t)iel;
        }
        if (out->concat && (out->total == 0 || out->seq == 0 || out->seq > out->total)) {
            return SMS_PDU_ELEN;
        }
    }

    if (out->alphabet == SMS_PDU_GSM7) {
        int skip_septets = ((udh_octets * 8) + 6) / 7;    /* ceil to septet */
        if ((int)udl < skip_septets) {
            return SMS_PDU_ELEN;
        }
        int text_septets = (int)udl - skip_septets;
        size_t needed = ((size_t)udl * 7 + 7) / 8;
        if (needed > avail_ud) {
            return SMS_PDU_ELEN;
        }
        gsm7_to_utf8(ud, avail_ud, skip_septets * 7, text_septets, out->text,
                     sizeof out->text, &out->text_len, &out->truncated);
        return SMS_PDU_OK;
    }

    /* UCS2 and 8-bit: TP-UDL counts octets, the UDH is a byte prefix. */
    if ((int)udl < udh_octets || (size_t)udl > avail_ud) {
        return SMS_PDU_ELEN;
    }
    const uint8_t *data = ud + udh_octets;
    size_t nbytes = (size_t)udl - (size_t)udh_octets;
    size_t w = 0;

    if (out->alphabet == SMS_PDU_8BIT) {
        for (size_t k = 0; k < nbytes; k++) {
            char tmp[4];
            int nb = utf8_encode(data[k], tmp);
            if (nb == 0 || w + (size_t)nb >= sizeof out->text) {
                out->truncated = true;
                break;
            }
            memcpy(out->text + w, tmp, (size_t)nb);
            w += (size_t)nb;
        }
    } else {
        if (nbytes % 2 != 0) {
            return SMS_PDU_EENCODING;
        }
        for (size_t k = 0; k < nbytes; k += 2) {
            uint32_t cp = ((uint32_t)data[k] << 8) | data[k + 1];
            if (cp >= 0xD800 && cp <= 0xDBFF) {           /* high surrogate */
                if (k + 4 > nbytes) {
                    return SMS_PDU_EENCODING;             /* pair cut off */
                }
                uint32_t lo = ((uint32_t)data[k + 2] << 8) | data[k + 3];
                if (lo < 0xDC00 || lo > 0xDFFF) {
                    return SMS_PDU_EENCODING;
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                k += 2;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                return SMS_PDU_EENCODING;                 /* lone low */
            }
            char tmp[4];
            int nb = utf8_encode(cp, tmp);
            if (nb == 0 || w + (size_t)nb >= sizeof out->text) {
                out->truncated = true;
                break;
            }
            memcpy(out->text + w, tmp, (size_t)nb);
            w += (size_t)nb;
        }
    }
    out->text[w] = '\0';
    out->text_len = (uint16_t)w;
    return SMS_PDU_OK;
}

/* ---- TP-STATUS-REPORT ------------------------------------------------ */

int sms_pdu_decode_report(const char *hex, sms_report_t *out)
{
    if (!hex || !out) {
        return SMS_PDU_EARG;
    }
    memset(out, 0, sizeof *out);

    uint8_t p[SMS_PDU_OCTET_MAX];
    int n = hex_to_octets(hex, p, sizeof p);
    if (n < 0) {
        return n;
    }
    size_t i = 1 + (size_t)p[0];
    if (i + 1 > (size_t)n) {
        return SMS_PDU_ELEN;
    }
    uint8_t fo = p[i++];
    if ((fo & 0x03) != 0x02) {
        return SMS_PDU_ETYPE;
    }
    if (i + 1 > (size_t)n) {
        return SMS_PDU_ELEN;
    }
    out->mr = p[i++];

    int used = decode_address(p + i, (size_t)n - i, out->number, sizeof out->number);
    if (used < 0) {
        return used;
    }
    i += (size_t)used;

    if (i + 7 + 7 + 1 > (size_t)n) {
        return SMS_PDU_ELEN;
    }
    out->ts_valid = decode_scts(p + i, &out->ts);
    i += 7;                              /* TP-SCTS  */
    i += 7;                              /* TP-DT: discharge time, unused */
    out->st = p[i];
    return SMS_PDU_OK;
}

/* ---- TP-SUBMIT (encode) ---------------------------------------------- */

/* Destination digits out of a human-typed number. Writes digits only (no
 * '+'), *intl for a leading '+' or "00". */
static int normalize_number(const char *in, char *digits, size_t cap, bool *intl)
{
    if (!in) {
        return SMS_PDU_EARG;
    }
    const char *s = in;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    *intl = false;
    if (*s == '+') {
        *intl = true;
        s++;
    } else if (s[0] == '0' && s[1] == '0') {
        *intl = true;
        s += 2;
    }
    size_t n = 0;
    for (; *s; s++) {
        char c = *s;
        if (c == ' ' || c == '\t' || c == '-' || c == '(' || c == ')' || c == '.') {
            continue;
        }
        if (c < '0' || c > '9') {
            return SMS_PDU_EARG;        /* v0 sends to digits only */
        }
        if (n + 1 >= cap) {
            return SMS_PDU_EARG;
        }
        digits[n++] = c;
    }
    digits[n] = '\0';
    if (n == 0) {
        return SMS_PDU_EARG;
    }
    return (int)n;
}

/* One pass over the text: is it GSM 7-bit at all, and how big is it either
 * way? `septets` is the GSM-7 cost (extension characters 2), `units` the
 * UCS2 cost in UTF-16 units. */
static int measure_text(const char *text, int *septets, int *units)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t len = strlen(text);
    size_t i = 0;
    int sept = 0;
    int un = 0;
    bool gsm7 = true;

    while (i < len) {
        uint32_t cp;
        int nb = utf8_decode(s + i, len - i, &cp);
        if (nb <= 0) {
            return SMS_PDU_EENCODING;
        }
        uint8_t tmp[2];
        int ns = gsm7_encode_cp(cp, tmp);
        if (ns == 0) {
            gsm7 = false;
        } else {
            sept += ns;
        }
        if (cp >= 0x10000) {
            un += 2;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            return SMS_PDU_EENCODING;
        } else {
            un += 1;
        }
        i += (size_t)nb;
    }
    *septets = gsm7 ? sept : -1;
    *units = un;
    return SMS_PDU_OK;
}

/* Pack up to `cap` septets of GSM-7 text into `ud` at `bit_base`. Returns the
 * bytes consumed from `text`; *used_septets gets what was written. The text
 * is guaranteed GSM-7 encodable by measure_text(). */
static size_t pack_gsm7(const char *text, int cap, uint8_t *ud, size_t ud_len,
                        int bit_base, int *used_septets)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t len = strlen(text);
    size_t i = 0;
    int used = 0;
    while (i < len) {
        uint32_t cp;
        int nb = utf8_decode(s + i, len - i, &cp);
        if (nb <= 0) {
            break;
        }
        uint8_t tmp[2];
        int ns = gsm7_encode_cp(cp, tmp);
        if (ns == 0 || used + ns > cap) {
            break;
        }
        if (((size_t)bit_base + (size_t)(used + ns) * 7 + 7) / 8 > ud_len) {
            break;
        }
        for (int k = 0; k < ns; k++) {
            put_septet(ud, ud_len, bit_base, used + k, tmp[k]);
        }
        used += ns;
        i += (size_t)nb;
    }
    *used_septets = used;
    return i;
}

/* The UCS2 twin: UTF-16BE units, never splitting a surrogate pair. */
static size_t pack_ucs2(const char *text, int cap, uint8_t *ud, size_t ud_len,
                        int *used_units)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t len = strlen(text);
    size_t i = 0;
    int used = 0;
    while (i < len) {
        uint32_t cp;
        int nb = utf8_decode(s + i, len - i, &cp);
        if (nb <= 0) {
            break;
        }
        int need = cp >= 0x10000 ? 2 : 1;
        if (used + need > cap || (size_t)(used + need) * 2 > ud_len) {
            break;
        }
        if (need == 2) {
            uint32_t v = cp - 0x10000;
            uint16_t hi = (uint16_t)(0xD800 + (v >> 10));
            uint16_t lo = (uint16_t)(0xDC00 + (v & 0x3FF));
            ud[used * 2]     = (uint8_t)(hi >> 8);
            ud[used * 2 + 1] = (uint8_t)(hi & 0xFF);
            ud[used * 2 + 2] = (uint8_t)(lo >> 8);
            ud[used * 2 + 3] = (uint8_t)(lo & 0xFF);
        } else {
            ud[used * 2]     = (uint8_t)(cp >> 8);
            ud[used * 2 + 1] = (uint8_t)(cp & 0xFF);
        }
        used += need;
        i += (size_t)nb;
    }
    *used_units = used;
    return i;
}

int sms_pdu_encode_submit(const char *number, const char *text_utf8,
                          uint8_t ref, uint8_t mr,
                          sms_pdu_part_t *parts, int max_parts)
{
    if (!number || !text_utf8 || !parts || max_parts < 1 || !*text_utf8) {
        return SMS_PDU_EARG;
    }
    if (max_parts > SMS_PDU_MAX_PARTS) {
        max_parts = SMS_PDU_MAX_PARTS;
    }

    char digits[SMS_PDU_NUMBER_LEN];
    bool intl = false;
    int ndigits = normalize_number(number, digits, sizeof digits, &intl);
    if (ndigits < 0) {
        return ndigits;
    }

    int septets = 0;
    int units = 0;
    int rc = measure_text(text_utf8, &septets, &units);
    if (rc != SMS_PDU_OK) {
        return rc;
    }
    bool gsm7 = septets > 0;

    int nparts;
    if (gsm7) {
        nparts = septets <= 160 ? 1 : (septets + 152) / 153;
    } else {
        nparts = units <= 70 ? 1 : (units + 66) / 67;
    }
    if (nparts > max_parts || nparts > 255) {
        return SMS_PDU_ETEXT;
    }

    size_t da_bytes = ((size_t)ndigits + 1) / 2;
    const char *p = text_utf8;

    for (int k = 0; k < nparts; k++) {
        uint8_t t[SMS_PDU_OCTET_MAX];
        memset(t, 0, sizeof t);
        size_t o = 0;
        bool concat = nparts > 1;

        t[o++] = 0x00;                       /* SMSC: the modem's default */
        uint8_t fo = 0x01 | 0x20;            /* submit + status report    */
        if (concat) {
            fo |= 0x40;                      /* TP-UDHI                   */
        }
        t[o++] = fo;
        t[o++] = mr;
        t[o++] = (uint8_t)ndigits;
        t[o++] = intl ? 0x91 : 0x81;
        for (size_t d = 0; d < da_bytes; d++) {
            uint8_t lo = (uint8_t)(digits[2 * d] - '0');
            uint8_t hi = 0x0F;
            if (2 * d + 1 < (size_t)ndigits) {
                hi = (uint8_t)(digits[2 * d + 1] - '0');
            }
            t[o++] = (uint8_t)((hi << 4) | lo);
        }
        t[o++] = 0x00;                       /* TP-PID                    */
        t[o++] = gsm7 ? 0x00 : 0x08;         /* TP-DCS: 7-bit / UCS2       */
        /* TP-VPF = 00: no validity period octets. */

        size_t udl_at = o++;
        size_t ud_at = o;
        uint8_t udh[6];
        int udh_len = 0;
        if (concat) {
            udh[0] = 5;                      /* UDHL: IEI + len + 3        */
            udh[1] = 0x00;                   /* concat, 8-bit reference    */
            udh[2] = 0x03;
            udh[3] = ref;
            udh[4] = (uint8_t)nparts;
            udh[5] = (uint8_t)(k + 1);
            udh_len = (int)sizeof udh;
            memcpy(t + ud_at, udh, sizeof udh);
        }

        int udl;
        if (gsm7) {
            int cap = concat ? 153 : 160;
            int skip = (udh_len * 8 + 6) / 7;          /* septets the UDH eats */
            int used = 0;
            size_t maybe = pack_gsm7(p, cap, t + ud_at, sizeof t - ud_at,
                                     skip * 7, &used);
            udl = skip + used;
            size_t ud_bytes = ((size_t)udl * 7 + 7) / 8;
            o = ud_at + ud_bytes;
            p += maybe;
        } else {
            int cap = concat ? 67 : 70;
            int used = 0;
            size_t maybe = pack_ucs2(p, cap, t + ud_at + udh_len,
                                     sizeof t - ud_at - (size_t)udh_len, &used);
            udl = udh_len + used * 2;
            o = ud_at + (size_t)udh_len + (size_t)used * 2;
            p += maybe;
        }

        /* TP-UD is capped at 140 octets (160 septets); the TPDU around it is
         * longer by its header. Once the UD fits, the 160-octet hex buffer
         * always does too (1 + 10 header + 140 = 151). */
        if (o > ud_at + 140) {
            return SMS_PDU_ETEXT;
        }
        t[udl_at] = (uint8_t)udl;

        hex_write(parts[k].pdu, t, o);
        parts[k].tpdu_len = (uint16_t)(o - 1);     /* the SMSC octet is not
                                                      part of the TPDU */
    }

    if (*p != '\0') {                              /* never truncate silently */
        return SMS_PDU_ETEXT;
    }
    return nparts;
}

/* ---- messages -------------------------------------------------------- */

const char *sms_pdu_strerror(int err)
{
    switch (err) {
    case SMS_PDU_OK:        return "ok";
    case SMS_PDU_EARG:      return "bad argument";
    case SMS_PDU_EHEX:      return "not a hex PDU";
    case SMS_PDU_ELEN:      return "truncated or inconsistent length";
    case SMS_PDU_ETYPE:     return "wrong PDU type";
    case SMS_PDU_EDCS:      return "unsupported data coding scheme";
    case SMS_PDU_ETEXT:     return "text does not fit the part cap";
    case SMS_PDU_EENCODING: return "undecodable text encoding";
    default:                return "unknown error";
    }
}
