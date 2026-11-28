/*
 * messages.c — the per-chat message store (see messages.h for the contract).
 *
 * Plain C, no UI/LVGL includes: the model layer never reaches into the
 * renderer (spec §16.4). The store is static state filled by the target's
 * source at load time; pages read copies out of it.
 */

#include "model/messages.h"

#include <stdio.h>
#include <string.h>

#include "model/chat_model.h"   /* UI_CHAT_MAX: one slot per chat */

static ui_chat_msgs_t g_store[UI_CHAT_MAX];

void model_messages_reset(void)
{
    memset(g_store, 0, sizeof g_store);
}

void model_messages_set(int chat_idx, const ui_message_t *msgs, int n)
{
    if (!msgs || chat_idx < 0 || chat_idx >= UI_CHAT_MAX) {
        return;
    }
    if (n < 0) {
        n = 0;   /* a source error must not turn into a huge memcpy */
    }
    if (n > UI_MSG_MAX_PER_CHAT) {
        n = UI_MSG_MAX_PER_CHAT;
    }
    ui_chat_msgs_t *s = &g_store[chat_idx];
    memcpy(s->msgs, msgs, (size_t)n * sizeof *msgs);

    /* Oldest first: a stable insertion sort by ts, so equal stamps keep
     * their source order. n is small (capped at 24) — no fancy sort. */
    for (int i = 1; i < n; i++) {
        ui_message_t key = s->msgs[i];
        int j = i - 1;
        while (j >= 0 && s->msgs[j].ts > key.ts) {
            s->msgs[j + 1] = s->msgs[j];
            j--;
        }
        s->msgs[j + 1] = key;
    }
    s->count = n;
}

int model_messages_append(int chat_idx, const ui_message_t *m)
{
    if (!m || chat_idx < 0 || chat_idx >= UI_CHAT_MAX) {
        return -1;
    }
    ui_chat_msgs_t *s = &g_store[chat_idx];

    /* A duplicate id is a no-op (the seam may redeliver). */
    for (int i = 0; i < s->count; i++) {
        if (m->id[0] && strcmp(s->msgs[i].id, m->id) == 0) {
            return -2;
        }
    }

    /* Insert in ts order (stable: equal stamps go after existing). */
    int pos = s->count;
    for (int i = 0; i < s->count; i++) {
        if (s->msgs[i].ts > m->ts) {
            pos = i;
            break;
        }
    }
    if (pos >= UI_MSG_MAX_PER_CHAT) {
        /* Slot full: drop the oldest, shift the rest down. */
        memmove(&s->msgs[0], &s->msgs[1],
                (size_t)(UI_MSG_MAX_PER_CHAT - 1) * sizeof s->msgs[0]);
        pos = UI_MSG_MAX_PER_CHAT - 1;
    } else if (pos < s->count) {
        memmove(&s->msgs[pos + 1], &s->msgs[pos],
                (size_t)(s->count - pos) * sizeof s->msgs[0]);
    }
    s->msgs[pos] = *m;
    if (s->count < UI_MSG_MAX_PER_CHAT) {
        s->count++;
    }
    return 0;
}

int model_messages_ack(int chat_idx, const char *msg_id, uint8_t ack)
{
    if (!msg_id || !msg_id[0] || chat_idx < 0 || chat_idx >= UI_CHAT_MAX) {
        return 0;
    }
    ui_chat_msgs_t *s = &g_store[chat_idx];
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->msgs[i].id, msg_id) == 0) {
            if (ack > s->msgs[i].ack) {
                s->msgs[i].ack = ack;
                return 1;
            }
            return 0;   /* unknown id or no advance */
        }
    }
    return 0;
}

int ui_chat_messages_load(int chat_idx, ui_chat_msgs_t *out)
{
    if (!out || chat_idx < 0 || chat_idx >= UI_CHAT_MAX) {
        return -1;
    }
    const ui_chat_msgs_t *s = &g_store[chat_idx];
    if (s->count == 0) {
        return -1;
    }
    memcpy(out, s, sizeof *out);
    return 0;
}

void ui_msg_time_fmt(uint16_t ts, char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }
    int day = ts / 1440;
    int min = ts % 1440;
    if (day <= 0) {
        snprintf(buf, len, "%02d:%02d", min / 60, min % 60);
    } else if (day == 1) {
        snprintf(buf, len, "yest %02d:%02d", min / 60, min % 60);
    } else {
        snprintf(buf, len, "%d d %02d:%02d", day, min / 60, min % 60);
    }
}

bool ui_msg_needs_divider(const ui_message_t *a, const ui_message_t *b)
{
    if (!a || !b) {
        return false;
    }
    if (b->ts / 1440 > a->ts / 1440) {   /* the day changed */
        return true;
    }
    return b->ts - a->ts > UI_MSG_GAP_MIN;
}
