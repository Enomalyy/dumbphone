/*
 * chat_groups.h — the device's chat GROUPS: the chat list's strip (stage 4a).
 *
 * A "group" here is WhatsApp's folder/label notion — a BUNCH of chats
 * gathered under one name — not a group chat (that is `ui_chat_t.group`, the
 * conversation kind). Stage 4a owns device-side truth only: the device holds
 * an ordered set of named groups, and each chat carries an assignment to at
 * most one of them. Chats with no assignment belong to no named group; the
 * strip's CATCH-ALL cell, however, is the whole list — the chat page lands
 * on it, and a landing view must never hide chats (WhatsApp's own default tab
 * is every conversation). Named groups are filters over that same list.
 *
 * Importing WhatsApp's real assignments is not here: that is stage 4b, blocked
 * on the #51 transport. Nothing in this file talks to a network or a file
 * except its own small store (model_groups_load/save).
 *
 * The strip is built from this table plus a chat snapshot by
 * model_groups_strip(): the catch-all, the stored groups in their order, then
 * the Archived cell — Archived is an ordinary cell, reusing the archived
 * count the chat model already carries (ui_chat_list_t.archived_count), not a
 * second notion.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "model/chat_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Named groups on the strip. Together with the catch-all and the Archived
 * cell this is MENU_MAX_CATS (8) exactly, so a full table cannot overflow the
 * renderer's cell budget. */
#define MODEL_GROUPS_MAX        6
/* One name, UTF-8, clamped on write (never split mid-sequence). Sized for a
 * strip cell: the cell ellipsizes anything longer. */
#define MODEL_GROUP_NAME_LEN   24
/* One assignment row per chat at most (the snapshot is capped at
 * UI_CHAT_MAX), keyed by the chat's id when the source has one, else name. */
#define MODEL_GROUPS_ASSIGN_MAX UI_CHAT_MAX

/* What a strip cell is. */
typedef enum {
    MODEL_STRIP_CATCHALL = 0,  /* "All": every chat in the snapshot       */
    MODEL_STRIP_GROUP,         /* a named group: its assigned chats       */
    MODEL_STRIP_ARCHIVED       /* the archived chats (count only, today)  */
} model_strip_kind_t;

/* One cell of the strip. `name` points into this module's own storage (stable
 * until the table changes) or a string literal. */
typedef struct {
    const char *name;
    uint8_t     kind;    /* model_strip_kind_t                 */
    uint8_t     group;   /* MODEL_STRIP_GROUP: the group index */
    int         count;   /* chats the cell holds               */
    int         unread;  /* unread across those chats          */
} model_strip_cell_t;

/* ---- the group table ------------------------------------------------ */

/* Forget every group and assignment (in memory). */
void model_groups_reset(void);

/* How many named groups are stored. */
int model_groups_count(void);

/* A group's name ("" for an out-of-range index). */
const char *model_group_name(int g);

/* Add a named group at the end of the order. Empty, duplicate and
 * over-length names are refused (-1), as is a full table. */
int model_groups_add(const char *name);

/* ---- assignments ---------------------------------------------------- */

/* The group a chat belongs to, or -1. The chat's identity is `id` when it has
 * one (a live-store chat), else its display name — the same rule the strip
 * uses; both are tried so an id-keyed row still answers a name lookup.
 *
 * A chat may be a member of ONE OR MORE groups (the mask API); this is the
 * SINGLE-group view, kept for the strip: it returns the LOWEST-indexed group
 * whose bit is set, or -1 for an empty mask. The mask (model_group_mask) is
 * the authoritative truth; the two views always agree for a single-bit mask. */
int model_group_of(const char *id, const char *name);

/* Assign the chat to group `g`; -1 clears the assignment. False when the
 * index is out of range or the assignment table is full.
 *
 * Assigning REPLACES the mask with a single bit (1 << g) — the stage 4a
 * single-group contract. Clearing (g < 0) removes the row. */
bool model_group_assign(const char *id, const char *name, int g);

/* The membership mask: bit N (0..5) set = the chat is a member of group N.
 * 0 = no group (an unset chat answers 0).
 *
 * set_mask stores EXACTLY the given bits (masked to 6 bits); it accepts a
 * chat with no assignment yet and never touches another chat. A mask of 0
 * clears the row. Returns 0 on success, <0 when the key is empty or the
 * table is full (and the chat is new). */
int model_group_set_mask(const char *chat_id, uint8_t mask);
uint8_t model_group_mask(const char *chat_id);

/* Replace the names table with the given names (indices 0..5; extras and
 * out-of-range slots are ignored, empty names are stored as "").
 * Assignments are retained — a mask is a set of bits, not a name. The
 * indices of the names are the indices the server means, so a chat's mask
 * always points at the same group after a hello arrives. */
void model_groups_seed_names(const char **names, int n);

/* The group of chat row `idx` of `list`. The row's STABLE uid (F5a) names
 * the chat when it is in the directory (a live chat); a JSON-fixture row
 * carries a synthesized uid that the directory does not know, so model_chat_id
 * answers "" and the name is the key — the same rule the strip uses. */
int model_group_of_chat(const ui_chat_list_t *list, int idx);

/* ---- the strip ------------------------------------------------------ */

/* Resolve `list` into the strip's cells, in strip order:
 *   [0] the catch-all ("All", the whole list),
 *   [1..] the named groups in stored order,
 *   [last] Archived, when the list has archived chats (and room is left).
 * Returns the cell count; never 0 — a missing source still gets the
 * catch-all, so the page keeps its honest empty state under a real cell.
 * Counts and unread are resolved here so the UI never recounts. */
int model_groups_strip(const ui_chat_list_t *list,
                       model_strip_cell_t *cells, int max);

/* Is a chat with group index `group_of_chat` in `cell`? The catch-all holds
 * every chat; an Archived cell holds none of the snapshot's chats (its rows
 * come from the archived summary the chat model already builds). */
bool model_strip_cell_has(const model_strip_cell_t *cell, int group_of_chat);

/* ---- persistence ---------------------------------------------------- */

/* The store's file name in the user partition. The harness installs a store
 * file under it (`--groups`) so a golden scene exercises the real load path. */
#define MODEL_GROUPS_STORE_FILE "chat_groups"

/* The group table is stored as one small text file in the user partition
 * (`chat_groups`): a version line ("1" single-group, "2" 6-bit mask), one
 * `group=<i>:<name>` per slot (v1: `group=<name>` in order), one
 * `assign=<mask>:<chat key>` per assignment (v1: `assign=<group>:<chat key>`).
 * Version-1 files still load (as single-bit masks).
 *
 * The mutators above are IN MEMORY ONLY: model_groups_save() is what makes
 * the current set durable. A data source that supplies its own chats (the
 * host's JSON fixture today) seeds groups the same way but never saves — its
 * assignments are part of its data, exactly like the chats it supplies, and
 * must not overwrite what the device's owner set. */
int model_groups_save(void);
int model_groups_load(void);

#ifdef __cplusplus
}
#endif
