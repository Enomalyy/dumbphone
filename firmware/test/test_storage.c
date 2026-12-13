/* test_storage.c — storage_device / hal_posixio / flash+SD tiers and the
 * filesystem-reality (N7) tests. Split from test_host.c by subsystem
 * (local track); shared declarations live in test_host_internal.h.
 * Pure code-move. */
#include "test_host_internal.h"

/* === Virtual flash/SD device model (issue #50) ============================ */

#include <sys/stat.h>
#include <unistd.h>
#include "../host/src/storage_device.h"
#include "../host/include/dp_sim_clock.h"
#include "../host/include/dp_diag.h"

void test_storage_device_cap(void)
{
    /* Capacity: writes that would push the user partition over the cap are
     * refused (ENOSPC), and the device reports what it actually holds. */
    storage_device_set_config(/*flash=*/1024, 0, 1, 0, "data-device-test");
    storage_device_reset_stats();
    mkdir("data-device-test", 0755);
    mkdir("data-device-test/user", 0755);
    mkdir("data-device-test/system", 0755);

    /* Survive the cap: a 700-byte file fits under the 1024-byte cap. */
    char buf[700] = {0};
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "big", buf, sizeof buf) == 0,
          "write under the cap succeeds");

    /* A second write would push past 1024 bytes -> ENOSPC. */
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "big2", buf, sizeof buf) != 0,
          "write past the flash cap fails (ENOSPC)");
    CHECK(storage_device_over_cap_events() > 0,
          "ENOSPC is counted as an over-cap event");

    /* Wear counter rose. */
    CHECK(storage_device_wear_writes() > 0, "writes are counted");

    /* Free space shrinks as files land. */
    uint64_t free_now = storage_device_free(0);
    CHECK(free_now > 0 && free_now < 1024 && free_now == 1024 - 700,
          "free space is reported under the cap");

    /* Remove the user's files while the config still points at the test
     * directory, then restore the default config so later tests see the
     * stock device. */
    hal_storage_remove(HAL_STORAGE_USER, "big");
    hal_storage_remove(HAL_STORAGE_USER, "big2");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test/user");
    rmdir("data-device-test/system");
    rmdir("data-device-test");
}

/* Fill to 100%: the next write is refused (ENOSPC) and the free space is
 * exactly zero — the full-flash state the Storage page surfaces. */
void test_storage_device_full(void)
{
    storage_device_set_config(/*flash=*/4096, 0, 1, 0, "data-device-test-full");
    storage_device_reset_stats();
    mkdir("data-device-test-full", 0755);
    mkdir("data-device-test-full/user", 0755);
    mkdir("data-device-test-full/system", 0755);

    char big[4000] = {1};
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "big", big, sizeof big) == 0,
          "a 4000-byte fill fits under the 4096-byte cap");

    CHECK(storage_device_free(0) == 4096 - 4000,
          "free space is exactly what remains");
    CHECK(storage_device_check_write(0, 4000, 96) == 0,
          "the remaining 96 bytes are allowed");
    CHECK(storage_device_check_write(0, 4000, 97) != 0,
          "one byte past the cap is refused");
    CHECK(storage_device_free(0) == 96,
          "free space does not wobble after a refusal");

    hal_storage_remove(HAL_STORAGE_USER, "big");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test-full/user");
    rmdir("data-device-test-full/system");
    rmdir("data-device-test-full");
}

/* A 32 GB card reports its honest capacity; a 0-byte sparse file must not
 * be mistaken for a full card, and the last byte is refused. */
void test_storage_device_sd_sparse(void)
{
    storage_device_set_config(0, 32ULL * 1024 * 1024 * 1024, 1, 0,
                              "data-device-test-sd32");
    storage_device_reset_stats();
    mkdir("data-device-test-sd32", 0755);
    mkdir("data-device-test-sd32/sd", 0755);

    uint64_t cap = 32ULL * 1024 * 1024 * 1024;
    CHECK(storage_device_free(1) == cap,
          "a fresh 32 GB card reports its full capacity (sparse = 0 used)");
    CHECK(storage_device_check_write(1, cap - 1, 1) == 0,
          "the last byte of the card is allowed");
    CHECK(storage_device_check_write(1, cap - 1, 2) != 0,
          "one byte past the card is refused");

    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test-sd32/sd");
    rmdir("data-device-test-sd32");
}

/* S1 / B1 — the STRUCTURAL guard against the positional-write class.
 *
 * The device backends zero-fill the gap between a file's end and a write
 * offset; the bug (audit B1) measured that end with ftello() right after
 * fopen("r+b") — which sits at 0 — so a write at page 5 zero-filled pages
 * 0..4. The host never ran that code (sparse files read back as zeros),
 * which is how 3 784 green checks missed it. This test drives the SAME
 * shared implementation (hal/hal_posixio.c) the three backends now call:
 * write page 0, write page 5, read page 0 back. It fails against the
 * ftello-at-0 gap fill and passes against the SEEK_END one. */
void test_posixio_gap_zero_fill(void)
{
    const char *dir = "data-s1-posixio";
    char fp[128];
    mkdir(dir, 0755);
    mkdir("data-s1-posixio/wa", 0755);
    snprintf(fp, sizeof fp, "%s/wa/chat_s1.dat", dir);

    static uint8_t page0[4096], page5[4096], back[4096];
    static uint8_t scratch[512];
    memset(page0, 0xA5, sizeof page0);
    memset(page5, 0x5C, sizeof page5);
    remove(fp);

    /* Half 1 — the zero-fill (the audit's B1 proper): page 0 first, then
     * page 5; the gap between must be zero-filled WITHOUT touching page
     * 0. The parent directory exists here, so this isolates the fill. */
    CHECK(dp_posix_write_at_path(fp, 0, page0, sizeof page0, scratch,
                                 sizeof scratch) == 0,
          "S1-posixio: page 0 writes into a fresh file");
    CHECK(dp_posix_write_at_path(fp, 5u * 4096u, page5, sizeof page5,
                                 scratch, sizeof scratch) == 0,
          "S1-posixio: page 5 writes past end-of-file");

    /* The gap is materialised: the file is 6 pages long, and the gap's
     * last byte (page 5's first byte minus one) is zero. */
    size_t got = 0;
    struct stat st;
    CHECK(stat(fp, &st) == 0 && (size_t)st.st_size == 6u * 4096u,
          "S1-posixio: the file is 6 pages long after the page-5 write");
    CHECK(dp_posix_read_at_path(fp, 5u * 4096u - 1u, back, 1, &got) == 0 &&
              got == 1 && back[0] == 0x00,
          "S1-posixio: the gap is zero-filled");

    /* THE regression: page 0 must survive the page-5 write. */
    memset(back, 0xFF, sizeof back);
    CHECK(dp_posix_read_at_path(fp, 0, back, sizeof back, &got) == 0 &&
              got == sizeof back && memcmp(back, page0, sizeof back) == 0,
          "S1-posixio: page 0 survives a write at page 5 (B1)");

    /* Page 5 reads back whole, and a short read at EOF is success. */
    memset(back, 0xFF, sizeof back);
    CHECK(dp_posix_read_at_path(fp, 5u * 4096u, back, sizeof back, &got) == 0 &&
              got == sizeof back && memcmp(back, page5, sizeof back) == 0,
          "S1-posixio: page 5 reads back intact");
    CHECK(dp_posix_read_at_path(fp, 6u * 4096u, back, sizeof back, &got) == 0 &&
              got == 0,
          "S1-posixio: a read past EOF is a successful short read");

    /* Half 2 — the missing parent directory (B1's other face): the
     * device backends fopen("w+b") a path under /sdcard/wa/ (littlefs)
     * or a nested simulated path (host) without creating the directory,
     * so the very first write of a fresh store fails. The open wrapper
     * must mkdir the parents. */
    remove(fp);
    rmdir("data-s1-posixio/wa");
    CHECK(dp_posix_write_at_path(fp, 0, page0, sizeof page0, scratch,
                                 sizeof scratch) == 0,
          "S1-posixio: a write creates missing parent directories (B1)");
    CHECK(dp_posix_read_at_path(fp, 0, back, sizeof back, &got) == 0 &&
              got == sizeof back && memcmp(back, page0, sizeof back) == 0,
          "S1-posixio: the created file reads back whole");

    remove(fp);
    rmdir("data-s1-posixio/wa");
    rmdir(dir);
}

/* ------------------------------------------------------------------ */
/* M21 — host paged-write fidelity. Two host-only gaps the audit found:
 *  (1) write_at_impl skipped storage_device_check_write(), so a positional
 *      write that grows the volume past its cap was never refused — the
 *      device's storage_service gate is untested on the host.
 *  (2) write_at_impl charged dp_sim_clock_charge_io() on top of the charge
 *      storage_device_tick_write() already makes, double-billing every
 *      paged write's latency.
 * Both are locked here: a paged write past the cap is refused, and one SD
 * paged write bills the sim clock exactly once.                       */
/* ------------------------------------------------------------------ */
void test_m21_host_paged_write_fidelity(void)
{
    static uint8_t buf[4096];
    const char *dir = "data-m21-fidelity";
    char path[80];

    /* Clean any state a previous run left behind. remove()/rmdir() are the
     * tests' cleanup vocabulary (this file has no recursive rm); every call
     * is a harmless no-op when the path is absent. */
    remove("data-m21-fidelity/user/m21.bin");
    remove("data-m21-fidelity/sd/m21-charge.bin");

    /* (1) ENOSPC: a paged write that would grow the volume past its cap is
     * refused, exactly like the device. Cap = 8 KiB = two pages. */
    storage_device_set_config(8192, 0, 1, 0, dir);
    storage_device_ensure_dirs();
    memset(buf, 0xAB, sizeof buf);
    /* Paths are relative to the tier root: the host backend prefixes
     * part_dir() (data-m21-fidelity/user, .../sd) onto them. */
    snprintf(path, sizeof path, "m21.bin");
    CHECK(hal_storage_write_at(HAL_STORAGE_USER, path, 0, buf, 4096) == 0,
          "M21: first page within the cap writes");
    CHECK(hal_storage_write_at(HAL_STORAGE_USER, path, 4096, buf, 4096) == 0,
          "M21: second page reaches the cap exactly");
    CHECK(hal_storage_write_at(HAL_STORAGE_USER, path, 8192, buf, 4096) == -1,
          "M21: a paged write past the cap is refused (ENOSPC)");

    /* (2) single charge: one SD paged write bills the sim clock once.
     * A 4096-byte SD write is 900 + 3200*1 = 4100 us; write #1 of the
     * frame draws no controller-GC spike. */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);          /* bill the worker, not the UI */
    snprintf(path, sizeof path, "m21-charge.bin");
    CHECK(hal_storage_write_at(HAL_STORAGE_SD, path, 0, buf, 4096) == 0,
          "M21: SD paged write succeeds");
    uint64_t worker_us = dp_sim_clock_frame_worker_us();
    CHECK(worker_us == 4100,
          "M21: a paged SD write is charged exactly once (4100us, not 8200)");

    remove("data-m21-fidelity/user/m21.bin");
    remove("data-m21-fidelity/sd/m21-charge.bin");
    rmdir("data-m21-fidelity/user");
    rmdir("data-m21-fidelity/sd");
    rmdir("data-m21-fidelity/system");
    rmdir("data-m21-fidelity");
    storage_device_set_config(0, 0, 1, 0, NULL);
}

/* ------------------------------------------------------------------ */
/* B2 — the flash tier is the littlefs USER partition, not the NVS     */
/* SYSTEM blob. msg_store routes its WAL, tail mirrors and sealed-page */
/* staging through flash_part(). On the ESP32-S3 HAL_STORAGE_SYSTEM is */
/* the 64 KB NVS settings area (15-char keys): a 64 KB wal.log and a   */
/* 17-char tail_<uid8>.dat key do not fit there, and nvs_info() reads  */
/* zero free bytes, pinning flash-pressure reclamation at 100%. The    */
/* canonical flash tier is hal_storage_part_of_tier(DP_TIER_FLASH),    */
/* which every backend serves from HAL_STORAGE_USER.                   */
/*                                                                     */
/* This does NOT reproduce as a functional fault on the host: there is */
/* no NVS backend here, HAL_STORAGE_SYSTEM is an ordinary directory,   */
/* and hal_storage_info() reads the same whole-flash volume for both   */
/* tiers, so pressure behaves identically either way. What the host    */
/* CAN show is the misrouting itself — the WAL landing in the SYSTEM   */
/* directory instead of the USER tier the rest of the system treats as */
/* flash. This test pins the routing to the canonical tier.            */
/* ------------------------------------------------------------------ */
void test_b2_flash_tier_routing(void)
{
    static uint8_t payload[64];
    msg_store_init();   /* idempotent: guarantees the store is up */
    storage_device_set_config(0, 8 * 1024 * 1024, 1, 0, "data-b2-tier");
    storage_device_ensure_dirs();
    msg_store_reset(true);   /* clean WAL / staging state for this test */
    /* Our own WAL path so the assertion is deterministic and the cleanup
     * exact; the default is restored afterwards. */
    msg_store_set_paths("b2_test_wal.log", NULL);

    memset(payload, 0x5A, sizeof payload);
    CHECK(msg_store_wal_append(DP_WAL_KIND_CHAT, payload, sizeof payload) == 0,
          "B2: the WAL record appends");
    msg_store_service_sync();   /* flush_pass drains the slot to flash_part() */

    size_t len = 0;
    hal_storage_part_t flash_tier = hal_storage_part_of_tier(DP_TIER_FLASH);
    CHECK(hal_storage_size(flash_tier, "b2_test_wal.log", &len) == 0 && len > 0,
          "B2: the WAL lives on the flash tier (USER littlefs), not SYSTEM");
    CHECK(hal_storage_size(HAL_STORAGE_SYSTEM, "b2_test_wal.log", &len) != 0,
          "B2: the WAL is absent from the SYSTEM tier");

    hal_storage_remove(flash_tier, "b2_test_wal.log");
    hal_storage_remove(HAL_STORAGE_SYSTEM, "b2_test_wal.log");
    msg_store_set_paths(MSG_STORE_WAL_PATH, NULL);
    msg_store_reset(true);
    storage_device_set_config(0, 0, 1, 0, NULL);
    rmdir("data-b2-tier/user");
    rmdir("data-b2-tier/system");
    rmdir("data-b2-tier/sd");
    rmdir("data-b2-tier");
}

/* M23: the CHAT journal record is staged in a fixed buffer before it is
 * appended to the WAL. store_journal()/store_journal_row() encoded it into
 * a uint8_t pl[128], but enc_chat() emits up to ~271 bytes for a realistic
 * Hebrew row (id[64] + name[64] + last[128] + time[8], each length-prefixed,
 * plus flags and unread) — so a wide Hebrew snippet was silently dropped and
 * the row never came back across a reboot. */
static void fill_hebrew(char *dst, size_t cap, size_t want)
{
    /* Alef (U+05D0 = D7 90 in UTF-8) repeated to a target byte width, so
     * the encoded record size is deterministic without hand-counting
     * glyphs. Two bytes per char; round the target down to whole chars. */
    size_t i = 0;
    if (want > cap - 1) {
        want = cap - 1;
    }
    want &= ~(size_t)1;
    while (i + 2 <= want) {
        dst[i++] = (char)'\xD7';
        dst[i++] = (char)'\x90';
    }
    dst[i] = '\0';
}

void test_m23_journal_hebrew_chat(void)
{
    ui_chat_t row;
    bool rsms;
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0, "M23: fresh store");

    /* The audit's worst case: a 60-byte id, a 50-byte name and a Hebrew
     * snippet at the chat header's 95-byte cap — 94 B (47 Alefs), the
     * largest whole-glyph width under it. The CHAT record encodes to
     * ~220 bytes, well past the old 128-byte staging buffer. */
    char id[64];
    memset(id, '9', 60);
    id[60] = '\0';
    tr_event_t e = ev_chat(id, "");
    fill_hebrew(e.name, sizeof e.name, 50);
    fill_hebrew(e.last, sizeof e.last, 94);
    snprintf(e.time, sizeof e.time, "12:34");
    e.unread = 3;

    CHECK(strlen(e.name) == 50 && strlen(e.last) == 94,
          "M23: the Hebrew fields are the intended widths");
    CHECK(store_journal(&e) == 0,
          "M23: a wide Hebrew CHAT row journals instead of being dropped");

    /* Power-cycle: the WAL mirror drains, RAM is gone, and the row must
     * come back through the CHAT-record replay. */
    store_test_reboot();
    chat_uid_t uid = model_chat_uid_by_id(e.chat_id);
    CHECK(uid != DP_CHAT_UID_NONE, "M23: the chat survives the reboot");
    CHECK(model_chat_get(uid, &row, &rsms) == 0 &&
          strcmp(row.last, e.last) == 0,
          "M23: the Hebrew snippet survives the reboot");
    CHECK(model_chat_get(uid, &row, &rsms) == 0 &&
          strcmp(row.name, e.name) == 0,
          "M23: the Hebrew name survives the reboot");
}

/* #38: the eject lifecycle, at the hal_storage SD tier. An ejected card
 * refuses writes with the device's own answer, reads report absence, info
 * reports the card gone, and a re-inserted card restores everything. */
void test_sd_tier_eject(void)
{
    storage_device_set_config(0, 32768, 1, 0, "data-sd-tier-eject-test");
    storage_device_reset_stats();
    mkdir("data-sd-tier-eject-test", 0755);
    mkdir("data-sd-tier-eject-test/sd", 0755);

    static uint8_t blob[256];
    memset(blob, 0x5A, sizeof blob);

    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob) == 0,
          "SD write lands while the card is present");
    size_t sz = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob, &sz) == 0 && sz == sizeof blob,
          "SD read reports the file while present");
    uint64_t free_now = 0, total_now = 0;
    CHECK(hal_storage_info(HAL_STORAGE_SD, &free_now, &total_now) == 0,
          "SD info is honest while present");
    CHECK(total_now == 32768ULL && free_now == 32768ULL - sizeof blob,
          "SD info reports the real total and free");

    storage_device_sd_eject();

    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob) != 0,
          "SD write is refused after eject");
    CHECK(hal_storage_read_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob, &sz) != 0,
          "SD read reports absence after eject");
    size_t absent_size = 0;
    CHECK(hal_storage_size(HAL_STORAGE_SD, "a.bin", &absent_size) != 0,
          "SD size reports absence after eject");
    CHECK(storage_device_sd_used() == 0,
          "SD usage reads as zero after eject");
    CHECK(hal_storage_append(HAL_STORAGE_SD, "a.bin", blob, 16) != 0,
          "SD append is refused after eject");
    CHECK(hal_storage_rename(HAL_STORAGE_SD, "a.bin", "b.bin") != 0,
          "SD rename is refused after eject");
    CHECK(hal_storage_remove(HAL_STORAGE_SD, "a.bin") != 0,
          "SD remove is refused after eject");
    CHECK(hal_storage_info(HAL_STORAGE_SD, &free_now, &total_now) != 0,
          "SD info reports the card gone after eject");
    CHECK(free_now == 0 && total_now == 0, "absent card reports zeros");
    uint64_t cap_gone = 0;
    CHECK(hal_storage_capacity(HAL_STORAGE_SD, &cap_gone) != 0,
          "SD capacity reports -1 (nothing to hold) after eject");
    CHECK(cap_gone == 0, "absent card holds nothing");

    storage_device_sd_insert();

    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "b.bin", blob, sizeof blob) == 0,
          "SD write succeeds after re-insert");
    CHECK(hal_storage_info(HAL_STORAGE_SD, &free_now, &total_now) == 0,
          "SD info is honest again after re-insert");
    CHECK(total_now == 32768ULL, "the re-inserted card reports its capacity");

    hal_storage_remove(HAL_STORAGE_SD, "a.bin");
    hal_storage_remove(HAL_STORAGE_SD, "b.bin");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-sd-tier-eject-test/sd");
    rmdir("data-sd-tier-eject-test");
}

/* #38: the capacity budget is what is actually on the device. A sibling
 * file in the flash volume is included in the figure — the old
 * device_cap/2 guess claimed half the whole card whether or not real data
 * was on it. */
void test_capacity_accounts_siblings(void)
{
    storage_device_set_config(100 * 1024, 0, 1, 0, "data-capacity-siblings-test");
    storage_device_reset_stats();
    mkdir("data-capacity-siblings-test", 0755);
    mkdir("data-capacity-siblings-test/user", 0755);
    mkdir("data-capacity-siblings-test/system", 0755);

    uint8_t junk[10 * 1024];
    memset(junk, 0xA5, sizeof junk);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, sizeof junk) == 0,
          "the sibling file lands");

    uint64_t cap = 0;
    CHECK(hal_storage_capacity(HAL_STORAGE_USER, &cap) == 0,
          "capacity is honest for the volume it reports");
    uint64_t expected = (100 * 1024 - sizeof junk) / 2;
    CHECK(cap == expected,
          "capacity is (free - 0)/2 with the sibling included");

    /* And after the journal is written on top, the figure shrinks the same
     * way (the store packs the journal against what is actually there). */
    hal_storage_write_file(HAL_STORAGE_USER, "more", junk, sizeof junk);
    CHECK(hal_storage_capacity(HAL_STORAGE_USER, &cap) == 0,
          "capacity re-reads honestly");
    uint64_t expected2 = (100 * 1024 - 2 * sizeof junk) / 2;
    CHECK(cap == expected2, "second sibling lands in the figure too");

    hal_storage_remove(HAL_STORAGE_USER, "junk");
    hal_storage_remove(HAL_STORAGE_USER, "more");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-capacity-siblings-test/user");
    rmdir("data-capacity-siblings-test/system");
    rmdir("data-capacity-siblings-test");
}

/* Phase 2 gate item 1: the virtual I/O latency clock. A 4 KB UI-thread flash
 * read must assert frame_ui_stall_us >= 260 and survive the 1000 µs budget;
 * the accumulator resets per frame; an over-budget frame trips the gate. */
void test_sim_hal_contracts(void)
{
    storage_device_set_config(0, 0, 1, 0, "data-sim-clock-test");
    storage_device_reset_stats();
    mkdir("data-sim-clock-test", 0755);
    mkdir("data-sim-clock-test/user", 0755);
    mkdir("data-sim-clock-test/system", 0755);

    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();

    /* A 4 KB flash write on a worker charges the worker accumulator, not the UI one. */
    char buf[4096];
    memset(buf, 0xAB, sizeof buf);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "sim-clock", buf, sizeof buf) == 0,
          "4 KB file lands on flash");
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "worker-side write does not count as UI stall");
    CHECK(dp_sim_clock_frame_worker_us() > 0,
          "worker-side write charges the worker accumulator");

    /* Frame boundary, then a read on the flagged UI thread. */
    dp_sim_clock_begin_frame();
    dp_sim_clock_set_ui_thread(true);
    size_t n = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "sim-clock", buf, sizeof buf, &n) == 0,
          "4 KB file reads back");
    CHECK(n == 4096, "read 4 KB file");
    CHECK(dp_sim_clock_frame_ui_stall_us() >= 260,
          "4 KB UI-thread flash read charges >= 260 µs");
    CHECK(dp_sim_clock_assert_frame_budget() == 0,
          "4 KB read stays within the 1000 µs UI budget");

    /* The clock is reset per frame. */
    dp_sim_clock_begin_frame();
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "frame accumulators reset at the frame boundary");

    /* An over-budget frame fails the gate and is recorded. */
    dp_sim_clock_charge_io(DP_TIER_FLASH, false, 8 * 4096, true);
    /* 32 KB reads: 120 + 35 * 32 = 1240 µs */
    CHECK(dp_sim_clock_assert_frame_budget() != 0,
          "assert_frame_budget fails above the 1000 µs budget");
    dp_sim_clock_begin_frame();
    CHECK(dp_sim_clock_peak_ui_stall_us() >= 1240,
          "peak records the over-budget frame");
    CHECK(dp_sim_clock_ui_stall_violations() >= 1,
          "over-budget frame is counted as a violation");

    /* Phase 2 gate item 2 (hal_flash_map_ro): the two T9 partitions map
     * with a stable pointer, validate as dictionaries, and a third distinct
     * partition is refused (the MMU cap from docs/constraints.json). */
    size_t en_len = 0, he_len = 0;
    const uint8_t *en = (const uint8_t *)hal_flash_map_ro("t9_dict", &en_len);
    const uint8_t *he = (const uint8_t *)hal_flash_map_ro("t9_dict_he", &he_len);
    if (en && he) {
        CHECK(en_len > 0 && he_len > 0,
              "partitions map with a non-zero length");
        CHECK(memcmp(en, "T9D1", 4) == 0, "t9_dict: valid T9D1 magic");
        CHECK(memcmp(he, "T9D1", 4) == 0, "t9_dict_he: valid T9D1 magic");
        t9_dict_t en_d, he_d;
        CHECK(t9_dict_open(&en_d, en, en_len) == T9_DICT_OK,
              "t9_dict: the mapped partition opens");
        CHECK(t9_dict_open(&he_d, he, he_len) == T9_DICT_OK,
              "t9_dict_he: the mapped partition opens");
        CHECK(en_d.word_count > 0 && en_d.word_count < 1000000,
              "t9_dict: a sane word count");
        CHECK(he_d.word_count > 0 && he_d.word_count < 1000000,
              "t9_dict_he: a sane word count");
        CHECK(en_d.lang == 0, "t9_dict: it is the latin partition");
        CHECK(he_d.lang == 1, "t9_dict_he: it is the hebrew partition");
        CHECK(hal_flash_map_ro("t9_dict_fr", NULL) == NULL,
              "a third distinct partition is refused (the cap)");
        CHECK(hal_flash_map_ro("t9_dict", NULL) == en,
              "a re-ask of the same partition is stable");
        CHECK(hal_flash_map_ro("t9_dict_he", NULL) == he,
              "the second partition is NOT the first");
    } else {
        printf("[test] partition blobs absent (run `just t9-dict` / `just t9-dict-he`) - "
               "partition contract skipped\n");
        CHECK(hal_flash_map_ro("t9_dict_fr", NULL) == NULL,
              "a third distinct partition is refused (absent blobs)");
    }

    /* ---- Phase 2 gate item 4, half A: JSON -> HAL routing -----------
     * The browser's pointer/key messages arrive as JSON on the frame
     * server's WebSocket. frame_route_message() is the display-free half of
     * that server (shared object with dumbphone-desktop), so the exact
     * coordinates it derives are asserted here: window pixels in, panel
     * pixels at the injection seam out. A panel at (0,0) with scale 1.0 is
     * the window == panel case; the mapping is exercised again with a
     * scale/offset below. */
    {
        hal_stub_reset();
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);

        uint16_t tx, ty;
        bool tdown;
        hal_key_t k;
        bool kdown;

        CHECK(frame_route_message("{\"down\":true,\"x\":160,\"y\":300}",
                                  strlen("{\"down\":true,\"x\":160,\"y\":300}")),
              "route: pointerdown is consumed");
        CHECK(hal_stub_touch_count() == 1, "route: pointerdown injects one touch");
        CHECK(hal_stub_touch_at(0, &tx, &ty, &tdown) && tx == 160 && ty == 300 && tdown,
              "route: pointerdown lands at exactly (160,300) as a press");

        CHECK(frame_route_message("{\"move\":true,\"x\":160,\"y\":180}",
                                  strlen("{\"move\":true,\"x\":160,\"y\":180}")),
              "route: pointermove is consumed");
        CHECK(hal_stub_touch_count() == 2, "route: pointermove injects one touch");
        CHECK(hal_stub_touch_at(1, &tx, &ty, &tdown) && tx == 160 && ty == 180 && tdown,
              "route: pointermove lands at exactly (160,180) as a press");

        CHECK(frame_route_message("{\"up\":true,\"x\":160,\"y\":180}",
                                  strlen("{\"up\":true,\"x\":160,\"y\":180}")),
              "route: pointerup is consumed");
        CHECK(hal_stub_touch_count() == 3, "route: pointerup injects one touch");
        CHECK(hal_stub_touch_at(2, &tx, &ty, &tdown) && tx == 160 && ty == 180 && !tdown,
              "route: pointerup lands at exactly (160,180) as a release");
        CHECK(hal_stub_overflow_count() == 0, "route: no event was dropped");

        /* Drain the ring through the real consumer: down -> move -> up. */
        hal_input_event_t ev;
        CHECK(hal_input_poll(&ev) && ev.type == HAL_INPUT_TOUCH_DOWN &&
              ev.u.touch.x == 160 && ev.u.touch.y == 300,
              "route: the queued first event is TOUCH_DOWN at (160,300)");
        CHECK(hal_input_poll(&ev) && ev.type == HAL_INPUT_TOUCH_MOVE &&
              ev.u.touch.x == 160 && ev.u.touch.y == 180,
              "route: the queued second event is TOUCH_MOVE at (160,180)");
        CHECK(hal_input_poll(&ev) && ev.type == HAL_INPUT_TOUCH_UP &&
              ev.u.touch.y == 180,
              "route: the queued third event is TOUCH_UP");

        /* Keys: the browser sends UPPERCASE names with down true/false. */
        hal_stub_reset();
        CHECK(frame_route_message("{\"key\":\"UP\",\"down\":true}",
                                  strlen("{\"key\":\"UP\",\"down\":true}")),
              "route: keydown is consumed");
        CHECK(frame_route_message("{\"key\":\"UP\",\"down\":false}",
                                  strlen("{\"key\":\"UP\",\"down\":false}")),
              "route: keyup is consumed");
        CHECK(hal_stub_key_count() == 2, "route: keydown+keyup inject two keys");
        CHECK(hal_stub_key_at(0, &k, &kdown) && k == HAL_KEY_UP && kdown,
              "route: keydown injects HAL_KEY_UP down");
        CHECK(hal_stub_key_at(1, &k, &kdown) && k == HAL_KEY_UP && !kdown,
              "route: keyup injects HAL_KEY_UP up");

        /* A digit and a legacy bezel id: the first routes as a key, the
         * second falls through to the caller's bezel path. */
        hal_stub_reset();
        CHECK(frame_route_message("{\"key\":\"DIGIT_5\",\"down\":true}",
                                  strlen("{\"key\":\"DIGIT_5\",\"down\":true}")) &&
              hal_stub_key_at(0, &k, &kdown) && k == HAL_KEY_DIGIT_5 && kdown,
              "route: DIGIT_5 names the keypad key");
        CHECK(!frame_route_message("{\"key\":\"call\",\"down\":true}",
                                   strlen("{\"key\":\"call\",\"down\":true}")),
              "route: a lowercase legacy bezel id falls through to the bezel path");
        CHECK(!frame_route_message("{\"tap\":true,\"x\":10,\"y\":10}",
                                   strlen("{\"tap\":true,\"x\":10,\"y\":10}")),
              "route: the legacy tap is NOT consumed (falls through)");

        /* Window -> panel mapping with a bezel: panel at (40,60), scale 2. */
        hal_stub_reset();
        frame_route_set_window(800, 1000);
        frame_route_set_panel(40, 60, 2.0f);
        frame_route_message("{\"down\":true,\"x\":360,\"y\":660}",
                            strlen("{\"down\":true,\"x\":360,\"y\":660}"));
        CHECK(hal_stub_touch_at(0, &tx, &ty, &tdown) && tx == 160 && ty == 300,
              "route: (360,660) window with a (40,60)@2x panel is (160,300)");
        /* Clamped into the panel, never past it (window == panel, no bezel). */
        hal_stub_reset();
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);
        frame_route_message("{\"down\":true,\"x\":99999,\"y\":99999}",
                            strlen("{\"down\":true,\"x\":99999,\"y\":99999}"));
        CHECK(hal_stub_touch_at(0, &tx, &ty, &tdown) &&
              tx == (uint16_t)(ui_geom_w() - 1) && ty == (uint16_t)(ui_geom_h() - 1),
              "route: an off-frame point clamps to the panel's last pixel");
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);
        hal_stub_reset();
        while (hal_input_poll(&ev)) { }
    }

    /* ---- Phase 2 gate item 4, half B: the drag scrolls, the row does not
     * activate. Driven through the production input chain: JSON ->
     * frame_route -> hal_input ring -> ui_input_poll() (the shell's own
     * drain, which owns the touch state the LVGL indev reads) -> LVGL
     * pointer indev -> rows_box scroll target -> on_row_tap's press_moved
     * gate. A list shorter than the box cannot scroll, so the chat list is
     * populated past a screenful first. */
    {
        test_shell_ensure_init();
        test_sync_reset();
        lv_obj_add_flag(ui_home_root(), LV_OBJ_FLAG_HIDDEN);

        for (int i = 0; i < 9; i++) {
            char id[16], name[24], last[32];
            snprintf(id, sizeof id, "drag%d", i);
            snprintf(name, sizeof name, "Chat %d", i);
            snprintf(last, sizeof last, "message %d", i);
            tr_event_t ce = ev_chat(id, name);
            snprintf(ce.last, sizeof ce.last, "%s", last);
            snprintf(ce.time, sizeof ce.time, "20:0%d", i);
            sync_apply(&ce);
        }
        ui_shell_request_screen(UI_SCREEN_CHATLIST);
        ui_shell_run_iteration();

        list_page_t *p = ui_messaging_page();
        lv_obj_t *rows = p ? ui_list_rows_box(p) : NULL;
        CHECK(rows != NULL, "drag-scroll: chatlist page has rows");
        CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST,
              "drag-scroll: CHATLIST is the active screen");
        int overflow_before = (int)lv_obj_get_scroll_bottom(rows);
        CHECK(overflow_before > 0,
              "drag-scroll: the row area overflows its box (content scrolls)");

        int sel_before = (int)ui_list_sel(p);
        int sy_before = (int)lv_obj_get_scroll_y(rows);

        /* The arc a finger makes on a list: press on a row, drag up past the
         * dead zone across two frames, release. Fed through the real JSON
         * router so the coordinates are the browser's, not the test's. */
        hal_stub_reset();
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);
        static const char *const drag_msgs[] = {
            "{\"down\":true,\"x\":160,\"y\":300}",
            "{\"move\":true,\"x\":160,\"y\":240}",
            "{\"move\":true,\"x\":160,\"y\":180}",
            "{\"up\":true,\"x\":160,\"y\":180}",
        };
        lv_indev_t *indev = lv_indev_get_next(NULL);
        CHECK(indev != NULL, "drag-scroll: the shell's pointer indev exists");
        int sy_mid = sy_before;
        for (size_t i = 0; i < sizeof drag_msgs / sizeof drag_msgs[0]; i++) {
            CHECK(frame_route_message(drag_msgs[i], strlen(drag_msgs[i])),
                  "drag-scroll: every drag message is routed");
            ui_input_poll();      /* HAL ring -> the touch state the indev reads */
            lv_indev_read(indev); /* the same read the indev's timer performs   */
            if (i + 1 == 3) {
                sy_mid = (int)lv_obj_get_scroll_y(rows);   /* before the release */
            }
        }

        int sel_after = (int)ui_list_sel(p);
        int sy_after = (int)lv_obj_get_scroll_y(rows);
        printf("drag-scroll: rows box %ld px, content overflow %d px, "
               "scroll_y %d -> %d -> %d, selection %d -> %d\n",
               (long)lv_obj_get_height(rows), overflow_before,
               sy_before, sy_mid, sy_after, sel_before, sel_after);

        CHECK(sy_mid != sy_before,
              "drag-scroll: the row area scrolled while the finger was down");
        CHECK(sel_after == sel_before,
              "drag-scroll: the touched row was not activated by the drag");
        CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST,
              "drag-scroll: the drag did not navigate");

        /* The throw animation outlives the test's indev work; stop it so no
         * later read runs against a deleted target. */
        lv_anim_delete_all();
        test_sync_reset();
        ui_shell_request_screen(UI_SCREEN_HOME);
        ui_shell_run_iteration();
    }

    /* Leave the test's global state as we found it. */
    dp_sim_clock_set_ui_thread(false);
    hal_storage_remove(HAL_STORAGE_USER, "sim-clock");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-sim-clock-test/user");
    rmdir("data-sim-clock-test/system");
    rmdir("data-sim-clock-test");
}

static void *sim_clock_worker_fn(void *arg)
{
    (void)arg;
    /* The worker reads the same global, but its own per-thread flag is
     * never true: the charge lands in the worker accumulator. */
    dp_sim_clock_charge_io(DP_TIER_FLASH, false, 1024,
                           dp_sim_clock_ui_thread_active());
    return NULL;
}

/* M3-R3: the clock charges erase spikes per accumulated 4 KB page (not per
 * call), attributes I/O to the thread that did it (_Thread_local), restores
 * a nested UI flag, and the WASM pump runs the same per-frame clock. */
void test_sim_clock_pages_and_threads(void)
{
    /* --- 1. spike cadence: per 4 KB page, carried across calls -------- */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    dp_sim_clock_charge_io(DP_TIER_FLASH, true, 512ULL * 1024ULL, false);
    CHECK(dp_sim_clock_frame_worker_us() == 128ULL * 2200ULL + 8ULL * 40000ULL,
          "512 KB write: 128 pages -> 281,600 base + 8 spikes x 40,000 = 601,600 us");

    /* Sixteen 4 KB writes in any grouping: identical totals. */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    for (int i = 0; i < 16; i++) {
        dp_sim_clock_charge_io(DP_TIER_FLASH, true, 4096, false);
    }
    CHECK(dp_sim_clock_frame_worker_us() == 16ULL * 2200ULL + 40000ULL,
          "16 x 4 KB in sixteen calls: 16 pages -> one 40,000 us spike");

    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    dp_sim_clock_charge_io(DP_TIER_FLASH, true, 16ULL * 4096ULL, false);
    CHECK(dp_sim_clock_frame_worker_us() == 16ULL * 2200ULL + 40000ULL,
          "16 x 4 KB in one call: identical total (same 16 pages, one spike)");

    /* 15 writes stay spike-free; exactly the 16th page fires one. */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    for (int i = 0; i < 15; i++) {
        dp_sim_clock_charge_io(DP_TIER_FLASH, true, 1, false);
    }
    CHECK(dp_sim_clock_frame_worker_us() == 15ULL * 2200ULL,
          "15 x 1-byte writes: 15 pages, no spike");
    dp_sim_clock_charge_io(DP_TIER_FLASH, true, 1, false);
    CHECK(dp_sim_clock_frame_worker_us() == 16ULL * 2200ULL + 40000ULL,
          "the 16th page (16th 1-byte write) fires exactly one spike");

    /* --- 2. thread attribution ---------------------------------------- */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(true);
    dp_sim_clock_begin_frame();
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, sim_clock_worker_fn, NULL) == 0,
          "worker thread spawns");
    CHECK(pthread_join(worker, NULL) == 0, "worker thread joins");
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "worker I/O is never booked as a UI stall");
    CHECK(dp_sim_clock_frame_worker_us() > 0,
          "worker I/O lands in the worker accumulator");
    dp_sim_clock_set_ui_thread(false);

    /* --- 3. nested set_ui_thread() restores --------------------------- */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(true);     /* outer */
    dp_sim_clock_begin_frame();
    dp_sim_clock_set_ui_thread(true);     /* nested */
    dp_sim_clock_set_ui_thread(false);    /* nested close */
    CHECK(dp_sim_clock_ui_thread_active() == true,
          "nested set_ui_thread() pair restores the outer value");
    /* the audit's exact scenario: a 32 KB UI read after the nested pair */
    dp_sim_clock_charge_io(DP_TIER_FLASH, false, 32 * 4096,
                           dp_sim_clock_ui_thread_active());
    CHECK(dp_sim_clock_frame_ui_stall_us() >= 1240,
          "32 KB UI read after a nested pair still lands in the UI accumulator");
    CHECK(dp_sim_clock_assert_frame_budget() != 0,
          "the same read trips the 1000 us budget");
    dp_sim_clock_set_ui_thread(false);    /* outer close */
    CHECK(dp_sim_clock_ui_thread_active() == false,
          "the outer close clears the flag");

    /* --- 4. WASM pump begins a frame ---------------------------------- */
    /* web_hooks.c is web-only (emscripten), so the wiring is checked at
     * the source seam, plus the behavioural contract the pump relies on: */
    FILE *f = fopen("host/src/web_hooks.c", "r");
    CHECK(f != NULL, "web_hooks.c is readable");
    char wsrc[16384];
    size_t len = 0;
    if (f) {
        len = fread(wsrc, 1, sizeof(wsrc) - 1, f);
        wsrc[len] = 0;
        fclose(f);
    }
    CHECK(strstr(wsrc, "dp_sim_clock_begin_frame(") != NULL,
          "web_frame_pump() begins a frame");
    CHECK(strstr(wsrc, "dp_sim_clock_set_ui_thread(") != NULL,
          "web_frame_pump() marks the pumping thread UI");
    dp_sim_clock_reset_for_test();
    uint64_t frames_before = dp_sim_clock_frame_count();
    dp_sim_clock_begin_frame();
    CHECK(dp_sim_clock_frame_count() == frames_before + 1,
          "begin_frame() advances the frame counter (what the pump drives)");

    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_reset_for_test();
}

void test_storage_device_sd(void)
{
    /* SD presence: an ejected card refuses sd-side writes (an is_sd write
     * path); absence is reported honestly. */
    storage_device_set_config(0, 32768, 1, 0, "data-device-test-sd");
    storage_device_init();
    CHECK(storage_device_sd_present(), "SD is present by default");
    CHECK(storage_device_free(1) == 32768, "fresh SD reports its full capacity");
    storage_device_sd_eject();
    CHECK(!storage_device_sd_present(), "SD reports absent after eject");
    CHECK(storage_device_free(1) == 0, "absent SD reports zero free");
    CHECK(storage_device_check_write(1, 0, 100) != 0,
          "write to an ejected card is refused");
    storage_device_sd_insert();
    CHECK(storage_device_check_write(1, 0, 100) == 0,
          "write to a re-inserted card succeeds");
    storage_device_set_config(0, 0, 1, 0, NULL);
}

/* ==================================================================== */
/* S7b/N6+N7 — the filesystem reality. The host simulator runs on ext4; */
/* the device's card runs FatFs. Two defect classes were invisible to   */
/* 5 300 green host checks because of that divergence:                 */
/*   N6  every storage name violates 8.3 and FatFs was built 8.3-only  */
/*       (locked by tools/check-fs-guards.py sections 1-2 + the S3      */
/*       build; the length audit runs there, not here).                 */
/*   N7  fopen cannot create parents (ENOENT on a fresh card), and      */
/*       FatFs f_rename refuses to overwrite (FR_EXIST -> EEXIST), so   */
/*       tmp+rename updates fail after the first.                       */
/* The reproductions (leg report, run 2026-12-07): fopen("wb") into a  */
/* missing parent -> ENOENT; a FatFs-style rename -> replace #1 OK,     */
/* #2/#3 fail EEXIST; POSIX replaces fine. The tests below lock the     */
/* fix by execution; the device-side wiring is locked by the guard.     */
/* ==================================================================== */
#include "../host/include/fault_seams.h"

/* Recursively remove a scratch tree (the S7b tests make their own). */
static void s7b_rm_rf(const char *path)
{
    char fp[600];
    snprintf(fp, sizeof fp, "%s", path);
    DIR *d = opendir(fp);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(fp, sizeof fp, "%s/%s", path, e->d_name);
            s7b_rm_rf(fp);
        }
        closedir(d);
        rmdir(path);
    } else {
        remove(path);
    }
}

/* N7 part 1: directories that are never created. fopen cannot create a
 * parent: on a fresh card wa/ does not exist and every whole-file write
 * into wa/... failed ENOENT — the device's fs_write_file/fs_append opened
 * straight through. PROVEN BY EXECUTION: fresh empty root + writes into
 * wa/sub/deep/ on both tiers, with the raw-fopen ENOENT control that is
 * the pre-fix behaviour. */
void test_n7_parent_chain_creation(void)
{
    char root_tmpl[] = "/tmp/dp-s7b-fresh-XXXXXX";
    char *root = mkdtemp(root_tmpl);
    CHECK(root != NULL, "n7/1: a fresh empty root can be made");
    if (!root) return;

    storage_device_set_config(512 * 1024, 8 * 1024 * 1024, 1, 0, root);
    storage_device_ensure_dirs();

    /* Control: the raw mechanism fails — this is the ENOENT a fresh card
     * gave every firmware write before the fix. */
    char raw[600];
    snprintf(raw, sizeof raw, "%s/control/wa/x.dat", root);
    FILE *f = fopen(raw, "wb");
    CHECK(f == NULL && errno == ENOENT,
          "n7/1: control - raw fopen into a missing parent fails ENOENT");
    if (f) fclose(f);

    /* The storage HAL creates the whole chain: three levels under wa/,
     * on both file tiers, by write, append and positional write. */
    const char *body = "deep write";
    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "wa/sub/deep/x.dat",
                                 body, strlen(body)) == 0,
          "n7/1: write_file creates the parent chain (SD)");
    CHECK(hal_storage_append(HAL_STORAGE_SD, "wa/sub/deep/y.dat",
                             body, strlen(body)) == 0,
          "n7/1: append creates the parent chain (SD)");
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "wa/sub/deep/z.dat",
                                 body, strlen(body)) == 0,
          "n7/1: write_file creates the parent chain (USER)");
    CHECK(hal_storage_write_at(HAL_STORAGE_SD, "wa/sub/deep/p.dat",
                               4096, body, strlen(body)) == 0,
          "n7/1: write_at creates the parent chain (SD)");

    /* The bytes really landed, at full depth, not a phantom success. */
    char fp[600];
    uint8_t back[64];
    size_t blen = 0;
    snprintf(fp, sizeof fp, "%s/sd/wa/sub/deep/x.dat", root);
    FILE *g = fopen(fp, "rb");
    CHECK(g != NULL, "n7/1: the file exists at the full depth");
    if (g) {
        blen = fread(back, 1, sizeof back, g);
        fclose(g);
    }
    CHECK(blen == strlen(body) && memcmp(back, body, blen) == 0,
          "n7/1: the written bytes read back");

    storage_device_set_config(0, 0, 1, 0, NULL);
    s7b_rm_rf(root);
}

/* A rename that tells the FatFs truth: refuses an existing destination
 * with EEXIST (f_rename FR_EXIST through the IDF VFS). */
static int s7b_fatfs_style_rename(const char *a, const char *b)
{
    struct stat st;
    if (stat(b, &st) == 0) {
        errno = EEXIST;
        return -1;
    }
    return rename(a, b);
}

static int s7b_enospc_rename(const char *a, const char *b)
{
    (void)a;
    (void)b;
    errno = ENOSPC;
    return -1;
}

/* N7 part 2: the rename that works once. The primitive (try replace,
 * fall back to unlink+rename on EEXIST) is proven three ways: the
 * control that shows the defect, the primitive under FatFs refusal for
 * rounds 2 and 3, and parity on real POSIX. Then the same semantics
 * through the HAL with the host's FatFs seam on. */
void test_n7_replace_semantics(void)
{
    char root_tmpl[] = "/tmp/dp-s7b-repl-XXXXXX";
    char *root = mkdtemp(root_tmpl);
    CHECK(root != NULL, "n7/2: scratch dir");
    if (!root) return;

    char old_p[600], new_p[600];
    snprintf(old_p, sizeof old_p, "%s/old.dat", root);
    snprintf(new_p, sizeof new_p, "%s/new.dat", root);
    char msg[160], v[8], back[16];
    FILE *f;

    /* (a) Control — the defect: a bare FatFs-style rename works once. */
    f = fopen(old_p, "wb");
    fwrite("v1", 1, 3, f);
    fclose(f);
    CHECK(s7b_fatfs_style_rename(old_p, new_p) == 0,
          "n7/2: control - replace #1 succeeds");
    f = fopen(old_p, "wb");
    fwrite("v2", 1, 3, f);
    fclose(f);
    CHECK(s7b_fatfs_style_rename(old_p, new_p) == -1 && errno == EEXIST,
          "n7/2: control - replace #2 fails EEXIST (the defect)");
    /* new.dat still exists (holding v1) — rounds below replace it. */

    /* (b) The primitive under the same refusal: #2 and #3 succeed. */
    for (int round = 2; round <= 3; round++) {
        snprintf(v, sizeof v, "v%d", round);
        f = fopen(old_p, "wb");
        fwrite(v, 1, strlen(v), f);
        fclose(f);
        snprintf(msg, sizeof msg,
                 "n7/2: primitive - replace #%d succeeds under FatFs refusal",
                 round);
        CHECK(dp_posix_replace_path_ex(old_p, new_p,
                                       s7b_fatfs_style_rename) == 0, msg);
        FILE *g = fopen(new_p, "rb");
        size_t n = 0;
        memset(back, 0, sizeof back);
        if (g) {
            n = fread(back, 1, sizeof back - 1, g);
            fclose(g);
        }
        snprintf(msg, sizeof msg,
                 "n7/2: primitive - round %d content is correct", round);
        CHECK(n == strlen(v) && memcmp(back, v, n) == 0, msg);
        snprintf(msg, sizeof msg,
                 "n7/2: primitive - round %d consumed the old path", round);
        CHECK(access(old_p, F_OK) != 0, msg);
    }

    /* (b2) Negative path: non-EEXIST rename failure (ENOSPC) MUST NOT unlink
     * new_p — destination must survive with its previous content ("v3"). */
    f = fopen(old_p, "wb");
    fwrite("v4", 1, 2, f);
    fclose(f);
    CHECK(dp_posix_replace_path_ex(old_p, new_p, s7b_enospc_rename) == -1 &&
          errno == ENOSPC,
          "n7/2: negative - ENOSPC rename fails with ENOSPC");
    CHECK(access(new_p, F_OK) == 0,
          "n7/2: negative - ENOSPC preserves existing destination");
    {
        FILE *g = fopen(new_p, "rb");
        memset(back, 0, sizeof back);
        size_t n = g ? fread(back, 1, sizeof back - 1, g) : 0;
        if (g) fclose(g);
        CHECK(n == 2 && memcmp(back, "v3", 2) == 0,
              "n7/2: negative - destination content untouched after ENOSPC");
    }
    remove(old_p);

    /* N25: empty string mkdir_p must not read past NUL (checked under ASan). */
    {
        char empty[1] = { '\0' };
        dp_posix_mkdir_p(empty);
    }

    /* (c) Parity — the same three rounds on real POSIX. */
    remove(new_p);
    for (int round = 1; round <= 3; round++) {
        snprintf(v, sizeof v, "p%d", round);
        f = fopen(old_p, "wb");
        fwrite(v, 1, strlen(v), f);
        fclose(f);
        snprintf(msg, sizeof msg,
                 "n7/2: POSIX parity - replace #%d succeeds", round);
        CHECK(dp_posix_replace_path(old_p, new_p) == 0, msg);
        FILE *g = fopen(new_p, "rb");
        size_t n = 0;
        memset(back, 0, sizeof back);
        if (g) {
            n = fread(back, 1, sizeof back - 1, g);
            fclose(g);
        }
        snprintf(msg, sizeof msg,
                 "n7/2: POSIX parity - round %d content is correct", round);
        CHECK(n == strlen(v) && memcmp(back, v, n) == 0, msg);
    }
    remove(new_p);
    remove(old_p);
    s7b_rm_rf(root);

    /* (d) Through the HAL with the host's FatFs seam on: the target is
     * replaced three times in a row — what archive.idx used to fail at. */
    char root2_tmpl[] = "/tmp/dp-s7b-hal-XXXXXX";
    char *root2 = mkdtemp(root2_tmpl);
    CHECK(root2 != NULL, "n7/2: HAL scratch dir");
    if (!root2) return;
    storage_device_set_config(512 * 1024, 8 * 1024 * 1024, 1, 0, root2);
    storage_device_ensure_dirs();
    hal_storage_test_rename_refuses_existing(1);
    for (int round = 1; round <= 3; round++) {
        snprintf(v, sizeof v, "h%d", round);
        char stage[64];
        snprintf(stage, sizeof stage, "s7b_stage_%d.dat", round);
        snprintf(msg, sizeof msg,
                 "n7/2: HAL - round %d stage write", round);
        CHECK(hal_storage_write_file(HAL_STORAGE_SD, stage, v, strlen(v)) == 0,
              msg);
        snprintf(msg, sizeof msg,
                 "n7/2: HAL - round %d rename lands over the target", round);
        CHECK(hal_storage_rename(HAL_STORAGE_SD, stage, "s7b_target.dat") == 0,
              msg);
        char rb[16];
        size_t blen = 0;
        memset(rb, 0, sizeof rb);
        snprintf(msg, sizeof msg,
                 "n7/2: HAL - round %d target holds the new bytes", round);
        CHECK(hal_storage_read_file(HAL_STORAGE_SD, "s7b_target.dat", rb,
                                    sizeof rb - 1, &blen) == 0 &&
              blen == strlen(v) && memcmp(rb, v, blen) == 0, msg);
    }
    hal_storage_test_rename_refuses_existing(0);
    storage_device_set_config(0, 0, 1, 0, NULL);
    s7b_rm_rf(root2);
}

/* N7 end-to-end: archive.idx lands THREE times. Under the FatFs rename
 * seam, three overflow upserts demote three chats and every flush must
 * replace archive.idx (count 1 -> 2 -> 3). Before the fix, rounds 2-3
 * failed (the rename hit EEXIST and the archive stayed stale); every
 * round is verified by the raw on-disk count AND a CRC-checked reload
 * (a torn or missing archive loads as empty, so the count proves the
 * CRC too). The same flush rewrites chats.idx through the same
 * replace-safe rename on rounds 2-3. */
void test_n7_archive_triple_rewrite(void)
{
    char root_tmpl[] = "/tmp/dp-s7b-arch-XXXXXX";
    char *root = mkdtemp(root_tmpl);
    CHECK(root != NULL, "n7/3: scratch root");
    if (!root) return;

    storage_device_set_config(512 * 1024, 8 * 1024 * 1024, 1, 0, root);
    storage_device_ensure_dirs();
    chat_dir_set_paths("s7b_chats.idx", "s7b_archive.idx");
    hal_storage_test_rename_refuses_existing(1);   /* FatFs semantics */

    chat_dir_init();
    model_messages_reset();

    /* Fill the WhatsApp partition (no demotions yet). */
    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA; i++) {
        snprintf(id, sizeof id, "s7b%03d@c.us", i);
        chat_dir_upsert(id, "s7b", false, false);
    }

    char msg[160], fp[600];
    for (int round = 1; round <= 3; round++) {
        /* The overflow upsert demotes one more chat into the archive. */
        snprintf(id, sizeof id, "s7b%03d@c.us", UI_CHAT_MAX_WA + round - 1);
        snprintf(msg, sizeof msg, "n7/3: round %d overflow upsert", round);
        CHECK(chat_dir_upsert(id, "s7b", false, false) != DP_CHAT_UID_NONE,
              msg);

        snprintf(msg, sizeof msg, "n7/3: round %d flush", round);
        CHECK(chat_dir_flush() == 0, msg);

        /* Raw: magic "DPA1" + the count field (offset 4 — layout is
         * magic u32 | count u32 | count x 256 B headers) is exactly
         * round. */
        snprintf(fp, sizeof fp, "%s/sd/s7b_archive.idx", root);
        uint8_t buf[16];
        FILE *g = fopen(fp, "rb");
        snprintf(msg, sizeof msg, "n7/3: round %d archive.idx is on disk",
                 round);
        CHECK(g != NULL && fread(buf, 1, 16, g) == 16, msg);
        if (g) fclose(g);
        snprintf(msg, sizeof msg, "n7/3: round %d archive magic is DPA1",
                 round);
        CHECK(buf[0] == 'D' && buf[1] == 'P' && buf[2] == 'A' &&
              buf[3] == '1', msg);
        uint32_t count = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) |
                         ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
        snprintf(msg, sizeof msg, "n7/3: round %d archive count is %d (saw %u)",
                 round, round, count);
        CHECK(count == (uint32_t)round, msg);

        /* CRC-checked reload: init clears RAM, load rebuilds the live
         * directory, reload_archive parses archive.idx — a corrupt or
         * stale archive yields an empty one, so this proves the CRC and
         * the content in one go. */
        chat_dir_init();
        snprintf(msg, sizeof msg, "n7/3: round %d chats.idx reloads", round);
        CHECK(chat_dir_load() == 0, msg);
        chat_dir_reload_archive();
        snprintf(msg, sizeof msg,
                 "n7/3: round %d archive reloads with %d records (CRC ok)",
                 round, round);
        CHECK(chat_dir_archived_count() == round, msg);
    }

    /* Teardown. */
    hal_storage_test_rename_refuses_existing(0);
    chat_dir_set_paths(NULL, NULL);
    chat_dir_init();
    storage_device_set_config(0, 0, 1, 0, NULL);
    s7b_rm_rf(root);
}
