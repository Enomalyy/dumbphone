/*
 * dp_mem_render_window.h — the render window, internal to the shell.
 *
 * The frame-alloc gate splits allocations by call context: app (outside
 * the render window) vs render (inside it). This header declares the
 * two functions that open/close that window. It is NOT part of the public
 * dp_mem_budget.h contract on purpose: app modules (the whole ui layer
 * and model layer) must not include it — a leak hidden behind an explicit
 * bracket is the exact hole the B2-R3 audit attacked.
 *
 * Included by ui/ui_shell.c only, which owns the frame loop and the one
 * render window per tick. The vendor/local-patches files declare their own
 * externs; they do not include this header either.
 *
 * The bracket is _Thread_local: an allocation is classified as render only
 * on the thread that opened the window; a worker thread cannot inherit it.
 */
#ifndef DP_MEM_RENDER_WINDOW_H
#define DP_MEM_RENDER_WINDOW_H

void dp_mem_enter_render(void);
void dp_mem_exit_render(void);

#endif
