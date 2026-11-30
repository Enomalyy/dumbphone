/*
 * hal_input_stub.c — test-host only: ui_input_poll() finds nothing.
 *
 * The desktop binary links hal_sdl_input.c instead (a real keyboard), so
 * this stub lives here, never in the shared hal_stubs.c.
 */
#include <stdbool.h>

#include "hal/hal_input.h"

bool hal_input_poll(hal_input_event_t *out)
{
    (void)out;
    return false;
}
