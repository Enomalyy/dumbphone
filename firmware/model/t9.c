/*
 * t9.c — the T9 engine (issue #34 P1a).
 *
 * Nothing here knows about LVGL, pages or the panel. The dictionary is read
 * through model/t9_dict.h; the user overlay and the boost cache are the only
 * writable state. Ranking rules and their reasons live in model/t9.h.
 *
 * Query shape, per docs/t9-keyboard-design.md §2:
 *   1-3 digits  -> the prefix table: the top candidates for that many presses
 *                  are already chosen by the builder, so no scan happens;
 *   4+ digits   -> the 4-digit LUT jumps to the bucket, a binary search
 *                  narrows it for 5+ digits, then a short linear scan collects
 *                  exact-length matches and prefix completions together.
 * The busiest 4-digit bucket is ~150-250 entries (~1.6 KB), which is tens of
 * microseconds from flash cache.
 */
#include "model/t9.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCAN_CAP 64

/* Latin keypad: abc=2 … wxyz=9. */
static int latin_digit(unsigned char c)
{
    static const char map[] = "22233344455566677778889999";
    if (c >= 'a' && c <= 'z') {
        return map[c - 'a'] - '0';
    }
    if (c >= 'A' && c <= 'Z') {
        return map[c - 'A'] - '0';
    }
    return -1;
}

/* Hebrew keypad (issue #34's Hebrew comment): 22 letters over the same eight
 * keys, alphabetical groups of three, finals folded onto the base letter —
 *   2 אבג · 3 דהו · 4 זחט · 5 יכלך · 6 מנסם · 7 עפצף · 8 קרשץ · 9 ת
 * Indexed by U+05D0..U+05EA (alef..tav), the five finals included. */
static int hebrew_digit(uint32_t cp)
{
    static const unsigned char map[27] = {
        2, 2, 2,   /* א ב ג */
        3, 3, 3,   /* ד ה ו */
        4, 4, 4,   /* ז ח ט */
        5, 5, 5, 5,/* י ך כ ל */
        6, 6, 6, 6, 6, /* ם מ ן נ ס */
        7, 7, 7, 7, 7, /* ע ף פ ץ צ */
        8, 8, 8,   /* ק ר ש */
        9,         /* ת */
    };
    if (cp < 0x05D0 || cp > 0x05EA) {
        return -1;
    }
    return map[cp - 0x05D0];
}

/* Decode one UTF-8 scalar. Returns bytes consumed (>=1), or 0 at the end,
 * -1 on a malformed sequence. */
static int utf8_next(const unsigned char *s, size_t avail, uint32_t *cp)
{
    if (avail == 0) {
        return 0;
    }
    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    }
    if ((s[0] & 0xE0) == 0xC0 && avail >= 2 && (s[1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        return 2;
    }
    if ((s[0] & 0xF0) == 0xE0 && avail >= 3 &&
        (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x0F) << 12) |
              ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && avail >= 4 &&
        (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
              ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        return 4;
    }
    return -1;
}

void t9_reset(t9_t *t9)
{
    if (!t9) {
        return;
    }
    memset(t9, 0, sizeof *t9);
    t9->lang = T9_LANG_LATIN;
}

void t9_set_language(t9_t *t9, t9_lang_t lang)
{
    if (t9 && (lang == T9_LANG_LATIN || lang == T9_LANG_HEBREW)) {
        t9->lang = lang;
    }
}

t9_lang_t t9_language(const t9_t *t9)
{
    return t9 ? t9->lang : T9_LANG_LATIN;
}

bool t9_key_from_word(const t9_t *t9, const char *word, char *out, size_t out_len)
{
    if (!t9 || !word || !out || out_len == 0) {
        return false;
    }
    const unsigned char *s = (const unsigned char *)word;
    size_t n = 0;
    int letters = 0;
    while (*s) {
        uint32_t cp = 0;
        int k = utf8_next(s, strlen((const char *)s), &cp);
        if (k <= 0) {
            return false;
        }
        s += k;
        if (cp == '\'' || cp == 0x2019 || cp == ' ' || cp == '-') {
            continue;                  /* not part of the key */
        }
        int d = t9->lang == T9_LANG_HEBREW ? hebrew_digit(cp) : latin_digit((unsigned char)cp);
        if (d < 0 || letters >= T9_DICT_KEY_MAX) {
            return false;
        }
        if ((size_t)letters + 1 >= out_len) {
            return false;
        }
        out[n++] = (char)('0' + d);
        letters++;
    }
    if (n == 0) {
        return false;
    }
    out[n] = '\0';
    return true;
}

/* ---- candidate helpers ---------------------------------------------- */

static int cand_cmp(const void *pa, const void *pb)
{
    const t9_cand_t *a = (const t9_cand_t *)pa;
    const t9_cand_t *b = (const t9_cand_t *)pb;
    int ae = (a->flags & T9_CAND_EXACT) != 0;
    int be = (b->flags & T9_CAND_EXACT) != 0;
    if (ae != be) {
        return ae ? -1 : 1;              /* Slot 1 lock: exact match first */
    }
    if (a->score != b->score) {
        return a->score < b->score ? -1 : 1;
    }
    if (a->entry != b->entry) {
        return a->entry < b->entry ? -1 : 1;
    }
    return strcmp(a->word, b->word);
}

/* Keep the best SCAN_CAP candidates: when the buffer is full, the worst is
 * replaced only if the newcomer ranks better. Buckets are small enough that
 * this never loses a winner. */
static void cand_add(t9_cand_t *buf, int *n, const t9_cand_t *c)
{
    if (*n < SCAN_CAP) {
        buf[(*n)++] = *c;
        return;
    }
    int worst = 0;
    for (int i = 1; i < *n; i++) {
        if (cand_cmp(&buf[i], &buf[worst]) > 0) {
            worst = i;
        }
    }
    if (cand_cmp(c, &buf[worst]) < 0) {
        buf[worst] = *c;
    }
}

static int boost_of(const t9_t *t9, const char *word)
{
    for (int i = 0; i < t9->boost_n; i++) {
        if (strcmp(t9->boost[i].word, word) == 0) {
            return t9->boost[i].boosts;
        }
    }
    return 0;
}

/* ---- dictionary scan ------------------------------------------------ */

static int cont_digit(uint32_t cont, int j)
{
    return (int)((cont >> (24 - 3 * j - 3)) & 7);
}

/* Lexicographic compare of an entry's key against the query, starting after
 * the fourth digit. Keylen < 4 cannot carry a 4-digit query and sorts after
 * every real entry in the bucket (they only appear between buckets). */
static int cmp_entry_query(uint32_t cont, int keylen, const char *digits, int len)
{
    if (keylen < 4) {
        return 1;
    }
    int ne = keylen - 4;
    int nq = len - 4;
    int n = ne < nq ? ne : nq;
    for (int j = 0; j < n; j++) {
        int a = cont_digit(cont, j);
        int b = t9_dict_digit_value(digits[4 + j]);
        if (a != b) {
            return a < b ? -1 : 1;
        }
    }
    if (ne < nq) {
        return -1;
    }
    return ne > nq ? 1 : 0;
}

static bool cont_matches(uint32_t cont, int keylen, const char *digits, int len)
{
    if (keylen < len) {
        return false;
    }
    for (int j = 0; j < len - 4; j++) {
        if (cont_digit(cont, j) != t9_dict_digit_value(digits[4 + j])) {
            return false;
        }
    }
    return true;
}

static bool cand_from_entry(const t9_dict_t *d, uint32_t idx, int len,
                            t9_cand_t *c)
{
    t9_entry_t e;
    if (t9_dict_entry(d, idx, &e) != 0 || e.keylen < len ||
        e.keylen > T9_DICT_KEY_MAX) {
        return false;
    }
    int wl = t9_dict_word(d, e.pool_off, c->word, sizeof c->word);
    if (wl < 0) {
        return false;
    }
    c->keylen = e.keylen;
    c->entry = (int32_t)idx;
    c->flags = (e.keylen == (uint8_t)len) ? T9_CAND_EXACT : 0;
    c->score = e.rank;
    return true;
}

static void scan_dictionary(const t9_dict_t *d, const char *digits, int len,
                            t9_cand_t *buf, int *n)
{
    if (!d || d->status != T9_DICT_OK) {
        return;
    }
    t9_cand_t c;

    if (len <= 3) {
        uint32_t code = t9_dict_code(digits, len);
        for (int slot = 0; slot < T9_DICT_PREFIX_TOP; slot++) {
            int idx = t9_dict_prefix(d, len, code, slot);
            if (idx < 0) {
                break;
            }
            if (cand_from_entry(d, (uint32_t)idx, len, &c)) {
                cand_add(buf, n, &c);
            }
        }
        return;
    }

    uint32_t code = t9_dict_code(digits, 4);
    uint32_t lo = t9_dict_lut(d, code);
    uint32_t hi = code + 1 < T9_DICT_LUT_N ? t9_dict_lut(d, code + 1) : d->word_count;
    if (lo > d->word_count) {
        lo = d->word_count;
    }
    if (hi > d->word_count) {
        hi = d->word_count;
    }

    /* 5+ digits: binary search the bucket. 4 digits: the bucket is the answer. */
    if (len > 4) {
        uint32_t a = lo, b = hi;
        while (a < b) {
            uint32_t mid = a + (b - a) / 2;
            t9_entry_t e;
            if (t9_dict_entry(d, mid, &e) != 0) {
                break;
            }
            if (cmp_entry_query(e.digits, e.keylen, digits, len) < 0) {
                a = mid + 1;
            } else {
                b = mid;
            }
        }
        lo = a;
    } else {
        /* The LUT start can point at the bucket's first entry; a shorter key
         * that sorts before it is not in the bucket. */
        while (lo < hi) {
            t9_entry_t e;
            if (t9_dict_entry(d, lo, &e) != 0 || e.keylen < 4) {
                lo++;
            } else {
                break;
            }
        }
    }

    for (uint32_t i = lo; i < hi; i++) {
        t9_entry_t e;
        if (t9_dict_entry(d, i, &e) != 0) {
            break;
        }
        if (e.keylen < 4) {
            break;                    /* interloper between buckets */
        }
        if (!cont_matches(e.digits, e.keylen, digits, len)) {
            break;                    /* sorted: nothing further can match */
        }
        if (cand_from_entry(d, i, len, &c)) {
            cand_add(buf, n, &c);
        }
    }
}

/* ---- query ---------------------------------------------------------- */

int t9_candidates(t9_t *t9, const t9_dict_t *dict, const char *digits,
                  t9_cand_t *out, int max)
{
    if (!t9 || !digits || !out || max <= 0) {
        return 0;
    }
    size_t len = strlen(digits);
    if (len == 0 || len > T9_QUERY_MAX) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (t9_dict_digit_value(digits[i]) < 0) {
            return 0;
        }
    }

    t9_cand_t buf[SCAN_CAP];
    int n = 0;
    scan_dictionary(dict, digits, (int)len, buf, &n);

    /* User words whose key extends (or matches) the typed digits. */
    for (int i = 0; i < t9->user_n; i++) {
        const t9_user_word_t *u = &t9->user[i];
        if (u->keylen < len || strncmp(u->key, digits, len) != 0) {
            continue;
        }
        t9_cand_t c;
        memset(&c, 0, sizeof c);
        snprintf(c.word, sizeof c.word, "%s", u->word);
        c.keylen = u->keylen;
        c.entry = -1;
        c.flags = T9_CAND_USER |
                  (u->keylen == (uint8_t)len ? T9_CAND_EXACT : 0);
        c.score = (int16_t)(-400 - (int)(u->uses < 99 ? u->uses : 99));
        cand_add(buf, &n, &c);
    }

    /* The user's accepted words move up within their group. */
    for (int i = 0; i < n; i++) {
        int b = boost_of(t9, buf[i].word);
        if (b > 0) {
            int s = (int)buf[i].score - 12 * b;
            if (s < -1000) {
                s = -1000;
            }
            buf[i].score = (int16_t)s;
            buf[i].flags |= T9_CAND_BOOST;
        }
    }

    qsort(buf, (size_t)n, sizeof buf[0], cand_cmp);

    /* Merge duplicates (a learned word is usually also a stock word). */
    int m = 0;
    for (int i = 0; i < n; i++) {
        int j = 0;
        for (; j < m; j++) {
            if (strcmp(buf[j].word, buf[i].word) == 0) {
                break;
            }
        }
        if (j < m) {
            buf[j].flags |= (uint8_t)(buf[i].flags & (T9_CAND_USER | T9_CAND_BOOST));
            if (buf[i].score < buf[j].score) {
                buf[j].score = buf[i].score;
            }
        } else {
            buf[m++] = buf[i];
        }
    }
    /* A merge can change a score; restore the order. */
    qsort(buf, (size_t)m, sizeof buf[0], cand_cmp);

    int out_n = m < max ? m : max;
    memcpy(out, buf, sizeof buf[0] * (size_t)out_n);
    return out_n;
}

/* ---- overlay -------------------------------------------------------- */

static int str_ieq_ascii(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb) {
            return 0;
        }
    }
    return *a == 0 && *b == 0;
}

int t9_learn(t9_t *t9, const char *word)
{
    if (!t9 || !word) {
        return -1;
    }
    char key[T9_DICT_KEY_MAX + 1];
    if (!t9_key_from_word(t9, word, key, sizeof key)) {
        return -1;
    }
    size_t wl = strlen(word);
    if (wl >= T9_CAND_WORD) {
        return -1;
    }
    for (int i = 0; i < t9->user_n; i++) {
        if (str_ieq_ascii(t9->user[i].word, word)) {
            if (t9->user[i].uses < 0xFFFF) {
                t9->user[i].uses++;
            }
            t9->user[i].seq = ++t9->seq;
            return 0;
        }
    }
    int slot = t9->user_n;
    if (slot >= T9_USER_CAP) {
        /* Full: evict the least-used, oldest word. */
        slot = 0;
        for (int i = 1; i < t9->user_n; i++) {
            if (t9->user[i].uses < t9->user[slot].uses ||
                (t9->user[i].uses == t9->user[slot].uses &&
                 t9->user[i].seq < t9->user[slot].seq)) {
                slot = i;
            }
        }
    } else {
        t9->user_n++;
    }
    t9_user_word_t *u = &t9->user[slot];
    memset(u, 0, sizeof *u);
    memcpy(u->word, word, wl + 1);
    memcpy(u->key, key, strlen(key) + 1);
    u->keylen = (uint8_t)strlen(key);
    u->uses = 1;
    u->seq = ++t9->seq;
    return 0;
}

static void boost_remove(t9_t *t9, const char *word)
{
    for (int i = 0; i < t9->boost_n; i++) {
        if (str_ieq_ascii(t9->boost[i].word, word)) {
            t9->boost[i] = t9->boost[t9->boost_n - 1];
            t9->boost_n--;
            return;
        }
    }
}

int t9_forget(t9_t *t9, const char *word)
{
    if (!t9 || !word) {
        return -1;
    }
    int removed = -1;
    for (int i = 0; i < t9->user_n; i++) {
        if (str_ieq_ascii(t9->user[i].word, word)) {
            t9->user[i] = t9->user[t9->user_n - 1];
            t9->user_n--;
            removed = 0;
            break;
        }
    }
    boost_remove(t9, word);
    return removed;
}

int t9_accept(t9_t *t9, const char *word)
{
    if (!t9 || !word || word[0] == 0 || strlen(word) >= T9_CAND_WORD) {
        return -1;
    }
    for (int i = 0; i < t9->boost_n; i++) {
        if (str_ieq_ascii(t9->boost[i].word, word)) {
            if (t9->boost[i].boosts < 0xFFFF) {
                t9->boost[i].boosts++;
            }
            t9->boost[i].seq = ++t9->seq;
            return 0;
        }
    }
    int slot = t9->boost_n;
    if (slot >= T9_BOOST_CAP) {
        slot = 0;
        for (int i = 1; i < t9->boost_n; i++) {
            if (t9->boost[i].boosts < t9->boost[slot].boosts ||
                (t9->boost[i].boosts == t9->boost[slot].boosts &&
                 t9->boost[i].seq < t9->boost[slot].seq)) {
                slot = i;
            }
        }
    } else {
        t9->boost_n++;
    }
    memset(&t9->boost[slot], 0, sizeof t9->boost[slot]);
    snprintf(t9->boost[slot].word, sizeof t9->boost[slot].word, "%s", word);
    t9->boost[slot].boosts = 1;
    t9->boost[slot].seq = ++t9->seq;
    return 0;
}

int t9_user_count(const t9_t *t9)
{
    return t9 ? t9->user_n : 0;
}

int t9_boost_count(const t9_t *t9)
{
    return t9 ? t9->boost_n : 0;
}

int t9_export(const t9_t *t9, char *buf, size_t buf_len)
{
    if (!t9 || !buf || buf_len == 0) {
        return -1;
    }
    size_t n = 0;
    for (int i = 0; i < t9->user_n; i++) {
        int w = snprintf(buf + n, buf_len - n, "t9u %s %u\n",
                         t9->user[i].word, (unsigned)t9->user[i].uses);
        if (w < 0 || (size_t)w >= buf_len - n) {
            return -1;
        }
        n += (size_t)w;
    }
    for (int i = 0; i < t9->boost_n; i++) {
        int w = snprintf(buf + n, buf_len - n, "t9b %s %u\n",
                         t9->boost[i].word, (unsigned)t9->boost[i].boosts);
        if (w < 0 || (size_t)w >= buf_len - n) {
            return -1;
        }
        n += (size_t)w;
    }
    return (int)n;
}

int t9_import(t9_t *t9, const char *buf)
{
    if (!t9 || !buf) {
        return -1;
    }
    t9->user_n = 0;
    t9->boost_n = 0;
    t9->seq = 0;
    int accepted = 0;
    const char *p = buf;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t linelen = eol ? (size_t)(eol - p) : strlen(p);
        char line[128];
        if (linelen >= sizeof line) {
            p = eol ? eol + 1 : p + linelen;
            continue;
        }
        memcpy(line, p, linelen);
        line[linelen] = '\0';
        p = eol ? eol + 1 : p + linelen;

        char tag[8], word[T9_CAND_WORD];
        unsigned count = 0;
        if (sscanf(line, "%7s %39s %u", tag, word, &count) == 3) {
            if (strcmp(tag, "t9u") == 0) {
                if (t9_learn(t9, word) == 0) {
                    /* learn() counts one use; restore the stored count. */
                    for (int i = 0; i < t9->user_n; i++) {
                        if (str_ieq_ascii(t9->user[i].word, word)) {
                            t9->user[i].uses =
                                (uint16_t)(count > 0xFFFF ? 0xFFFF : count);
                            break;
                        }
                    }
                    accepted++;
                }
            } else if (strcmp(tag, "t9b") == 0) {
                if (t9_accept(t9, word) == 0) {
                    for (int i = 0; i < t9->boost_n; i++) {
                        if (strcmp(t9->boost[i].word, word) == 0) {
                            t9->boost[i].boosts =
                                (uint16_t)(count > 0xFFFF ? 0xFFFF : count);
                        }
                    }
                    accepted++;
                }
            }
        }
    }
    return accepted;
}
