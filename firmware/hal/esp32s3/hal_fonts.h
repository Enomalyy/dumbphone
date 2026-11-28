/*
 * hal_fonts.h — the device's face source (ui_port.h's font contract, issue #17).
 *
 * The image has no filesystem, so the faces in host/assets/fonts are embedded
 * into the flash as rodata (EMBED_FILES in hal/CMakeLists.txt) and looked up by
 * the same name the UI already passes to ui_port_font(). The lookup table is
 * generated from the directory glob, so "which faces exist" has exactly one
 * source of truth — the directory — for both targets: a face is added by
 * dropping a TTF in host/assets/fonts, never by editing a per-build list.
 *
 * The UI has one text path. Nothing in ui/ knows whether a face came from a
 * file or from flash.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char    *name;    /* exactly as it appears in host/assets/fonts */
    const uint8_t *data;    /* the copy embedded in the image */
    size_t         size;
} hal_font_entry_t;

/* NULL when the face is not in the image — the caller's fallback policy is the
 * UI's (ui_shell.c falls back to built-in Montserrat), not the port's. */
const hal_font_entry_t *hal_font_find(const char *name);
