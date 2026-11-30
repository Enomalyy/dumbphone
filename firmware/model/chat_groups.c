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
#define GROUPS_VER   "1"

/* The chat-key column is a chat id's full width (UI_CHAT_ID_LEN), because a
 * live-store chat is assigned by id. */
#define KEY_LEN      UI_CHAT_ID_LEN

static char    g_names[MODEL_GROUPS_MAX][MODEL_GROUP_NAME_LEN + 1];
static int     g_count;

static char    g_key[MODEL_GROUPS_ASSIGN_MAX][KEY_LEN + 1];
static int8_t  g_assign_group[MODEL_GROUPS_ASSIGN_MAX];   /* -1 = free row */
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
        g_assign_group[i] = -1;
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

int model_group_of(const char *id, const char *name)
{
    if (id && id[0]) {
        for (int i = 0; i < g_assign_n; i++) {
            if (strcmp(g_key[i], id) == 0) {
                return g_assign_group[i];
            }
        }
    }
    if (name && name[0]) {
        for (int i = 0; i < g_assign_n; i++) {
            if (strcmp(g_key[i], name) == 0) {
                return g_assign_group[i];
            }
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

    for (int i = 0; i < g_assign_n; i++) {
        if (strcmp(g_key[i], key) == 0) {
            if (g < 0) {
                /* clear: drop the row, keeping the table compact */
                g_key[i][0] = '\0';
                g_assign_group[i] = -1;
                for (int j = i; j + 1 < g_assign_n; j++) {
                    memcpy(g_key[j], g_key[j + 1], sizeof g_key[j]);
                    g_assign_group[j] = g_assign_group[j + 1];
                }
                g_assign_n--;
                g_key[g_assign_n][0] = '\0';
                g_assign_group[g_assign_n] = -1;
                return true;
            }
            g_assign_group[i] = (int8_t)g;
            return true;
        }
    }
    if (g < 0) {
        return true;   /* clearing an assignment that was never made */
    }
    if (g_assign_n >= MODEL_GROUPS_ASSIGN_MAX) {
        return false;
    }
    int i = g_assign_n++;
    snprintf(g_key[i], sizeof g_key[i], "%s", key);
    g_assign_group[i] = (int8_t)g;
    return true;
}

int model_group_of_chat(const ui_chat_list_t *list, bool live_index, int idx)
{
    if (!list || idx < 0 || idx >= list->count) {
        return -1;
    }
    const char *id = live_index ? model_chat_id(idx) : "";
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

int model_groups_strip(const ui_chat_list_t *list, bool live_index,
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
            int g = model_group_of_chat(list, live_index, i);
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
    for (int g = 0; g < g_count; g++) {
        off = append(g_io_buf, sizeof g_io_buf, off, "group=%s\n", g_names[g]);
    }
    for (int i = 0; i < g_assign_n; i++) {
        off = append(g_io_buf, sizeof g_io_buf, off, "assign=%d:%s\n",
                     (int)g_assign_group[i], g_key[i]);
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
     * exist first however the lines are ordered. */
    for (size_t i = 0; i < len; i++) {
        if (g_io_buf[i] == '\n') {
            g_io_buf[i] = '\0';
        }
    }
    char *const end = g_io_buf + len;

    int version_ok = 0;
    for (char *rec = g_io_buf; rec < end; rec += strlen(rec) + 1) {
        if (!version_ok) {
            version_ok = (strcmp(rec, GROUPS_VER) == 0);
            continue;   /* a file with another version voids itself */
        }
        if (strncmp(rec, "group=", 6) == 0) {
            model_groups_add(rec + 6);
        }
    }
    if (!version_ok) {
        model_groups_reset();
        return 0;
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
        int g = atoi(val);
        /* The key is the whole rest of the line (an id may itself carry
         * ':' — only the part before the first one is a number). */
        if (g >= 0 && g < model_groups_count()) {
            model_group_assign(NULL, colon + 1, g);
        }
    }
    return 0;
}
