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
#include <time.h>
#include "hal/hal_mem.h"   /* DP_BIG_BSS: the store lives in PSRAM on the chip */
#include "model/chat_model.h"   /* UI_CHAT_MAX: one slot per chat */

static DP_BIG_BSS ui_chat_msgs_t g_store[UI_CHAT_MAX];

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
    if (s->count == UI_MSG_MAX_PER_CHAT) {
        /* Slot full: the insert evicts the OLDEST, never a neighbour of the
         * newcomer. pos == 0 means the message is older than everything
         * retained — dropping it costs nothing newer, so do not evict.
         * (The pre-fix shift-right here wrote one element past msgs[] and
         * smashed s->count; #41 B1.) */
        if (pos == 0) {
            return 0;
        }
        memmove(&s->msgs[0], &s->msgs[1],
                (size_t)(pos - 1) * sizeof s->msgs[0]);
        pos--;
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

int model_messages_rekey_id(int chat_idx, const char *old_id, const char *new_id)
{
    if (!old_id || !new_id || !old_id[0] || !new_id[0] ||
        strcmp(old_id, new_id) == 0 ||
        chat_idx < 0 || chat_idx >= UI_CHAT_MAX) {
        return 0;
    }
    ui_chat_msgs_t *s = &g_store[chat_idx];
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->msgs[i].id, old_id) == 0) {
            /* Bounded copy; the id is only ever echo-compared, so a
             * truncation never misleads it. NUL-terminate. */
            snprintf(s->msgs[i].id, sizeof s->msgs[i].id, "%s", new_id);
            return 1;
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

uint32_t model_messages_last_ts(int chat_idx)
{
    if (chat_idx < 0 || chat_idx >= UI_CHAT_MAX) {
        return 0;
    }
    const ui_chat_msgs_t *s = &g_store[chat_idx];
    return s->count > 0 ? s->msgs[s->count - 1].ts : 0;
}

/* Local midnight of ts as a day number (days since the epoch in local
 * time). Rendering and dividers compare these, so a message is "today"
 * by the calendar, not by a rolling 24-hour window. */
static long local_day_number(uint32_t ts)
{
    time_t t = (time_t)ts;
    struct tm mt;
    if (!localtime_r(&t, &mt)) {
        return 0;
    }
    mt.tm_hour = 0;
    mt.tm_min  = 0;
    mt.tm_sec  = 0;
    mt.tm_isdst = -1;
    time_t mid = mktime(&mt);
    if (mid < 0) {
        return 0;
    }
    return (long)(mid / 86400);
}

static uint32_t (*g_clock)(void);   /* NULL: the libc wall clock */

void ui_msg_set_clock(uint32_t (*fn)(void))
{
    g_clock = fn;
}

uint32_t ui_msg_now(void)
{
    return g_clock ? g_clock() : (uint32_t)time(NULL);
}

uint32_t ui_msg_ts_from_local(int days_ago, int hh, int mm)
{
    if (days_ago < 0) {
        days_ago = 0;
    }
    time_t now = time(NULL);
    struct tm t;
    if (!localtime_r(&now, &t)) {
        return 0;
    }
    t.tm_mday -= days_ago;   /* mktime normalises month/year rollover */
    t.tm_hour = hh;
    t.tm_min  = mm;
    t.tm_sec  = 0;
    t.tm_isdst = -1;
    time_t r = mktime(&t);
    return (r < 0) ? 0 : (uint32_t)r;
}

void ui_msg_time_fmt(uint32_t ts, char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }
    time_t t = (time_t)ts;
    struct tm mt;
    if (!localtime_r(&t, &mt)) {
        snprintf(buf, len, "--:--");
        return;
    }
    /* Calendar days between the message and now. A future stamp (clock
     * skew) reads as today; nothing is ever clamped onto another day. */
    time_t now = time(NULL);
    struct tm nt;
    long days = 0;
    if (localtime_r(&now, &nt)) {
        days = local_day_number((uint32_t)now) - local_day_number(ts);
        if (days < 0) {
            days = 0;
        }
    }
    if (days <= 0) {
        snprintf(buf, len, "%02d:%02d", mt.tm_hour, mt.tm_min);
    } else if (days == 1) {
        snprintf(buf, len, "yest %02d:%02d", mt.tm_hour, mt.tm_min);
    } else {
        snprintf(buf, len, "%ld d %02d:%02d", days, mt.tm_hour, mt.tm_min);
    }
}

bool ui_msg_needs_divider(const ui_message_t *a, const ui_message_t *b)
{
    if (!a || !b) {
        return false;
    }
    if (local_day_number(b->ts) != local_day_number(a->ts)) {
        return true;   /* the local day changed */
    }
    if (b->ts <= a->ts) {
        return false;  /* out of order / same instant: no divider */
    }
    return (b->ts - a->ts) > (uint32_t)UI_MSG_GAP_MIN * 60u;
}
