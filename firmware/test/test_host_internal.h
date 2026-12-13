/*
 * test_host_internal.h — shared declarations for the test_host.c split.
 *
 * The include block, CHECK macro and pass/fail counters are the original
 * test_host.c preamble; the declarations below cover every test entry point
 * main() calls plus the helpers shared across the split files. Generated as
 * part of the mechanical split — no test semantics changed.
 */
#ifndef TEST_HOST_INTERNAL_H
#define TEST_HOST_INTERNAL_H
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>        /* S3b: hermetic test — enumerate and wipe store residue */

#include "../host/src/storage_device.h"
#include "../host/include/dp_sim_clock.h"
#include "../host/include/dp_diag.h"

#include "hal/dp_delay.h"      /* S2: B3 — the tick-safe delay arithmetic */
#include "hal/hal_display.h"
#include "hal/hal_gram.h"
#include "hal/hal_mem.h"       /* DP_BIG_BSS: the F5b window descriptors */
#include "hal/hal_posixio.h"   /* S1: the one positional-I/O implementation */
#include "hal/hal_storage.h"
#include "model/chat_groups.h"
#include "model/chat_model.h"
#include "model/compose.h"
#include "model/contacts.h"
#include "model/dial.h"
#include "hal/hal_flash_maps.h"
#include "hal/hal_flash.h"
#include "model/messages.h"
#include "model/search.h"
#include "hal/hal_notify.h"
#include "model/settings.h"
#include "model/dp_mem_budget.h"
#include "kernel/dp_app.h"      /* F4: the app/kernel contract             */
#include "kernel/dp_workers.h"  /* F4: the Core-0 SPSC queues              */
#include "model/dp_page_cache.h" /* F3: the 1 MB page cache                */
#include "model/dp_stream.h"     /* F3: the page-streaming API             */
#include "model/sms_pdu.h"
#include "model/store.h"
#include "model/sync.h"
#include "model/t9.h"
#include "model/t9_dict.h"
#include "ui/ui_capture.h"
#include "ui/ui_chat_view.h"
#include "ui/ui_keymap.h"
#include "ui/ui_compose.h"
#include "ui/ui_shell.h"
#include "ui/ui_home.h"
#include "ui/ui_field.h"
#include "ui/ui_field_internal.h"   /* ui_field_commit_at for the pill-tap fixture */
#include "ui/ui_theme.h"
#include "ui/ui_geometry.h"
#include "ui/ui_home.h"
#include "ui/ui_input.h"
#include "ui/ui_messaging.h"
#include "ui/ui_options.h"
#include "ui/ui_port.h"
#include "ui/ui_dial.h"
#include "ui/ui_quick.h"
#include "ui/ui_sidebar.h"
#include "ui/ui_shortcuts.h"
#include "ui/ui_typing.h"
#include "ui/ui_text.h"
#include "ui/ui_wallpaper.h"
#include "ui/ui_wallpaper_select.h"
#include "ui/ui_flavourtext.h"
#include "dp_constraints.h"

#include "frame_route.h"   /* the desktop frame server's JSON dispatch */
#include "sdl_key_held.h"  /* the SDL backend's press-time resolution table */

/* In-process HAL input backend (host/src/hal_input_stub.c): the injection
 * seam frame_route_message() calls, plus a log of what it injected. */
void hal_stub_reset(void);
int  hal_stub_touch_count(void);
bool hal_stub_touch_at(int i, uint16_t *x, uint16_t *y, bool *down);
int  hal_stub_key_count(void);
bool hal_stub_key_at(int i, hal_key_t *key, bool *down);
int  hal_stub_overflow_count(void);

extern int n_pass;
extern int n_fail;

#define CHECK(cond, name) do {                                   \
    if (cond) {                                                  \
        n_pass++;                                                \
    } else {                                                     \
        n_fail++;                                                \
        printf("FAIL %s (line %d)\n", name, __LINE__);           \
    }                                                            \
} while (0)

/* The tests journal to a scratch store, never the simulator's live one. */
#define TEST_STORE_PATH "store_test.bin"

/* int load_harness_run(void); — defined in test_load_harness.c, declared
 * there and here for main(). */
int load_harness_run(void);

/* Helpers shared across the split files (defined in their original region's
 * file, no longer static). */
dp_win_status_t test_acquire_window(chat_uid_t uid, uint32_t before_seq,
                                           int count, dp_msg_window_t *out);
tr_event_t ev_chat(const char *id, const char *name);
tr_event_t ev_msg(const char *id, const char *chat, const char *body,
                         uint32_t ts, bool mine, bool fresh);
void store_test_reset(void);
void store_test_reboot(void);
void test_shell_ensure_init(void);

/* Test entry points registered in main() (defined in the split files). */
void test_ui_wallpaper(void);
void test_wallpaper_battlestation_parity(void);
void test_wallpaper_servershed_parity(void);
void test_wallpaper_cinders_parity(void);
void test_wallpaper_ember_parity(void);
void test_wallpaper_city_parity(void);
void test_wallpaper_aurora_parity(void);
void test_wallpaper_room_heights(void);
void test_wallpaper_long_uptime(void);
void test_ui_text(void);
void test_ui_geometry(void);
void test_key_repeat(void);
void test_chat_groups(void);
void test_group_mask_seam(void);
void test_model_chats(void);
void test_ui_font_prefs(void);
void test_shortcuts_ui(void);
void test_flavour_text(void);
void test_model_settings(void);
/* model/clock.h — the clock model (TZ ring, debounce, sentinel, persist) */
void test_clock_tz_table(void);
void test_clock_tz_cycle_wrap(void);
void test_clock_tz_debounce(void);
void test_clock_epoch_sentinel(void);
void test_clock_epoch_persist(void);
void test_brightness_curve(void);
void test_sync_reset(void);
void test_sync(void);
void test_sync_rekey_sent_id(void);
void test_sync_fix1_echo(void);
void test_msg1_one_bubble(void);
void test_msg2_ack_ladder(void);
void test_msg3_ack_mark_states(void);
void test_msg5_echo_suppression(void);
void test_msg7_pending_timeout(void);
void test_msg8_sender_name(void);
void test_msg9_duplicate_id(void);
void test_sync_order_by_time(void);
void test_sync6_identity(void);
void test_sync_reset_clears_stale(void);
void test_host_wipe_store_residue(void);
void test_sync_finding12(void);
void test_sync5_restart_order(void);
void test_notif1_unread_badge(void);
void test_notif2_clear_persists(void);
void test_notif3_open_chat_no_badge(void);
void test_notif5_6_notify_and_mute(void);
void test_notif6_mute_persists(void);
void test_store_replay(void);
void test_store_fixture_journal_disabled(void);
void test_store_drops_fixture_era_records(void);
void test_store_torn_tail(void);
void test_store_repair_atomic(void);
void test_store_mid_write_eject_keeps_records(void);
void test_message_ts(void);
void test_messages_append_full(void);
void test_msg_rec_freeze(void);
void test_msg_store_5k(void);
void test_msg_body_spill(void);
void test_msg_tail_mirror(void);
void test_msg_flush_discipline(void);
void test_gram(void);
void test_t9_dict(void);
void test_t9_engine(void);
void test_t9_pages(void);
void test_t9_overlay(void);
void test_t9_hebrew(void);
void test_t9_language(void);
void test_flash_map_slots(void);
void test_t9_dict_language_switch(void);
void test_t9_dict_language_recovery(void);
void test_field_language_toggle_real_hits(void);
void test_field_no_mixed_script_peel(void);
void test_field_lang_toggle_mid_composition(void);
void test_t9_user_overlay_script_filter(void);
void test_t9_digit_letters(void);
void test_field_t9(void);
void test_field_paging_acceptance(void);
void test_field_prefix_and_add(void);
void test_field_mode_cycle(void);
void test_field_mode_123(void);
void test_field_lang_toggle(void);
void test_field_multitap(void);
void test_field_punct(void);
void test_capture(void);
void test_capture_lock_duration(void);
void test_msg6_failed_send(void);
void test_chats_recent_first(void);
void test_compose(void);
void test_field_take_insert(void);
void test_sms_pdu_deliver(void);
void test_sms_pdu_encode(void);
void test_search(void);
void test_field_rows_cap(void);
void test_field_caret_insert(void);
void test_field_picker_cycle(void);
void test_field_picker_commit(void);
void test_restructure_zero_frame_allocs(void);
void test_m22_chat_list_virtualizes(void);
void test_n17_refresh_preserves_uid_and_clamps(void);
void test_n18_cold_resolve_lands_bottom(void);
void test_n18_load_retry_capped(void);
void test_n18_on_show_reacquires_window(void);
void test_nav_zones_scroll(void);
void test_chat_mode_faces(void);
void test_chat_expand_collapse(void);
/* BUG-B (Eli's web retest): every route to the voice/STT controls is
 * gated on TYPE; NAV leaves all four inert. */
void test_chat_voice_gate_nav(void);
void test_chat_reply_forward(void);
void test_notif_chip_pin(void);
void test_notif_list_badge(void);
void test_compose_picker_ok(void);
void test_conv_capture_torn_down(void);
void test_compose_reanchors_after_pill_tap(void);
void test_compose_reanchors_both_tap_paths(void);
void test_search_relayouts_after_pill_tap(void);
void test_shell_mode_readout_fits(void);
void test_field_view_utf8_and_ribbon(void);
void test_compose_picker_back_and_send(void);
void test_mode_readout_45(void);
void test_compose_row_44(void);
void test_editor_back_deletes_not_pops(void);
void test_softkey_tap_back_on_dial(void);
void test_softkey_tap_back_in_composition(void);
void test_softkey_tap_back_picker_open(void);
void test_softkey_tap_back_empty_pops(void);
void test_shell_back_and_menu_under_sidebar(void);
void test_shell_held_shortcut_under_sidebar(void);
void test_shell_quick_dismiss_rearms_wallpaper(void);
void test_flavourtext_page(void);
void test_home_hint_role_and_zorder(void);
void test_wallpaper_selector(void);
void test_chat_strip_groups(void);
void test_field_back_consumed(void);
void test_field_caret_utf8(void);
void test_field_midtext_commit(void);
void test_field_tap_commits_word(void);
void test_field_auto_capitalisation(void);
void test_field_punct_and_picker_back(void);
void test_field_numeric(void);
void test_dial_matches(void);
void test_relay_json_escape(void);
void test_relay_command_ring(void);
void test_mem_budget_and_font_lru(void);
void test_font_fallback_failure_path(void);
void test_font_eviction_restyle(void);
void test_chatview_hidden_slot_font_eviction(void);
void test_dp_mem_budget_seams(void);
void test_dp_mem_realloc_semantics(void);
void test_drag_threshold(void);
void test_sdl_key_held(void);
void test_stray_key_release(void);
void test_frame_route_bezel(void);
void test_diag_snapshot(void);
void test_chat_dir_partitions(void);
void test_chat_dir_demotion(void);
void test_chat_dir_promote(void);
void test_b9_sd_mount_reconciles_archive(void);
void test_chat_dir_collision(void);
void test_m17a_demoted_sms_stays_sms(void);
void test_m17b_promote_keeps_resolved_uid(void);
void test_m17c_new_chat_avoids_archived_uid(void);
void test_m17e_promote_refusal_keeps_archive_record(void);
void test_chat_dir_persistence(void);
void test_f5c_skeleton_in_place(void);
void test_f5c_sd_eject(void);
void test_f5c_burst_drain(void);
void test_f5c_quota_toast(void);
void test_m29a_toast_hides_after_timeout(void);
void test_m29c_first_burst_capped(void);
void test_f5c_flash_pressure(void);
void test_m15_evicted_page_invisible(void);
void test_m16_ack_sealed_page_persisted(void);
void test_m20a_miss_served_synchronously_deferred(void);
void test_m20b_page0_sd_absent_is_media_absent(void);
void test_m20c_spill_truncated_marker(void);
void test_m20d_sd_chip_with_zero_resident(void);
void test_m20a_cold_acquire_no_ui_read(void);
void test_m20a_cold_open_shows_skeleton(void);
void test_m29b_page_violation_message_honest(void);
void test_m24_voice_local_id_no_stall(void);
void test_notif_relay_badge_proof(void);
void test_m32_relay_chat_frame_preserves_mute(void);
void test_m33_ui_thread_write_counted(void);
void test_relay_web_transport(void);
void test_relay_group_frames(void);
void test_relay_client_frames(void);
void test_relay_client_loopback(void);
void test_relay_host_auth_lifecycle(void);
void test_relay_ci_boot_unique(void);
void test_relay_commands_hold_until_live(void);
void test_relay_cursor_worker_only(void);
void test_relay_chunked_body_stream(void);
void test_storage_device_cap(void);
void test_storage_device_full(void);
void test_storage_device_sd_sparse(void);
void test_posixio_gap_zero_fill(void);
void test_m21_host_paged_write_fidelity(void);
void test_b2_flash_tier_routing(void);
void test_m23_journal_hebrew_chat(void);
void test_sd_tier_eject(void);
void test_capacity_accounts_siblings(void);
void test_hal_ws_posix_loopback(void);
void test_hal_ws_posix_backpressure(void);
void test_hal_ws_posix_fragmented(void);
void test_hal_ws_posix_orphan_cont(void);
void test_hal_ws_posix_mid_fragment_text(void);
void test_hal_ws_posix_large_frame(void);
void test_hal_ws_posix_handshake_no_nul(void);
void test_hal_ws_posix_exact_cap_frame(void);
void test_ws_msg_asm_fragmented(void);
void test_ws_msg_asm_multichunk(void);
void test_ws_msg_asm_edge(void);
void test_ws_msg_asm_zero_len_cont(void);
void test_ws_msg_asm_relay_frame_cap(void);
void test_ws_rx_session_n1(void);
void test_ws_tx_queue_n4(void);
void test_sim_hal_contracts(void);
void test_hal_net_contracts(void);
void test_sim_clock_pages_and_threads(void);
void test_storage_device_sd(void);
void test_kernel_quotas_and_lifecycle(void);
void test_f3_cache_transitions(void);
void test_f3_lru_eviction(void);
void test_f3_cross_app_eviction(void);
void test_f3_readahead(void);
void test_f3_sd_eject(void);
void test_f3_thrash_walk(void);
void test_f3_app_reset_clean(void);
void test_f3_dirty_eviction_writeback(void);
void test_f3_quota_names_app(void);
void test_f3_stream_table(void);
void test_b4_slot0_claim(void);
void test_b6_flush_ring_overflow(void);
void test_m34_exclusive_active_contract(void);
void test_m27_launch_rollback(void);
void test_m27_free_all_generation(void);
void test_m27_align_charges_quota(void);
void test_b3_delay_arithmetic(void);
void test_m18a_dirty_flush_pin(void);
void test_m18b_stale_handle_aba(void);
void test_n2_handle_slot255_sweep(void);
void test_n2_page_cache_slot255(void);
void test_m18c_close_dirty_quota(void);
void test_m19b_closed_stream_fetch_no_leak(void);
void test_b8_cache_stale_after_flush(void);
void test_kernel_exclusive_ui_integration(void);
void test_m10_recovery_scrubs_physical_slot(void);
void test_m31_wal_kind_corruption_rejected(void);
void test_m31_page_header_validation(void);
void test_m31_chat_dir_header_deterministic(void);
void test_m11_echo_short_id_no_overread(void);
void test_m12_body_read_no_one_byte_overflow(void);
void test_m13_derive_recover_no_underflow(void);
void test_m14a_wal_dirty_survives_failed_write(void);
void test_m14b_wal_overflow_preserves_undrained(void);
void test_m14c_worker_gate_counts_eviction_ring(void);
void test_m14d_tail_delete_waits_for_landing(void);
void test_stage3_2tier_durability(void);
void test_m14e_pressure_reclaims_only_sd_backed(void);
void test_n7_parent_chain_creation(void);
void test_n7_replace_semantics(void);
void test_n7_archive_triple_rewrite(void);

#endif /* TEST_HOST_INTERNAL_H */
