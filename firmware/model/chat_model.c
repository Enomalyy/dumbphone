/*
 * chat_model.c — the per-category slice builder (spec §2, §16.4).
 *
 * Pure logic over a ui_chat_list_t: no files, no LVGL, no globals. The UI
 * maps each row to its menu_item_t (icons, "You:" prefixes, labels are
 * presentation and stay there); the relay will write the list it maintains
 * (spec §9) through the same types.
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "model/chat_model.h"
#include "model/messages.h"
#include "hal/hal_mem.h"   /* DP_BIG_BSS: the live list lives in PSRAM on the chip */

int model_chats_slice(const ui_chat_list_t *list, model_chat_cat_t cat,
                      model_chat_row_t *rows, int max)
{
    if (max <= 0) {
        return 0;
    }
    if (!list) {
        rows[0].chat = NULL;
        rows[0].kind = MODEL_CHAT_ROW_NO_DATA;
        rows[0].archived_count = 0;
        return 1;
    }

    int n = 0;

    if (cat == MODEL_CHAT_CAT_ARCHIVED) {
        if (list->archived_count > 0) {
            rows[n].chat = NULL;
            rows[n].kind = MODEL_CHAT_ROW_ARCHIVED;
            rows[n].archived_count = list->archived_count;
            n++;
        }
        return n;
    }

    for (int i = 0; i < list->count && n < max; i++) {
        const ui_chat_t *c = &list->chats[i];
        if (cat == MODEL_CHAT_CAT_FAMILY && !c->family) continue;
        if (cat == MODEL_CHAT_CAT_UNREAD && c->unread == 0) continue;
        if (cat == MODEL_CHAT_CAT_FAVORITES && !c->favorite) continue;
        rows[n].chat = c;
        rows[n].kind = MODEL_CHAT_ROW_CHAT;
        rows[n].archived_count = 0;
        n++;
    }

    /* ALL carries the trailing "New Chat" row whenever the slice has room. */
    if (cat == MODEL_CHAT_CAT_ALL && n < max) {
        rows[n].chat = NULL;
        rows[n].kind = MODEL_CHAT_ROW_NEW_CHAT;
        rows[n].archived_count = 0;
        n++;
    }
    return n;
}

/* Per-chat transport flags: the source sets them as it loads the list. */
static bool g_sms[UI_CHAT_MAX];

void model_chats_reset_sms(void)
{
    memset(g_sms, 0, sizeof g_sms);
}

void model_chat_set_sms(int chat_idx, bool sms)
{
    if (chat_idx >= 0 && chat_idx < UI_CHAT_MAX) {
        g_sms[chat_idx] = sms;
    }
}

bool ui_chat_is_sms(int chat_idx)
{
    return chat_idx >= 0 && chat_idx < UI_CHAT_MAX ? g_sms[chat_idx] : false;
}

int model_chats_unread_total(const ui_chat_list_t *list)
{
    if (!list) {
        return 0;
    }
    int total = 0;
    for (int i = 0; i < list->count; i++) {
        total += list->chats[i].unread;
    }
    return total;
}

/* ------------------------------------------------------------------ */
/* The live chat list — written by the transport seam (spec §9 /      */
/* issue #20) through model/sync.c, read as a snapshot by the UI.     */
/* ------------------------------------------------------------------ */

static DP_BIG_BSS ui_chat_t g_live[UI_CHAT_MAX];
static DP_BIG_BSS char g_live_id[UI_CHAT_MAX][UI_CHAT_ID_LEN];
static int  g_live_count = 0;
static int  g_live_archived = 0;

void model_chats_live_reset(void)
{
    memset(g_live, 0, sizeof g_live);
    memset(g_live_id, 0, sizeof g_live_id);
    g_live_count = 0;
    g_live_archived = 0;
}

int model_chats_snapshot(ui_chat_list_t *out)
{
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof *out);
    if (g_live_count <= 0) {
        return -1;   /* no transport data yet */
    }
    for (int i = 0; i < g_live_count; i++) {
        out->chats[i] = g_live[i];
    }
    out->count = g_live_count;
    out->archived_count = g_live_archived;
    return 0;
}

int model_chat_upsert(const char *id, const char *name, bool group)
{
    if (!id || !id[0]) {
        return -1;
    }
    for (int i = 0; i < g_live_count; i++) {
        if (strcmp(g_live_id[i], id) == 0) {
            if (name && name[0]) {
                snprintf(g_live[i].name, sizeof g_live[i].name, "%s", name);
            }
            return i;
        }
    }
    if (g_live_count >= UI_CHAT_MAX) {
        return -1;
    }
    int i = g_live_count++;
    memset(&g_live[i], 0, sizeof g_live[i]);
    snprintf(g_live_id[i], sizeof g_live_id[i], "%s", id);
    if (name && name[0]) {
        snprintf(g_live[i].name, sizeof g_live[i].name, "%s", name);
    }
    g_live[i].group = group;
    return i;
}

int model_chat_index_by_id(const char *id)
{
    if (!id || !id[0]) {
        return -1;
    }
    for (int i = 0; i < g_live_count; i++) {
        if (strcmp(g_live_id[i], id) == 0) {
            return i;
        }
    }
    return -1;
}

const char *model_chat_id(int idx)
{
    return (idx >= 0 && idx < g_live_count) ? g_live_id[idx] : "";
}

int model_chats_live_count(void)
{
    return g_live_count;
}

int model_chats_live_archived(void)
{
    return g_live_archived;
}

int model_chat_get(int idx, ui_chat_t *out, bool *sms)
{
    if (!out || idx < 0 || idx >= g_live_count) {
        return -1;
    }
    *out = g_live[idx];
    if (sms) {
        *sms = ui_chat_is_sms(idx);
    }
    return 0;
}

void model_chat_set_last(int idx, const ui_message_t *m)
{
    if (idx < 0 || idx >= g_live_count || !m) {
        return;
    }
    ui_chat_t *c = &g_live[idx];
    /* The row snippet truncates long bodies (the bubble wraps them). */
    snprintf(c->last, sizeof c->last, "%.127s", m->body);
    /* The row shows plain HH:MM in local time (the full "yest 14:05"
     * form is the conversation divider's, model/messages.c). */
    time_t t = (time_t)m->ts;
    struct tm mt;
    if (localtime_r(&t, &mt)) {
        snprintf(c->time, sizeof c->time, "%02d:%02d", mt.tm_hour, mt.tm_min);
    } else {
        snprintf(c->time, sizeof c->time, "--:--");
    }
    c->mine = m->mine;
}

void model_chat_bump_unread(int idx)
{
    if (idx < 0 || idx >= g_live_count) {
        return;
    }
    ui_chat_t *c = &g_live[idx];
    if (c->unread < 9999) {
        c->unread++;
    }
}

void model_chat_set_row(int idx, const char *last, const char *time,
                        uint16_t unread, bool mine, bool family,
                        bool favorite)
{
    if (idx < 0 || idx >= g_live_count) {
        return;
    }
    ui_chat_t *c = &g_live[idx];
    snprintf(c->last, sizeof c->last, "%.127s", last ? last : "");
    snprintf(c->time, sizeof c->time, "%.*s",
             (int)(sizeof c->time) - 1, time ? time : "");
    c->unread = unread;
    c->mine = mine;
    c->family = family;
    c->favorite = favorite;
}

void model_chat_clear_unread(int idx)
{
    if (idx >= 0 && idx < g_live_count) {
        g_live[idx].unread = 0;
    }
}

void model_chats_live_set_archived(int n)
{
    g_live_archived = (n > 0) ? n : 0;
}
