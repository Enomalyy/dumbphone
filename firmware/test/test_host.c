/*
 * test_host.c — the host test binary's main() and the shared harness.
 *
 * Split by subsystem (local track): the test bodies live in test_ui.c,
 * test_msg_store.c, test_storage.c, test_ws.c, test_relay.c and test_kernel.c;
 * everything they share (includes, CHECK, n_pass/n_fail, cross-file helpers
 * and the main() entry points) is declared in test_host_internal.h.
 * Pure code-move: no test semantics changed.
 */
#include "test_host_internal.h"

int n_pass = 0;
int n_fail = 0;

/* S6/M20a — the window API is non-blocking (MEM-4): a cold window
 * reports DP_WIN_LOADING and posts its page fetches to the Core-0
 * worker. The data-integrity tests verify the STORE's records, not the
 * async contract, so they drive that worker on the test thread
 * (single-threaded tests, so running the fetches here is safe — it is
 * exactly the pump the production retry loop rides) and re-acquire until
 * the window resolves or a real terminal status arrives. A LOADING that
 * never resolves after the budget is a genuine failure and returns
 * LOADING for the caller's CHECK to catch. */
dp_win_status_t test_acquire_window(chat_uid_t uid, uint32_t before_seq,
                                           int count, dp_msg_window_t *out)
{
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 512; i++) {
        dp_win_status_t st =
            msg_store_acquire_window(uid, before_seq, count, out);
        if (st != DP_WIN_LOADING) {
            return st;   /* the caller owns the window (and its handles) */
        }
        msg_store_release_window(out);   /* drop the partial pins */
        memset(out, 0, sizeof *out);
        dp_stream_pending_t p;
        int guard = 0;
        while (dp_stream_take_pending(&p) && guard++ < 4096) {
            int s2 = 0;
            dp_stream_run_pending(&p, &s2);
        }
    }
    return DP_WIN_LOADING;
}

int main(int argc, char **argv)
{
    /* F7: the load harness also runs standalone — `just load-harness`
     * (and `just check`'s harness step) invokes this filter so the four
     * profiles + the fixture/uid proofs run without the full suite. */
    if (argc > 1 && strcmp(argv[1], "load-harness") == 0) {
        int fails = load_harness_run();
        printf("test-host: load harness %s\n", fails ? "FAIL" : "PASS");
        return fails ? 1 : 0;
    }

    /* M5: a clean checkout has no data/user/ — create the store up front so
     * the tests that write settings/groups never depend on a pre-existing
     * directory. (The store's own init does the same; harmless to redo.) */
    storage_device_ensure_dirs();
    test_host_wipe_store_residue();   /* S3b: hermetic — wipe cross-run store residue */
    /* The tests are a fixture source too: every test must journal to the
     * scratch file, never the simulator's live journal (firmware/data/user).
     * Setting it once up front covers the sync/ui tests that don't set a
     * path of their own; the store tests set the same path explicitly. */
    store_set_path(TEST_STORE_PATH);
    test_wallpaper_aurora_parity();
    test_wallpaper_city_parity();
    test_wallpaper_ember_parity();
    test_wallpaper_cinders_parity();
    test_wallpaper_battlestation_parity();
    test_wallpaper_servershed_parity();
    test_wallpaper_room_heights();
    test_wallpaper_long_uptime();
    test_ui_text();
    test_ui_geometry();
    test_key_repeat();
    test_model_chats();
    test_chat_groups();
    test_group_mask_seam();
    test_search();
    test_field_rows_cap();
    test_field_caret_insert();
    test_field_caret_utf8();
    test_field_midtext_commit();
    test_field_tap_commits_word();
    test_field_auto_capitalisation();
    test_field_back_consumed();
    test_field_picker_cycle();
    test_field_picker_commit();
    test_field_punct_and_picker_back();
#if !__has_feature(address_sanitizer)
    /* The strip test comes first: the chat strip reads its group table at
     * build time, so the groups must be in place before the shell builds
     * the page. The lazy build then leaves only CHATLIST + HOME up for the
     * restructure test below. */
    test_chat_strip_groups();
    /* Second: the shell boots and the lazy-build / row-pooling contract is
     * checked on the fresh boot set, BEFORE any other test builds more pages. */
    test_restructure_zero_frame_allocs();
    /* §3 NAV-1/NAV-2 + §4 NOTIF-3's page side: the conversation page's
     * key zones and the "↓ N new" pin, plus the list's badge lifecycle. */
    test_nav_zones_scroll();
    test_chat_mode_faces();
    test_chat_expand_collapse();
    test_chat_voice_gate_nav();
    test_chat_reply_forward();
    test_notif_chip_pin();
    test_notif_list_badge();
    test_notif_relay_badge_proof();
    test_m32_relay_chat_frame_preserves_mute();
    test_compose_picker_ok();
    test_compose_reanchors_after_pill_tap();
    test_compose_reanchors_both_tap_paths();
    test_search_relayouts_after_pill_tap();
    test_shell_mode_readout_fits();
    test_conv_capture_torn_down();
    test_field_view_utf8_and_ribbon();
    test_compose_picker_back_and_send();
    test_compose_row_44();
    test_mode_readout_45();
    test_shell_back_and_menu_under_sidebar();
    test_shell_held_shortcut_under_sidebar();
    test_shell_quick_dismiss_rearms_wallpaper();
    test_home_hint_role_and_zorder();
    test_wallpaper_selector();
    test_mem_budget_and_font_lru();
    test_font_fallback_failure_path();
    /* M22 runs AFTER the memory-budget gate above: seeding 300 chats is the
     * first test to populate the chat list past MENU_MAX_ITEMS, which
     * materializes the full 33-row pool (~41 KB LVGL). Keeping it after
     * test_mem_budget_and_font_lru() means that gate still measures the
     * standard resident peak; the fully-populated-list budget implication is
     * reported as a follow-up, not folded into this gate. The call sits under
     * the same !ASan guard as its definition (the 300-chat seed is slow under
     * ASan, and the win_start window arithmetic is index-only). */
    test_m22_chat_list_virtualizes();
    /* N17 (local track): refresh preserves the selection by uid and a
     * shrinking list clamps it — same 300-chat seed weight as m22, so it
     * rides the same ASan-excluded block. */
    test_n17_refresh_preserves_uid_and_clamps();
#endif
    test_field_numeric();
    test_dial_matches();
    test_message_ts();
    test_messages_append_full();
    test_msg_rec_freeze();
    test_msg_store_5k();
    test_msg_body_spill();
    /* Stage 3 (2-tier store): replaces deleted 7-tier tail_*.dat mirror test */
    test_stage3_2tier_durability();
    test_msg_flush_discipline();
    test_gram();
    test_sync();
    test_sync_rekey_sent_id();
    test_sync_fix1_echo();

    /* docs/spec-messaging-and-interaction.md §1 (MSG-1..7, MSG-9) and §2
     * (SYNC-1..6): one check per requirement. */
    test_msg1_one_bubble();
    test_msg2_ack_ladder();
    test_msg3_ack_mark_states();
    test_msg5_echo_suppression();
    test_msg6_failed_send();
    test_msg7_pending_timeout();
    test_msg8_sender_name();
    test_msg9_duplicate_id();
    test_sync_order_by_time();
    test_sync6_identity();
    test_sync5_restart_order();
    /* docs/spec-messaging-and-interaction.md §4 (NOTIF-1…6): the unread
     * badge lifecycle — the count, the clear, the open-chat exemption, the
     * HAL notify seam and the mute flag, each with its restart leg. */
    test_notif1_unread_badge();
    test_notif2_clear_persists();
    test_notif3_open_chat_no_badge();
    test_notif5_6_notify_and_mute();
    test_notif6_mute_persists();
    test_chats_recent_first();
    test_chat_dir_partitions();
    test_chat_dir_demotion();
    test_chat_dir_promote();
    test_b9_sd_mount_reconciles_archive();
    test_chat_dir_collision();
    test_m17a_demoted_sms_stays_sms();
    test_m17b_promote_keeps_resolved_uid();
    test_m17c_new_chat_avoids_archived_uid();
    test_m17e_promote_refusal_keeps_archive_record();
    test_chat_dir_persistence();
    test_sync_reset_clears_stale();
    test_sync_finding12();
    test_store_replay();
    test_store_fixture_journal_disabled();
    test_store_drops_fixture_era_records();
    test_store_torn_tail();
    test_store_repair_atomic();
    test_store_mid_write_eject_keeps_records();
    test_font_eviction_restyle();
    test_chatview_hidden_slot_font_eviction();
    test_ui_font_prefs();
    test_model_settings();
    test_clock_tz_table();
    test_clock_tz_cycle_wrap();
    test_clock_tz_debounce();
    test_clock_epoch_sentinel();
    test_clock_epoch_persist();
    test_brightness_curve();
    test_flavour_text();
#if !__has_feature(address_sanitizer)
    test_diag_snapshot();   /* telemetry snapshot — shell boot, plain build only */
    test_flavourtext_page();   /* drives the full shell under ASAN: skip */
    test_editor_back_deletes_not_pops();   /* M3: editor BACK reachability */
    test_softkey_tap_back_on_dial();      /* M4-R3: touch BACK, dial */
    test_softkey_tap_back_in_composition();   /* M4-R3: touch BACK, T9 word */
    test_softkey_tap_back_picker_open();   /* M4-R3: touch BACK, picker */
    test_softkey_tap_back_empty_pops();    /* M4-R3: touch BACK, empty */
#endif
    test_ui_wallpaper();
    test_shortcuts_ui();
    test_t9_dict();
    test_t9_engine();
    test_t9_pages();
    test_t9_overlay();
    test_t9_language();
    test_flash_map_slots();
    test_t9_dict_language_switch();
    test_t9_dict_language_recovery();
    test_field_language_toggle_real_hits();
    test_field_no_mixed_script_peel();
    test_t9_hebrew();
    test_t9_digit_letters();
    test_field_t9();
    test_field_paging_acceptance();
    test_field_prefix_and_add();
    test_field_mode_cycle();
    test_field_mode_123();
    test_field_lang_toggle();
    test_field_lang_toggle_mid_composition();
    test_t9_user_overlay_script_filter();
    test_field_multitap();
    test_field_punct();
    test_capture();
    test_capture_lock_duration();
    test_compose();
    test_field_take_insert();
    test_sms_pdu_deliver();
    test_sms_pdu_encode();
    test_relay_json_escape();
    test_relay_command_ring();
    test_relay_web_transport();
    test_relay_client_frames();
    test_relay_client_loopback();
    test_relay_host_auth_lifecycle();
    test_relay_ci_boot_unique();
    test_relay_commands_hold_until_live();
    test_relay_cursor_worker_only();
    test_relay_chunked_body_stream();
    test_relay_group_frames();
    test_hal_ws_posix_loopback();
    test_hal_ws_posix_backpressure();
    test_hal_ws_posix_fragmented();
    test_hal_ws_posix_handshake_no_nul();
    test_hal_ws_posix_exact_cap_frame();
    test_ws_msg_asm_fragmented();
    test_ws_msg_asm_multichunk();
    test_ws_msg_asm_edge();
    test_ws_rx_session_n1();
    test_ws_tx_queue_n4();
    test_ws_msg_asm_zero_len_cont();
    test_ws_msg_asm_relay_frame_cap();
    test_hal_ws_posix_orphan_cont();
    test_hal_ws_posix_mid_fragment_text();
    test_hal_ws_posix_large_frame();
    test_n7_parent_chain_creation();
    test_n7_replace_semantics();
    test_n7_archive_triple_rewrite();
    test_storage_device_cap();
    test_storage_device_sd();
    test_storage_device_full();
    test_storage_device_sd_sparse();
    test_posixio_gap_zero_fill();
    test_m21_host_paged_write_fidelity();
    test_b2_flash_tier_routing();
    test_m23_journal_hebrew_chat();
    test_sd_tier_eject();
    test_capacity_accounts_siblings();
    test_sim_hal_contracts();
    test_hal_net_contracts();
    test_sim_clock_pages_and_threads();
    test_dp_mem_budget_seams();
    test_dp_mem_realloc_semantics();
    /* F4: the app/kernel contract — quotas name the app that overran,
     * free_all() returns the region, generation tagging drops a closed
     * app's completion, and the exclusive panel exits on END. */
    test_kernel_quotas_and_lifecycle();
    /* F3: the page cache + stream layer — transitions, LRU, quotas, the
     * Rule D4 eject semantics, the no-thrash walk, write-back. */
    test_f3_cache_transitions();
    test_f3_lru_eviction();
    test_f3_cross_app_eviction();
    test_f3_readahead();
    test_f3_sd_eject();
    test_f3_thrash_walk();
    test_f3_app_reset_clean();
    test_f3_dirty_eviction_writeback();
    test_f3_quota_names_app();
    test_f3_stream_table();
    /* S2: the scheduler/lifecycle stabilisation legs (audit B4/B6/M34...). */
    test_b4_slot0_claim();
    test_b6_flush_ring_overflow();
    test_m34_exclusive_active_contract();
    test_m27_launch_rollback();
    test_m27_free_all_generation();
    test_m27_align_charges_quota();
    test_b3_delay_arithmetic();
    /* S3a: the page-cache/stream/store-invalidation stabilisation leg. */
    test_m18a_dirty_flush_pin();
    test_m18b_stale_handle_aba();
    test_m18c_close_dirty_quota();
    test_m19b_closed_stream_fetch_no_leak();
    test_b8_cache_stale_after_flush();
    test_n2_handle_slot255_sweep();
    test_n2_page_cache_slot255();
#if !__has_feature(address_sanitizer)
    test_kernel_exclusive_ui_integration();
#endif

    test_drag_threshold();
    test_sdl_key_held();
    test_stray_key_release();
    test_frame_route_bezel();
    /* F5c: the Visible Degradation Contract — skeleton, [!SD] badge + chip,
     * burst drain, quota toast, flash-pressure reclaimer. */
    test_f5c_skeleton_in_place();
    /* N18 (local track): cold-window resolve contract — bottom landing,
     * bounded retry loop, on_show re-acquire. */
    test_n18_cold_resolve_lands_bottom();
    test_n18_load_retry_capped();
    test_n18_on_show_reacquires_window();
    test_f5c_sd_eject();
    test_f5c_burst_drain();
    test_f5c_quota_toast();
    test_m29a_toast_hides_after_timeout();
    test_m29b_page_violation_message_honest();
    test_m29c_first_burst_capped();
    /* Stage 3 (2-tier store): tail_*.dat flash-pressure reclaimer retired */
    /* S3b: msg_store ownership + degradation honesty (audit B5/M15/M16/
     * M20/M24). Each test is the audit's reproduce recipe. */
    test_m15_evicted_page_invisible();
    test_m16_ack_sealed_page_persisted();
    test_m20a_miss_served_synchronously_deferred();
    test_m20a_cold_acquire_no_ui_read();
    test_m20a_cold_open_shows_skeleton();
    test_m20b_page0_sd_absent_is_media_absent();
    test_m20c_spill_truncated_marker();
    test_m20d_sd_chip_with_zero_resident();
    test_m24_voice_local_id_no_stall();
    /* S4a: store records, durability and directory correctness
     * (audit M10..M14). Each test is the audit's reproduce recipe. */
    test_m10_recovery_scrubs_physical_slot();
    test_m31_wal_kind_corruption_rejected();
    test_m31_page_header_validation();
    test_m31_chat_dir_header_deterministic();
    test_m33_ui_thread_write_counted();   /* S4b: the flush-discipline counter is live */
    test_m11_echo_short_id_no_overread();
    test_m12_body_read_no_one_byte_overflow();
    /* Stage 3 (2-tier store): tail_*.dat / g_evict[4] tests retired;
     * 2-tier eviction + durability covered by test_stage3_2tier_durability(). */
    test_m14a_wal_dirty_survives_failed_write();
    test_m14b_wal_overflow_preserves_undrained();
    /* Stage 3 (2-tier store): g_evict / tail_*.dat / flash-pressure retired */

    /* Hermetic exit (F5b): the Core-0 worker thread flushes store state
     * asynchronously; a tail mirror or WAL write landing after the last
     * test's reset would leak into the next run — a stale tail_<uid>.dat
     * resurrects phantom messages in derive_cold(). Drain while the
     * system is up, join the worker (no write can follow the join), then
     * delete everything the store could have written. */
    msg_store_service_sync();
    dp_kernel_shutdown();          /* joins the io worker thread */
    /* F7: the load harness runs with the kernel down — its profiles act
     * as the worker through the documented test seams, so they are
     * deterministic and need no network, device or simulator. */
    n_fail += load_harness_run();
    msg_store_reset(true);         /* delete every registered file */
    hal_storage_remove(HAL_STORAGE_USER, TEST_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_USER, TEST_STORE_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_USER, "store_test.tmp");
    hal_storage_remove(HAL_STORAGE_USER, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_USER, MSG_STORE_WAL_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_SYSTEM, TEST_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, TEST_STORE_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH ".repair");

    printf("test-host: %d passed, %d failed\n", n_pass, n_fail);
    if (n_fail > 0) {
        return 1;
    }
    printf("PASS\n");
    return 0;
}

