/* fault_seams.h — test fault-injection seams (host-only).
 *
 * The bezel HUD's three toggles call into these; the UI never reads them
 * back. "Eject SD" and "Cut Write" deliberately reuse the test seams that
 * crash-consistency tests drive. "Deny Mic" is the new mic seam: on the host
 * there is no real mic, so capture already fails; the seam exists so the
 * HUD can show/flip the denied state and tests can exercise it.
 */
#pragma once

void hal_audio_test_deny_mic(int on);
int  hal_audio_test_deny_mic_active(void);
void hal_storage_test_cut_writes(int n);
/* S7b/N7: make the host rename() refuse an existing destination with
 * EEXIST — the device's FatFs answer (f_rename FR_EXIST through the IDF
 * VFS). Tests drive the replace primitive end-to-end with this on. */
void hal_storage_test_rename_refuses_existing(int on);
