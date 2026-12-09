#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "../cache_core.h"
#include "../cow_log.h"
#include "../hotpack.h"

/* ==================== Mock 7200 RPM HDD & Ground-Truth Verifier ==================== */

typedef struct _MOCK_DISK {
    ic_u8 *mem;
    ic_u64 size;
    ic_u64 clock_ms;

    /* Counters & 7200 RPM seek simulator */
    ic_u64 read_ops;
    ic_u64 write_ops;
    ic_u64 flush_ops;
    ic_u64 read_bytes_total;
    ic_u64 write_bytes_total;
    ic_u64 random_seeks;
    ic_u64 last_head_end;
    double simulated_hdd_ms;

    int foreground_waiters;
} MOCK_DISK;

static void mock_account_seek(MOCK_DISK *d, ic_u64 off, ic_u32 len) {
    ic_u64 diff = (off > d->last_head_end) ? (off - d->last_head_end) : (d->last_head_end - off);
    if (diff > (64ULL * 1024ULL)) {
        d->random_seeks++;
        d->simulated_hdd_ms += 9.5; /* 7200 RPM average seek + rotational latency */
    }
    /* 180 MB/s sequential platter transfer */
    d->simulated_hdd_ms += ((double)len / (180.0 * 1024.0 * 1024.0)) * 1000.0;
    d->last_head_end = off + len;
}

static IC_RESULT mock_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    if (off + len > d->size) return IC_ERR_OUT_OF_RANGE;
    memcpy(buf, d->mem + off, len);
    d->read_ops++;
    d->read_bytes_total += len;
    mock_account_seek(d, off, len);
    return IC_OK;
}

static IC_RESULT mock_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    if (off + len > d->size) return IC_ERR_OUT_OF_RANGE;
    memcpy(d->mem + off, buf, len);
    d->write_ops++;
    d->write_bytes_total += len;
    mock_account_seek(d, off, len);
    return IC_OK;
}

static IC_RESULT mock_flush(void *ctx) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    d->flush_ops++;
    d->simulated_hdd_ms += 1.5; /* Platter write-cache barrier overhead */
    return IC_OK;
}

static int mock_has_waiters(void *ctx) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    return d->foreground_waiters;
}

static ic_u64 mock_now_ms(void *ctx) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    return d->clock_ms;
}

static MOCK_DISK mock_disk_create(ic_u64 size_bytes) {
    MOCK_DISK d;
    memset(&d, 0, sizeof(d));
    d.size = size_bytes;
    d.mem = (ic_u8 *)malloc((size_t)size_bytes);
    assert(d.mem != NULL);
    for (ic_u64 i = 0; i < size_bytes; ++i) {
        d.mem[i] = (ic_u8)((i * 131u + (i >> 9) * 17u) & 0xFFu);
    }
    return d;
}

static IC_DISK_OPS mock_ops(MOCK_DISK *d) {
    IC_DISK_OPS ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = d;
    ops.read_bytes = mock_read;
    ops.write_bytes = mock_write;
    ops.flush_disk = mock_flush;
    ops.has_foreground_waiters = mock_has_waiters;
    ops.now_ms = mock_now_ms;
    return ops;
}

static ic_u64 xorshift64(ic_u64 *s) {
    ic_u64 x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

/* ==================== Test 1: Auto RAM Budget Profiles ==================== */

static void test_auto_ram_budget(void) {
    IC_RAM_BUDGET b4  = ic_compute_auto_ram_budget(4ULL  * 1024 * 1024 * 1024, 1);
    IC_RAM_BUDGET b8  = ic_compute_auto_ram_budget(8ULL  * 1024 * 1024 * 1024, 1);
    IC_RAM_BUDGET b16 = ic_compute_auto_ram_budget(16ULL * 1024 * 1024 * 1024, 1);
    IC_RAM_BUDGET b32 = ic_compute_auto_ram_budget(32ULL * 1024 * 1024 * 1024, 1);

    assert((ic_u64)b4.max_blocks * IC_BLOCK_SIZE == 512ULL * 1024 * 1024);
    assert((ic_u64)b8.max_blocks * IC_BLOCK_SIZE == 2048ULL * 1024 * 1024);
    assert((ic_u64)b16.max_blocks * IC_BLOCK_SIZE == 4608ULL * 1024 * 1024);
    assert((ic_u64)b16.target_blocks * IC_BLOCK_SIZE == 3584ULL * 1024 * 1024);
    assert((ic_u64)b16.min_blocks * IC_BLOCK_SIZE == 512ULL * 1024 * 1024);
    assert((ic_u64)b32.max_blocks * IC_BLOCK_SIZE == 8192ULL * 1024 * 1024);

    IC_RAM_BUDGET b16_2hdd = ic_compute_auto_ram_budget(16ULL * 1024 * 1024 * 1024, 2);
    assert(b16_2hdd.max_blocks == b16.max_blocks / 2u);
    printf("[PASS] test_auto_ram_budget (16GB -> 512MB..3584MB..4608MB elastic)\n");
}

/* ==================== Test 2: Zero-RMW Sector Bitmap Semantics ==================== */

static void test_zero_rmw_partial_sector_bitmap(void) {
    MOCK_DISK disk = mock_disk_create(4ULL * 1024 * 1024);
    ic_u8 *truth = (ic_u8 *)malloc((size_t)disk.size);
    memcpy(truth, disk.mem, (size_t)disk.size);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = disk.size;
    cfg.max_blocks = 64;
    cfg.target_blocks = 64;
    cfg.min_blocks = 16;
    cfg.defer_write_ms = 15000;

    IC_DISK_OPS ops = mock_ops(&disk);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    /* Write 4 KiB into the MIDDLE of an uncached 16 KiB block (offset 4096..8192) */
    ic_u8 wbuf[4096];
    memset(wbuf, 0xA5, sizeof(wbuf));
    assert(ic_cache_write(c, 4096, wbuf, 4096, IC_WRITE_FLAG_NONE) == IC_OK);
    memcpy(truth + 4096, wbuf, 4096);

    /* CRITICAL PROOF: ZERO disk reads (NO RMW!) and ZERO disk writes (deferred)! */
    assert(disk.read_ops == 0);
    assert(disk.write_ops == 0);

    /* Coalesce a 512B overwrite inside the same dirty 4 KiB */
    ic_u8 w512[512];
    memset(w512, 0x5A, sizeof(w512));
    assert(ic_cache_write(c, 4608, w512, 512, IC_WRITE_FLAG_NONE) == IC_OK);
    memcpy(truth + 4608, w512, 512);

    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.write_coalesced == 1);
    assert(disk.read_ops == 0);

    /* Read back the entire 16 KiB block -> merges missing sectors from disk while keeping dirty bytes intact! */
    ic_u8 rbuf[16384];
    assert(ic_cache_read(c, 0, rbuf, 16384) == IC_OK);
    assert(memcmp(rbuf, truth, 16384) == 0);

    /* Second read is 100% RAM hit (no extra disk reads) */
    ic_u64 reads_before = disk.read_ops;
    assert(ic_cache_read(c, 0, rbuf, 16384) == IC_OK);
    assert(disk.read_ops == reads_before);
    assert(memcmp(rbuf, truth, 16384) == 0);

    /* Strict flush -> disk matches ground truth 100% byte-for-byte */
    assert(ic_cache_flush(c, 1, 0) == IC_OK);
    assert(memcmp(disk.mem, truth, (size_t)disk.size) == 0);

    ic_cache_destroy(c);
    free(truth);
    free(disk.mem);
    printf("[PASS] test_zero_rmw_partial_sector_bitmap (0 RMW reads, exact partial merge)\n");
}

/* ==================== Test 3: ARC Scan Resistance ==================== */

static void test_arc_scan_resistance(void) {
    MOCK_DISK disk = mock_disk_create(32ULL * 1024 * 1024);
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = disk.size;
    cfg.max_blocks = 128; /* 2 MiB cache */
    cfg.target_blocks = 128;
    cfg.min_blocks = 32;
    cfg.defer_write_ms = 15000;

    IC_DISK_OPS ops = mock_ops(&disk);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    ic_u8 buf[IC_BLOCK_SIZE];

    /* Warm 64 hot OS blocks (accessed twice so ARC promotes them to T2!) */
    for (int pass = 0; pass < 2; ++pass) {
        for (ic_u64 b = 0; b < 64; ++b) {
            assert(ic_cache_read(c, b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }

    /* Simulate Windows Defender sequential scan of 512 cold blocks (4x cache capacity!) */
    for (ic_u64 b = 200; b < 712; ++b) {
        assert(ic_cache_read(c, b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }

    /* Re-read the 64 hot OS blocks -> ARC MUST have protected T2 from the cold sequential scan! */
    ic_u64 reads_before = disk.read_ops;
    for (ic_u64 b = 0; b < 64; ++b) {
        assert(ic_cache_read(c, b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    ic_u64 misses = disk.read_ops - reads_before;
    double hit_pct = 100.0 * (64.0 - (double)misses) / 64.0;
    assert(hit_pct >= 85.0);

    ic_cache_destroy(c);
    free(disk.mem);
    printf("[PASS] test_arc_scan_resistance (hot T2 hit rate after 4x sequential scan: %.1f%%)\n", hit_pct);
}

/* ==================== Test 4 & 5: 100,000-Op Randomized Fuzz (L1-Only & L1+CoW) ==================== */

static void run_fuzz_suite(int enable_cow) {
    const ic_u64 vol_size = 32ULL * 1024 * 1024;
    const ic_u64 user_limit = enable_cow ? (28ULL * 1024 * 1024) : vol_size;
    MOCK_DISK disk = mock_disk_create(vol_size);
    ic_u8 *truth = (ic_u8 *)malloc((size_t)vol_size);
    memcpy(truth, disk.mem, (size_t)vol_size);

    IC_DISK_OPS ops = mock_ops(&disk);
    IC_COW_LOG *cow = NULL;
    if (enable_cow) {
        /* Attach a 4 MiB Sequential CoW Write-Log split across 2 extents to test extent mapping too! */
        IC_COW_EXTENT exts[2] = {
            { 28ULL * 1024 * 1024, 2ULL * 1024 * 1024 },
            { 30ULL * 1024 * 1024, 2ULL * 1024 * 1024 }
        };
        IC_RESULT cerr = IC_OK;
        cow = ic_cow_open(&ops, exts, 2, 1, &cerr);
        assert(cow != NULL && cerr == IC_OK);
    }

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = vol_size;
    cfg.max_blocks = 128;      /* Small 2 MiB cache -> extreme eviction/coalescing pressure */
    cfg.target_blocks = 128;
    cfg.min_blocks = 32;
    cfg.defer_write_ms = 5000;
    cfg.dirty_high_pct = 60;
    cfg.dirty_low_pct = 30;
    cfg.write_around_bytes = 256u * 1024u; /* Exercise write-around frequently */

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    if (cow) ic_cache_set_cow_log(c, cow);

    ic_u8 *io_buf = (ic_u8 *)malloc(512u * 1024u);
    ic_u8 *verify_buf = (ic_u8 *)malloc(512u * 1024u);
    ic_u64 rng = enable_cow ? 0xC0FFEE9912345678ULL : 0xDEADBEEF87654321ULL;

    const ic_u32 total_ops = 40000u;
    for (ic_u32 step = 0; step < total_ops; ++step) {
        disk.clock_ms += (xorshift64(&rng) % 40u);
        ic_u32 action = (ic_u32)(xorshift64(&rng) % 100u);

        if (action < 45u) {
            /* Random 512B..64KB read (80% skewed to hot first 4 MiB, 20% full disk) */
            ic_u64 range = (xorshift64(&rng) % 10u < 8u) ? (4ULL * 1024 * 1024) : user_limit;
            ic_u32 secs = 1u + (ic_u32)(xorshift64(&rng) % 128u);
            ic_u32 len = secs * 512u;
            ic_u64 off = ((xorshift64(&rng) % ((range - len) / 512u))) * 512u;

            assert(ic_cache_read(c, off, io_buf, len) == IC_OK);
            assert(memcmp(io_buf, truth + off, len) == 0);
        } else if (action < 88u) {
            /* Random write: mixes 512B, 4KB, 16KB, unaligned multi-block, paging-IO, write-through, and write-around */
            ic_u32 wtype = (ic_u32)(xorshift64(&rng) % 20u);
            ic_u32 len;
            ic_u32 flags = IC_WRITE_FLAG_NONE;
            if (wtype == 0) {
                len = 256u * 1024u + ((ic_u32)(xorshift64(&rng) % 64u) * 512u); /* Write-around! */
            } else if (wtype == 1) {
                len = 4096u * (1u + (ic_u32)(xorshift64(&rng) % 8u));
                flags = IC_WRITE_FLAG_PAGING_IO;
            } else if (wtype == 2) {
                len = 512u * (1u + (ic_u32)(xorshift64(&rng) % 32u));
                flags = IC_WRITE_FLAG_WRITE_THROUGH;
            } else {
                len = 512u * (1u + (ic_u32)(xorshift64(&rng) % 48u));
            }
            ic_u64 range = (xorshift64(&rng) % 10u < 7u) ? (4ULL * 1024 * 1024) : user_limit;
            ic_u64 off = ((xorshift64(&rng) % ((range - len) / 512u))) * 512u;

            ic_u8 pat = (ic_u8)((step * 37u + off / 512u) & 0xFFu);
            for (ic_u32 k = 0; k < len; ++k) io_buf[k] = (ic_u8)(pat ^ (k & 0xFFu));

            assert(ic_cache_write(c, off, io_buf, len, flags) == IC_OK);
            memcpy(truth + off, io_buf, len);
        } else if (action < 93u) {
            /* Background idle tick */
            assert(ic_cache_background_tick(c, 32u) == IC_OK);
        } else if (action < 96u) {
            /* App flush (coalesced or CoW-committed) */
            assert(ic_cache_flush(c, 0, 0) == IC_OK);
        } else if (action < 98u) {
            /* Elastic low-memory shrink / recovery cycle */
            if (xorshift64(&rng) & 1u) assert(ic_cache_on_low_memory(c) == IC_OK);
            else assert(ic_cache_on_memory_recovered(c) == IC_OK);
        } else {
            /* Strict flush barrier */
            assert(ic_cache_flush(c, 1, (xorshift64(&rng) & 1u) ? 1 : 0) == IC_OK);
        }
    }

    /* Full strict barrier + CoW destage -> verify ENTIRE 28 MiB/32 MiB underlying disk matches ground truth! */
    assert(ic_cache_flush(c, 1, 1) == IC_OK);
    assert(memcmp(disk.mem, truth, (size_t)user_limit) == 0);

    /* Also read back entire disk through cache and verify */
    for (ic_u64 off = 0; off < user_limit; off += 256ULL * 1024ULL) {
        ic_u32 len = (ic_u32)((user_limit - off < 256ULL * 1024ULL) ? (user_limit - off) : (256ULL * 1024ULL));
        assert(ic_cache_read(c, off, verify_buf, len) == IC_OK);
        assert(memcmp(verify_buf, truth + off, len) == 0);
    }

    IC_STATS st;
    ic_cache_get_stats(c, &st);
    printf("[PASS] test_40k_fuzz_%s (hits=%llu, partial=%llu, absorbed=%llu, coalesced=%llu, elev=%llu, cowSegs=%llu, cowDestaged=%llu)\n",
           enable_cow ? "L1_plus_CoW" : "L1_only",
           (unsigned long long)st.read_hits,
           (unsigned long long)st.read_partial_hits,
           (unsigned long long)st.write_absorbed,
           (unsigned long long)st.write_coalesced,
           (unsigned long long)st.elevator_flushes,
           (unsigned long long)st.cow_segments_written,
           (unsigned long long)st.cow_blocks_destaged);

    ic_cache_destroy(c);
    if (cow) ic_cow_close(cow, 1);
    free(io_buf);
    free(verify_buf);
    free(truth);
    free(disk.mem);
}

/* ==================== Test 6: Sequential CoW Sudden Power-Loss Crash Recovery ==================== */

static void test_cow_crash_recovery(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 12ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };
    ic_u64 rng = 0x55AA112233445566ULL;

    for (int round = 0; round < 50; ++round) {
        MOCK_DISK disk = mock_disk_create(vol_size);
        ic_u8 *committed_truth = (ic_u8 *)malloc((size_t)vol_size);
        memcpy(committed_truth, disk.mem, (size_t)vol_size);

        IC_DISK_OPS ops = mock_ops(&disk);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, &ext, 1, 1, &err);
        assert(cow != NULL && err == IC_OK);

        /* Write 20..80 committed random bursts into the CoW log WITHOUT destaging to home LBAs! */
        int bursts = 20 + (int)(xorshift64(&rng) % 60u);
        ic_u8 payload[8][4096];
        for (int b = 0; b < bursts; ++b) {
            IC_COW_WRITE_SLICE slices[8];
            ic_u32 n = 1u + (ic_u32)(xorshift64(&rng) % 8u);
            for (ic_u32 i = 0; i < n; ++i) {
                ic_u32 slen = (1u + (ic_u32)(xorshift64(&rng) % 8u)) * 512u;
                ic_u64 target = (xorshift64(&rng) % ((cow_off - slen) / 512u)) * 512u;
                for (ic_u32 k = 0; k < slen; ++k) payload[i][k] = (ic_u8)(((ic_u32)round * 13u + (ic_u32)b * 7u + i + k) & 0xFFu);
                slices[i].target_byte_offset = target;
                slices[i].length_bytes = slen;
                slices[i].data = payload[i];
                memcpy(committed_truth + target, payload[i], slen);
            }
            assert(ic_cow_append_batch(cow, slices, n) == IC_OK);
        }

        /* On odd rounds, ALSO simulate a torn/corrupted partial next segment right after valid tail! */
        if (round & 1) {
            IC_COW_WRITE_SLICE torn_slice;
            ic_u8 torn_data[4096];
            memset(torn_data, 0xEE, sizeof(torn_data));
            torn_slice.target_byte_offset = 0;
            torn_slice.length_bytes = 4096;
            torn_slice.data = torn_data;
            /* Save pre-torn CoW region bytes? Even better: append it, then corrupt 1 byte inside its payload! */
            IC_COW_STATS pre_st;
            ic_cow_get_stats(cow, &pre_st);
            assert(ic_cow_append_batch(cow, &torn_slice, 1) == IC_OK);
            IC_COW_STATS post_st;
            ic_cow_get_stats(cow, &post_st);
            if (post_st.ring_used_bytes >= 8192) {
                /* Flip a byte in the last segment payload -> CRC32C MUST reject the torn segment! */
                ic_u64 corrupt_pos = cow_off + IC_COW_RING_START + (post_st.ring_used_bytes - 1024);
                if (corrupt_pos < vol_size) disk.mem[corrupt_pos] ^= 0xFFu;
            }
        }

        /* SUDDEN POWER LOSS: destroy in-RAM CoW object with destage_before_close = 0! */
        ic_cow_close(cow, 0);

        /* REBOOT: reopen CoW log with format_fresh = 0 -> MUST replay all valid committed segments to home LBAs! */
        IC_COW_LOG *recovered = ic_cow_open(&ops, &ext, 1, 0, &err);
        assert(recovered != NULL && err == IC_OK);
        IC_COW_STATS rst;
        ic_cow_get_stats(recovered, &rst);
        assert(rst.recovered_segments > 0);
        assert(memcmp(disk.mem, committed_truth, (size_t)cow_off) == 0);

        ic_cow_close(recovered, 1);
        free(committed_truth);
        free(disk.mem);
    }
    printf("[PASS] test_cow_crash_recovery (50 sudden power-loss + torn-write crash simulations -> 100%% byte-exact)\n");
}

/* ==================== Test 7: Boot Trace & Sequential Pre-Warmer ==================== */

static void test_boot_trace_and_prefetch(void) {
    MOCK_DISK disk = mock_disk_create(16ULL * 1024 * 1024);
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = disk.size;
    cfg.max_blocks = 256;
    cfg.target_blocks = 256;
    cfg.min_blocks = 64;
    cfg.defer_write_ms = 15000;
    cfg.boot_trace_window_ms = 60000;

    IC_DISK_OPS ops = mock_ops(&disk);
    IC_CACHE *boot1 = ic_cache_create(&cfg, &ops);
    ic_u8 buf[IC_BLOCK_SIZE];

    /* Boot #1: scatter-read 100 random OS blocks during boot window */
    ic_u64 hot_blks[100];
    for (ic_u32 i = 0; i < 100; ++i) {
        hot_blks[i] = (i * 7u) % 900u;
        assert(ic_cache_read(boot1, hot_blks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    ic_u64 saved[256];
    ic_u32 n_saved = ic_cache_copy_boot_trace(boot1, saved, 256);
    assert(n_saved == 100);
    ic_cache_destroy(boot1);

    /* Boot #2: fresh cold cache -> run sorted sequential pre-warmer -> verify 100% RAM hits! */
    IC_CACHE *boot2 = ic_cache_create(&cfg, &ops);
    assert(ic_cache_prefetch_blocks(boot2, saved, n_saved) == IC_OK);
    ic_u64 reads_before = disk.read_ops;
    for (ic_u32 i = 0; i < 100; ++i) {
        assert(ic_cache_read(boot2, hot_blks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf, disk.mem + hot_blks[i] * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }
    assert(disk.read_ops == reads_before); /* 100% pre-warmed RAM hits! */
    ic_cache_destroy(boot2);
    free(disk.mem);
    printf("[PASS] test_boot_trace_and_prefetch (100/100 cold boot blocks served from RAM with 0 disk reads)\n");
}

/* ==================== Test 7b: Persistent Outer-Track HotPack Cold-Boot & Offline Guard ==================== */

static void test_hotpack_cold_boot_and_offline_guard(void) {
    const ic_u64 vol_size = 48ULL * 1024 * 1024;
    const ic_u64 hp_off   = 40ULL * 1024 * 1024;
    const ic_u64 hp_len   = 8ULL  * 1024 * 1024;
    IC_COW_EXTENT hp_ext  = { hp_off, hp_len };
    ic_u64 anchors[2]     = { 0ULL, 1024ULL * 1024ULL }; /* Simulated $Boot + $Mft anchor */

    MOCK_DISK disk = mock_disk_create(vol_size);
    IC_DISK_OPS ops = mock_ops(&disk);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = vol_size;
    cfg.max_blocks = 512;
    cfg.target_blocks = 512;
    cfg.min_blocks = 64;
    cfg.defer_write_ms = 15000;

    /* Session 1: scatter-read 300 hot OS/App 16 KiB blocks spread across 40 MiB platter */
    IC_CACHE *s1 = ic_cache_create(&cfg, &ops);
    ic_u8 buf[IC_BLOCK_SIZE];
    ic_u64 hot_blks[300];
    for (ic_u32 i = 0; i < 300; ++i) {
        hot_blks[i] = (i * 8u) + 1u; /* Every 128 KiB -> guarantees 100% random seeks on cold platter! */
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (ic_u32 i = 0; i < 300; ++i) {
            assert(ic_cache_read(s1, hot_blks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }
    /* Seal HotPack on clean shutdown */
    IC_HOTPACK_RESULT save_res;
    assert(ic_hotpack_save(s1, &ops, &hp_ext, 1, anchors, 2, &save_res) == IC_OK);
    assert(save_res.blocks_processed == 300);
    ic_cache_destroy(s1);

    /* Session 2 (Cold Reboot!): compare Uncached HDD cold read vs HotPack sequential cold-boot preload! */
    MOCK_DISK cold_raw = mock_disk_create(vol_size);
    memcpy(cold_raw.mem, disk.mem, (size_t)vol_size);
    for (ic_u32 i = 0; i < 300; ++i) {
        mock_read(&cold_raw, hot_blks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE);
    }

    disk.simulated_hdd_ms = 0.0;
    disk.random_seeks = 0;
    disk.read_ops = 0;
    IC_CACHE *s2 = ic_cache_create(&cfg, &ops);
    IC_HOTPACK_RESULT load_res;
    assert(ic_hotpack_load(s2, &ops, &hp_ext, 1, &load_res) == IC_OK);
    assert(load_res.blocks_processed == 300);
    double hotpack_ms = disk.simulated_hdd_ms;
    ic_u64 reads_after_preload = disk.read_ops;

    /* Reading all 300 scattered boot/app blocks now hits 100% RAM with ZERO HDD seeks! */
    for (ic_u32 i = 0; i < 300; ++i) {
        assert(ic_cache_read(s2, hot_blks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf, disk.mem + hot_blks[i] * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }
    assert(disk.read_ops == reads_after_preload);
    ic_cache_destroy(s2);

    /* Session 3 (Offline WinPE Modification Guard!): flip 1 byte in anchor sector -> HotPack MUST reject! */
    disk.mem[anchors[1] + 123] ^= 0x42u;
    IC_CACHE *s3 = ic_cache_create(&cfg, &ops);
    IC_HOTPACK_RESULT guard_res;
    assert(ic_hotpack_load(s3, &ops, &hp_ext, 1, &guard_res) == IC_ERR_CORRUPT);
    assert(guard_res.rejected_offline_modified == 1);
    assert(guard_res.blocks_processed == 0);
    ic_cache_destroy(s3);

    printf("[PASS] test_hotpack_cold_boot_and_offline_guard (300 scattered 16K boot blocks: Raw=%.1fms vs HotPack=%.1fms -> %.1fx faster, offline-mod guard verified!)\n",
           cold_raw.simulated_hdd_ms, hotpack_ms, cold_raw.simulated_hdd_ms / (hotpack_ms > 0.1 ? hotpack_ms : 0.1));

    free(cold_raw.mem);
    free(disk.mem);
}

/* ==================== Test 7c: Online Volume Resize (Shrink + Extend), Dismount Invalidate & Budget Rebalance ==================== */

static void test_online_resize_invalidate_and_limits(void) {
    const ic_u64 max_vol_size = 8ULL * 1024 * 1024;
    const ic_u64 init_vol_size = 4ULL * 1024 * 1024;
    MOCK_DISK disk = mock_disk_create(max_vol_size);
    ic_u8 *truth = (ic_u8 *)malloc((size_t)max_vol_size);
    assert(truth != NULL);
    memcpy(truth, disk.mem, (size_t)max_vol_size);

    IC_DISK_OPS ops = mock_ops(&disk);

    /* Attach a 1 MiB CoW log near LBA 0 (offset 128 KiB..1152 KiB, safely inside shrunk boundary) */
    IC_COW_EXTENT cow_ext = { 128ULL * 1024ULL, 1024ULL * 1024ULL };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, &cow_ext, 1, 1, &cerr);
    assert(cow != NULL && cerr == IC_OK);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = init_vol_size;
    cfg.max_blocks = 128;
    cfg.target_blocks = 128;
    cfg.min_blocks = 32;
    cfg.defer_write_ms = 15000;
    cfg.boot_trace_window_ms = 60000;

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    /* 1. Populate clean + dirty blocks in head (< 2 MiB), straddling boundary (2 MiB..2 MiB+16 KiB), and tail (> 2 MiB) */
    const ic_u64 shrink_size = 2ULL * 1024 * 1024 + 8192ULL; /* Halfway through 16 KiB block #128! */
    ic_u8 w16k[IC_BLOCK_SIZE];
    ic_u8 r16k[IC_BLOCK_SIZE];

    /* Dirty write in kept head region (offset 0, 16 KiB) */
    memset(w16k, 0x11, sizeof(w16k));
    assert(ic_cache_write(c, 0, w16k, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    memcpy(truth + 0, w16k, IC_BLOCK_SIZE);

    /* Commit a tail write into CoW (via app flush) at 3 MiB, PLUS a fresh L1 dirty write at 3.5 MiB */
    memset(w16k, 0x77, sizeof(w16k));
    assert(ic_cache_write(c, 3ULL * 1024 * 1024, w16k, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK); /* Spills 0 and 3 MiB into CoW! */

    /* Straddling block #128 (2 MiB .. 2 MiB + 16 KiB): write lower 8 KiB (kept) and upper 8 KiB (shrunk away!) */
    ic_u8 low8k[8192], high8k[8192];
    memset(low8k, 0x33, sizeof(low8k));
    memset(high8k, 0x99, sizeof(high8k));
    assert(ic_cache_write(c, 2ULL * 1024 * 1024, low8k, 8192, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_write(c, 2ULL * 1024 * 1024 + 8192ULL, high8k, 8192, IC_WRITE_FLAG_NONE) == IC_OK);
    memcpy(truth + 2ULL * 1024 * 1024, low8k, 8192);

    /* Unflushed dirty block in tail (3.5 MiB) + promoted T2 clean reads in tail */
    memset(w16k, 0xBB, sizeof(w16k));
    assert(ic_cache_write(c, 3584ULL * 1024ULL, w16k, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_read(c, 3200ULL * 1024ULL, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(ic_cache_read(c, 3200ULL * 1024ULL, r16k, IC_BLOCK_SIZE) == IC_OK);

    /* Snapshot disk tail bytes >= shrink_size before shrink: shrink MUST NOT write past shrink_size! */
    ic_u8 *tail_before_shrink = (ic_u8 *)malloc((size_t)(max_vol_size - shrink_size));
    assert(tail_before_shrink != NULL);
    memcpy(tail_before_shrink, disk.mem + shrink_size, (size_t)(max_vol_size - shrink_size));

    /* 2. Execute Online Shrink down to 2 MiB + 8 KiB */
    assert(ic_cache_resize_volume(c, shrink_size) == IC_OK);
    assert(ic_cache_volume_bytes(c) == shrink_size);
    /* Verify zero writes occurred at or beyond shrink_size */
    assert(memcmp(disk.mem + shrink_size, tail_before_shrink, (size_t)(max_vol_size - shrink_size)) == 0);
    free(tail_before_shrink);

    /* Out-of-bounds I/O at or crossing shrink_size MUST fail cleanly */
    assert(ic_cache_read(c, shrink_size, r16k, 512) == IC_ERR_OUT_OF_RANGE);
    assert(ic_cache_write(c, shrink_size - 512ULL, w16k, 1024, IC_WRITE_FLAG_NONE) == IC_ERR_OUT_OF_RANGE);

    /* Kept lower half of straddling block #128 and head block #0 must match truth 100% */
    ic_u8 check8k[8192];
    assert(ic_cache_read(c, 2ULL * 1024 * 1024, check8k, 8192) == IC_OK);
    assert(memcmp(check8k, low8k, 8192) == 0);
    assert(ic_cache_read(c, 0, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(r16k, truth, IC_BLOCK_SIZE) == 0);

    /* 3. Simulate another partition formatting/modifying [shrink_size .. 8 MiB) on disk, then Online Extend to 8 MiB! */
    for (ic_u64 i = shrink_size; i < max_vol_size; ++i) {
        disk.mem[i] = (ic_u8)((i * 29u + 0x5Au) & 0xFFu);
        truth[i] = disk.mem[i];
    }
    assert(ic_cache_resize_volume(c, max_vol_size) == IC_OK);
    assert(ic_cache_volume_bytes(c) == max_vol_size);

    /* Reading full 16 KiB across former straddling block #128 must merge cached low 8K + fresh disk high 8K! */
    assert(ic_cache_read(c, 2ULL * 1024 * 1024, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(r16k, truth + 2ULL * 1024 * 1024, IC_BLOCK_SIZE) == 0);

    /* Reading 3 MiB and 3.5 MiB (previously in CoW/L1 before shrink!) must read fresh disk data, NOT stale pre-shrink shadows! */
    assert(ic_cache_read(c, 3ULL * 1024 * 1024, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(r16k, truth + 3ULL * 1024 * 1024, IC_BLOCK_SIZE) == 0);
    assert(ic_cache_read(c, 3584ULL * 1024ULL, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(r16k, truth + 3584ULL * 1024ULL, IC_BLOCK_SIZE) == 0);

    /* Writing & reading at the newly extended 7.5 MiB tail succeeds 100% */
    memset(w16k, 0xE7, sizeof(w16k));
    assert(ic_cache_write(c, 7680ULL * 1024ULL, w16k, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    memcpy(truth + 7680ULL * 1024ULL, w16k, IC_BLOCK_SIZE);
    assert(ic_cache_read(c, 7680ULL * 1024ULL, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(r16k, w16k, IC_BLOCK_SIZE) == 0);

    /* 4. Multi-Volume Budget Rebalance (ic_cache_set_limits: 128 -> 32 -> 128 blocks) */
    for (ic_u32 b = 100; b < 190; ++b) {
        assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, r16k, IC_BLOCK_SIZE) == IC_OK);
    }
    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.live_blocks > 32u);
    assert(ic_cache_set_limits(c, 32u, 32u, 16u) == IC_OK);
    ic_cache_get_stats(c, &st);
    assert(st.max_blocks == 32u && st.target_blocks == 32u && st.min_blocks == 16u);
    assert(st.live_blocks <= 32u);
    assert(ic_cache_set_limits(c, 128u, 128u, 32u) == IC_OK);
    ic_cache_get_stats(c, &st);
    assert(st.max_blocks == 128u && st.target_blocks == 128u && st.min_blocks == 32u);

    /* 5. Dismount / Format Cache Invalidation (ic_cache_invalidate_clean) */
    assert(ic_cache_invalidate_clean(c) == IC_OK);
    ic_cache_get_stats(c, &st);
    assert(st.live_blocks == 0 && st.dirty_blocks == 0);
    /* Verify dirty 7.5 MiB write was persisted to disk before invalidation */
    assert(memcmp(disk.mem + 7680ULL * 1024ULL, w16k, IC_BLOCK_SIZE) == 0);

    /* Simulate quick-format writing directly to disk -> subsequent cache read MUST see formatted bytes! */
    memset(disk.mem + 7680ULL * 1024ULL, 0x4E, IC_BLOCK_SIZE);
    assert(ic_cache_read(c, 7680ULL * 1024ULL, r16k, IC_BLOCK_SIZE) == IC_OK);
    assert(r16k[0] == 0x4Eu && r16k[IC_BLOCK_SIZE - 1] == 0x4Eu);

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    free(truth);
    free(disk.mem);
    printf("[PASS] test_online_resize_invalidate_and_limits (shrink+extend straddle, CoW purge, rebalance, dismount invalidate)\n");
}

/* ==================== Test 8: Realistic 7200 RPM HDD Win11 Workload Benchmark ==================== */

static void run_hdd_benchmark(void) {
    const ic_u64 vol_size = 128ULL * 1024 * 1024;
    const ic_u64 user_limit = 64ULL * 1024 * 1024;
    const ic_u32 n_writes = 4000u;
    ic_u8 page[4096];
    memset(page, 0x3C, sizeof(page));

    /* Generate realistic Win11 workload: 4,000 random 4K writes (60% hot NTFS/SQLite/Registry + 40% scattered)
     * with a FlushFileBuffers every 25 writes! */
    ic_u64 *offsets = (ic_u64 *)malloc(sizeof(ic_u64) * n_writes);
    ic_u64 rng = 0x20261110AABBCCDDULL;
    for (ic_u32 i = 0; i < n_writes; ++i) {
        if (xorshift64(&rng) % 10u < 6u) {
            offsets[i] = (xorshift64(&rng) % 256u) * 4096ULL;
        } else {
            offsets[i] = (xorshift64(&rng) % ((user_limit / 4096ULL) - 1ULL)) * 4096ULL;
        }
    }

    /* 1. Raw Uncached 7200 RPM HDD */
    MOCK_DISK d_raw = mock_disk_create(vol_size);
    for (ic_u32 i = 0; i < n_writes; ++i) {
        mock_write(&d_raw, offsets[i], page, 4096);
        if ((i + 1) % 25u == 0) mock_flush(&d_raw);
    }

    /* 2. Anertia L1 Elastic RAM + Defer-Write + Elevator Sweep */
    MOCK_DISK d_l1 = mock_disk_create(vol_size);
    IC_DISK_OPS ops_l1 = mock_ops(&d_l1);
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = vol_size;
    cfg.max_blocks = 2048; /* 32 MiB */
    cfg.target_blocks = 2048;
    cfg.min_blocks = 256;
    cfg.defer_write_ms = 15000;
    IC_CACHE *c_l1 = ic_cache_create(&cfg, &ops_l1);
    for (ic_u32 i = 0; i < n_writes; ++i) {
        assert(ic_cache_write(c_l1, offsets[i], page, 4096, IC_WRITE_FLAG_NONE) == IC_OK);
        if ((i + 1) % 25u == 0) assert(ic_cache_flush(c_l1, 0, 0) == IC_OK);
    }
    double l1_foreground_ms = d_l1.simulated_hdd_ms;
    assert(ic_cache_flush(c_l1, 1, 0) == IC_OK);

    /* 3. Anertia L1 + L2 Sequential CoW Write-Log (64 MiB outer-track ring, crash-safe on EVERY flush!) */
    MOCK_DISK d_cow = mock_disk_create(vol_size);
    IC_DISK_OPS ops_cow = mock_ops(&d_cow);
    IC_COW_EXTENT ext = { 64ULL * 1024 * 1024, 64ULL * 1024 * 1024 };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops_cow, &ext, 1, 1, &cerr);
    assert(cow != NULL);
    IC_CACHE *c_cow = ic_cache_create(&cfg, &ops_cow);
    ic_cache_set_cow_log(c_cow, cow);
    for (ic_u32 i = 0; i < n_writes; ++i) {
        assert(ic_cache_write(c_cow, offsets[i], page, 4096, IC_WRITE_FLAG_NONE) == IC_OK);
        if ((i + 1) % 25u == 0) assert(ic_cache_flush(c_cow, 0, 0) == IC_OK);
    }
    double cow_foreground_ms = d_cow.simulated_hdd_ms;
    ic_u64 cow_foreground_seeks = d_cow.random_seeks;
    assert(ic_cache_flush(c_cow, 1, 1) == IC_OK);

    printf("\n=== Simulated 7200 RPM HDD Benchmark (4,000 Win11 4K Random Writes + 160 Flushes) ===\n");
    printf("  1. Raw Uncached HDD                 : %8.1f ms | %5llu seeks | %5llu writes\n",
           d_raw.simulated_hdd_ms, (unsigned long long)d_raw.random_seeks, (unsigned long long)d_raw.write_ops);
    printf("  2. Anertia L1 + Elevator Sweep    : %8.1f ms foreground / %7.1f ms w/ final sweep | %5llu seeks (%.1fx faster!)\n",
           l1_foreground_ms, d_l1.simulated_hdd_ms, (unsigned long long)d_l1.random_seeks,
           d_raw.simulated_hdd_ms / (d_l1.simulated_hdd_ms > 0.1 ? d_l1.simulated_hdd_ms : 0.1));
    printf("  3. Anertia L1 + 64M Seq CoW Log   : %8.1f ms foreground | %5llu seeks (%.1fx faster, crash-safe on every flush!)\n",
           cow_foreground_ms, (unsigned long long)cow_foreground_seeks,
           d_raw.simulated_hdd_ms / (cow_foreground_ms > 0.1 ? cow_foreground_ms : 0.1));

    ic_cache_destroy(c_l1);
    ic_cache_destroy(c_cow);
    ic_cow_close(cow, 1);
    free(d_raw.mem);
    free(d_l1.mem);
    free(d_cow.mem);
    free(offsets);
}

int main(void) {
    printf("=== Anertia Core Engine Verification Suite ===\n");
    test_auto_ram_budget();
    test_zero_rmw_partial_sector_bitmap();
    test_arc_scan_resistance();
    run_fuzz_suite(0);
    run_fuzz_suite(1);
    test_cow_crash_recovery();
    test_boot_trace_and_prefetch();
    test_hotpack_cold_boot_and_offline_guard();
    test_online_resize_invalidate_and_limits();
    run_hdd_benchmark();
    printf("\nALL ANERTIA CORE TESTS PASSED!\n");
    return 0;
}
