/*
 * transport.c — the dispatcher behind the messaging transport seam
 * (model/transport.h, spec §9 / issue #20).
 *
 * The app calls only tr_*; this file forwards to whichever tr_ops_t was
 * selected at startup. With no implementation selected every call is a
 * harmless no-op and the status reads "none" — the store simply keeps its
 * last state, which is exactly the offline contract.
 */

#include <stddef.h>

#include "model/transport.h"

static const tr_ops_t *g_ops = NULL;

void tr_set_ops(const tr_ops_t *ops)
{
    g_ops = ops;
}

void tr_start(const tr_config_t *cfg)
{
    if (g_ops && g_ops->start) {
        g_ops->start(cfg);
    }
}

void tr_stop(void)
{
    if (g_ops && g_ops->stop) {
        g_ops->stop();
    }
}

int tr_poll(tr_event_t *out, int max)
{
    if (!g_ops || !g_ops->poll || !out || max <= 0) {
        return 0;
    }
    return g_ops->poll(out, max);
}

int tr_queue_depth(void)
{
    if (!g_ops || !g_ops->depth) {
        return 0;   /* an implementation without the seam reports nothing */
    }
    return g_ops->depth();
}

int tr_send(const char *chat_id, const char *text, char *out_id, size_t n)
{
    if (!g_ops || !g_ops->send) {
        return -1;
    }
    return g_ops->send(chat_id, text, out_id, n);
}

int tr_mark_read(const char *chat_id)
{
    if (!g_ops || !g_ops->mark_read) {
        return -1;
    }
    return g_ops->mark_read(chat_id);
}

int tr_group_set(const char *chat_id, uint8_t mask)
{
    if (!g_ops || !g_ops->group_set) {
        return -1;
    }
    return g_ops->group_set(chat_id, mask);
}

const char *tr_status(void)
{
    if (g_ops && g_ops->status) {
        return g_ops->status();
    }
    return "none";
}
