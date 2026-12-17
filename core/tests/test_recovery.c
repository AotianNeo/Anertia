/*
 * Recovery regression tests on the RAM disks from test_anertia.c. Reuse the
 * mock backend with both volatile and durable media, without running its main.
 * Run with assertions enabled and a linker that supports --wrap=malloc.
 *
 *   cc -std=c11 -O2 -I. -Wl,--wrap=malloc core/tests/test_recovery.c \
 *      core/cache_core.c core/cow_log.c core/hotpack.c core/ml_cache.c -o /tmp/test_recovery
 *
 * To reproduce the original failures, compile this file against 5049154 with
 * -DIC_TEST_BASELINE. Only the legacy snapshot loader and live attach API are
 * available there. Each scenario has a separate no-fault control.
 * Exit codes: 0 all passed, 1 recovery mismatch, 2 setup or control failure.
 */
#ifdef NDEBUG
#error This test uses the existing test helpers with assertions enabled.
#endif
#define main anertia_original_tests_main
#include "core/tests/test_anertia.c"
#undef main

#ifdef IC_TEST_BASELINE
#define TEST_HOTPACK_FLAGS (IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN)
#define TEST_LIVE_ATTACH   IC_COW_OPEN_RECOVER_OR_FORMAT
#else
#define TEST_HOTPACK_FLAGS (IC_HOTPACK_LOAD_LBA_HINTS | IC_HOTPACK_LOAD_REQUIRE_FIN)
#define TEST_LIVE_ATTACH   IC_COW_OPEN_ATTACH_CLEAN
#endif

enum scenario {
    PARTIAL, TOMBSTONE_WT, TOMBSTONE_STRICT, CHECKPOINT, SUPERBLOCK_READ,
    ADJACENT, FOREGROUND
};
static const char *names[] = {
    "partial-destage", "tombstone-write-through", "tombstone-strict",
    "checkpoint", "superblock-read", "adjacent-range", "foreground-read"
};
static const ic_u64 log_base = 6ULL * 1024 * 1024;
static const ic_u64 home = 128ULL * 1024;
/* Fail one selected operation. Checking the fault count also catches changes
 * to allocation sizes that would silently disable the OOM paths. */
static int fail_log_write, fail_super_write, fail_super_reads;
static size_t fail_alloc_size;
static unsigned fault_count;

static void reset_faults(void) {
    fail_log_write = fail_super_write = fail_super_reads = 0;
    fail_alloc_size = 0;
}

void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    if (fail_alloc_size && size == fail_alloc_size) {
        fail_alloc_size = 0;
        ++fault_count;
        return NULL;
    }
    return __real_malloc(size);
}

static IC_RESULT read_hook(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    if (fail_super_reads && off >= log_base && off < log_base + IC_COW_RING_START) {
        --fail_super_reads;
        ++fault_count;
        return IC_ERR_IO;
    }
    return adv_read(ctx, off, buf, len);
}

static IC_RESULT write_hook(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    if (fail_log_write && off >= log_base + IC_COW_RING_START) {
        fail_log_write = 0;
        ++fault_count;
        return IC_ERR_IO;
    }
    if (fail_super_write && off >= log_base && off < log_base + IC_COW_RING_START) {
        fail_super_write = 0;
        ++fault_count;
        return IC_ERR_IO;
    }
    return adv_write(ctx, off, buf, len);
}

/* Write A to CoW. Vary the destage, replacement or reopen operation, then
 * discard all volatile state and compare the recovered bytes with the last
 * durable value. In the partial case 65 blocks exceed the 64-block budget. */
static int run_case(enum scenario scenario, int stress) {
    reset_faults();
    fault_count = 0;
    ADV_DISK disk = adv_disk_create(8ULL * 1024 * 1024);
    IC_DISK_OPS ops = adv_ops(&disk);
    ops.read_bytes = read_hook;
    ops.write_bytes = write_hook;
    IC_COW_EXTENT ext = {log_base, 2ULL * 1024 * 1024};
    IC_RESULT err = IC_OK;
    IC_COW_LOG *log = ic_cow_open(&ops, disk.size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    IC_CONFIG cfg = {0};
    cfg.volume_bytes = disk.size;
    cfg.max_blocks = cfg.target_blocks = 256;
    cfg.min_blocks = 32;
    cfg.sector_size = 512;
    cfg.defer_write_ms = 3000;
    cfg.dirty_high_pct = 65;
    cfg.dirty_low_pct = 35;
    cfg.honor_app_flush = 0;
    IC_CACHE *cache = ic_cache_create(&cfg, &ops);
    if (!cache || !log) {
        fprintf(stderr, "Cache or log setup failed\n");
        return 2;
    }
    ic_cache_set_cow_log(cache, log);
    ic_u8 a[4096], b[4096];
    memset(a, 0x11, sizeof(a));
    memset(b, 0x22, sizeof(b));
    const ic_u8 *expected = a;
    const ic_u32 n = (scenario == PARTIAL) ? (stress ? 65u : 64u) : 1u;
    IC_RESULT tick = IC_OK, wr = IC_OK, flush = IC_OK, reopen = IC_OK;
    int eligible = -1, setup = 0, mismatch = 0;
    unsigned wanted_faults = 0;
    if (stress && scenario != PARTIAL)
        wanted_faults = (scenario == SUPERBLOCK_READ) ? 2u : 1u;

    for (ic_u32 i = 0; i < n; ++i) {
        wr = ic_cache_write(cache, home + (ic_u64)i * IC_BLOCK_SIZE, a, sizeof(a), IC_WRITE_FLAG_NONE);
        if (wr != IC_OK) { setup = 1; break; }
    }
    if (scenario == FOREGROUND) {
        disk.foreground_waiters = 1;
        /* Fault the allocation in spill_dirty_to_cow for a single dirty block. */
        if (stress) fail_alloc_size = 34u * sizeof(IC_COW_WRITE_SLICE);
    }
    flush = ic_cache_flush(cache, 0, 0);
    disk.foreground_waiters = 0;
    reset_faults();
    if (scenario != FOREGROUND) {
        IC_COW_STATS stats;
        ic_cow_get_stats(log, &stats);
        if (flush != IC_OK || stats.active_redirect_blocks != n || stats.segments_written != 1) setup = 1;
    }
    if (scenario == PARTIAL || scenario == CHECKPOINT) {
        if (stress && scenario == CHECKPOINT) fail_super_write = 1;
        tick = ic_cache_background_tick(cache, 64);
        reset_faults();
    }
    if (scenario == SUPERBLOCK_READ) {
        ic_cache_set_cow_log(cache, NULL);
        ic_cache_destroy(cache);
        cache = NULL;
        ic_cow_close(log, 0);
        adv_power_loss(&disk);
        ic_u64 writes = disk.write_ops;
        if (stress) fail_super_reads = 2;
        log = ic_cow_open(&ops, disk.size, &ext, 1, IC_COW_OPEN_RECOVER_OR_FORMAT, &reopen);
        if (stress && (log || reopen != IC_ERR_IO || disk.write_ops != writes)) mismatch = 1;
        reset_faults();
    } else if (scenario == ADJACENT || scenario == TOMBSTONE_STRICT) {
        ic_u64 off = (scenario == ADJACENT) ? home + sizeof(a) : home;
        wr = ic_cache_write(cache, off, b, sizeof(b), IC_WRITE_FLAG_NONE);
        if (stress && scenario == ADJACENT) fail_alloc_size = sizeof(void *);
        if (stress && scenario == TOMBSTONE_STRICT) fail_log_write = 1;
        flush = ic_cache_flush(cache, 1, scenario == ADJACENT);
        reset_faults();
        if (scenario == TOMBSTONE_STRICT) {
            expected = (flush == IC_OK) ? b : a;
            if (stress) {
                IC_STATS stats;
                ic_cache_get_stats(cache, &stats);
                if (flush != IC_ERR_IO || stats.dirty_blocks != 1) mismatch = 1;
            }
        }
    } else if (scenario != FOREGROUND) {
        eligible = ic_cache_should_bypass_write_async(cache, home, sizeof(b), IC_WRITE_FLAG_WRITE_THROUGH);
        if (stress && scenario == TOMBSTONE_WT) fail_log_write = 1;
        /* A replayable home block must still veto asynchronous bypass. */
        if ((scenario == PARTIAL || scenario == CHECKPOINT) && eligible != !stress) mismatch = 1;
        wr = ic_cache_write(cache, home, b, sizeof(b), IC_WRITE_FLAG_WRITE_THROUGH);
        reset_faults();
        flush = ic_cache_flush(cache, 0, 0);
        expected = b;
    }

    if (tick != (stress && scenario == CHECKPOINT ? IC_ERR_IO : IC_OK)) mismatch = 1;
    if (wr != (stress && scenario == TOMBSTONE_WT ? IC_ERR_IO : IC_OK)) mismatch = 1;
    if (flush != (stress && scenario == TOMBSTONE_STRICT ? IC_ERR_IO : IC_OK)) mismatch = 1;

    /* Destroying L1 can flush dirty blocks. Defer it until the comparisons
     * finish so that cleanup cannot make an unsuccessful flush look durable. */
    if (cache) ic_cache_set_cow_log(cache, NULL);
    if (log) ic_cow_close(log, 0);
    adv_power_loss(&disk);
    ic_u8 before = disk.stable_mem[home];
    log = ic_cow_open(&ops, disk.size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
    if (!log || err != IC_OK) mismatch = 1;
    if (memcmp(disk.stable_mem + home, expected, sizeof(a))) mismatch = 1;
    if (scenario == ADJACENT && memcmp(disk.stable_mem + home + sizeof(a), b, sizeof(b))) mismatch = 1;
    if (scenario == PARTIAL) {
        for (ic_u32 i = 1; i < n; ++i) {
            if (memcmp(disk.stable_mem + home + (ic_u64)i * IC_BLOCK_SIZE, a, sizeof(a))) mismatch = 1;
        }
    }
    if (fault_count != wanted_faults) setup = 1;
    if (!stress && (tick || wr || flush || reopen || mismatch)) setup = 1;
    int status = setup ? 2 : mismatch ? 1 : 0;
    printf("%-7s %-23s %-7s blocks=%u faults=%u tick=%d write=%d flush=%d reopen=%d "
           "bypass=%d before=%02X after=%02X expected=%02X\n",
           status == 2 ? "SETUP" : status == 1 ? "FAIL" : "PASS",
           names[scenario], stress ? "test" : "control", (unsigned)n, fault_count,
           tick, wr, flush, reopen, eligible, before, disk.stable_mem[home], expected[0]);
    if (log) ic_cow_close(log, 0);
    if (cache) ic_cache_destroy(cache);
    adv_disk_destroy(&disk);
    return status;
}

/* Reuse a finalized legacy file after a change outside its anchor sectors.
 * Test both an offline change and a write issued before userspace loads it.
 * In the second pair the header and index are on separate physical extents. */
static int hot_case(int late_write, int change) {
    const ic_u64 mib = 1024ULL * 1024, target = 2 * mib;
    MOCK_DISK d = mock_disk_create(16 * mib);
    IC_DISK_OPS ops = mock_ops(&d);
    IC_CONFIG cfg = {.volume_bytes = d.size, .max_blocks = 256, .target_blocks = 256,
                     .min_blocks = 16, .defer_write_ms = 3000};
    IC_COW_EXTENT hp[] = {{10 * mib, late_write ? IC_HOTPACK_PAGE_SIZE : 4 * mib},
                          {12 * mib, 3 * mib}};
    ic_u32 extent_count = late_write ? 2u : 1u;
    ic_u64 anchors[] = {0, mib};
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c);
    ic_u8 buf[IC_BLOCK_SIZE];
    for (ic_u32 i = 0; i < 40; i++) {
        ic_u64 off = target + i * 4u * IC_BLOCK_SIZE;
        assert(ic_cache_read(c, off, buf, sizeof(buf)) == IC_OK);
        assert(ic_cache_read(c, off, buf, sizeof(buf)) == IC_OK);
    }
    IC_HOTPACK_RESULT result;
    assert(ic_hotpack_save(c, &ops, hp, extent_count, anchors, 2, &result) == IC_OK);
    assert(result.blocks_processed == 40);
#ifndef IC_TEST_BASELINE
    ic_u64 writes = d.write_ops, flushes = d.flush_ops;
    assert(ic_hotpack_load_ex(c, &ops, hp, extent_count, TEST_HOTPACK_FLAGS, &result) == IC_ERR_CORRUPT);
    assert(!result.blocks_processed && d.write_ops == writes && d.flush_ops == flushes);
#endif
    assert(ic_hotpack_finalize(&ops, d.size, hp, extent_count, NULL, 0) == IC_OK);
    ic_cache_destroy(c);
    if (!late_write && change) memset(d.mem + target, 0x7b, 4096);
    c = ic_cache_create(&cfg, &ops);
    assert(c);
    if (late_write) {
        if (change) {
            memset(buf, 0x7b, 4096);
            assert(ic_cache_write(c, target, buf, 4096, IC_WRITE_FLAG_WRITE_THROUGH) == IC_OK);
        }
        assert(ic_cache_flush(c, 1, 1) == IC_OK);
        assert(ic_cache_invalidate_clean(c) == IC_OK);
    }
#ifndef IC_TEST_BASELINE
    writes = d.write_ops;
    flushes = d.flush_ops;
    ic_u64 reads = d.read_ops;
    d.foreground_waiters = 1;
    assert(ic_hotpack_load_ex(c, &ops, hp, extent_count, TEST_HOTPACK_FLAGS, &result) == IC_OK);
    assert(!result.blocks_processed && d.read_ops == reads);
    d.foreground_waiters = 0;

    /* Simulate the mapped prefix of a fragmented legacy snapshot. The
     * finalized header and index fit in 128 KiB, its 640 KiB payload does
     * not. Only the read-only hint path may use this mapping. */
    IC_COW_EXTENT prefix[2] = {hp[0], hp[1]};
    prefix[extent_count - 1u].length_bytes = 128u * 1024u - (late_write ? IC_HOTPACK_PAGE_SIZE : 0u);
    assert(ic_hotpack_load_ex(c, &ops, prefix, extent_count,
                              IC_HOTPACK_LOAD_REQUIRE_FIN, &result) == IC_ERR_CORRUPT);
    assert(!result.blocks_processed && result.rejected_corrupt);
    /* A valid header CRC cannot authorize reading a truncated index. */
    ic_u8 original[IC_HOTPACK_PAGE_SIZE];
    ic_u8 *page = d.mem + hp[0].start_byte_offset;
    memcpy(original, page, sizeof(original));
    IC_HOTPACK_HEADER *h = (IC_HOTPACK_HEADER *)page;
    h->entry_count = 8192u; /* 128 KiB of entries plus one header page. */
    h->header_crc32c = 0;
    h->header_crc32c = ic_crc32c(page, sizeof(original));
    assert(ic_hotpack_load_ex(c, &ops, prefix, extent_count, TEST_HOTPACK_FLAGS, &result) == IC_ERR_CORRUPT);
    assert(!result.blocks_processed && result.rejected_corrupt);
    memcpy(page, original, sizeof(original));

    ic_u64 index = late_write ? hp[1].start_byte_offset : hp[0].start_byte_offset + IC_HOTPACK_PAGE_SIZE;
    d.mem[index] ^= 1u;
    assert(ic_hotpack_load_ex(c, &ops, prefix, extent_count, TEST_HOTPACK_FLAGS, &result) == IC_ERR_CORRUPT);
    assert(result.rejected_corrupt && !result.blocks_processed);
    d.mem[index] ^= 1u;
    IC_CACHE *pc = ic_cache_create(&cfg, &ops);
    assert(pc);
    reads = d.read_ops;
    assert(ic_hotpack_load_ex(pc, &ops, prefix, extent_count, TEST_HOTPACK_FLAGS, &result) == IC_OK);
    assert(d.read_ops - reads == 42u && result.blocks_processed == 40u);
    assert(ic_cache_try_read_hit(pc, target, buf, sizeof(buf)));
    assert(!memcmp(buf, d.mem + target, sizeof(buf)));
    ic_cache_destroy(pc);
    reads = d.read_ops;
#endif
    IC_RESULT load = ic_hotpack_load_ex(c, &ops, hp, extent_count, TEST_HOTPACK_FLAGS, &result);
#ifndef IC_TEST_BASELINE
    assert(d.write_ops == writes && d.flush_ops == flushes);
    assert(d.read_ops - reads == 42u); /* Header, index and 40 nonadjacent home reads. */
#endif
    memset(buf, 0xff, sizeof(buf));
    int hit = ic_cache_try_read_hit(c, target, buf, 4096);
    if (!hit) assert(ic_cache_read(c, target, buf, 4096) == IC_OK);
    int bad = load != IC_OK || !hit || result.blocks_processed != 40 ||
              memcmp(buf, d.mem + target, 4096) != 0;
    int status = (!change && (bad || load != IC_OK)) ? 2 : bad;
    printf("%-7s %-23s %-7s load=%d hit=%d disk=%02X read=%02X\n",
        status == 2 ? "SETUP" : status ? "FAIL" : "PASS",
        late_write ? "hotpack-late-load" : "hotpack-offline-change",
        change ? "test" : "control", load, hit, d.mem[target], buf[0]);
    ic_cache_destroy(c);
    free(d.mem);
    return status;
}

#ifndef IC_TEST_BASELINE
/* Fill T2 in ascending order, so the MRU traversal yields descending LBAs.
 * Save across three extents. The first 128-request slice must merge 2,048
 * blocks and retain the final block for a later idle read. */
static void compact_hint_test(void) {
    const ic_u64 mib = 1024ULL * 1024, target = 2 * mib;
    const ic_u32 count = 2049u;
    const ic_u64 newest = target + (ic_u64)(count - 1u) * IC_BLOCK_SIZE;
    MOCK_DISK d = mock_disk_create(48 * mib);
    d.enforce_align = 4096u;
    IC_DISK_OPS ops = mock_ops(&d);
    IC_CONFIG cfg = {.volume_bytes = d.size, .max_blocks = 4096, .sector_size = 4096,
                     .defer_write_ms = 3000};
    IC_COW_EXTENT hp[] = {{42 * mib, 4096}, {43 * mib, 8192}, {44 * mib, 128 * 1024}};
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c);
    ic_u8 buf[IC_BLOCK_SIZE];
    for (ic_u32 i = 0; i < count; ++i) {
        ic_u64 off = target + (ic_u64)i * IC_BLOCK_SIZE;
        assert(ic_cache_read(c, off, buf, sizeof(buf)) == IC_OK);
        assert(ic_cache_read(c, off, buf, sizeof(buf)) == IC_OK);
    }
    /* A dirty block outside the container must not force a global flush. */
    assert(ic_cache_write(c, home, buf, 4096, IC_WRITE_FLAG_NONE) == IC_OK);
    IC_HOTPACK_RESULT result;
    ic_u64 reads = d.read_ops;
    ic_u64 anchors[] = {0, mib};
    assert(ic_hotpack_save_hints(c, &ops, hp, 3, anchors, 2, &result) == IC_OK);
    assert(result.blocks_processed == count && d.read_ops == reads);
    assert(d.write_ops == 3 && d.flush_ops == 1 && d.write_bytes_total == 24 * 1024);
    assert(!ic_cache_block_may_be_in_hotpack(c, newest >> IC_BLOCK_SHIFT));
    IC_HOTPACK_HEADER hdr;
    memcpy(&hdr, d.mem + hp[0].start_byte_offset, sizeof(hdr));
    assert(!memcmp(hdr.magic, IC_HOTPACK_HINT_MAGIC, 8));
    assert(hdr.flags == IC_HOTPACK_FLAG_FINALIZED && hdr.entry_count == count);
    assert(!hdr.anchor_count && !hdr.payload_crc32c);
    ic_cache_destroy(c);

    memset(d.mem + newest, 0x7b, sizeof(buf));
    c = ic_cache_create(&cfg, &ops);
    assert(c);
    ic_u64 writes = d.write_ops, flushes = d.flush_ops;
    assert(ic_hotpack_load(c, &ops, hp, 3, &result) == IC_ERR_CORRUPT);
    assert(ic_hotpack_load_ex(c, &ops, hp, 3, IC_HOTPACK_LOAD_CONSUME, &result) == IC_ERR_CORRUPT);
    assert(ic_hotpack_load_ex(c, &ops, hp, 3, IC_HOTPACK_LOAD_LBA_HINTS, &result) == IC_ERR_INVALID_ARG);
    assert(ic_hotpack_load_ex(c, &ops, hp, 3, TEST_HOTPACK_FLAGS | IC_HOTPACK_LOAD_CONSUME,
                              &result) == IC_ERR_INVALID_ARG);
    /* Damage the header padding and the second half of the index separately. */
    for (ic_u32 i = 0; i < 3; i += 2) {
        ic_u64 off = hp[i].start_byte_offset + 256;
        d.mem[off] ^= 1u;
        assert(ic_hotpack_load_ex(c, &ops, hp, 3, TEST_HOTPACK_FLAGS, &result) == IC_ERR_CORRUPT);
        assert(result.rejected_corrupt && !result.blocks_processed);
        d.mem[off] ^= 1u;
    }
    reads = d.read_ops;
    ic_u64 bytes = d.read_bytes_total;
    assert(ic_hotpack_load_ex(c, &ops, hp, 3, TEST_HOTPACK_FLAGS, &result) == IC_OK);
    assert(result.blocks_processed == count - 1u && ic_cache_has_hot_hints(c));
    assert(d.read_ops - reads == 3u + 128u);
    assert(d.read_bytes_total - bytes == 24 * 1024 + 32 * mib);
    assert(d.write_ops == writes && d.flush_ops == flushes);
    assert(!ic_cache_try_read_hit(c, target, buf, sizeof(buf)));
    assert(ic_cache_try_read_hit(c, newest, buf, sizeof(buf)));
    assert(!memcmp(buf, d.mem + newest, sizeof(buf)));
    assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK && !ic_cache_has_hot_hints(c));
    assert(d.read_ops - reads == 3u + 129u && ic_cache_try_read_hit(c, target, buf, sizeof(buf)));
    assert(d.write_ops == writes && d.flush_ops == flushes);
    ic_cache_destroy(c);
    free(d.mem);
    puts("PASS    compact-hints           2049 LBAs, 24 KiB metadata, 128 + 1 home reads, no load writes");
}

/* Two index requests consume the first 250 ms exactly. Each idle
 * continuation then has time for one source request. */
static IC_RESULT ranked_hint_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    d->clock_ms += 125u;
    return mock_read(ctx, off, buf, len);
}

static void ranked_hint_test(void) {
    const ic_u64 order[] = {80, 160, 81, 159, 79, 220, 158};
    const ic_u64 expected[][8] = {
        {100, 80, 160, 81, 159, 79, 220, 158},
        {81, 100, 80, 160, 159, 79, 220, 158},
        {100, 80, 160, 159, 79, 220, 158, 0}
    };
    MOCK_DISK d = mock_disk_create(8ULL << 20);
    IC_DISK_OPS ops = mock_ops(&d);
    ops.read_bytes = ranked_hint_read;
    IC_CONFIG cfg = {.volume_bytes=d.size, .max_blocks=16, .min_blocks=1, .sector_size=4096};
    IC_COW_EXTENT hp = {6ULL << 20, 1ULL << 20};
    IC_HOTPACK_RESULT r;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c);
    for (unsigned i = 7; i > 0; --i) {
        ic_u64 idx = order[i - 1u];
        d.mem[idx * IC_BLOCK_SIZE] = (ic_u8)idx;
        assert(ic_cache_preload_hot_block(c, idx, d.mem + idx * IC_BLOCK_SIZE) == IC_OK);
    }
    assert(ic_hotpack_save_hints(c, &ops, &hp, 1, NULL, 0, &r) == IC_OK && r.blocks_processed == 7);
    ic_cache_destroy(c);
    for (unsigned mode = 0; mode < 3; ++mode) {
        c = ic_cache_create(&cfg, &ops);
        assert(c);
        ic_cache_set_ml_enabled(c, 0); /* Exercise exact T2 tail eviction. */
        assert(ic_cache_preload_hot_block(c, 100, d.mem + 100 * IC_BLOCK_SIZE) == IC_OK);
        ic_u64 before = d.read_ops;
        assert(ic_hotpack_load_ex(c, &ops, &hp, 1, TEST_HOTPACK_FLAGS, &r) == IC_OK);
        assert(!r.blocks_processed && ic_cache_has_hot_hints(c) && d.read_ops - before == 2);
        assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK);
        assert(ic_cache_is_full_hit(c, 80 * IC_BLOCK_SIZE, IC_BLOCK_SIZE));
        assert(ic_cache_is_full_hit(c, 81 * IC_BLOCK_SIZE, IC_BLOCK_SIZE));
        assert(!ic_cache_is_full_hit(c, 160 * IC_BLOCK_SIZE, IC_BLOCK_SIZE));
        /* A coalesced colder block may be promoted or removed before we
         * fetch a higher-priority hint. Neither may corrupt the T2 order. */
        if (mode == 1) {
            ic_u8 buf[IC_BLOCK_SIZE];
            assert(ic_cache_read(c, 81 * IC_BLOCK_SIZE, buf, sizeof(buf)) == IC_OK && buf[0] == 81);
        } else if (mode == 2) {
            IC_COW_EXTENT discard = {81 * IC_BLOCK_SIZE, IC_BLOCK_SIZE};
            assert(ic_cache_prepare_cow_attach(c, &discard) == IC_OK);
        }
        assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK);
        assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK);
        assert(!ic_cache_has_hot_hints(c) && d.read_ops - before == 5);
        ic_u32 n = mode == 2 ? 7u : 8u;
        while (n > 1u) {
            --n;
            assert(ic_cache_set_target_blocks(c, n) == IC_OK);
            assert(!ic_cache_is_full_hit(c, expected[mode][n] * IC_BLOCK_SIZE, IC_BLOCK_SIZE));
            assert(ic_cache_is_full_hit(c, expected[mode][n-1u] * IC_BLOCK_SIZE, IC_BLOCK_SIZE));
        }
        ic_cache_destroy(c);
    }
    free(d.mem);
    puts("PASS    ranked-hints            zero first slice, interleaved runs, promotion, removal and T2 eviction");
}

/* A deterministic 10 ms per request exposes ordering at both deadlines.
 * These are scheduling tests, not measured HDD latency or throughput. */
static IC_RESULT timed_hint_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    d->clock_ms += 10u;
    return mock_read(ctx, off, buf, len);
}

static void scattered_hint_test(void) {
    const ic_u64 mib = 1ULL << 20, base = 4 * mib, stride = 8 * IC_BLOCK_SIZE;
    const ic_u32 count = 160u;
    const ic_u64 hottest = base + (count - 1u) * stride;
    MOCK_DISK d = mock_disk_create(48 * mib);
    IC_DISK_OPS ops = mock_ops(&d);
    ops.read_bytes = timed_hint_read;
    IC_COW_EXTENT hp = {40 * mib, 8 * mib};
    IC_COW_EXTENT journal = {28 * mib, 8 * mib};
    IC_CONFIG cfg = {.volume_bytes = d.size, .max_blocks = 512, .sector_size = 4096,
                     .defer_write_ms = 3000};
    IC_HOTPACK_RESULT result;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c);
    for (ic_u32 i = 0; i < count; ++i) {
        ic_u64 off = base + i * stride;
        assert(ic_cache_preload_hot_block(c, off >> IC_BLOCK_SHIFT, d.mem + off) == IC_OK);
    }
    assert(ic_hotpack_save_hints(c, &ops, &hp, 1, NULL, 0, &result) == IC_OK);
    assert(result.blocks_processed == count);
    ic_cache_destroy(c);

    c = ic_cache_create(&cfg, &ops);
    assert(c);
    ic_u8 buf[IC_BLOCK_SIZE];
    const ic_u64 partial = hottest - stride;
    assert(ic_cache_preload_hot_block_masked(c, partial >> IC_BLOCK_SHIFT, 0xff, d.mem + partial) == IC_OK);
    assert(ic_cache_preload_hot_block(c, journal.start_byte_offset >> IC_BLOCK_SHIFT,
                                      d.mem + journal.start_byte_offset) == IC_OK);
    assert(ic_hotpack_load_ex(c, &ops, &hp, 1, TEST_HOTPACK_FLAGS, &result) == IC_OK);
    /* Two metadata requests, then 23 of the hottest nonresident lines.
     * An ascending global sort would have missed the highest LBAs. */
    assert(d.read_ops == 25 && result.blocks_processed == 23);
    assert(ic_cache_has_hot_hints(c) && !ic_cache_is_full_hit(c, base, IC_BLOCK_SIZE));
    assert(ic_cache_is_full_hit(c, hottest, IC_BLOCK_SIZE));
    assert(ic_cache_is_full_hit(c, hottest - 23u * stride, IC_BLOCK_SIZE));
    assert(!ic_cache_is_full_hit(c, partial, IC_BLOCK_SIZE));
    assert(ic_cache_is_full_hit(c, partial, 4096));
    assert(ic_cache_prepare_cow_attach(c, &journal) == IC_OK);
    assert(ic_cache_has_hot_hints(c) && ic_cache_is_full_hit(c, hottest, IC_BLOCK_SIZE));
    assert(!ic_cache_is_full_hit(c, journal.start_byte_offset, IC_BLOCK_SIZE));

    ic_u64 reads = d.read_ops;
    d.foreground_waiters = 1;
    assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK && d.read_ops == reads);
    d.foreground_waiters = 0;
    /* The next candidates become partially resident, dirty, or redirected
     * between slices. None of these may be read or overwritten by prefetch. */
    const ic_u64 live = hottest - 24u * stride, dirty = live - stride, redirected = dirty - stride;
    IC_RESULT err = IC_OK;
    IC_COW_LOG *log = ic_cow_open(&ops, d.size, &journal, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(log && err == IC_OK);
    ic_cache_set_cow_log(c, log);
    memset(buf, 0xae, sizeof(buf));
    /* Inject a redirect without an L1 line so the CoW exclusion is tested
     * independently of the resident-line guard. */
    IC_COW_WRITE_SLICE slice = {redirected, IC_BLOCK_SIZE, buf};
    assert(ic_cow_append_batch(log, &slice, 1) == IC_OK);
    assert(ic_cow_has_active_range(log, redirected, IC_BLOCK_SIZE));
    assert(ic_cache_write(c, dirty, buf, 4096, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_preload_hot_block_masked(c, live >> IC_BLOCK_SHIFT, 0xff, d.mem + live) == IC_OK);
    memset(d.mem + base, 0xb7, IC_BLOCK_SIZE);
    reads = d.read_ops;
    ic_u64 writes = d.write_ops, flushes = d.flush_ops;
    unsigned slices = 0;
    while (ic_cache_has_hot_hints(c)) {
        ic_u64 before = d.read_ops;
        assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK);
        assert(d.read_ops - before <= 4 && ++slices <= 40);
    }
    assert(d.read_ops - reads == count - 24u - 3u);
    assert(d.write_ops == writes && d.flush_ops == flushes);
    assert(ic_cache_try_read_hit(c, base, buf, sizeof(buf)) && buf[0] == 0xb7);
    assert(ic_cache_try_read_hit(c, dirty, buf, 4096) && buf[0] == 0xae);
    assert(!ic_cache_is_full_hit(c, redirected, IC_BLOCK_SIZE));
    assert(ic_cache_read(c, redirected, buf, sizeof(buf)) == IC_OK && buf[0] == 0xae);
    assert(!ic_cache_is_full_hit(c, live, IC_BLOCK_SIZE));
    assert(ic_cache_flush(c, 1, 1) == IC_OK);
    ic_cache_set_cow_log(c, NULL);
    ic_cow_close(log, 0);
    ic_cache_destroy(c);
    /* Bound lifetime across busy periods. Invalidation and pressure must
     * retire the remaining plan without issuing any further source reads. */
    for (unsigned mode = 0; mode < 4; ++mode) {
        c = ic_cache_create(&cfg, &ops);
        assert(c);
        assert(ic_hotpack_load_ex(c, &ops, &hp, 1, TEST_HOTPACK_FLAGS, &result) == IC_OK);
        assert(ic_cache_has_hot_hints(c));
        reads = d.read_ops;
        if (mode == 0) d.clock_ms += 120000;
        if (mode == 1) assert(ic_cache_invalidate_clean(c) == IC_OK);
        if (mode == 2) assert(ic_cache_on_low_memory(c) == IC_OK);
        if (mode == 3) assert(ic_cache_resize_volume(c, d.size + 4096) == IC_OK);
        assert(!ic_cache_has_hot_hints(c));
        assert(ic_cache_continue_hot_hints(c, NULL) == IC_OK && d.read_ops == reads);
        ic_cache_destroy(c);
    }
    free(d.mem);
    printf("PASS    scattered-hints         priority before LBA, 23 initial + 133 deferred in %u slices, 4 skipped\n", slices);
}
#endif

/* A live attach after a new write must decline a pending log. The control
 * recovers it before any new writes. This models the order using the core. */
static int ordering_case(int late) {
    const ic_u64 mib = 1024ULL * 1024;
    ADV_DISK d = adv_disk_create(32 * mib);
    IC_DISK_OPS ops = adv_ops(&d);
    IC_COW_EXTENT ext[] = {{10 * mib, 8 * mib}, {22 * mib, 8 * mib}};
    IC_RESULT err = IC_OK;
    IC_COW_LOG *log = ic_cow_open(&ops, d.size, ext, 2, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(log);
    IC_CONFIG cfg = {.volume_bytes = d.size, .max_blocks = 256, .defer_write_ms = 3000};
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c);
    ic_cache_set_cow_log(c, log);
    ic_u8 a[4096], b[4096], buf[4096];
    memset(a, 0x11, sizeof(a));
    memset(b, 0x22, sizeof(b));
    assert(ic_cache_write(c, home, a, sizeof(a), IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    assert(ic_cow_pending_blocks(log) == 1);
    ic_cache_set_cow_log(c, NULL);
    ic_cache_destroy(c);
    ic_cow_close(log, 0);
    adv_power_loss(&d);
    cfg.defer_write_ms = 0;
    cfg.honor_app_flush = 1;
    c = ic_cache_create(&cfg, &ops);
    assert(c);
    if (!late) {
        log = ic_cow_open(&ops, d.size, ext, 2, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(log);
        ic_cow_close(log, 1);
    }
    assert(ic_cache_write(c, home, b, sizeof(b), IC_WRITE_FLAG_WRITE_THROUGH) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    assert(ic_cache_read(c, home, buf, sizeof(buf)) == IC_OK);
    assert(!memcmp(buf, b, sizeof(b)) && !memcmp(d.stable_mem + home, b, sizeof(b)));
    ic_u64 writes = d.write_ops;
    log = ic_cow_open(&ops, d.size, ext, 2, TEST_LIVE_ATTACH, &err);
    if (log) ic_cache_set_cow_log(c, log);
    assert(ic_cache_read(c, home, buf, sizeof(buf)) == IC_OK);
    int bad = memcmp(d.stable_mem + home, b, sizeof(b)) != 0 || memcmp(buf, b, sizeof(b)) != 0;
    if (late && (log || err != IC_ERR_CORRUPT || writes != d.write_ops)) bad = 1;
    int status = (!late && (!log || err != IC_OK || bad)) ? 2 : bad;
    printf("%-7s %-23s %-7s reopen=%d disk=%02X read=%02X expected=22\n",
        status == 2 ? "SETUP" : status ? "FAIL" : "PASS", "recovery-order-model",
        late ? "test" : "control", err, d.stable_mem[home], buf[0]);
    ic_cache_set_cow_log(c, NULL);
    if (log) ic_cow_close(log, 0);
    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    return status;
}

#ifndef IC_TEST_BASELINE
static void staged_journal_test(void) {
    ADV_DISK d = adv_disk_create(16ULL << 20);
    IC_DISK_OPS ops = adv_ops(&d);
    IC_COW_EXTENT ext = {4ULL << 20, 8ULL << 20};
    IC_RESULT err;
    ic_u8 *p = d.volatile_mem + ext.start_byte_offset;
    const ic_u64 gen = 0x56cd112233445577ULL;
    memset(p, 0, 3 * IC_COW_PAGE_SIZE);
    assert(!ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_PREPARE_STAGED, &err));
    assert(err == IC_ERR_CORRUPT && d.write_ops == 0);
    memcpy(p, IC_COW_STAGE_MAGIC, 8);
    memcpy(p + 8, &gen, 8);
    memcpy(p + 16, &ext.length_bytes, 8);
    const unsigned bad[] = {0, 16, 56, IC_COW_PAGE_SIZE, IC_COW_RING_START};
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        p[bad[i]] ^= 1;
        assert(!ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_PREPARE_STAGED, &err));
        assert(err == IC_ERR_CORRUPT && d.write_ops == 0);
        p[bad[i]] ^= 1;
    }
    d.fail_read_err = IC_ERR_IO;
    d.fail_read_start = ext.start_byte_offset + IC_COW_RING_START;
    d.fail_read_end = d.fail_read_start + IC_COW_PAGE_SIZE;
    assert(!ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_PREPARE_STAGED, &err));
    assert(err == IC_ERR_IO && d.write_ops == 0);
    d.fail_read_err = IC_OK;
    assert(adv_flush(&d) == IC_OK);
    d.fail_flush_err = IC_ERR_IO;
    assert(!ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_PREPARE_STAGED, &err));
    assert(err == IC_ERR_IO);
    adv_power_loss(&d);
    d.fail_flush_err = IC_OK;
    IC_COW_LOG *log = ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_PREPARE_STAGED, &err);
    assert(log && err == IC_OK);
    ic_cow_close(log, 0);
    adv_power_loss(&d);
    assert(((const IC_COW_SUPERBLOCK *)p)->generation == gen);
    assert(((const IC_COW_SUPERBLOCK *)(p + IC_COW_PAGE_SIZE))->generation == gen);
    ic_u64 writes = d.write_ops;
    log = ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_ATTACH_CLEAN, &err);
    assert(log && err == IC_OK && ic_cow_pending_blocks(log) == 0);
    ic_cow_close(log, 0);
    assert(!ic_cow_open(&ops, d.size, &ext, 1, IC_COW_OPEN_PREPARE_STAGED, &err));
    assert(err == IC_ERR_CORRUPT && d.write_ops == writes);
    adv_disk_destroy(&d);
    puts("PASS    staged-journal marker, injected failures and durable clean attach");
}
#endif

int main(void) {
    unsigned failed = 0, setup = 0, count = 0;
    enum { HOT_OFFLINE = FOREGROUND + 1, HOT_LATE, LIVE_ATTACH };
    for (int i = PARTIAL; i <= LIVE_ATTACH; ++i) {
        for (int stress = 0; stress <= 1; ++stress) {
            int r;
            if (i <= FOREGROUND) r = run_case((enum scenario)i, stress);
            else if (i == LIVE_ATTACH) r = ordering_case(stress);
            else r = hot_case(i == HOT_LATE, stress);
            if (r == 1) ++failed;
            if (r == 2) ++setup;
            ++count;
        }
    }
#ifndef IC_TEST_BASELINE
    staged_journal_test();
    compact_hint_test();
    scattered_hint_test();
    ranked_hint_test();
#endif
    printf("Cases=%u mismatches=%u setup_errors=%u\n", count, failed, setup);
    return setup ? 2 : failed ? 1 : 0;
}
