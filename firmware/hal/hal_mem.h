/*
 * hal_mem.h — where a big static lives (issue #35 item 5).
 *
 * The device has 512 KB of internal DRAM and 8 MB of PSRAM, and the model's
 * tables (the message store, the dedup ring, the chat slice) are pure data
 * with no DMA or ISR requirement. On the chip they belong in PSRAM; on the
 * desktop and in the browser build the attribute does not exist.
 *
 * DP_BIG_BSS marks exactly that: a static that may live in external RAM.
 * It must NOT be used for anything the display HAL DMAs from, anything an ISR
 * touches, or anything read before PSRAM is initialised (boot reasons: the
 * external-RAM BSS segment is zeroed by the startup code, after PSRAM init).
 *
 * Why not `EXT_RAM_BSS_ATTR` everywhere: IDF only places the section when
 * CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY is on (it is, in
 * sdkconfig.defaults). With the option off the macro degrades to nothing, so
 * a tree that builds on a PSRAM-less part still builds.
 */
#pragma once

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#include "esp_attr.h"

#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY)
#define DP_BIG_BSS EXT_RAM_BSS_ATTR
#else
#define DP_BIG_BSS
#endif

#else
#define DP_BIG_BSS
#endif
