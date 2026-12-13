/*
 * chat_groups.c — the device's chat groups and the strip built from them
 * (stage 4a, model/chat_groups.h has the contract).
 *
 * Pure data plus the one small text store: no LVGL, no ui/, no network. The
 * UI reads the table through model_groups_strip() and never keeps a copy.
 */
#include "model/chat_groups.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal/hal_mem.h"     /* DP_BIG_BSS: the tables live in PSRAM on the chip */
#include "hal/hal_storage.h"

#define GROUPS_FILE  MODEL_GROUPS_STORE_FILE
/* "2" writes assignments as `assign=<mask>:<key>` with mask bits 0..5 =
 * groups 0..5. "1" (the single-group format) is still accepted on load. */
#define GROUPS_VER   "2"

/* The chat-key column is a chat id's full width (UI_CHAT_ID_LEN), because a
 * live-store chat is assigned by id. */
#define KEY_LEN      UI_CHAT_ID_LEN
/* 6 named groups -> 6-bit membership mask (bits 0..5 = groups 0..5). */
#define MASK_BITS    6
#define MASK_MAX     ((1u << MASK_BITS) - 1u)

static char    g_names[MODEL_GROUPS_MAX][MODEL_GROUP_NAME_LEN + 1];
static int     g_count;

/* F5a: ASSIGN_MAX followed UI_CHAT_MAX from 32 to 576 — these tables are
 * now ~38 KB and must live in PSRAM (budget-check: internal SRAM limit
 * 143,360 B; the directory alone is 147 KB). */
static DP_BIG_BSS char g_key[MODEL_GROUPS_ASSIGN_MAX][KEY_LEN + 1];
/* The row's membership mask: bit N set = the chat is a member of group N.
 * A live row always has a non-zero mask (a cleared row is removed, so a
 * present row means "at least one group"). */
static DP_BIG_BSS uint8_t g_assign_mask[MODEL_GROUPS_ASSIGN_MAX];
static int     g_assign_n;

/* Byte length of the UTF-8 sequence starting at s (an invalid lead byte is
 * treated as one byte so nothing is ever cut mid-sequence). */
static int utf8_char_len(const unsigned char *s)
{
    unsigned char b = s[0];
    if (b < 0x80) {
        return 1;
    }
    if (b < 0xE0) {
        return 2;
    }
    if (b < 0xF0) {
        return 3;
    }
    return 4;
}

/* Copy a whole UTF-8 string into `cap` bytes, dropping (not splitting) the
 * sequence that would not fit. */
static void clamp_utf8(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    if (in) {
        const unsigned char *src = (const unsigned char *)in;
        size_t len = strlen(in);
        size_t i = 0;
        while (i < len) {
            int l = utf8_char_len(src + i);
            if ((size_t)i + (size_t)l > len || n + (size_t)l > cap) {
                break;
            }
            memcpy(out + n, src + i, (size_t)l);
            n += (size_t)l;
            i += (size_t)l;
        }
    }
    out[n] = '\0';
}

/* The key a chat is stored under: its id when it has one, else its name.
 * False when the chat has neither. */
static bool chat_key(const char *id, const char *name, char *out, size_t cap)
{
    const char *src = (id && id[0]) ? id : (name && name[0] ? name : NULL);
    if (!src) {
        return false;
    }
    snprintf(out, cap, "%s", src);
    return true;
}

/* ------------------------------------------------------------------ */
/* The group table                                                     */
/* ------------------------------------------------------------------ */

void model_groups_reset(void)
{
    memset(g_names, 0, sizeof g_names);
    memset(g_key, 0, sizeof g_key);
    for (int i = 0; i < MODEL_GROUPS_ASSIGN_MAX; i++) {
        g_assign_mask[i] = 0;
    }
    g_count = 0;
    g_assign_n = 0;
}

int model_groups_count(void)
{
    return g_count;
}

const char *model_group_name(int g)
{
    return (g >= 0 && g < g_count) ? g_names[g] : "";
}

int model_groups_add(const char *name)
{
    if (!name || !name[0] || g_count >= MODEL_GROUPS_MAX) {
        return -1;
    }
    char buf[MODEL_GROUP_NAME_LEN + 1];
    clamp_utf8(name, buf, MODEL_GROUP_NAME_LEN);
    if (!buf[0]) {
        return -1;
    }
    for (int i = 0; i < g_count; i++) {
        if (strcmp(g_names[i], buf) == 0) {
            return i;   /* idempotent: a source may repeat a group name */
        }
    }
    int g = g_count++;
    snprintf(g_names[g], sizeof g_names[g], "%s", buf);
    return g;
}

/* ------------------------------------------------------------------ */
/* Assignments                                                         */
/* ------------------------------------------------------------------ */

/* Find the row for `key` (a chat identity); -1 when none. */
static int find_row(const char *key)
{
    for (int i = 0; i < g_assign_n; i++) {
        if (strcmp(g_key[i], key) == 0) {
            return i;
        }
    }
    return -1;
}

/* Drop row `i`, keeping the table compact. */
static void drop_row(int i)
{
    g_key[i][0] = '\0';
    g_assign_mask[i] = 0;
    for (int j = i; j + 1 < g_assign_n; j++) {
        memcpy(g_key[j], g_key[j + 1], sizeof g_key[j]);
        g_assign_mask[j] = g_assign_mask[j + 1];
    }
    g_assign_n--;
    g_key[g_assign_n][0] = '\0';
    g_assign_mask[g_assign_n] = 0;
}

/* The lowest-indexed group whose bit is set (the single-group view). */
static int lowest_set_bit(uint8_t mask)
{
    for (int g = 0; g < MASK_BITS; g++) {
        if (mask & (1u << g)) {
            return g;
        }
    }
    return -1;
}

int model_group_of(const char *id, const char *name)
{
    if (id && id[0]) {
        int i = find_row(id);
        if (i >= 0 && g_assign_mask[i] != 0) {
            return lowest_set_bit(g_assign_mask[i]);
        }
    }
    if (name && name[0]) {
        int i = find_row(name);
        if (i >= 0 && g_assign_mask[i] != 0) {
            return lowest_set_bit(g_assign_mask[i]);
        }
    }
    return -1;
}

bool model_group_assign(const char *id, const char *name, int g)
{
    char key[KEY_LEN + 1];
    if (!chat_key(id, name, key, sizeof key)) {
        return false;
    }
    if (g >= g_count) {
        return false;
    }

    int i = find_row(key);
    if (i >= 0) {
        if (g < 0) {
            drop_row(i);
            return true;
        }
        /* Assigning REPLACES the mask with a single bit — the stage 4a
         * contract; use model_group_set_mask for multi-membership. */
        g_assign_mask[i] = (uint8_t)(1u << g);
        return true;
    }
    if (g < 0) {
        return true;   /* clearing an assignment that was never made */
    }
    if (g_assign_n >= MODEL_GROUPS_ASSIGN_MAX) {
        return false;
    }
    i = g_assign_n++;
    snprintf(g_key[i], sizeof g_key[i], "%s", key);
    g_assign_mask[i] = (uint8_t)(1u << g);
    return true;
}

int model_group_set_mask(const char *chat_id, uint8_t mask)
{
    if (!chat_id || !chat_id[0]) {
        return -1;
    }
    mask = (uint8_t)(mask & MASK_MAX);

    int i = find_row(chat_id);
    if (i >= 0) {
        if (mask == 0) {
            drop_row(i);
            return 0;
        }
        g_assign_mask[i] = mask;
        return 0;
    }
    if (mask == 0) {
        return 0;   /* clearing an assignment that was never made */
    }
    if (g_assign_n >= MODEL_GROUPS_ASSIGN_MAX) {
        return -1;
    }
    i = g_assign_n++;
    snprintf(g_key[i], sizeof g_key[i], "%s", chat_id);
    g_assign_mask[i] = mask;
    return 0;
}

uint8_t model_group_mask(const char *chat_id)
{
    if (!chat_id || !chat_id[0]) {
        return 0;
    }
    int i = find_row(chat_id);
    return i >= 0 ? g_assign_mask[i] : 0;
}

void model_groups_seed_names(const char **names, int n)
{
    memset(g_names, 0, sizeof g_names);
    if (names) {
        int cap = n < 0 ? 0 : (n > MODEL_GROUPS_MAX ? MODEL_GROUPS_MAX : n);
        for (int i = 0; i < cap; i++) {
            if (names[i] && names[i][0]) {
                clamp_utf8(names[i], g_names[i], MODEL_GROUP_NAME_LEN);
            }
        }
    }
    /* g_count is the number of SLOTS written, not the non-empty count: an
     * empty name at index i keeps index i (the server's mask indices stay
     * aligned) and the strip simply renders a nameless cell. */
    g_count = n < 0 ? 0 : (n > MODEL_GROUPS_MAX ? MODEL_GROUPS_MAX : n);
}

int model_group_of_chat(const ui_chat_list_t *list, int idx)
{
    if (!list || idx < 0 || idx >= list->count) {
        return -1;
    }
    /* F5a: the row's stable uid names a directory chat; a synthesized
     * (JSON) uid answers "" and the name is the key, as before. */
    const char *id = model_chat_id(list->chats[idx].uid);
    return model_group_of(id, list->chats[idx].name);
}

/* ------------------------------------------------------------------ */
/* The strip                                                           */
/* ------------------------------------------------------------------ */

bool model_strip_cell_has(const model_strip_cell_t *cell, int group_of_chat)
{
    if (!cell) {
        return true;
    }
    switch (cell->kind) {
    case MODEL_STRIP_CATCHALL:
        /* The landing cell: every chat, so the page never hides one. */
        return true;
    case MODEL_STRIP_GROUP:
        return group_of_chat == (int)cell->group;
    case MODEL_STRIP_ARCHIVED:
    default:
        /* The snapshot carries no per-chat archived flag — the archived
         * count is the model's only truth, and its rows come from the
         * ARCHIVED summary slice. */
        return false;
    }
}

int model_groups_strip(const ui_chat_list_t *list,
                       model_strip_cell_t *cells, int max)
{
    if (!cells || max <= 0) {
        return 0;
    }

    int n = 0;
    /* The catch-all first: it is where the page lands, and it holds the whole
     * list. Named groups are filters over the same list, so a chat that is in
     * a group is still in "All". */
    cells[n].name = "All";
    cells[n].kind = MODEL_STRIP_CATCHALL;
    cells[n].group = 0;
    cells[n].count = list ? list->count : 0;
    cells[n].unread = list ? model_chats_unread_total(list) : 0;
    n++;

    const int base = n;
    for (int g = 0; g < g_count && n < max; g++) {
        cells[n].name = g_names[g];
        cells[n].kind = MODEL_STRIP_GROUP;
        cells[n].group = (uint8_t)g;
        cells[n].count = 0;
        cells[n].unread = 0;
        n++;
    }
    const int named = n - base;

    if (list) {
        for (int i = 0; i < list->count; i++) {
            int g = model_group_of_chat(list, i);
            if (g >= 0 && g < named) {
                cells[base + g].count++;
                cells[base + g].unread += list->chats[i].unread;
            }
        }
    }

    if (list && list->archived_count > 0 && n < max) {
        cells[n].name = "Archived";
        cells[n].kind = MODEL_STRIP_ARCHIVED;
        cells[n].group = 0;
        cells[n].count = list->archived_count;
        cells[n].unread = 0;
        n++;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Persistence                                                         */
/* ------------------------------------------------------------------ */

/* Worst case, exactly: version 2 + groups 6*(6+24+1) + assignments
 * 32*(7+3+1+64+1). Rounded up; the store is a handful of short lines. */
#define GROUPS_BUF 3200
static DP_BIG_BSS char g_io_buf[GROUPS_BUF];

static int append(char *buf, size_t cap, int off, const char *fmt, ...)
{
    if (off < 0 || (size_t)off >= cap) {
        return off;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, cap - (size_t)off, fmt, ap);
    va_end(ap);
    if (n > 0) {
        off += n;
        if ((size_t)off >= cap) {
            off = (int)cap - 1;
        }
    }
    return off;
}

int model_groups_save(void)
{
    int off = 0;
    off = append(g_io_buf, sizeof g_io_buf, off, "%s\n", GROUPS_VER);
    /* Every slot carries its index, so a nameless (empty) slot keeps its
     * position — the server's mask bit N means slot N, not the Nth name. */
    for (int g = 0; g < g_count; g++) {
        off = append(g_io_buf, sizeof g_io_buf, off, "group=%d:%s\n",
                     g, g_names[g]);
    }
    for (int i = 0; i < g_assign_n; i++) {
        off = append(g_io_buf, sizeof g_io_buf, off, "assign=%d:%s\n",
                     (int)g_assign_mask[i], g_key[i]);
    }
    return hal_storage_write_file(HAL_STORAGE_USER, GROUPS_FILE, g_io_buf,
                                  (size_t)off);
}

int model_groups_load(void)
{
    model_groups_reset();

    size_t len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, GROUPS_FILE, g_io_buf,
                              sizeof g_io_buf - 1, &len) != 0) {
        return 0;   /* nothing stored: an empty table is the honest default */
    }
    if (len >= sizeof g_io_buf - 1) {
        model_groups_reset();   /* truncated read: treat it as absent */
        return 0;
    }
    g_io_buf[len] = '\0';

    /* Split in place into NUL-terminated records, then read them in two
     * passes: an assignment names its group by index, so the groups must
     * exist first however the lines are ordered. Only "1" (the original
     * single-group format) and "2" (the 6-bit mask format) are accepted;
     * anything else voids the file. */
    for (size_t i = 0; i < len; i++) {
        if (g_io_buf[i] == '\n') {
            g_io_buf[i] = '\0';
        }
    }
    char *const end = g_io_buf + len;

    /* First pass: recognize the version and restore the names (in the
     * version's own format). Assignments come after the groups so the names
     * exist however the lines are ordered. */
    int version = 0;   /* 0 = unknown/void */
    int n_names_loaded = 0;
    for (char *rec = g_io_buf; rec < end; rec += strlen(rec) + 1) {
        if (version == 0) {
            if (strcmp(rec, "1") == 0) {
                version = 1;
            } else if (strcmp(rec, "2") == 0) {
                version = 2;
            }
            continue;   /* only the version line is read here */
        }
        if (strncmp(rec, "group=", 6) == 0) {
            char *val = rec + 6;
            if (version == 2) {
                /* "group=<i>:<name>" — restore the slot at its index. */
                char *colon = strchr(val, ':');
                if (colon) {
                    *colon = '\0';
                    int i = atoi(val);
                    const char *name = colon + 1;
                    if (i >= 0 && i < MODEL_GROUPS_MAX) {
                        clamp_utf8(name, g_names[i], MODEL_GROUP_NAME_LEN);
                        n_names_loaded = i + 1;
                    }
                }
            } else {
                model_groups_add(val);
                n_names_loaded++;
            }
        }
    }
    if (version == 0) {
        model_groups_reset();
        return 0;
    }
    if (version == 2) {
        g_count = n_names_loaded;
    }
    for (char *rec = g_io_buf; rec < end; rec += strlen(rec) + 1) {
        if (strncmp(rec, "assign=", 7) != 0) {
            continue;
        }
        char *val = rec + 7;
        char *colon = strchr(val, ':');
        if (!colon) {
            continue;
        }
        *colon = '\0';
        int v = atoi(val);
        /* The key is the whole rest of the line (an id may itself carry
         * ':' — only the part before the first one is a number). */
        if (version == 1) {
            /* Single-group assignment: mask = 1 << group. */
            if (v >= 0 && v < model_groups_count()) {
                model_group_assign(NULL, colon + 1, v);
            }
        } else {
            if (v >= 0 && v <= MASK_MAX) {
                model_group_set_mask(colon + 1, (uint8_t)v);
            }
        }
    }
    return 0;
}
