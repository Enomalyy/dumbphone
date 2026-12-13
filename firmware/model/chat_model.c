/*
 * chat_model.c — the live chat directory, the category slices, and the
 * chat source behind it all (see chat_model.h).
 *
 * Phase 4 (F5a): the rows come from model/chat_dir.c — the partitioned
 * 512+64 directory keyed by stable uids. This file turns directory state
 * into UI-shaped rows and owns the category slices; the JSON fallback and
 * the live-first policy are unchanged.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hal/hal_mem.h"
#include "model/chat_model.h"
#include "model/messages.h"

/* ------------------------------------------------------------------ */
/* The live chat store — the transport seam (spec §9)                  */
/* ------------------------------------------------------------------ */

/* The live store's archived-count override: META records the source's
 * archived_count once at replay; after that the directory's own demoted
 * count wins (a demotion is the source of truth once the device is live). */
static int g_live_archived = 0;

/* The chat id of the open conversation (NOTIF-3), or "" when none is.
 * Kept as an id, not an index: indices reorder under the user's eyes and
 * a stale index would suppress the wrong badge (or the wrong one's). */
static char g_open_chat_id[UI_CHAT_ID_LEN];

void model_chats_live_reset(void)
{
    chat_dir_init();
    g_live_archived = 0;
    g_open_chat_id[0] = '\0';
}

void model_chats_live_set_archived(int n)
{
    g_live_archived = (n < 0) ? 0 : n;
}

int model_chats_live_archived(void)
{
    int demoted = chat_dir_archived_count();
    return demoted ? demoted : g_live_archived;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

int model_chat_get(chat_uid_t uid, ui_chat_t *out, bool *sms)
{
    const dp_chat_hdr_t *c = chat_dir_get(uid);
    if (!c || !out) {
        return -1;
    }
    memset(out, 0, sizeof *out);
    out->uid = c->uid;
    copy_text(out->name, sizeof out->name, c->name);
    copy_text(out->last, sizeof out->last, c->last);
    copy_text(out->time, sizeof out->time, c->time);
    out->unread = c->unread;
    out->mine = (c->flags & DP_CHAT_FLAG_MINE) != 0;
    out->group = (c->flags & DP_CHAT_FLAG_GROUP) != 0;
    out->family = (c->flags & DP_CHAT_FLAG_FAMILY) != 0;
    out->favorite = (c->flags & DP_CHAT_FLAG_PINNED) != 0;
    out->muted = (c->flags & DP_CHAT_FLAG_MUTED) != 0;
    out->sms = (c->flags & DP_CHAT_FLAG_SMS) != 0;
    if (sms) {
        *sms = out->sms;
    }
    return 0;
}

chat_uid_t model_chat_upsert(const char *id, const char *name, bool group,
                             bool sms)
{
    return chat_dir_upsert(id, name, group, sms);
}

chat_uid_t model_chat_uid_by_id(const char *id)
{
    return chat_dir_find(id);
}

const char *model_chat_id(chat_uid_t uid)
{
    return chat_dir_id(uid);
}

int model_chats_uids(chat_uid_t *out, int max)
{
    int n = chat_dir_live_count();
    if (n > max) {
        n = max;
    }
    for (int i = 0; i < n; i++) {
        out[i] = chat_dir_uid_at_view(i);
    }
    return n;
}

int model_chats_live_count(void)
{
    return chat_dir_live_count();
}

int model_chats_snapshot(ui_chat_list_t *out)
{
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof *out);
    out->archived_count = model_chats_live_archived();

    int n = chat_dir_view(NULL);
    if (n > UI_CHAT_MAX) {
        n = UI_CHAT_MAX;
    }
    if (n == 0) {
        return -1;   /* the caller falls back to the JSON source */
    }
    for (int i = 0; i < n; i++) {
        model_chat_get(chat_dir_uid_at_view(i), &out->chats[i], NULL);
    }
    out->count = n;
    return 0;
}

/* ---- per-chat activity, unread and row state ------------------------- */

/* Format the display time for a message timestamp: "HH:MM" local time, or
 * "" when ts is 0 (no message). model_chat_set_last calls this for every
 * message, so the formatting lives here rather than in the directory. */
static void format_time(uint32_t ts, char *out, size_t cap)
{
    if (ts == 0 || cap == 0) {
        if (cap) {
            out[0] = '\0';
        }
        return;
    }
    time_t t = (time_t)ts;
    struct tm tm_buf;
#if defined(_WIN32)
    if (localtime_s(&tm_buf, &t) != 0) {
        out[0] = '\0';
        return;
    }
#else
    if (!localtime_r(&t, &tm_buf)) {
        out[0] = '\0';
        return;
    }
#endif
    snprintf(out, cap, "%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min);
}

void model_chat_set_last(chat_uid_t uid, const ui_message_t *m)
{
    if (!m) {
        return;
    }
    char time[8];
    format_time(m->ts, time, sizeof time);
    chat_dir_set_last(uid, m->body, time, m->mine, m->ts);
}

void model_chat_bump_unread(chat_uid_t uid)
{
    chat_dir_bump_unread(uid);
}

void model_chat_set_row(chat_uid_t uid, const char *last, const char *time,
                        uint16_t unread, bool mine, bool family,
                        bool favorite)
{
    uint8_t row_flags = 0;
    if (mine) {
        row_flags |= DP_CHAT_FLAG_MINE;
    }
    if (family) {
        row_flags |= DP_CHAT_FLAG_FAMILY;
    }
    if (favorite) {
        row_flags |= DP_CHAT_FLAG_PINNED;
    }
    chat_dir_set_row(uid, last, time, unread, row_flags);
}

void model_chats_bump_activity(chat_uid_t uid)
{
    chat_dir_touch(uid, 0);
}

void model_chats_set_recency(chat_uid_t uid, uint32_t ts)
{
    chat_dir_touch(uid, ts);
}

void model_chat_clear_unread(chat_uid_t uid)
{
    chat_dir_clear_unread(uid);
}

void model_chats_set_open(const char *id)
{
    copy_text(g_open_chat_id, sizeof g_open_chat_id, id);
}

bool model_chat_is_open(const char *id)
{
    return id && id[0] && strcmp(g_open_chat_id, id) == 0;
}

int model_chats_unread_total_live(void)
{
    return chat_dir_unread_total();
}

void model_chat_set_muted(chat_uid_t uid, bool muted)
{
    chat_dir_set_flag(uid, DP_CHAT_FLAG_MUTED, muted);
}

bool model_chat_is_muted(chat_uid_t uid)
{
    return chat_dir_has_flag(uid, DP_CHAT_FLAG_MUTED);
}

/* ---- NOTIF-6: mute is row state --------------------------------------- */

void model_chat_set_sms(chat_uid_t uid, bool sms)
{
    chat_dir_set_sms(uid, sms);
}

bool ui_chat_is_sms(chat_uid_t uid)
{
    return chat_dir_has_flag(uid, DP_CHAT_FLAG_SMS);
}

/* ------------------------------------------------------------------ */
/* The category slices (spec §2)                                       */
/*                                                                     */
/* The source policy lives in the UI (ui_messaging.c resolve_source):    */
/* the live directory wins while it has data, the target's chat source   */
/* (host: JSON, device: the bundled snapshot) is the fallback. Both fill */
/* the same ui_chat_list_t, so the shell renders identically either way. */
/* ------------------------------------------------------------------ */

static bool chat_matches_cat(const ui_chat_t *c, model_chat_cat_t cat)
{
    switch (cat) {
        case MODEL_CHAT_CAT_FAMILY:    return c->family;
        case MODEL_CHAT_CAT_UNREAD:    return c->unread > 0;
        case MODEL_CHAT_CAT_FAVORITES: return c->favorite;
        case MODEL_CHAT_CAT_ALL:
        case MODEL_CHAT_CAT_COUNT:     return true;
        case MODEL_CHAT_CAT_ARCHIVED:  return false;   /* summary row */
    }
    return false;
}

int model_chats_slice(const ui_chat_list_t *list, model_chat_cat_t cat,
                      model_chat_row_t *rows, int max)
{
    if (!rows || max <= 0) {
        return 0;
    }
    if (!list) {
        rows[0].kind = MODEL_CHAT_ROW_NO_DATA;
        rows[0].chat = NULL;
        return 1;   /* the honest empty state: no source, no rows */
    }

    int n = 0;
    for (int i = 0; i < list->count && n < max; i++) {
        if (!chat_matches_cat(&list->chats[i], cat)) {
            continue;
        }
        rows[n].kind = MODEL_CHAT_ROW_CHAT;
        rows[n].chat = &list->chats[i];
        rows[n].archived_count = 0;
        n++;
    }

    /* ALL gets one trailing New Chat row when there is room (spec §2.3:
     * "a trailing row for New Chat"). The other categories do not. */
    if (cat == MODEL_CHAT_CAT_ALL && n < max) {
        rows[n].kind = MODEL_CHAT_ROW_NEW_CHAT;
        rows[n].chat = NULL;
        rows[n].archived_count = 0;
        n++;
    }

    /* ARCHIVED is a summary row, not a list: one row when there are
     * archived chats, none otherwise. */
    if (cat == MODEL_CHAT_CAT_ARCHIVED) {
        if (list->archived_count > 0 && n + 1 <= max) {
            rows[n].kind = MODEL_CHAT_ROW_ARCHIVED;
            rows[n].chat = NULL;
            rows[n].archived_count = list->archived_count;
            n++;
        }
    }
    return n;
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