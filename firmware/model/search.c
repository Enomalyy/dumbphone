/*
 * search.c — the folded substring matcher behind every search box.
 *
 * See search.h. Both strings are folded into file-static buffers: there is
 * no allocation (the UI task's stack is small, and a name search may run on
 * every keystroke). The folded form is still UTF-8, so a plain bytewise
 * strstr is correct — a continuation byte (0x80..0xBF) never equals a lead
 * byte or an ASCII character, so a match can never start mid-codepoint.
 */

#include "model/search.h"

#include <string.h>

/* Room for the longest data string we search plus its folded form. Chat
 * names are capped at 64 bytes (UI_CHAT_NAME_LEN); the query is the field's
 * committed text plus one word. 320 covers both, folded, with slack. */
#define SEARCH_BUF 320

static char g_fold_text[SEARCH_BUF];
static char g_fold_query[SEARCH_BUF];

/* Fold one string: ASCII lower-cased, Hebrew final forms normalised. A
 * sequence that would overflow is truncated rather than split. */
static void fold(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s;

    for (; *p; p++) {
        unsigned char c = *p;
        if (c == 0xD7 && p[1]) {            /* the Hebrew block's lead byte */
            unsigned char q = p[1];
            switch (q) {
            case 0x9A: q = 0x9B; break;     /* final kaf   -> kaf    */
            case 0x9D: q = 0x9E; break;     /* final mem   -> mem    */
            case 0x9F: q = 0xA0; break;     /* final nun   -> nun    */
            case 0xA3: q = 0xA4; break;     /* final pe    -> pe     */
            case 0xA5: q = 0xA6; break;     /* final tsadi -> tsadi  */
            default: break;
            }
            if (n + 2 >= cap) {
                break;
            }
            out[n++] = (char)0xD7;
            out[n++] = (char)q;
            p++;                            /* the second byte is consumed */
            continue;
        }
        if (n + 1 >= cap) {
            break;
        }
        out[n++] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : (char)c;
    }
    out[n] = '\0';
}

bool model_search_match(const char *text, const char *query)
{
    if (!query || !query[0]) {
        return true;                        /* no filter */
    }
    if (!text) {
        return false;
    }

    fold(g_fold_query, sizeof g_fold_query, query);
    fold(g_fold_text, sizeof g_fold_text, text);

    /* Spaces around the query are not part of what the user is looking for;
     * the field's auto-space puts one there after every committed word. */
    char *q = g_fold_query;
    while (*q == ' ') {
        q++;
    }
    size_t qn = strlen(q);
    while (qn > 0 && q[qn - 1] == ' ') {
        q[--qn] = '\0';
    }
    if (qn == 0) {
        return true;
    }
    return strstr(g_fold_text, q) != NULL;
}
