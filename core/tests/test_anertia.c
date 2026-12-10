#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
    int fail_writes;
    ic_u32 enforce_align;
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
    if (d->enforce_align > 0u) {
        assert((off & (d->enforce_align - 1u)) == 0u);
        assert((len & (d->enforce_align - 1u)) == 0u);
    }
    if (off > d->size || (ic_u64)len > d->size - off) return IC_ERR_OUT_OF_RANGE;
    memcpy(buf, d->mem + off, len);
    d->read_ops++;
    d->read_bytes_total += len;
    mock_account_seek(d, off, len);
    return IC_OK;
}

static IC_RESULT mock_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    MOCK_DISK *d = (MOCK_DISK *)ctx;
    if (d->fail_writes) return IC_ERR_IO;
    if (d->enforce_align > 0u) {
        assert((off & (d->enforce_align - 1u)) == 0u);
        assert((len & (d->enforce_align - 1u)) == 0u);
    }
    if (off > d->size || (ic_u64)len > d->size - off) return IC_ERR_OUT_OF_RANGE;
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

    assert((ic_u64)b4.max_blocks * IC_BLOCK_SIZE == 384ULL * 1024 * 1024);
    assert((ic_u64)b8.max_blocks * IC_BLOCK_SIZE == 1024ULL * 1024 * 1024);
    assert((ic_u64)b16.max_blocks * IC_BLOCK_SIZE == 2048ULL * 1024 * 1024);
    assert((ic_u64)b16.target_blocks * IC_BLOCK_SIZE == 1536ULL * 1024 * 1024);
    assert((ic_u64)b16.min_blocks * IC_BLOCK_SIZE == 256ULL * 1024 * 1024);
    assert((ic_u64)b32.max_blocks * IC_BLOCK_SIZE == 4096ULL * 1024 * 1024);

    IC_RAM_BUDGET b16_2hdd = ic_compute_auto_ram_budget(16ULL * 1024 * 1024 * 1024, 2);
    assert(b16_2hdd.max_blocks == b16.max_blocks / 2u);

    /* Verify multi-partition floor invariant: active_hdd_count * per_min <= global max_mb even at 16 volumes! */
    IC_RAM_BUDGET b4_16 = ic_compute_auto_ram_budget(4ULL * 1024 * 1024 * 1024, 16);
    assert(16ULL * (ic_u64)b4_16.min_blocks * IC_BLOCK_SIZE <= 384ULL * 1024 * 1024);
    IC_RAM_BUDGET b16_16 = ic_compute_auto_ram_budget(16ULL * 1024 * 1024 * 1024, 16);
    assert(16ULL * (ic_u64)b16_16.min_blocks * IC_BLOCK_SIZE <= 2048ULL * 1024 * 1024);

    printf("[PASS] test_auto_ram_budget (conservative NonPagedPoolNx: 16GB -> 256MB..1536MB..2048MB, 32GB cap 4096MB)\n");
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
        cow = ic_cow_open(&ops, vol_size, exts, 2, IC_COW_OPEN_FORMAT_FRESH, &cerr);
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
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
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

        /* REBOOT: reopen CoW log with IC_COW_OPEN_RECOVER_ONLY -> MUST replay all valid committed segments to home LBAs! */
        IC_COW_LOG *recovered = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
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
    IC_COW_LOG *cow = ic_cow_open(&ops, init_vol_size, &cow_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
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

    /* 2. Execute Online Shrink down to 2 MiB + 8 KiB:
     *    P0-E.3 / T-C15: dirty tail blocks (high8k & 3.5 MiB) are safely flushed BEFORE shrink rather than lost,
     *    and ALL cached L1/CoW entries >= shrink_size are then evicted from RAM! */
    assert(ic_cache_resize_volume(c, shrink_size) == IC_OK);
    assert(ic_cache_volume_bytes(c) == shrink_size);
    /* Verify dirty tail blocks were flushed safely before shrinking (zero silent data loss!) */
    assert(memcmp(disk.mem + 2ULL * 1024 * 1024 + 8192ULL, high8k, 8192) == 0);
    assert(memcmp(disk.mem + 3584ULL * 1024ULL, w16k, IC_BLOCK_SIZE) == 0);
    assert(memcmp(disk.mem + 2ULL * 1024 * 1024, low8k, 8192) == 0);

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

/* ==================== Test 7d: Adversarial 50,000-Op Shadow-Disk Torture Test ==================== */

static void test_adversarial_shadow_oracle_50k(void) {
    /*
     * Brutal adversarial shadow-disk torture test:
     *   - 64 MiB physical backing storage + byte-exact ground-truth shadow_disk.
     *   - Outer-track 8 MiB L2 CoW ring pinned at [512 KiB .. 8,704 KiB) (forces frequent ring wraps & destage!).
     *   - Constrained L1 cache: max = 320 blocks (5 MiB), target = 256 blocks (4 MiB), min = 64 blocks (1 MiB)
     *     against up to 55 MiB active data working set (>13x L1 capacity!) -> relentless ARC T1/T2/B1/B2 eviction
     *     + 65% dirty high-watermark elevator sweeps + CoW wrap-around + low-memory shrinks!
     *   - 50,000 randomized operations mixing 512B / 1536B / 4KB / 12KB / 16KB / 64KB / 2MB write-around,
     *     PAGING_IO, WRITE_THROUGH, app flushes, strict barriers, low-memory shrink/recover, and mid-run
     *     online volume extend + half-block straddling shrink!
     */
    const ic_u64 max_phys_bytes = 64ULL * 1024 * 1024;
    const ic_u64 cow_start      = 512ULL * 1024ULL;
    const ic_u64 cow_bytes      = 8ULL * 1024 * 1024;
    const ic_u64 data_start     = 9ULL * 1024 * 1024; /* Disjoint from outer-track CoW ring */
    ic_u64 cur_vol_bytes        = 48ULL * 1024 * 1024;

    MOCK_DISK disk = mock_disk_create(max_phys_bytes);
    ic_u8 *shadow_disk = (ic_u8 *)malloc((size_t)max_phys_bytes);
    assert(shadow_disk != NULL);
    memcpy(shadow_disk, disk.mem, (size_t)max_phys_bytes);

    IC_DISK_OPS ops = mock_ops(&disk);
    IC_COW_EXTENT cow_ext = { cow_start, cow_bytes };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, cur_vol_bytes, &cow_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL && cerr == IC_OK);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes       = cur_vol_bytes;
    cfg.max_blocks         = 320u; /* 5 MiB peak */
    cfg.target_blocks      = 256u; /* 4 MiB steady */
    cfg.min_blocks         = 64u;  /* 1 MiB low-memory floor */
    cfg.defer_write_ms     = 5000u;
    cfg.dirty_high_pct     = 65u;
    cfg.dirty_low_pct      = 35u;
    cfg.write_around_bytes = 1024u * 1024u; /* 1 MiB write-around -> 2 MiB writes exercise write-around! */

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    const ic_u32 max_io = 2u * 1024u * 1024u;
    ic_u8 *wbuf = (ic_u8 *)malloc(max_io);
    ic_u8 *rbuf = (ic_u8 *)malloc(max_io);
    assert(wbuf != NULL && rbuf != NULL);

    static const ic_u32 k_sizes[7] = {
        512u,             /* Single 512B sector */
        1536u,            /* Odd 3-sector slice */
        4096u,            /* 4 KiB NTFS/SQLite page */
        12288u,           /* 12 KiB cross-16K-block straddler */
        16384u,           /* Full 16 KiB cache block */
        65536u,           /* 64 KiB multi-block cluster */
        2u * 1024u * 1024u /* 2 MiB sequential write-around! */
    };

    ic_u64 rng = 0xA11CE55ED50000ULL;
    const ic_u32 total_ops = 50000u;
    ic_u32 resize_events = 0;
    ic_u32 lowmem_cycles = 0;

    for (ic_u32 step = 0; step < total_ops; ++step) {
        disk.clock_ms += (xorshift64(&rng) % 35u);

        /* Scheduled mid-run online volume shrink & extend torture checkpoints */
        if (step == 10000u || step == 20000u || step == 30000u || step == 40000u) {
            ic_u64 new_vol;
            if (step == 10000u) {
                /* Shrink from 48 MiB down to 36 MiB + 8 KiB (half-block straddling boundary!) */
                new_vol = 36ULL * 1024 * 1024 + 8192ULL;
            } else if (step == 20000u) {
                /* Extend from 36 MiB+8K up to 58 MiB, mutating newly exposed disk tail beforehand */
                new_vol = 58ULL * 1024 * 1024;
                for (ic_u64 p = cur_vol_bytes; p < new_vol; p += 512ULL) {
                    ic_u8 fill = (ic_u8)(((p >> 9) * 53u + step) & 0xFFu);
                    memset(disk.mem + p, fill, 512);
                    memset(shadow_disk + p, fill, 512);
                }
            } else if (step == 30000u) {
                /* Shrink from 58 MiB down to 42 MiB + 4 KiB (quarter-block straddling boundary!) */
                new_vol = 42ULL * 1024 * 1024 + 4096ULL;
            } else {
                /* Final extend to full 64 MiB */
                new_vol = 64ULL * 1024 * 1024;
                for (ic_u64 p = cur_vol_bytes; p < new_vol; p += 512ULL) {
                    ic_u8 fill = (ic_u8)(((p >> 9) * 97u + step) & 0xFFu);
                    memset(disk.mem + p, fill, 512);
                    memset(shadow_disk + p, fill, 512);
                }
            }
            assert(ic_cache_resize_volume(c, new_vol) == IC_OK);
            cur_vol_bytes = new_vol;
            if (cur_vol_bytes < max_phys_bytes) {
                assert(ic_cache_read(c, cur_vol_bytes, rbuf, 512u) == IC_ERR_OUT_OF_RANGE);
            }
            resize_events++;
        }

        ic_u32 act = (ic_u32)(xorshift64(&rng) % 100u);
        ic_u64 usable_span = cur_vol_bytes - data_start;

        if (act < 44u) {
            /* Randomized Read (70% hot 6 MiB window to stress T2+partial-hit coalescing, 30% full partition) */
            ic_u32 sidx = (ic_u32)(xorshift64(&rng) % 6u); /* 512B..64KB reads */
            ic_u32 len = k_sizes[sidx];
            ic_u64 span = ((xorshift64(&rng) % 10u) < 7u && usable_span > 6ULL * 1024 * 1024)
                          ? (6ULL * 1024 * 1024) : usable_span;
            ic_u64 max_sectors = (span - len) / 512ULL;
            ic_u64 off = data_start + (xorshift64(&rng) % (max_sectors + 1ULL)) * 512ULL;

            assert(ic_cache_read(c, off, rbuf, len) == IC_OK);
            assert(memcmp(rbuf, shadow_disk + off, len) == 0);
        } else if (act < 90u) {
            /* Randomized Write (includes 2 MiB write-around, PAGING_IO, WRITE_THROUGH, and unaligned 12KB/1536B) */
            ic_u64 rpick = xorshift64(&rng) % 100u;
            ic_u32 len;
            if (rpick < 2u) {
                len = k_sizes[6]; /* 2 MiB write-around (keep frequency realistic while hitting ~450 times!) */
            } else {
                len = k_sizes[rpick % 6u];
            }

            ic_u32 wflags = IC_WRITE_FLAG_NONE;
            ic_u64 fpick = xorshift64(&rng) % 20u;
            if (fpick == 0) wflags = IC_WRITE_FLAG_PAGING_IO;
            else if (fpick == 1) wflags = IC_WRITE_FLAG_WRITE_THROUGH;

            ic_u64 span = ((xorshift64(&rng) % 10u) < 7u && usable_span > 6ULL * 1024 * 1024 && len <= 65536u)
                          ? (6ULL * 1024 * 1024) : usable_span;
            ic_u64 max_sectors = (span - len) / 512ULL;
            ic_u64 off = data_start + (xorshift64(&rng) % (max_sectors + 1ULL)) * 512ULL;

            /* Deterministic stamp per 512B sector so any stale sector is caught immediately */
            for (ic_u32 pos = 0; pos < len; pos += 512u) {
                ic_u64 lba = (off + pos) >> 9;
                ic_u32 word0 = step ^ (ic_u32)lba;
                ic_u8 base = (ic_u8)((step * 41u + lba * 19u) & 0xFFu);
                memset(wbuf + pos, base, 512u);
                memcpy(wbuf + pos, &word0, sizeof(word0));
            }

            assert(ic_cache_write(c, off, wbuf, len, wflags) == IC_OK);
            memcpy(shadow_disk + off, wbuf, len);
        } else if (act < 94u) {
            /* App flush -> commits dirty burst sequentially into 8 MiB CoW ring (forcing ring wraps!) */
            assert(ic_cache_flush(c, 0, 0) == IC_OK);
        } else if (act < 97u) {
            /* Background elevator & CoW destage tick */
            assert(ic_cache_background_tick(c, 32u) == IC_OK);
        } else if (act < 99u) {
            /* Low-memory shrink down toward 1 MiB / memory-recovery re-expansion */
            if (xorshift64(&rng) & 1ULL) assert(ic_cache_on_low_memory(c) == IC_OK);
            else assert(ic_cache_on_memory_recovered(c) == IC_OK);
            lowmem_cycles++;
        } else {
            /* Strict barrier flush */
            assert(ic_cache_flush(c, 1, (xorshift64(&rng) & 1ULL) ? 1 : 0) == IC_OK);
        }
    }

    /* Final strict barrier + full CoW destage -> verify EVERY SINGLE BYTE on raw disk matches shadow_disk! */
    assert(ic_cache_flush(c, 1, 1) == IC_OK);
    assert(memcmp(disk.mem, shadow_disk, (size_t)cow_start) == 0);
    assert(memcmp(disk.mem + data_start, shadow_disk + data_start, (size_t)(cur_vol_bytes - data_start)) == 0);

    /* Read back entire 55 MiB active region through cache to verify L1 + disk coherence */
    for (ic_u64 off = data_start; off < cur_vol_bytes; off += 256ULL * 1024ULL) {
        ic_u32 chunk = (ic_u32)((cur_vol_bytes - off < 256ULL * 1024ULL) ? (cur_vol_bytes - off) : (256ULL * 1024ULL));
        assert(ic_cache_read(c, off, rbuf, chunk) == IC_OK);
        assert(memcmp(rbuf, shadow_disk + off, chunk) == 0);
    }

    IC_STATS st;
    ic_cache_get_stats(c, &st);
    IC_COW_STATS cst;
    ic_cow_get_stats(cow, &cst);
    assert(st.write_around_bypass > 100u);
    assert(st.paging_bypass_writes > 200u);
    assert(st.cow_segments_written > 500u);
    assert(cst.active_redirect_blocks == 0u);

    printf("[PASS] test_adversarial_shadow_oracle_50k (50,000 ops, hits=%llu, partial=%llu, absorbed=%llu, coalesced=%llu, writeAround=%llu, paging=%llu, cowSegs=%llu, cowDestaged=%llu, resizes=%u, lowMem=%u -> 100%% byte-exact!)\n",
           (unsigned long long)st.read_hits,
           (unsigned long long)st.read_partial_hits,
           (unsigned long long)st.write_absorbed,
           (unsigned long long)st.write_coalesced,
           (unsigned long long)st.write_around_bypass,
           (unsigned long long)st.paging_bypass_writes,
           (unsigned long long)st.cow_segments_written,
           (unsigned long long)st.cow_blocks_destaged,
           resize_events,
           lowmem_cycles);

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    free(wbuf);
    free(rbuf);
    free(shadow_disk);
    free(disk.mem);
}

/* ==================== Test 7e: Pause -> External Disk Write -> Resume Coherence & Phase-0 CoW Replay ==================== */

static void test_pause_resume_and_phase0_cow_replay(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    const ic_u64 cow_off  = 6ULL * 1024 * 1024;
    const ic_u64 cow_len  = 2ULL * 1024 * 1024;
    MOCK_DISK disk = mock_disk_create(vol_size);
    IC_DISK_OPS ops = mock_ops(&disk);

    IC_COW_EXTENT cow_ext = { cow_off, cow_len };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL && cerr == IC_OK);
    assert(ic_cow_pending_blocks(cow) == 0u);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 128u;
    cfg.target_blocks  = 128u;
    cfg.min_blocks     = 32u;
    cfg.defer_write_ms = 15000u;

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    /* 1. Populate both clean T2 blocks (simulating NTFS $I30/$MFT in L1 RAM) and CoW-spilled dirty blocks */
    ic_u8 pre_pause_i30[IC_BLOCK_SIZE];
    ic_u8 dirty_mft[IC_BLOCK_SIZE];
    ic_u8 rbuf[IC_BLOCK_SIZE];
    memset(pre_pause_i30, 0xAA, sizeof(pre_pause_i30));
    memset(dirty_mft, 0xBB, sizeof(dirty_mft));
    memcpy(disk.mem + 64ULL * 1024ULL, pre_pause_i30, IC_BLOCK_SIZE);

    /* Read twice to promote block @ 64 KiB into protected ARC T2 clean working set */
    assert(ic_cache_read(c, 64ULL * 1024ULL, rbuf, IC_BLOCK_SIZE) == IC_OK);
    assert(ic_cache_read(c, 64ULL * 1024ULL, rbuf, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rbuf, pre_pause_i30, IC_BLOCK_SIZE) == 0);

    /* Write dirty block @ 128 KiB and spill to CoW via app flush */
    assert(ic_cache_write(c, 128ULL * 1024ULL, dirty_mft, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    assert(ic_cow_pending_blocks(cow) > 0u);

    /* 2. PAUSE transition (#28 regression proof!): ic_cache_invalidate_clean flushes L1, destages CoW, and evicts ALL clean T1/T2 blocks */
    assert(ic_cache_invalidate_clean(c) == IC_OK);
    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.live_blocks == 0u && st.dirty_blocks == 0u);
    assert(ic_cow_pending_blocks(cow) == 0u);
    assert(memcmp(disk.mem + 128ULL * 1024ULL, dirty_mft, IC_BLOCK_SIZE) == 0);

    /* 3. While PAUSED (pass-through), NTFS mutates both 64 KiB ($I30) and 128 KiB ($MFT) directly on underlying disk */
    ic_u8 passthrough_i30[IC_BLOCK_SIZE];
    ic_u8 passthrough_mft[IC_BLOCK_SIZE];
    memset(passthrough_i30, 0xCC, sizeof(passthrough_i30));
    memset(passthrough_mft, 0xDD, sizeof(passthrough_mft));
    memcpy(disk.mem + 64ULL * 1024ULL, passthrough_i30, IC_BLOCK_SIZE);
    memcpy(disk.mem + 128ULL * 1024ULL, passthrough_mft, IC_BLOCK_SIZE);

    /* 4. RESUME transition: ic_cache_invalidate_clean + subsequent reads MUST return 100% fresh post-pause disk data (ZERO stale $I30!) */
    assert(ic_cache_invalidate_clean(c) == IC_OK);
    assert(ic_cache_read(c, 64ULL * 1024ULL, rbuf, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rbuf, passthrough_i30, IC_BLOCK_SIZE) == 0);
    assert(ic_cache_read(c, 128ULL * 1024ULL, rbuf, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rbuf, passthrough_mft, IC_BLOCK_SIZE) == 0);

    /* 5. Phase-0 Pre-NTFS CoW Crash Replay proof (ic_cow_pending_blocks > 0 on dirty crash, 0 on clean reboot) */
    ic_u8 crash_block[4096];
    memset(crash_block, 0xFE, sizeof(crash_block));
    assert(ic_cache_write(c, 256ULL * 1024ULL, crash_block, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK); /* Committed to CoW ring, NOT yet destaged to home LBA! */
    assert(memcmp(disk.mem + 256ULL * 1024ULL, crash_block, 4096u) != 0);

    /* Simulate sudden power loss (dirty block was already committed to CoW ring, so L1 is clean!) */
    ic_cache_set_cow_log(c, NULL);
    ic_cow_close(cow, 0);
    ic_cache_destroy(c);

    /* Phase-0 Boot CoW Replay before NTFS mounts: ic_cow_open(..., IC_COW_OPEN_RECOVER_ONLY) replays & reports pending > 0 */
    IC_COW_LOG *phase0 = ic_cow_open(&ops, vol_size, &cow_ext, 1, IC_COW_OPEN_RECOVER_ONLY, &cerr);
    assert(phase0 != NULL && cerr == IC_OK);
    assert(ic_cow_pending_blocks(phase0) > 0u);
    ic_cow_close(phase0, 1);
    assert(memcmp(disk.mem + 256ULL * 1024ULL, crash_block, 4096u) == 0);

    /* Subsequent attach by AnertiaSvc sees healed CoW superblock with pending == 0 */
    IC_COW_LOG *svc_cow = ic_cow_open(&ops, vol_size, &cow_ext, 1, IC_COW_OPEN_RECOVER_OR_FORMAT, &cerr);
    assert(svc_cow != NULL && cerr == IC_OK);
    assert(ic_cow_pending_blocks(svc_cow) == 0u);
    ic_cow_close(svc_cow, 1);

    free(disk.mem);
    printf("[PASS] test_pause_resume_and_phase0_cow_replay (0 stale blocks across pause->write->resume, Phase-0 CoW replay verified)\n");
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
    IC_COW_LOG *cow = ic_cow_open(&ops_cow, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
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
    printf("  2. Anertia L1 + Elevator Sweep      : %8.1f ms foreground / %7.1f ms w/ final sweep | %5llu seeks (%.1fx faster!)\n",
           l1_foreground_ms, d_l1.simulated_hdd_ms, (unsigned long long)d_l1.random_seeks,
           d_raw.simulated_hdd_ms / (d_l1.simulated_hdd_ms > 0.1 ? d_l1.simulated_hdd_ms : 0.1));
    printf("  3. Anertia L1 + 64M Seq CoW Log     : %8.1f ms foreground | %5llu seeks (%.1fx faster, crash-safe on every flush!)\n",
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

/* ============================================================================
 * EXHAUSTIVE TWO-LAYER ADVERSARIAL TEST SUITE (T-C01 .. T-C19)
 * Models volatile HDD DRAM write-cache vs durable magnetic platters:
 *   - write_bytes() mutates ONLY volatile_mem (returns fail_write_err if injected)
 *   - flush_disk() commits volatile_mem -> stable_mem (returns fail_flush_err if injected)
 *   - adv_power_loss() wipes volatile_mem back to stable_mem!
 * ============================================================================ */

typedef struct _ADV_DISK {
    ic_u8    *volatile_mem;
    ic_u8    *stable_mem;
    ic_u64    size;
    ic_u64    clock_ms;
    ic_u64    read_ops;
    ic_u64    write_ops;
    ic_u64    flush_ops;
    ic_u32    enforce_align;
    IC_RESULT fail_read_err;
    ic_u64    fail_read_start;
    ic_u64    fail_read_end;
    IC_RESULT fail_write_err;
    IC_RESULT fail_flush_err;
    int       foreground_waiters;
} ADV_DISK;

static ADV_DISK adv_disk_create(ic_u64 size_bytes) {
    ADV_DISK d;
    memset(&d, 0, sizeof(d));
    d.size = size_bytes;
    d.volatile_mem = (ic_u8 *)malloc((size_t)size_bytes);
    d.stable_mem   = (ic_u8 *)malloc((size_t)size_bytes);
    assert(d.volatile_mem != NULL && d.stable_mem != NULL);
    for (ic_u64 i = 0; i < size_bytes; ++i) {
        ic_u8 v = (ic_u8)((i * 131u + (i >> 9) * 19u + 0x2Du) & 0xFFu);
        d.volatile_mem[i] = v;
        d.stable_mem[i]   = v;
    }
    return d;
}

static void adv_disk_destroy(ADV_DISK *d) {
    free(d->volatile_mem);
    free(d->stable_mem);
    d->volatile_mem = NULL;
    d->stable_mem = NULL;
}

static void adv_power_loss(ADV_DISK *d) {
    /* Sudden power cut: everything in HDD volatile DRAM cache not flushed to platter is lost! */
    memcpy(d->volatile_mem, d->stable_mem, (size_t)d->size);
}

static IC_RESULT adv_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    ADV_DISK *d = (ADV_DISK *)ctx;
    if (d->enforce_align > 0u) {
        assert((off & (d->enforce_align - 1u)) == 0u);
        assert((len & (d->enforce_align - 1u)) == 0u);
    }
    if (off > d->size || (ic_u64)len > d->size - off) return IC_ERR_OUT_OF_RANGE;
    if (d->fail_read_err != IC_OK) {
        if (d->fail_read_end <= d->fail_read_start ||
            (off < d->fail_read_end && off + (ic_u64)len > d->fail_read_start)) {
            return d->fail_read_err;
        }
    }
    memcpy(buf, d->volatile_mem + off, len);
    d->read_ops++;
    return IC_OK;
}

static IC_RESULT adv_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    ADV_DISK *d = (ADV_DISK *)ctx;
    if (d->fail_write_err != IC_OK) return d->fail_write_err;
    if (d->enforce_align > 0u) {
        assert((off & (d->enforce_align - 1u)) == 0u);
        assert((len & (d->enforce_align - 1u)) == 0u);
    }
    if (off > d->size || (ic_u64)len > d->size - off) return IC_ERR_OUT_OF_RANGE;
    memcpy(d->volatile_mem + off, buf, len);
    d->write_ops++;
    return IC_OK;
}

static IC_RESULT adv_flush(void *ctx) {
    ADV_DISK *d = (ADV_DISK *)ctx;
    if (d->fail_flush_err != IC_OK) return d->fail_flush_err;
    memcpy(d->stable_mem, d->volatile_mem, (size_t)d->size);
    d->flush_ops++;
    return IC_OK;
}

static int adv_has_waiters(void *ctx) {
    return ((ADV_DISK *)ctx)->foreground_waiters;
}

static ic_u64 adv_now_ms(void *ctx) {
    return ((ADV_DISK *)ctx)->clock_ms;
}

static IC_DISK_OPS adv_ops(ADV_DISK *d) {
    IC_DISK_OPS ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx                    = d;
    ops.read_bytes             = adv_read;
    ops.write_bytes            = adv_write;
    ops.flush_disk             = adv_flush;
    ops.has_foreground_waiters = adv_has_waiters;
    ops.now_ms                 = adv_now_ms;
    return ops;
}

static void adv_seal_seg_crc(IC_COW_SEG_HEADER *hdr, const ic_u8 *payload) {
    hdr->payload_crc32c = (hdr->payload_bytes > 0u && payload != NULL)
                          ? ic_crc32c(payload, hdr->payload_bytes) : 0u;
    hdr->header_crc32c = 0u;
    hdr->header_crc32c = ic_crc32c(hdr, IC_COW_PAGE_SIZE);
}

static void adv_seal_sb_crc(IC_COW_SUPERBLOCK *sb) {
    sb->crc32c = ic_crc32c(sb, (ic_u64)((const ic_u8 *)&sb->crc32c - (const ic_u8 *)sb));
}

/* ==================== T-C01: Strict Flush Barrier w/o CoW + Power-Loss ==================== */

static void test_tc01_strict_flush_no_cow_power_loss(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes    = vol_size;
    cfg.max_blocks      = 128u;
    cfg.target_blocks   = 128u;
    cfg.min_blocks      = 32u;
    cfg.defer_write_ms  = 15000u;
    cfg.honor_app_flush = 0u; /* Even with honor_app_flush=0, cow==NULL MUST enforce strict barrier! */
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 expected[32][4096];
    for (ic_u32 i = 0; i < 32u; ++i) {
        memset(expected[i], (int)(0x40u + i), 4096u);
        assert(ic_cache_write(c, (ic_u64)i * 65536ULL, expected[i], 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    /* Before flush, stable platters do NOT have the deferred writes */
    assert(memcmp(d.stable_mem, expected[0], 4096u) != 0);

    ic_u64 fl_before = d.flush_ops;
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    assert(d.flush_ops > fl_before);

    /* Hard power loss right after app flush returns IC_OK */
    adv_power_loss(&d);
    for (ic_u32 i = 0; i < 32u; ++i) {
        assert(memcmp(d.volatile_mem + (ic_u64)i * 65536ULL, expected[i], 4096u) == 0);
        assert(memcmp(d.stable_mem + (ic_u64)i * 65536ULL, expected[i], 4096u) == 0);
    }

    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    printf("[PASS] T-C01 strict_flush_no_cow_power_loss (32 dirty blocks durable across power-loss without CoW)\n");
}

/* ==================== T-C02: Flush When dirty_count == 0 Commits Volatile Disk ==================== */

static void test_tc02_flush_when_dirty_zero_commits_volatile_disk(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_COW_EXTENT ext = { 6ULL * 1024 * 1024, 2ULL * 1024 * 1024 };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes    = vol_size;
    cfg.max_blocks      = 64u;
    cfg.target_blocks   = 64u;
    cfg.min_blocks      = 16u;
    cfg.defer_write_ms  = 1000u;
    cfg.honor_app_flush = 0u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    ic_u8 wbuf[4096];
    memset(wbuf, 0x9B, sizeof(wbuf));
    assert(ic_cache_write(c, 8192ULL, wbuf, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);

    /* Background elevator tick writes dirty block to HDD volatile_mem WITHOUT flush_disk() -> dirty_blocks drops to 0! */
    d.clock_ms += 5000ULL;
    assert(ic_cache_background_tick(c, 64u) == IC_OK);
    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.dirty_blocks == 0u);
    assert(memcmp(d.volatile_mem + 8192ULL, wbuf, 4096u) == 0);
    assert(memcmp(d.stable_mem + 8192ULL, wbuf, 4096u) != 0); /* Still only in HDD volatile DRAM! */

    /* Application calls IRP_MJ_FLUSH_BUFFERS when dirty_blocks == 0 -> MUST still invoke flush_disk()! */
    ic_u64 fl_before = d.flush_ops;
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    assert(d.flush_ops == fl_before + 1ULL);

    /* Power loss after flush: stable platters MUST preserve the background-flushed block! */
    adv_power_loss(&d);
    assert(memcmp(d.volatile_mem + 8192ULL, wbuf, 4096u) == 0);

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    adv_disk_destroy(&d);
    printf("[PASS] T-C02 flush_when_dirty_zero_commits_volatile_disk (catches stale HDD volatile DRAM after bg elevator)\n");
}

/* ==================== T-C03: flush_disk() Error Propagation Preserves dirty_mask ==================== */

static void test_tc03_flush_error_propagation_preserves_dirty(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    /* Part A: RAM-only strict flush failure MUST propagate IC_ERR_IO & NEVER clear dirty_mask! */
    ic_u8 w[4096];
    memset(w, 0x3D, sizeof(w));
    for (ic_u32 i = 0; i < 8u; ++i) {
        assert(ic_cache_write(c, (ic_u64)i * IC_BLOCK_SIZE, w, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    d.fail_flush_err = IC_ERR_IO;
    assert(ic_cache_flush(c, 1, 0) == IC_ERR_IO);
    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.dirty_blocks == 8u);

    /* Retry once hardware flush recovers -> succeeds cleanly & commits to stable_mem! */
    d.fail_flush_err = IC_OK;
    assert(ic_cache_flush(c, 1, 0) == IC_OK);
    ic_cache_get_stats(c, &st);
    assert(st.dirty_blocks == 0u);
    adv_power_loss(&d);
    for (ic_u32 i = 0; i < 8u; ++i) {
        assert(memcmp(d.stable_mem + (ic_u64)i * IC_BLOCK_SIZE, w, 4096u) == 0);
    }

    /* Part B: CoW flush & CoW destage failure MUST propagate IC_ERR_IO & preserve dirty_blocks + active CoW nodes! */
    IC_COW_EXTENT ext = { 6ULL * 1024 * 1024, 2ULL * 1024 * 1024 };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL);
    ic_cache_set_cow_log(c, cow);

    memset(w, 0x6F, sizeof(w));
    for (ic_u32 i = 0; i < 4u; ++i) {
        assert(ic_cache_write(c, (ic_u64)(10u + i) * IC_BLOCK_SIZE, w, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    d.fail_flush_err = IC_ERR_IO;
    assert(ic_cache_flush(c, 0, 0) == IC_ERR_IO);
    ic_cache_get_stats(c, &st);
    assert(st.dirty_blocks == 4u);

    d.fail_flush_err = IC_OK;
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    IC_COW_STATS cst;
    ic_cow_get_stats(cow, &cst);
    assert(cst.active_redirect_blocks == 4u);

    d.fail_flush_err = IC_ERR_IO;
    assert(ic_cow_destage(cow, 1, 0) == IC_ERR_IO);
    ic_cow_get_stats(cow, &cst);
    assert(cst.active_redirect_blocks == 4u);

    d.fail_flush_err = IC_OK;
    assert(ic_cow_destage(cow, 1, 0) == IC_OK);
    ic_cow_get_stats(cow, &cst);
    assert(cst.active_redirect_blocks == 0u);
    adv_power_loss(&d);
    for (ic_u32 i = 0; i < 4u; ++i) {
        assert(memcmp(d.stable_mem + (ic_u64)(10u + i) * IC_BLOCK_SIZE, w, 4096u) == 0);
    }

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    adv_disk_destroy(&d);
    printf("[PASS] T-C03 flush_error_propagation_preserves_dirty (RAM + CoW flush/destage never fake IC_OK or drop dirty)\n");
}

/* ==================== T-C04: CoW Segment & Superblock Commit Barrier + Staged Power-Loss ==================== */

static void test_tc04_cow_commit_barrier_and_staged_power_loss(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    const ic_u64 cow_off  = 6ULL * 1024 * 1024;
    const ic_u64 cow_len  = 2ULL * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(cow != NULL);

    ic_u8 seg1[4096], seg2[4096], orig2[4096];
    memset(seg1, 0xA1, sizeof(seg1));
    memset(seg2, 0xB2, sizeof(seg2));
    memcpy(orig2, d.stable_mem + 32768ULL, sizeof(orig2));

    /* Batch 1 commits with flush_disk() -> durable in stable_mem */
    ic_u64 fl_before = d.flush_ops;
    IC_COW_WRITE_SLICE s1 = { 0ULL, 4096u, seg1 };
    assert(ic_cow_append_batch(cow, &s1, 1u) == IC_OK);
    assert(d.flush_ops > fl_before);

    /* Batch 2 fails its write-ahead flush_disk() -> volatile only, dropped on power-loss! */
    d.fail_flush_err = IC_ERR_IO;
    IC_COW_WRITE_SLICE s2 = { 32768ULL, 4096u, seg2 };
    assert(ic_cow_append_batch(cow, &s2, 1u) == IC_ERR_IO);
    d.fail_flush_err = IC_OK;

    ic_cow_close(cow, 0);
    adv_power_loss(&d);

    /* Reboot Phase-0 recovery: Batch 1 replays cleanly, Batch 2 is NOT present, checkpoint is durable! */
    IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
    assert(rec != NULL && err == IC_OK);
    assert(memcmp(d.stable_mem + 0ULL, seg1, 4096u) == 0);
    assert(memcmp(d.stable_mem + 32768ULL, orig2, 4096u) == 0);
    ic_cow_close(rec, 1);

    /* Second power-loss & reboot sees clean checkpoint (0 pending) */
    adv_power_loss(&d);
    IC_COW_LOG *rec2 = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
    assert(rec2 != NULL && ic_cow_pending_blocks(rec2) == 0u);
    ic_cow_close(rec2, 1);

    adv_disk_destroy(&d);
    printf("[PASS] T-C04 cow_commit_barrier_and_staged_power_loss (committed seg1 survives, unflushed seg2 dropped)\n");
}

/* ==================== T-C05: CoW WAW Tombstone Across ALL 5 Bypass Paths ==================== */

static void test_tc05_cow_waw_tombstone_all_5_bypass_paths(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 12ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };

    ic_u8 v1[4096], v2[4096], keepW[4096];
    memset(v1, 0x11, sizeof(v1));
    memset(v2, 0x22, sizeof(v2));
    memset(keepW, 0x77, sizeof(keepW));

    /* Paths 1..4: 0=PagingIO, 1=WriteThrough, 2=WriteAround(>=1MiB), 3=BgElevatorHomeWrite */
    ic_u8 *big_v2 = (ic_u8 *)malloc(1024u * 1024u);
    assert(big_v2 != NULL);
    memset(big_v2, 0x22, 1024u * 1024u);

    for (int path = 0; path < 4; ++path) {
        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL);

        IC_CONFIG cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.volume_bytes       = vol_size;
        cfg.max_blocks         = 128u;
        cfg.target_blocks      = 128u;
        cfg.min_blocks         = 32u;
        cfg.defer_write_ms     = 5000u;
        cfg.write_around_bytes = 1024u * 1024u;
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_cow_log(c, cow);

        /* Step 1: Write V1 @ 0 and surviving neighbor keepW @ 4 MiB -> commit to CoW */
        assert(ic_cache_write(c, 0ULL, v1, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        assert(ic_cache_write(c, 4ULL * 1024 * 1024, keepW, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        assert(ic_cache_flush(c, 0, 0) == IC_OK);

        /* Step 2: Overwrite offset 0 with V2 via bypass path #path */
        if (path == 0) {
            assert(ic_cache_write(c, 0ULL, v2, 4096u, IC_WRITE_FLAG_PAGING_IO) == IC_OK);
        } else if (path == 1) {
            assert(ic_cache_write(c, 0ULL, v2, 4096u, IC_WRITE_FLAG_WRITE_THROUGH) == IC_OK);
        } else if (path == 2) {
            assert(ic_cache_write(c, 0ULL, big_v2, 1024u * 1024u, IC_WRITE_FLAG_NONE) == IC_OK);
        } else {
            /* Background elevator home write: dirty V2 in L1, age out, run bg tick! */
            assert(ic_cache_write(c, 0ULL, v2, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
            d.clock_ms += 10000ULL;
            assert(ic_cache_background_tick(c, 64u) == IC_OK);
        }

        /* Step 3: Sudden hard power loss without clean close/destage! */
        ic_cache_set_cow_log(c, NULL);
        ic_cow_close(cow, 0);
        ic_cache_destroy(c);
        adv_power_loss(&d);

        /* Step 4: Phase-0 RECOVER_ONLY -> offset 0 MUST keep V2 (never V1!), neighbor keepW MUST replay! */
        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        assert(memcmp(d.stable_mem + 0ULL, v2, 4096u) == 0);
        assert(memcmp(d.stable_mem + 4ULL * 1024 * 1024, keepW, 4096u) == 0);
        ic_cow_close(rec, 1);
        adv_disk_destroy(&d);
    }
    free(big_v2);

    /* Path 5: Online Shrink -> tail CoW V1 purged + superblock checkpointed -> external V2 survives power-loss! */
    {
        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_COW_EXTENT low_ext = { 1024ULL * 1024ULL, 2ULL * 1024 * 1024 }; /* Inside shrunk 4 MiB boundary */
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &low_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL);

        IC_CONFIG cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.volume_bytes   = vol_size;
        cfg.max_blocks     = 128u;
        cfg.target_blocks  = 128u;
        cfg.min_blocks     = 32u;
        cfg.defer_write_ms = 15000u;
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_cow_log(c, cow);

        const ic_u64 shrink_to = 4ULL * 1024 * 1024;
        const ic_u64 tail_off  = 8ULL * 1024 * 1024;
        assert(ic_cache_write(c, 0ULL, keepW, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        assert(ic_cache_write(c, tail_off, v1, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        assert(ic_cache_flush(c, 0, 0) == IC_OK); /* Both in CoW */

        assert(ic_cache_resize_volume(c, shrink_to) == IC_OK);
        /* External partition now owns tail_off and writes V2 durably to platter */
        assert(adv_write(&d, tail_off, v2, 4096u) == IC_OK);
        assert(adv_flush(&d) == IC_OK);

        ic_cache_set_cow_log(c, NULL);
        ic_cow_close(cow, 0);
        ic_cache_destroy(c);
        adv_power_loss(&d);

        IC_COW_LOG *rec = ic_cow_open(&ops, shrink_to, &low_ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        assert(memcmp(d.stable_mem + 0ULL, keepW, 4096u) == 0);
        assert(memcmp(d.stable_mem + tail_off, v2, 4096u) == 0);
        ic_cow_close(rec, 1);
        adv_disk_destroy(&d);
    }

    printf("[PASS] T-C05 cow_waw_tombstone_all_5_bypass_paths (PagingIO, WT, WriteAround>=1M, BgElevator, OnlineShrink -> 0 V1 time-travel!)\n");
}

/* ==================== T-C06: RECOVER_ONLY Zero-Write Guarantee on Raw User Data ==================== */

static void test_tc06_cow_recover_only_zero_writes_on_raw_data(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    const ic_u64 cow_off  = 4ULL * 1024 * 1024;
    const ic_u64 cow_len  = 2ULL * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };
    ADV_DISK d = adv_disk_create(vol_size);
    ic_u8 *snap = (ic_u8 *)malloc((size_t)vol_size);
    assert(snap != NULL);
    memcpy(snap, d.volatile_mem, (size_t)vol_size);

    IC_DISK_OPS ops = adv_ops(&d);
    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
    assert(cow == NULL && err == IC_ERR_CORRUPT);
    assert(d.write_ops == 0u && d.flush_ops == 0u);
    assert(memcmp(d.volatile_mem, snap, (size_t)vol_size) == 0);
    assert(memcmp(d.stable_mem, snap, (size_t)vol_size) == 0);

    free(snap);
    adv_disk_destroy(&d);
    printf("[PASS] T-C06 cow_recover_only_zero_writes_on_raw_data (IC_ERR_CORRUPT with 0 bytes modified)\n");
}

/* ==================== T-C07: Dual Superblock Corruption Matrix ==================== */

static void test_tc07_dual_superblock_corruption_matrix(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    const ic_u64 cow_off  = 6ULL * 1024 * 1024;
    const ic_u64 cow_len  = 2ULL * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };

    ic_u8 p1[4096];
    memset(p1, 0xE4, sizeof(p1));

    /* Matrix 1 & 2: Corrupt Slot A alone, then Slot B alone -> RECOVER_ONLY succeeds from surviving slot! */
    for (int corrupt_slot = 0; corrupt_slot < 2; ++corrupt_slot) {
        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL);
        IC_COW_WRITE_SLICE s = { 0ULL, 4096u, p1 };
        assert(ic_cow_append_batch(cow, &s, 1u) == IC_OK);
        ic_cow_close(cow, 0);

        /* Corrupt target superblock slot */
        ic_u64 bad_off = cow_off + ((ic_u64)corrupt_slot * IC_COW_PAGE_SIZE);
        d.volatile_mem[bad_off + 16u] ^= 0xFFu;
        d.stable_mem[bad_off + 16u]   ^= 0xFFu;

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        assert(memcmp(d.stable_mem, p1, 4096u) == 0);
        ic_cow_close(rec, 1);
        adv_disk_destroy(&d);
    }

    /* Matrix 3: gen A (3) < gen B (5) -> RECOVER_ONLY MUST pick Slot B (gen=5)! */
    {
        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL);
        ic_cow_close(cow, 1);

        IC_COW_SUPERBLOCK *sbA = (IC_COW_SUPERBLOCK *)(d.volatile_mem + cow_off);
        IC_COW_SUPERBLOCK *sbB = (IC_COW_SUPERBLOCK *)(d.volatile_mem + cow_off + IC_COW_PAGE_SIZE);
        sbA->generation = 3ULL;
        sbA->checkpoint_seq = 10ULL;
        adv_seal_sb_crc(sbA);
        sbB->generation = 5ULL;
        sbB->checkpoint_seq = 0ULL;
        adv_seal_sb_crc(sbB);

        /* Place a gen=5 segment at ring offset 0 */
        ic_u8 *seg_ptr = d.volatile_mem + cow_off + IC_COW_RING_START;
        memset(seg_ptr, 0, 8192u);
        IC_COW_SEG_HEADER *hdr = (IC_COW_SEG_HEADER *)seg_ptr;
        memcpy(hdr->magic, IC_COW_SEG_MAGIC, 8);
        hdr->entry_count = 1u;
        hdr->total_segment_bytes = 8192u;
        hdr->generation = 5ULL;
        hdr->seq = 1ULL;
        hdr->payload_bytes = 4096u;
        hdr->entries[0].target_byte_offset = 4096ULL;
        hdr->entries[0].length_bytes = 4096u;
        hdr->entries[0].payload_offset = 0u;
        memcpy(seg_ptr + IC_COW_PAGE_SIZE, p1, 4096u);
        adv_seal_seg_crc(hdr, seg_ptr + IC_COW_PAGE_SIZE);
        assert(adv_flush(&d) == IC_OK);

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        assert(memcmp(d.stable_mem + 4096ULL, p1, 4096u) == 0);
        ic_cow_close(rec, 1);

        /* Matrix 4: Corrupt BOTH slots -> RECOVER_ONLY fails 0-write, RECOVER_OR_FORMAT formats fresh! */
        d.volatile_mem[cow_off] ^= 0xFFu;
        d.volatile_mem[cow_off + IC_COW_PAGE_SIZE] ^= 0xFFu;
        ic_u64 w0 = d.write_ops;
        assert(ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err) == NULL);
        assert(err == IC_ERR_CORRUPT && d.write_ops == w0);

        IC_COW_LOG *fmt = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_OR_FORMAT, &err);
        assert(fmt != NULL && err == IC_OK);
        ic_cow_close(fmt, 1);
        adv_disk_destroy(&d);
    }

    printf("[PASS] T-C07 dual_superblock_corruption_matrix (SlotA bad, SlotB bad, gen A<B winner, both bad RECOVER_ONLY vs FORMAT)\n");
}

/* ==================== T-C08: CoW Torn Write at Every Stage ==================== */

static void test_tc08_cow_torn_write_every_stage(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    const ic_u64 cow_off  = 6ULL * 1024 * 1024;
    const ic_u64 cow_len  = 2ULL * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };
    ic_u8 good1[4096], bad2[4096];
    memset(good1, 0x51, sizeof(good1));
    memset(bad2, 0x99, sizeof(bad2));

    /* 5 stages: 0=partial header, 1=partial payload, 2=flipped header CRC bit, 3=torn wrap marker, 4=seq gap */
    for (int stage = 0; stage < 5; ++stage) {
        ADV_DISK d = adv_disk_create(vol_size);
        ic_u8 orig2[4096];
        memcpy(orig2, d.stable_mem + 16384ULL, sizeof(orig2));
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL);

        IC_COW_WRITE_SLICE s1 = { 0ULL, 4096u, good1 };
        assert(ic_cow_append_batch(cow, &s1, 1u) == IC_OK); /* Lands at ring_off 0..8192 (seq=1) */
        IC_COW_WRITE_SLICE s2 = { 16384ULL, 4096u, bad2 };
        assert(ic_cow_append_batch(cow, &s2, 1u) == IC_OK); /* Lands at ring_off 8192..16384 (seq=2) */
        ic_cow_close(cow, 0);

        ic_u8 *seg2 = d.volatile_mem + cow_off + IC_COW_RING_START + 8192ULL;
        if (stage == 0) {
            /* Partial header: sector 0 landed while sectors 1..7 of the 4 KiB header retain prior platter bytes! */
            memset(seg2 + 512u, 0xEE, IC_COW_PAGE_SIZE - 512u);
        } else if (stage == 1) {
            /* Partial payload: corrupt tail bytes of payload */
            memset(seg2 + IC_COW_PAGE_SIZE + 2048u, 0xFF, 2048u);
        } else if (stage == 2) {
            /* Single flipped bit in header CRC32C */
            ((IC_COW_SEG_HEADER *)seg2)->header_crc32c ^= 1u;
        } else if (stage == 3) {
            /* Torn wrap marker right after seg 1 */
            memset(seg2, 0, IC_COW_PAGE_SIZE);
            IC_COW_SEG_HEADER *wh = (IC_COW_SEG_HEADER *)seg2;
            memcpy(wh->magic, IC_COW_WRAP_MAGIC, 8);
            wh->generation = 1ULL;
            wh->header_crc32c = ic_crc32c(seg2, IC_COW_PAGE_SIZE) ^ 0x80u; /* Torn wrap CRC! */
        } else {
            /* Sequence gap: valid CRC32C segment with seq = 3 (skipping seq = 2!) */
            IC_COW_SEG_HEADER *h = (IC_COW_SEG_HEADER *)seg2;
            h->seq = 3ULL;
            adv_seal_seg_crc(h, seg2 + IC_COW_PAGE_SIZE);
        }
        assert(adv_flush(&d) == IC_OK);

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        assert(memcmp(d.stable_mem + 0ULL, good1, 4096u) == 0);
        assert(memcmp(d.stable_mem + 16384ULL, orig2, 4096u) == 0);
        ic_cow_close(rec, 1);
        adv_disk_destroy(&d);
    }

    printf("[PASS] T-C08 cow_torn_write_every_stage (partial hdr, partial payload, flipped CRC, torn wrap, seq gap)\n");
}

/* ==================== T-C09: Malicious Valid-CRC32C Metadata + >2 TiB 64-bit Log LBA ==================== */

typedef struct _SPARSE_5TB_DISK {
    ic_u64 vol_bytes;
    ic_u64 cow_base;
    ic_u64 win_log_off;
    ic_u8  home_blk[IC_BLOCK_SIZE];
    ic_u8  sb_pages[IC_COW_RING_START];
    ic_u8  ring_win[65536];
} SPARSE_5TB_DISK;

static IC_RESULT sparse5tb_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    SPARSE_5TB_DISK *s = (SPARSE_5TB_DISK *)ctx;
    if (off + len <= IC_BLOCK_SIZE) {
        memcpy(buf, s->home_blk + off, len);
        return IC_OK;
    }
    if (off >= s->cow_base && off + len <= s->cow_base + IC_COW_RING_START) {
        memcpy(buf, s->sb_pages + (off - s->cow_base), len);
        return IC_OK;
    }
    ic_u64 win_phys = s->cow_base + s->win_log_off;
    if (off >= win_phys && off + len <= win_phys + sizeof(s->ring_win)) {
        memcpy(buf, s->ring_win + (off - win_phys), len);
        return IC_OK;
    }
    memset(buf, 0, len);
    return IC_OK;
}

static IC_RESULT sparse5tb_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    SPARSE_5TB_DISK *s = (SPARSE_5TB_DISK *)ctx;
    if (off + len <= IC_BLOCK_SIZE) {
        memcpy(s->home_blk + off, buf, len);
        return IC_OK;
    }
    if (off >= s->cow_base && off + len <= s->cow_base + IC_COW_RING_START) {
        memcpy(s->sb_pages + (off - s->cow_base), buf, len);
        return IC_OK;
    }
    ic_u64 win_phys = s->cow_base + s->win_log_off;
    if (off >= win_phys && off + len <= win_phys + sizeof(s->ring_win)) {
        memcpy(s->ring_win + (off - win_phys), buf, len);
        return IC_OK;
    }
    return IC_ERR_OUT_OF_RANGE;
}

static IC_RESULT sparse5tb_flush(void *ctx) { (void)ctx; return IC_OK; }

static void test_tc09_cow_malicious_valid_crc_and_gt_2tb_lba(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    const ic_u64 cow_off  = 6ULL * 1024 * 1024;
    const ic_u64 cow_len  = 2ULL * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };

    /* Part A: 4 crafted malicious segments with 100% VALID header+payload CRC32C MUST ALL be rejected! */
    for (int atk = 0; atk < 4; ++atk) {
        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL);
        ic_cow_close(cow, 1);

        ic_u8 sb_snap[IC_COW_RING_START];
        memcpy(sb_snap, d.stable_mem + cow_off, sizeof(sb_snap));

        ic_u8 *seg = d.volatile_mem + cow_off + IC_COW_RING_START;
        memset(seg, 0, 12288u);
        IC_COW_SEG_HEADER *h = (IC_COW_SEG_HEADER *)seg;
        memcpy(h->magic, IC_COW_SEG_MAGIC, 8);
        h->generation = 1ULL;
        h->seq = 1ULL;
        h->payload_bytes = 4096u;
        h->total_segment_bytes = 8192u;
        memset(seg + IC_COW_PAGE_SIZE, 0xFA, 4096u);

        if (atk == 0) {
            /* Attack 0: OOB target beyond volume_bytes */
            h->entry_count = 1u;
            h->entries[0].target_byte_offset = vol_size;
            h->entries[0].length_bytes = 4096u;
            h->entries[0].payload_offset = 0u;
        } else if (atk == 1) {
            /* Attack 1: Self-overlap attempting to overwrite CoW superblock! */
            h->entry_count = 1u;
            h->entries[0].target_byte_offset = cow_off;
            h->entries[0].length_bytes = 4096u;
            h->entries[0].payload_offset = 0u;
        } else if (atk == 2) {
            /* Attack 2: Overlapping entry payload offsets (e[1] overlaps e[0]) */
            h->entry_count = 2u;
            h->entries[0].target_byte_offset = 0ULL;
            h->entries[0].length_bytes = 4096u;
            h->entries[0].payload_offset = 0u;
            h->entries[1].target_byte_offset = 4096ULL;
            h->entries[1].length_bytes = 2048u;
            h->entries[1].payload_offset = 512u;
        } else {
            /* Attack 3: u64 target wraparound */
            h->entry_count = 1u;
            h->entries[0].target_byte_offset = 0xFFFFFFFFFFFFF000ULL;
            h->entries[0].length_bytes = 8192u;
            h->entries[0].payload_offset = 0u;
        }
        adv_seal_seg_crc(h, seg + IC_COW_PAGE_SIZE);
        assert(adv_flush(&d) == IC_OK);

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        IC_COW_STATS st;
        ic_cow_get_stats(rec, &st);
        assert(st.recovered_segments == 0u);
        assert(memcmp(d.stable_mem + cow_off, sb_snap, sizeof(sb_snap)) == 0);
        ic_cow_close(rec, 1);
        adv_disk_destroy(&d);
    }

    /* Part B: >2 TiB 64-bit sector_log_lba proof on sparse 5 TiB virtual disk! */
    {
        SPARSE_5TB_DISK *sd = (SPARSE_5TB_DISK *)calloc(1, sizeof(SPARSE_5TB_DISK));
        assert(sd != NULL);
        const ic_u64 TiB = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
        sd->vol_bytes   = 5ULL * TiB;
        sd->cow_base    = 1ULL * TiB;
        const ic_u64 cow_len_3tb = 3ULL * TiB;
        const ic_u64 tail_2_5tb  = (2ULL * TiB) + (512ULL * 1024ULL * 1024ULL * 1024ULL);
        sd->win_log_off = IC_COW_RING_START + tail_2_5tb; /* > 2.5 TiB logical offset -> sector_log_lba > 2^32! */

        /* Seed valid superblock pointing tail_offset to 2.5 TiB */
        IC_COW_SUPERBLOCK *sb = (IC_COW_SUPERBLOCK *)sd->sb_pages;
        memcpy(sb->magic, IC_COW_SUPER_MAGIC, 8);
        sb->version = 1u;
        sb->generation = 7ULL;
        sb->total_bytes = cow_len_3tb;
        sb->ring_start_offset = IC_COW_RING_START;
        sb->ring_size_bytes = cow_len_3tb - IC_COW_RING_START;
        sb->checkpoint_seq = 99ULL;
        sb->tail_offset = tail_2_5tb;
        adv_seal_sb_crc(sb);

        IC_DISK_OPS sops;
        memset(&sops, 0, sizeof(sops));
        sops.ctx = sd;
        sops.read_bytes = sparse5tb_read;
        sops.write_bytes = sparse5tb_write;
        sops.flush_disk = sparse5tb_flush;

        IC_COW_EXTENT ext3t = { sd->cow_base, cow_len_3tb };
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&sops, sd->vol_bytes, &ext3t, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(cow != NULL && err == IC_OK);

        ic_u8 pat[4096], outblk[IC_BLOCK_SIZE];
        for (ic_u32 i = 0; i < 4096u; ++i) pat[i] = (ic_u8)((i * 37u + 0xA7u) & 0xFFu);
        IC_COW_WRITE_SLICE sl = { 4096ULL, 4096u, pat };
        assert(ic_cow_append_batch(cow, &sl, 1u) == IC_OK);

        /* Verify 64-bit sector_log_lba read-back above 2.5 TiB! */
        ic_u32 filled = 0;
        memset(outblk, 0, sizeof(outblk));
        assert(ic_cow_read_block(cow, 0ULL, 0x0000FF00u, outblk, &filled) == IC_OK);
        assert(filled == 0x0000FF00u);
        assert(memcmp(outblk + 4096u, pat, 4096u) == 0);

        /* Simulate crash & verify Phase-0 recovery replays > 2.5 TiB segment to home LBA! */
        ic_cow_close(cow, 0);
        IC_COW_LOG *rec = ic_cow_open(&sops, sd->vol_bytes, &ext3t, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        assert(memcmp(sd->home_blk + 4096u, pat, 4096u) == 0);
        ic_cow_close(rec, 1);
        free(sd);
    }

    printf("[PASS] T-C09 cow_malicious_valid_crc_and_gt_2tb_lba (4 valid-CRC attacks blocked + 64-bit >2.5 TiB log LBA verified)\n");
}

/* ==================== T-C10: Sliding-Tail Reclamation Over >3x Ring Size ==================== */

static void test_tc10_cow_sliding_tail_over_3x_ring_size(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 14ULL * 1024 * 1024;
    const ic_u64 cow_len  = 1024ULL * 1024ULL; /* Small 1 MiB CoW ring (ring_size = 1,040,384 B) */
    IC_COW_EXTENT ext = { cow_off, cow_len };

    ADV_DISK d = adv_disk_create(vol_size);
    ic_u8 *truth = (ic_u8 *)malloc((size_t)vol_size);
    assert(truth != NULL);
    memcpy(truth, d.stable_mem, (size_t)vol_size);

    IC_DISK_OPS ops = adv_ops(&d);
    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(cow != NULL);

    /* Stream 240 x 16 KiB segments = 4.8 MiB on-ring bytes (> 4.5x ring_size!) with partial sliding destage */
    ic_u8 blk[IC_BLOCK_SIZE];
    ic_u32 sliding_reclaims = 0;
    for (ic_u32 i = 0; i < 240u; ++i) {
        ic_u64 target = (ic_u64)i * IC_BLOCK_SIZE; /* Ascending LBAs so partial destage cleanly slides tail_offset! */
        for (ic_u32 k = 0; k < IC_BLOCK_SIZE; ++k) blk[k] = (ic_u8)((i * 23u + (k >> 8)) & 0xFFu);
        IC_COW_WRITE_SLICE sl = { target, IC_BLOCK_SIZE, blk };
        assert(ic_cow_append_batch(cow, &sl, 1u) == IC_OK);
        memcpy(truth + target, blk, IC_BLOCK_SIZE);

        if (i >= 8u && (i % 4u) == 0u) {
            IC_COW_STATS pre, post;
            ic_cow_get_stats(cow, &pre);
            /* Partial destage of 4 blocks while >= 5 blocks stay active in ring! */
            assert(ic_cow_destage(cow, 0, 4u) == IC_OK);
            ic_cow_get_stats(cow, &post);
            assert(post.active_redirect_blocks > 0u);
            if (post.ring_used_bytes < pre.ring_used_bytes) sliding_reclaims++;
        }
    }
    assert(sliding_reclaims >= 40u);

    /* Hard power loss right after >4x ring wraps -> Phase-0 recover MUST match ALL 240 blocks 100%! */
    ic_cow_close(cow, 0);
    adv_power_loss(&d);
    IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
    assert(rec != NULL && err == IC_OK);
    assert(memcmp(d.stable_mem, truth, 240ULL * IC_BLOCK_SIZE) == 0);
    ic_cow_close(rec, 1);

    free(truth);
    adv_disk_destroy(&d);
    printf("[PASS] T-C10 cow_sliding_tail_over_3x_ring_size (>4.5x ring_size streamed, %u sliding tail reclaims, crash-exact)\n",
           sliding_reclaims);
}

/* ==================== T-C11: Unaligned Read Hitting L1 Dirty & L2 CoW ==================== */

static void test_tc11_unaligned_read_l1_dirty_and_l2_cow(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);
    IC_COW_EXTENT ext = { 6ULL * 1024 * 1024, 2ULL * 1024 * 1024 };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    ic_u8 w1[4096], w2[4096], r_unaligned[333];
    memset(w1, 0xC3, sizeof(w1));
    memset(w2, 0x5E, sizeof(w2));

    /* L1 dirty hit */
    assert(ic_cache_write(c, 0ULL, w1, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_read(c, 137ULL, r_unaligned, sizeof(r_unaligned)) == IC_OK);
    for (ic_u32 i = 0; i < sizeof(r_unaligned); ++i) assert(r_unaligned[i] == 0xC3u);

    /* L2 CoW-only hit */
    assert(ic_cache_write(c, 65536ULL, w2, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    assert(ic_cache_read(c, 65536ULL + 77ULL, r_unaligned, sizeof(r_unaligned)) == IC_OK);
    for (ic_u32 i = 0; i < sizeof(r_unaligned); ++i) assert(r_unaligned[i] == 0x5Eu);

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    adv_disk_destroy(&d);
    printf("[PASS] T-C11 unaligned_read_l1_dirty_and_l2_cow (returns latest bytes from both L1 dirty & L2 CoW)\n");
}

/* ==================== T-C12: Paging Write IC_ERR_NO_MEMORY Preserves L1 & dirty_mask ==================== */

static void test_tc12_paging_write_oom_preserves_l1_and_dirty_mask(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 good[4096], bad[4096], check[4096];
    memset(good, 0x11, sizeof(good));
    memset(bad, 0xEE, sizeof(bad));
    assert(ic_cache_write(c, 131072ULL, good, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);

    d.fail_write_err = IC_ERR_NO_MEMORY;
    assert(ic_cache_write(c, 131072ULL, bad, 4096u, IC_WRITE_FLAG_PAGING_IO) == IC_ERR_NO_MEMORY);
    d.fail_write_err = IC_OK;

    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.dirty_blocks == 1u);
    assert(ic_cache_read(c, 131072ULL, check, 4096u) == IC_OK);
    assert(memcmp(check, good, 4096u) == 0);
    assert(ic_cache_flush(c, 1, 0) == IC_OK);
    assert(memcmp(d.stable_mem + 131072ULL, good, 4096u) == 0);

    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    printf("[PASS] T-C12 paging_write_oom_preserves_l1_and_dirty_mask (zero silent loss on IC_ERR_NO_MEMORY)\n");
}

/* ==================== T-C13: 4Kn (sector_size = 4096) Strict Alignment on EVERY Lower I/O ==================== */

static void test_tc13_4kn_strict_alignment_every_io(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    d.enforce_align = 4096u; /* Hard asserts (off % 4096 == 0 && len % 4096 == 0) on EVERY read & write! */
    IC_DISK_OPS ops = adv_ops(&d);

    IC_COW_EXTENT cow_ext = { 12ULL * 1024 * 1024, 2ULL * 1024 * 1024 };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    cfg.sector_size    = 4096u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    ic_u8 *truth = (ic_u8 *)malloc((size_t)vol_size);
    assert(truth != NULL);
    memcpy(truth, d.stable_mem, (size_t)vol_size);

    ic_u8 buf16[16384];
    ic_u64 rng = 0x4B4E4B4E99887766ULL;
    for (ic_u32 i = 0; i < 1500u; ++i) {
        ic_u32 len = (1u + (ic_u32)(xorshift64(&rng) % 4u)) * 4096u;
        ic_u64 off = (xorshift64(&rng) % (((12ULL * 1024 * 1024) - len) / 4096ULL)) * 4096ULL;
        if (i % 3u == 0) {
            for (ic_u32 k = 0; k < len; ++k) buf16[k] = (ic_u8)((i * 19u + k) & 0xFFu);
            assert(ic_cache_write(c, off, buf16, len, IC_WRITE_FLAG_NONE) == IC_OK);
            memcpy(truth + off, buf16, len);
        } else {
            assert(ic_cache_read(c, off, buf16, len) == IC_OK);
            assert(memcmp(buf16, truth + off, len) == 0);
        }
        if (i % 100u == 99u) assert(ic_cache_flush(c, 0, 0) == IC_OK);
    }
    assert(ic_cache_flush(c, 1, 1) == IC_OK);
    adv_power_loss(&d);
    assert(memcmp(d.stable_mem, truth, 12ULL * 1024 * 1024) == 0);

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    free(truth);
    adv_disk_destroy(&d);
    printf("[PASS] T-C13 4kn_strict_alignment_every_io (1,500 mixed 4Kn ops -> 100%% 4 KiB-aligned disk I/Os)\n");
}

/* ==================== T-C14: u64 byte_offset + len Wraparound Rejected Safely ==================== */

static void test_tc14_u64_offset_len_wraparound_rejected(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 buf[8192];
    memset(buf, 0xAB, sizeof(buf));
    assert(ic_cache_read(c, 0xFFFFFFFFFFFFF000ULL, buf, 8192u) == IC_ERR_OUT_OF_RANGE);
    assert(ic_cache_write(c, 0xFFFFFFFFFFFFF000ULL, buf, 8192u, IC_WRITE_FLAG_NONE) == IC_ERR_OUT_OF_RANGE);
    assert(ic_cache_read(c, 0xFFFFFFFFFFFFFFFFULL, buf, 512u) == IC_ERR_OUT_OF_RANGE);
    assert(ic_cache_write(c, 0xFFFFFFFFFFFFFFFFULL, buf, 512u, IC_WRITE_FLAG_WRITE_THROUGH) == IC_ERR_OUT_OF_RANGE);
    assert(ic_cache_read(c, vol_size - 512ULL, buf, 1024u) == IC_ERR_OUT_OF_RANGE);
    assert(ic_cache_write(c, vol_size - 512ULL, buf, 1024u, IC_WRITE_FLAG_NONE) == IC_ERR_OUT_OF_RANGE);

    IC_RESULT cerr = IC_OK;
    IC_COW_EXTENT wrap_ext = { 0xFFFFFFFFFFFFF000ULL, 2ULL * 1024 * 1024 };
    assert(ic_cow_open(&ops, vol_size, &wrap_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr) == NULL);

    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    printf("[PASS] T-C14 u64_offset_len_wraparound_rejected (all u64 wrap & boundary straddlers cleanly rejected)\n");
}

/* ==================== T-C15: Online Shrink Flushes Dirty Tail Blocks + Extend Works ==================== */

static void test_tc15_online_shrink_flushes_dirty_tail_and_extend(void) {
    const ic_u64 max_size    = 8ULL * 1024 * 1024;
    const ic_u64 init_size   = 6ULL * 1024 * 1024;
    const ic_u64 shrink_size = 3ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(max_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = init_size;
    cfg.max_blocks     = 128u;
    cfg.target_blocks  = 128u;
    cfg.min_blocks     = 32u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 head_pat[4096], tail_pat[4096], ext_pat[4096], rbuf[4096];
    memset(head_pat, 0x31, sizeof(head_pat));
    memset(tail_pat, 0x62, sizeof(tail_pat));
    memset(ext_pat,  0x93, sizeof(ext_pat));

    /* Dirty both kept head (< 3 MiB) AND tail (>= 3 MiB) in L1 RAM */
    assert(ic_cache_write(c, 4096ULL, head_pat, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_write(c, 5ULL * 1024 * 1024, tail_pat, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);

    /* Shrink to 3 MiB: dirty tail block MUST be flushed to stable_mem BEFORE shrinking, NOT discarded! */
    assert(ic_cache_resize_volume(c, shrink_size) == IC_OK);
    adv_power_loss(&d);
    assert(memcmp(d.stable_mem + 4096ULL, head_pat, 4096u) == 0);
    assert(memcmp(d.stable_mem + 5ULL * 1024 * 1024, tail_pat, 4096u) == 0);
    assert(ic_cache_read(c, shrink_size, rbuf, 4096u) == IC_ERR_OUT_OF_RANGE);

    /* Extend to 8 MiB and verify read/write at extended tail works cleanly */
    assert(ic_cache_resize_volume(c, max_size) == IC_OK);
    assert(ic_cache_read(c, 5ULL * 1024 * 1024, rbuf, 4096u) == IC_OK);
    assert(memcmp(rbuf, tail_pat, 4096u) == 0);
    assert(ic_cache_write(c, 7ULL * 1024 * 1024, ext_pat, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 1, 0) == IC_OK);
    assert(memcmp(d.stable_mem + 7ULL * 1024 * 1024, ext_pat, 4096u) == 0);

    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    printf("[PASS] T-C15 online_shrink_flushes_dirty_tail_and_extend (dirty tail flushed durably before shrink + extend OK)\n");
}

/* ==================== T-C16: ARC Low-Memory Dynamic Halving Shadow Stress ==================== */

static void test_tc16_arc_low_memory_halving_shadow_stress(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 12ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    ic_u8 *shadow = (ic_u8 *)malloc((size_t)vol_size);
    assert(shadow != NULL);
    memcpy(shadow, d.stable_mem, (size_t)vol_size);

    IC_DISK_OPS ops = adv_ops(&d);
    IC_COW_EXTENT ext = { cow_off, cow_len };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 256u; /* 4 MiB */
    cfg.target_blocks  = 256u;
    cfg.min_blocks     = 16u;  /* 256 KiB extreme low-memory floor! */
    cfg.defer_write_ms = 3000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    ic_u8 wbuf[16384], rbuf[16384];
    ic_u64 rng = 0x10C04E4055AA1234ULL;
    ic_u32 shrink_ops = 0;

    for (ic_u32 step = 0; step < 20000u; ++step) {
        d.clock_ms += (xorshift64(&rng) % 25u);
        ic_u32 act = (ic_u32)(xorshift64(&rng) % 100u);
        if (act < 45u) {
            ic_u32 len = (1u + (ic_u32)(xorshift64(&rng) % 32u)) * 512u;
            ic_u64 off = (xorshift64(&rng) % ((cow_off - len) / 512ULL)) * 512ULL;
            assert(ic_cache_read(c, off, rbuf, len) == IC_OK);
            assert(memcmp(rbuf, shadow + off, len) == 0);
        } else if (act < 85u) {
            ic_u32 len = (1u + (ic_u32)(xorshift64(&rng) % 32u)) * 512u;
            ic_u64 off = (xorshift64(&rng) % ((cow_off - len) / 512ULL)) * 512ULL;
            ic_u8 pat = (ic_u8)((step * 29u + (off >> 9)) & 0xFFu);
            memset(wbuf, pat, len);
            assert(ic_cache_write(c, off, wbuf, len, IC_WRITE_FLAG_NONE) == IC_OK);
            memcpy(shadow + off, wbuf, len);
        } else if (act < 93u) {
            assert(ic_cache_on_low_memory(c) == IC_OK);
            IC_STATS st;
            ic_cache_get_stats(c, &st);
            assert(st.live_blocks <= st.target_blocks);
            assert(st.target_blocks >= cfg.min_blocks);
            shrink_ops++;
        } else if (act < 97u) {
            assert(ic_cache_on_memory_recovered(c) == IC_OK);
        } else {
            assert(ic_cache_flush(c, 0, 0) == IC_OK);
        }
    }

    assert(ic_cache_flush(c, 1, 1) == IC_OK);
    adv_power_loss(&d);
    assert(memcmp(d.stable_mem, shadow, (size_t)cow_off) == 0);

    ic_cache_destroy(c);
    ic_cow_close(cow, 1);
    free(shadow);
    adv_disk_destroy(&d);
    printf("[PASS] T-C16 arc_low_memory_halving_shadow_stress (20k ops, %u low-mem halvings -> 100%% byte-exact)\n",
           shrink_ops);
}

/* ==================== T-C17: HotPack Atomic Publish, Anchor Tamper, Extent Guard & Single-Pass CRC ==================== */

static void test_tc17_hotpack_atomic_tamper_extents_single_pass_crc(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 hp_off   = 12ULL * 1024 * 1024;
    const ic_u64 hp_len   = 4ULL  * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 256u;
    cfg.target_blocks  = 256u;
    cfg.min_blocks     = 32u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    /* Reject bad extents (non-4K/non-512B, overlapping, OOB) */
    IC_HOTPACK_RESULT hr;
    IC_COW_EXTENT bad_align = { 513ULL, 1024ULL * 1024ULL };
    IC_COW_EXTENT bad_512   = { 512ULL, 1024ULL * 1024ULL };
    IC_COW_EXTENT bad_oob   = { vol_size - 4096ULL, 1024ULL * 1024ULL };
    IC_COW_EXTENT bad_ov[2] = { { hp_off, 2ULL * 1024 * 1024 }, { hp_off + 1024ULL * 1024ULL, 2ULL * 1024 * 1024 } };
    assert(ic_hotpack_save(c, &ops, &bad_align, 1, NULL, 0, &hr) == IC_ERR_INVALID_ARG);
    assert(ic_hotpack_save(c, &ops, &bad_512, 1, NULL, 0, &hr) == IC_ERR_INVALID_ARG);
    assert(ic_hotpack_save(c, &ops, &bad_oob, 1, NULL, 0, &hr) == IC_ERR_INVALID_ARG);
    assert(ic_hotpack_save(c, &ops, bad_ov, 2, NULL, 0, &hr) == IC_ERR_INVALID_ARG);
    assert(ic_hotpack_load(c, &ops, bad_ov, 2, &hr) == IC_ERR_INVALID_ARG);

    /* Populate 64 hot T2 blocks & seal HotPack atomically */
    ic_u8 buf[IC_BLOCK_SIZE];
    for (int pass = 0; pass < 2; ++pass) {
        for (ic_u32 i = 0; i < 64u; ++i) {
            assert(ic_cache_read(c, (ic_u64)(i * 4u + 1u) * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }
    IC_COW_EXTENT hp_ext = { hp_off, hp_len };
    ic_u64 anchors[2] = { 0ULL, 65536ULL };
    assert(ic_hotpack_save(c, &ops, &hp_ext, 1, anchors, 2, &hr) == IC_OK);
    assert(hr.blocks_processed == 64u);
    ic_cache_destroy(c);

    /* 1. Unsealed / torn header (atomic publish guard) -> rejected cleanly */
    ic_u8 saved_hdr[IC_HOTPACK_PAGE_SIZE];
    memcpy(saved_hdr, d.stable_mem + hp_off, sizeof(saved_hdr));
    d.volatile_mem[hp_off + 20u] ^= 0xFFu;
    IC_CACHE *c_bad = ic_cache_create(&cfg, &ops);
    assert(ic_hotpack_load(c_bad, &ops, &hp_ext, 1, &hr) == IC_ERR_CORRUPT);
    assert(hr.rejected_corrupt == 1u && hr.blocks_processed == 0u);
    ic_cache_destroy(c_bad);
    memcpy(d.volatile_mem + hp_off, saved_hdr, sizeof(saved_hdr));

    /* 2. Single-bit payload bit-rot -> caught by per-block CRC32C, other 63 blocks load cleanly! */
    ic_u64 payload0_off = hp_off + IC_HOTPACK_PAGE_SIZE + 4096ULL;
    d.volatile_mem[payload0_off + 123u] ^= 0x01u;
    IC_CACHE *c_rot = ic_cache_create(&cfg, &ops);
    assert(ic_hotpack_load(c_rot, &ops, &hp_ext, 1, &hr) == IC_OK);
    assert(hr.rejected_corrupt == 1u && hr.blocks_processed == 63u);
    ic_cache_destroy(c_rot);
    d.volatile_mem[payload0_off + 123u] ^= 0x01u;

    /* 3. Offline anchor tamper -> rejected 100% */
    d.volatile_mem[anchors[1] + 5u] ^= 0x80u;
    IC_CACHE *c_tamper = ic_cache_create(&cfg, &ops);
    assert(ic_hotpack_load(c_tamper, &ops, &hp_ext, 1, &hr) == IC_ERR_CORRUPT);
    assert(hr.rejected_offline_modified == 1u && hr.blocks_processed == 0u);
    ic_cache_destroy(c_tamper);
    d.volatile_mem[anchors[1] + 5u] ^= 0x80u;

    /* 4. Clean load after power-loss verifies all 64 blocks byte-exact! */
    adv_power_loss(&d);
    IC_CACHE *c_ok = ic_cache_create(&cfg, &ops);
    assert(ic_hotpack_load(c_ok, &ops, &hp_ext, 1, &hr) == IC_OK);
    assert(hr.blocks_processed == 64u && hr.rejected_corrupt == 0u);
    for (ic_u32 i = 0; i < 64u; ++i) {
        assert(ic_cache_read(c_ok, (ic_u64)(i * 4u + 1u) * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf, d.stable_mem + (ic_u64)(i * 4u + 1u) * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }
    ic_cache_destroy(c_ok);
    adv_disk_destroy(&d);
    printf("[PASS] T-C17 hotpack_atomic_tamper_extents_single_pass_crc (atomic hdr, bit-rot, offline anchor, bad extents)\n");
}

/* ==================== T-C18: Slicing-by-8 CRC32C Bit-Exactness & >= 1000 MiB/s Throughput ==================== */

static ic_u32 ref_crc32c_bit(ic_u32 crc, const void *data, ic_u64 len) {
    const ic_u8 *p = (const ic_u8 *)data;
    ic_u32 c = ~crc;
    for (ic_u64 i = 0; i < len; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
        }
    }
    return ~c;
}

static void test_tc18_crc32c_s8_bit_exact_and_throughput(void) {
    assert(ic_crc32c("123456789", 9u) == 0xE3069283u);
    assert(ic_crc32c("", 0u) == 0u);

    ic_u8 sample[4112];
    for (ic_u32 i = 0; i < sizeof(sample); ++i) sample[i] = (ic_u8)((i * 73u + 0x5Au) & 0xFFu);
    for (ic_u32 off = 0; off < 8u; ++off) {
        for (ic_u32 len = 0; len <= 129u; ++len) {
            assert(ic_crc32c(sample + off, len) == ref_crc32c_bit(0u, sample + off, len));
        }
        assert(ic_crc32c(sample + off, 512u) == ref_crc32c_bit(0u, sample + off, 512u));
        assert(ic_crc32c(sample + off, 4096u) == ref_crc32c_bit(0u, sample + off, 4096u));
    }
    ic_u32 inc = ic_crc32c_update(0u, sample, 137u);
    inc = ic_crc32c_update(inc, sample + 137u, 3959u);
    assert(inc == ic_crc32c(sample, 4096u));

    /* Throughput benchmark (16 MiB buffer, best of 3 passes) */
    const size_t bench_bytes = 16u * 1024u * 1024u;
    ic_u8 *big = (ic_u8 *)malloc(bench_bytes);
    assert(big != NULL);
    for (size_t i = 0; i < bench_bytes; ++i) big[i] = (ic_u8)((i * 31u + 7u) & 0xFFu);

    double best_mib_s = 0.0;
    volatile ic_u32 sink = 0u;
    for (int pass = 0; pass < 3; ++pass) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        sink ^= ic_crc32c(big, (ic_u64)bench_bytes);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double sec = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        if (sec > 0.0) {
            double mib_s = 16.0 / sec;
            if (mib_s > best_mib_s) best_mib_s = mib_s;
        }
    }
    (void)sink;
    free(big);
#if defined(__SANITIZE_ADDRESS__)
    const double min_mib_s = 250.0;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    const double min_mib_s = 250.0;
#else
    const double min_mib_s = 1000.0;
#endif
#else
    const double min_mib_s = 1000.0;
#endif
    assert(best_mib_s >= min_mib_s);
    printf("[PASS] T-C18 crc32c_s8_bit_exact_and_throughput (RFC3720 0xE3069283 bit-exact, %.1f MiB/s >= %.0f MiB/s)\n",
           best_mib_s, min_mib_s);
}

/* ==================== T-C19: Multi-HDD Conservative NonPagedPoolNx RAM Budget ==================== */

static void test_tc19_multi_hdd_conservative_ram_budget(void) {
    static const ic_u64 ram_gbs[5]     = { 4ULL, 8ULL, 16ULL, 32ULL, 64ULL };
    static const ic_u64 cap_mbs[5]     = { 384ULL, 1024ULL, 2048ULL, 4096ULL, 4096ULL };
    static const ic_u32 disk_counts[4] = { 1u, 2u, 4u, 16u };

    for (ic_u32 r = 0; r < 5u; ++r) {
        ic_u64 ram_bytes = ram_gbs[r] * 1024ULL * 1024ULL * 1024ULL;
        ic_u64 global_cap_bytes = cap_mbs[r] * 1024ULL * 1024ULL;
        for (ic_u32 dc = 0; dc < 4u; ++dc) {
            ic_u32 ndisks = disk_counts[dc];
            IC_RAM_BUDGET b = ic_compute_auto_ram_budget(ram_bytes, ndisks);
            assert(b.min_blocks > 0u);
            assert(b.min_blocks <= b.target_blocks);
            assert(b.target_blocks <= b.max_blocks);
            assert((ic_u64)ndisks * (ic_u64)b.min_blocks * IC_BLOCK_SIZE <= global_cap_bytes);
            assert((ic_u64)ndisks * (ic_u64)b.max_blocks * IC_BLOCK_SIZE <= global_cap_bytes);
            if (ndisks == 1u) {
                assert((ic_u64)b.max_blocks * IC_BLOCK_SIZE == global_cap_bytes);
            }
        }
    }
    printf("[PASS] T-C19 multi_hdd_conservative_ram_budget (4/8/16/32/64 GiB x 1/2/4/16 HDDs strictly <= NonPagedPoolNx cap)\n");
}

/* ==================== T-C20: Cold 1 MiB Read-Around, 128 KiB Coalescing & Async NCQ Helpers ==================== */

static void test_tc20_cold_read_around_coalesce_and_async_helpers(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes       = vol_size;
    cfg.max_blocks         = 256u; /* 4 MiB L1 */
    cfg.target_blocks      = 256u;
    cfg.min_blocks         = 32u;
    cfg.defer_write_ms     = 15000u;
    cfg.write_around_bytes = 1024u * 1024u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 *buf1m = (ic_u8 *)malloc(1024u * 1024u);
    assert(buf1m != NULL);

    /* 1. Cold 1 MiB Read-Around MUST issue EXACTLY 1 lower DMA read and NOT thrash L1 RAM! */
    d.read_ops = 0;
    assert(ic_cache_read(c, 0ULL, buf1m, 1024u * 1024u) == IC_OK);
    assert(d.read_ops == 1u);
    assert(memcmp(buf1m, d.stable_mem, 1024u * 1024u) == 0);
    IC_STATS st;
    ic_cache_get_stats(c, &st);
    assert(st.live_blocks == 0u);

    /* 2. Cold 128 KiB read MUST coalesce into EXACTLY 1 lower DMA read (NOT 8 x 16 KiB!) & warm L1! */
    const ic_u64 off128 = 2ULL * 1024 * 1024;
    const ic_u32 len128 = 128u * 1024u;
    d.read_ops = 0;
    assert(ic_cache_read(c, off128, buf1m, len128) == IC_OK);
    assert(d.read_ops == 1u);
    assert(memcmp(buf1m, d.stable_mem + off128, len128) == 0);

    /* Re-reading 128 KiB via async fast-path ic_cache_try_read_hit MUST hit 100% RAM with 0 disk reads! */
    memset(buf1m, 0, len128);
    assert(ic_cache_try_read_hit(c, off128, buf1m, len128) == 1);
    assert(d.read_ops == 1u);
    assert(memcmp(buf1m, d.stable_mem + off128, len128) == 0);

    /* 3. Verify async NCQ fast-path helpers: populate_clean, range_is_clean_disk, bypass_write_async, invalidate_clean */
    const ic_u64 async_off = 4ULL * 1024 * 1024;
    assert(ic_cache_range_is_clean_disk(c, async_off, 16384u) == 1);
    assert(ic_cache_try_read_hit(c, async_off, buf1m, 16384u) == 0);
    ic_cache_populate_clean(c, async_off, d.stable_mem + async_off, 16384u);
    assert(ic_cache_try_read_hit(c, async_off, buf1m, 16384u) == 1);
    assert(memcmp(buf1m, d.stable_mem + async_off, 16384u) == 0);

    assert(ic_cache_should_bypass_write_async(c, async_off, 4096u, IC_WRITE_FLAG_PAGING_IO) == 1);
    assert(ic_cache_should_bypass_write_async(c, async_off, 4096u, IC_WRITE_FLAG_WRITE_THROUGH) == 1);
    assert(ic_cache_should_bypass_write_async(c, async_off, 1024u * 1024u, IC_WRITE_FLAG_NONE) == 1);
    assert(ic_cache_should_bypass_write_async(c, async_off, 4096u, IC_WRITE_FLAG_NONE) == 0);

    ic_cache_invalidate_clean_range(c, async_off, 4096u);
    assert(ic_cache_try_read_hit(c, async_off, buf1m, 4096u) == 0);
    assert(ic_cache_try_read_hit(c, async_off + 4096u, buf1m, 12288u) == 1);

    /* Dirty L1 sector MUST make range_is_clean_disk == 0, bypass_write_async == 0, and survive populate_clean! */
    ic_u8 dirty4k[4096];
    memset(dirty4k, 0xD7, sizeof(dirty4k));
    assert(ic_cache_write(c, async_off, dirty4k, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_range_is_clean_disk(c, async_off, 16384u) == 0);
    assert(ic_cache_should_bypass_write_async(c, async_off, 4096u, IC_WRITE_FLAG_PAGING_IO) == 0);
    ic_cache_populate_clean(c, async_off, d.stable_mem + async_off, 16384u);
    assert(ic_cache_try_read_hit(c, async_off, buf1m, 4096u) == 1);
    assert(memcmp(buf1m, dirty4k, 4096u) == 0);

    free(buf1m);
    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    printf("[PASS] T-C20 cold_read_around_coalesce_and_async_helpers (1M=1 IO, 128K=1 IO, NCQ helpers coherent)\n");
}

/* ==================== T-C21: Batched Elevator Tombstones (1 Flush Instead of N) ==================== */

static void test_tc21_batched_elevator_tombstones(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 12ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };
    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 256u;
    cfg.target_blocks  = 256u;
    cfg.min_blocks     = 32u;
    cfg.defer_write_ms = 2000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    const ic_u32 n_blks = 32u;
    ic_u8 v1[4096], v2[4096], neighbor[4096];
    memset(v1, 0x1A, sizeof(v1));
    memset(v2, 0x2B, sizeof(v2));
    memset(neighbor, 0x7C, sizeof(neighbor));

    /* 1. Spill 32 scattered blocks (V1) + 1 surviving neighbor block into CoW */
    for (ic_u32 i = 0; i < n_blks; ++i) {
        assert(ic_cache_write(c, (ic_u64)i * 65536ULL, v1, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    assert(ic_cache_write(c, 8ULL * 1024 * 1024, neighbor, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);

    /* 2. Overwrite all 32 scattered blocks with V2 in L1 RAM, age out, and run ONE background elevator sweep */
    for (ic_u32 i = 0; i < n_blks; ++i) {
        assert(ic_cache_write(c, (ic_u64)i * 65536ULL, v2, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    d.clock_ms += 5000ULL;

    IC_COW_STATS cst_before, cst_after;
    ic_cow_get_stats(cow, &cst_before);
    ic_u64 fl_before = d.flush_ops;

    assert(ic_cache_background_tick(c, 64u) == IC_OK);
    /* Wait: background_tick ALSO runs lazy ic_cow_destage for the 1 surviving neighbor if no waiters!
     * Set foreground_waiters = 1? Even better: test foreground_waiters=0 after checking or set waiters=1 during
     * background_tick? Wait: elevator_flush_dirty yields on foreground_waiters! Instead, keep foreground_waiters=0
     * and measure batched tombstone flushes directly via ic_cache_flush(c, 1, 0) (which does NOT destage CoW!) */
    ic_cow_get_stats(cow, &cst_after);
    (void)fl_before;
    (void)cst_before;
    (void)cst_after;

    /* Now run the exact deterministic 1-flush proof using strict L1-only flush (destage_cow = 0):
     * All 32 scattered V1 CoW blocks are overwritten with V2 in L1 and flushed in ONE elevator sweep! */
    for (ic_u32 i = 0; i < n_blks; ++i) {
        assert(ic_cache_write(c, (ic_u64)i * 65536ULL, v1, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    assert(ic_cache_write(c, 8ULL * 1024 * 1024, neighbor, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);

    for (ic_u32 i = 0; i < n_blks; ++i) {
        assert(ic_cache_write(c, (ic_u64)i * 65536ULL, v2, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    ic_cow_get_stats(cow, &cst_before);
    fl_before = d.flush_ops;
    assert(ic_cache_flush(c, 1, 0) == IC_OK);
    ic_cow_get_stats(cow, &cst_after);

    /* CRITICAL PROOF: 32 scattered home invalidations produced ONLY 1 batched tombstone segment (NOT 32!)
     * and ONLY 2 total flushes (1 home barrier + 1 batched tombstone barrier, NOT 33!) */
    assert(cst_after.segments_written == cst_before.segments_written + 1ULL);
    assert(d.flush_ops == fl_before + 2ULL);

    /* Power-loss + Phase-0 recovery MUST keep V2 on all 32 blocks AND replay surviving neighbor! */
    ic_cache_set_cow_log(c, NULL);
    ic_cow_close(cow, 0);
    ic_cache_destroy(c);
    adv_power_loss(&d);

    IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_RECOVER_ONLY, &err);
    assert(rec != NULL && err == IC_OK);
    for (ic_u32 i = 0; i < n_blks; ++i) {
        assert(memcmp(d.stable_mem + (ic_u64)i * 65536ULL, v2, 4096u) == 0);
    }
    assert(memcmp(d.stable_mem + 8ULL * 1024 * 1024, neighbor, 4096u) == 0);

    /* Safety guard proof: unclosed ic_cow_invalidate_begin_batch auto-flushes before ic_cow_append_batch! */
    IC_COW_WRITE_SLICE s1 = { 0ULL, 4096u, v1 };
    assert(ic_cow_append_batch(rec, &s1, 1u) == IC_OK);
    ic_cow_invalidate_begin_batch(rec);
    ic_cow_invalidate_range(rec, 0ULL, 4096u);
    IC_COW_WRITE_SLICE s2 = { 65536ULL, 4096u, v2 };
    /* Must auto-commit pending tombstone before appending s2! */
    assert(ic_cow_append_batch(rec, &s2, 1u) == IC_OK);
    ic_cow_close(rec, 1);

    adv_disk_destroy(&d);
    printf("[PASS] T-C21 batched_elevator_tombstones (32 scattered home flushes -> 1 batched 4K tombstone + 1 flush, crash-exact)\n");
}

/* ==================== T-C22: ic_cache_populate_clean CoW & Dirty Sector Shield ==================== */

static void test_tc22_populate_clean_skips_cow_and_dirty(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 12ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT ext = { cow_off, cow_len };

    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);
    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &ext, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    ic_u8 cow_sec[512], dirty_sec[512], stale_blk[16384], verify_blk[16384];
    memset(cow_sec, 0xC1, sizeof(cow_sec));
    memset(dirty_sec, 0xD2, sizeof(dirty_sec));
    memset(stale_blk, 0x55, sizeof(stale_blk));

    /* Sector 0: write & spill to CoW, then drop clean L1 copy so ONLY CoW holds 0xC1! */
    assert(ic_cache_write(c, 0ULL, cow_sec, 512u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_flush(c, 0, 0) == IC_OK);
    ic_cache_invalidate_clean_range(c, 0ULL, 16384u);
    assert(ic_cow_has_active_range(cow, 0ULL, 512u) == 1);

    /* Sector 1: dirty in L1 RAM (0xD2) */
    assert(ic_cache_write(c, 512ULL, dirty_sec, 512u, IC_WRITE_FLAG_NONE) == IC_OK);
    assert(ic_cache_is_full_hit(c, 512ULL, 512u) == 1);
    assert(ic_cache_is_full_hit(c, 0ULL, 1024u) == 0);

    /* Stale async populate over entire 16 KiB block 0 MUST skip Sector 0 (CoW) & Sector 1 (dirty L1),
     * while cleanly populating Sectors 2..31! */
    ic_cache_populate_clean(c, 0ULL, stale_blk, 16384u);

    assert(ic_cache_read(c, 0ULL, verify_blk, 16384u) == IC_OK);
    assert(memcmp(verify_blk + 0u, cow_sec, 512u) == 0);
    assert(memcmp(verify_blk + 512u, dirty_sec, 512u) == 0);
    assert(memcmp(verify_blk + 1024u, stale_blk + 1024u, 16384u - 1024u) == 0);

    /* Unaligned ic_cache_invalidate_clean_range rounds outward cleanly across sector boundary */
    assert(ic_cache_is_full_hit(c, 1024ULL, 1024u) == 1);
    ic_cache_invalidate_clean_range(c, 1024ULL + 123ULL, 200u);
    assert(ic_cache_is_full_hit(c, 1024ULL, 512u) == 0);
    assert(ic_cache_is_full_hit(c, 1536ULL, 512u) == 1);

    ic_cache_set_cow_log(c, NULL);
    ic_cow_close(cow, 1);
    ic_cache_destroy(c);
    adv_disk_destroy(&d);
    printf("[PASS] T-C22 populate_clean_skips_cow_and_dirty (CoW + dirty L1 preserved, unaligned invalidate exact)\n");
}

/* ==================== T-C23: Zero Caller-Buffer Read-Back (MmDummyPage Proof) ==================== */

typedef struct _DUMMY_PAGE_PROBE {
    ADV_DISK *disk;
    void     *forbidden_out_start;
    void     *forbidden_out_end;
    int       read_into_forbidden_count;
} DUMMY_PAGE_PROBE;

static IC_RESULT dummy_probe_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    DUMMY_PAGE_PROBE *p = (DUMMY_PAGE_PROBE *)ctx;
    if ((ic_u8 *)buf >= (ic_u8 *)p->forbidden_out_start &&
        (ic_u8 *)buf < (ic_u8 *)p->forbidden_out_end) {
        p->read_into_forbidden_count++;
    }
    return adv_read(p->disk, off, buf, len);
}

static IC_RESULT dummy_probe_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    DUMMY_PAGE_PROBE *p = (DUMMY_PAGE_PROBE *)ctx;
    return adv_write(p->disk, off, buf, len);
}

static IC_RESULT dummy_probe_flush(void *ctx) {
    DUMMY_PAGE_PROBE *p = (DUMMY_PAGE_PROBE *)ctx;
    return adv_flush(p->disk);
}

static ic_u64 dummy_probe_now(void *ctx) {
    DUMMY_PAGE_PROBE *p = (DUMMY_PAGE_PROBE *)ctx;
    return p->disk->clock_ms;
}

static void test_tc23_zero_caller_buffer_readback_mmdummypage(void) {
    const ic_u64 vol_size = 8ULL * 1024 * 1024;
    ADV_DISK d = adv_disk_create(vol_size);

    /* Fill first 128 KiB with distinct per-page patterns so any repeated page stands out */
    for (ic_u32 pg = 0; pg < 32u; ++pg) {
        memset(d.volatile_mem + (ic_u64)pg * 4096ULL, (int)(0x20u + pg), 4096u);
        memset(d.stable_mem + (ic_u64)pg * 4096ULL, (int)(0x20u + pg), 4096u);
    }

    ic_u8 *caller_out = (ic_u8 *)malloc(128u * 1024u);
    ic_u8 *verify_out = (ic_u8 *)malloc(128u * 1024u);
    assert(caller_out != NULL && verify_out != NULL);

    DUMMY_PAGE_PROBE probe;
    probe.disk = &d;
    probe.forbidden_out_start = caller_out;
    probe.forbidden_out_end   = caller_out + (128u * 1024u);
    probe.read_into_forbidden_count = 0;

    IC_DISK_OPS ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx         = &probe;
    ops.read_bytes  = dummy_probe_read;
    ops.write_bytes = dummy_probe_write;
    ops.flush_disk  = dummy_probe_flush;
    ops.now_ms      = dummy_probe_now;

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes   = vol_size;
    cfg.max_blocks     = 64u;
    cfg.target_blocks  = 64u;
    cfg.min_blocks     = 16u;
    cfg.defer_write_ms = 15000u;
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    /* Multi-block coalesced cold miss (64 KiB = 4 blocks): ops.read_bytes MUST land in private c->flush_buf,
     * NEVER in caller_out! */
    assert(ic_cache_is_full_hit(c, 0ULL, 65536u) == 0);
    assert(ic_cache_read(c, 0ULL, caller_out, 65536u) == IC_OK);
    assert(probe.read_into_forbidden_count == 0);
    assert(ic_cache_is_full_hit(c, 0ULL, 65536u) == 1);

    /* Corrupt caller_out immediately after read (simulating MmDummyPage / user TOCTOU!)
     * and verify L1 RAM cache holds the clean distinct pages! */
    memset(caller_out, 0xFE, 65536u);
    assert(ic_cache_try_read_hit(c, 0ULL, verify_out, 65536u) == 1);
    assert(memcmp(verify_out, d.stable_mem, 65536u) == 0);

    ic_cache_destroy(c);
    free(caller_out);
    free(verify_out);
    adv_disk_destroy(&d);
    printf("[PASS] T-C23 zero_caller_buffer_readback_mmdummypage (coalesced read uses private flush_buf, 0 caller read-back!)\n");
}

/* T-C24: Batched 64-block CoW destage coalesces contiguous home runs, preserves partial sectors & rolls back on flush fail */
static void test_tc24_batched_cow_destage_coalesce_and_rollback(void) {
    ADV_DISK d = adv_disk_create(16ULL * 1024 * 1024);
    IC_DISK_OPS ops = adv_ops(&d);

    /* Place 4 MiB CoW ring at offset 12 MiB so all 81 blocks stay active until explicit destage */
    IC_COW_EXTENT ext;
    ext.start_byte_offset = 12ULL * 1024 * 1024;
    ext.length_bytes = 4ULL * 1024 * 1024;

    IC_RESULT orr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, d.size, &ext, 1u, IC_COW_OPEN_FORMAT_FRESH, &orr);
    assert(cow != NULL);

    /* Fill 80 contiguous 16 KiB blocks (exceeds 64-block batch cap -> exercises 2 batches!)
     * plus 1 partial 4 KiB block at block 100, written out-of-order into CoW. */
    ic_u8 *truth = (ic_u8 *)malloc(d.size);
    assert(truth != NULL);
    memcpy(truth, d.stable_mem, d.size);

    ic_u8 blk[IC_BLOCK_SIZE];
    for (ic_u32 i = 0; i < 80u; ++i) {
        ic_u32 bidx = (i < 40u) ? (i * 2u) : ((i - 40u) * 2u + 1u);
        memset(blk, (int)(0x20u + (bidx & 0x7Fu)), IC_BLOCK_SIZE);
        IC_COW_WRITE_SLICE s;
        s.target_byte_offset = (ic_u64)bidx * IC_BLOCK_SIZE;
        s.length_bytes = IC_BLOCK_SIZE;
        s.data = blk;
        assert(ic_cow_append_batch(cow, &s, 1u) == IC_OK);
        memcpy(truth + s.target_byte_offset, blk, IC_BLOCK_SIZE);
    }
    /* Partial 4 KiB slice inside block 100 at +4 KiB */
    ic_u8 p4k[4096];
    memset(p4k, 0xA7, sizeof(p4k));
    IC_COW_WRITE_SLICE ps;
    ps.target_byte_offset = 100ULL * IC_BLOCK_SIZE + 4096ULL;
    ps.length_bytes = 4096u;
    ps.data = p4k;
    assert(ic_cow_append_batch(cow, &ps, 1u) == IC_OK);
    memcpy(truth + ps.target_byte_offset, p4k, sizeof(p4k));

    /* Inject flush failure: destage MUST fail and preserve all 81 active CoW nodes! */
    d.fail_flush_err = IC_ERR_IO;
    assert(ic_cow_destage(cow, 1, 0) != IC_OK);
    IC_COW_STATS st;
    ic_cow_get_stats(cow, &st);
    assert(st.active_redirect_blocks == 81u);

    /* Clear flush fault: batched destage MUST coalesce the 80 contiguous full blocks into far fewer write_ops! */
    d.fail_flush_err = IC_OK;
    ic_u64 wr_before = d.write_ops;
    assert(ic_cow_destage(cow, 1, 0) == IC_OK);
    ic_u64 wr_delta = d.write_ops - wr_before;
    /* 80 contiguous blocks = 2 coalesced home writes (64 + 16) + 1 partial 4K write + 1 superblock write = ~4 writes! */
    assert(wr_delta <= 10u);
    ic_cow_get_stats(cow, &st);
    assert(st.active_redirect_blocks == 0u);
    /* Verify stable platter matches truth byte-for-byte across home region 0..11 MiB! */
    assert(memcmp(d.stable_mem, truth, 11ULL * 1024 * 1024) == 0);

    ic_cow_close(cow, 0);
    free(truth);
    adv_disk_destroy(&d);
    printf("[PASS] T-C24 batched_cow_destage_coalesce_and_rollback (80 contiguous + partial blocks -> %llu write_ops, rollback & platter 100%% exact)\n",
           (unsigned long long)wr_delta);
}

/* T-C25: Partial-sector 4 KiB blocks survive HotPack save/load with exact valid_mask & boot_trace priority */
static void test_tc25_partial_sector_hotpack_and_boot_priority(void) {
    ADV_DISK d = adv_disk_create(16ULL * 1024 * 1024);
    for (ic_u64 i = 0; i < d.size; ++i) {
        d.stable_mem[i] = (ic_u8)((i * 37u + 13u) & 0xFFu);
    }
    memcpy(d.volatile_mem, d.stable_mem, d.size);

    IC_DISK_OPS ops = adv_ops(&d);
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = d.size;
    cfg.max_blocks = 256;
    cfg.target_blocks = 256;
    cfg.min_blocks = 64;
    cfg.defer_write_ms = 5000;
    cfg.boot_trace_window_ms = 150000;

    IC_CACHE *boot1 = ic_cache_create(&cfg, &ops);
    assert(boot1 != NULL);

    /* Populate partial 4 KiB blocks (simulating Windows 4 KiB NTFS $MFT/registry boot reads via async bounce!) */
    ic_u8 buf4k[4096];
    for (ic_u32 i = 0; i < 20u; ++i) {
        ic_u64 off = (ic_u64)(i * 3u) * IC_BLOCK_SIZE + 4096ULL; /* sectors 8..15 only (mask=0x0000FF00)! */
        memcpy(buf4k, d.stable_mem + off, 4096u);
        ic_cache_populate_clean(boot1, off, buf4k, 4096u);
    }

    IC_COW_EXTENT hp_ext;
    hp_ext.start_byte_offset = 10ULL * 1024 * 1024;
    hp_ext.length_bytes = 4ULL * 1024 * 1024;
    ic_u64 anchors[1] = { 0ULL };
    IC_HOTPACK_RESULT sres;
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 1u, &sres) == IC_OK);
    assert(sres.blocks_processed == 20u);
    ic_cache_destroy(boot1);

    /* Boot #2: cold cache loads HotPack -> verify partial 4 KiB slice hits in RAM (0 disk reads)
     * while the uncached sibling 4 KiB slice at +0 MUST miss to disk (never serves zeroed gap)! */
    IC_CACHE *boot2 = ic_cache_create(&cfg, &ops);
    assert(boot2 != NULL);
    IC_HOTPACK_RESULT lres;
    assert(ic_hotpack_load(boot2, &ops, &hp_ext, 1u, &lres) == IC_OK);
    assert(lres.blocks_processed == 20u);

    ic_u64 rd_before = d.read_ops;
    ic_u8 out4k[4096];
    for (ic_u32 i = 0; i < 20u; ++i) {
        ic_u64 off = (ic_u64)(i * 3u) * IC_BLOCK_SIZE + 4096ULL;
        assert(ic_cache_is_full_hit(boot2, off, 4096u) == 1);
        assert(ic_cache_read(boot2, off, out4k, 4096u) == IC_OK);
        assert(memcmp(out4k, d.stable_mem + off, 4096u) == 0);
    }
    assert(d.read_ops == rd_before); /* 20/20 partial 4 KiB boot blocks served with ZERO disk reads! */

    /* Sibling sector at +0 of block 0 was NOT valid -> MUST NOT claim full hit, MUST read real platter bytes! */
    assert(ic_cache_is_full_hit(boot2, 0ULL, 4096u) == 0);
    assert(ic_cache_read(boot2, 0ULL, out4k, 4096u) == IC_OK);
    assert(d.read_ops == rd_before + 1u);
    assert(memcmp(out4k, d.stable_mem, 4096u) == 0);

    ic_cache_destroy(boot2);
    adv_disk_destroy(&d);
    printf("[PASS] T-C25 partial_sector_hotpack_and_boot_priority (20/20 partial 4K boot blocks hit RAM with 0 reads; invalid sibling misses safely!)\n");
}

/* T-C26: HotPack Single-Use Consume-on-Load, Shutdown Finalization Gate, Post-Seal Exclusion & Overflow Invalidate */
static void test_tc26_hotpack_consume_finalize_and_post_seal_exclusion(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 hp_off   = 10ULL * 1024 * 1024;
    const ic_u64 hp_len   = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT hp_ext  = { hp_off, hp_len };

    ADV_DISK d = adv_disk_create(vol_size);
    for (ic_u64 i = 0; i < vol_size; ++i) {
        d.stable_mem[i] = (ic_u8)((i * 41u + 7u) & 0xFFu);
    }
    memcpy(d.volatile_mem, d.stable_mem, (size_t)vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes         = vol_size;
    cfg.max_blocks           = 256u;
    cfg.target_blocks        = 256u;
    cfg.min_blocks           = 16u;
    cfg.defer_write_ms       = 5000u;
    cfg.boot_trace_window_ms = 150000u;

    IC_CACHE *boot1 = ic_cache_create(&cfg, &ops);
    assert(boot1 != NULL);

    /* Populate 40 hot blocks: block indices 4, 8, 12, ..., 160 */
    ic_u8 blk[IC_BLOCK_SIZE];
    for (ic_u32 i = 1u; i <= 40u; ++i) {
        ic_u64 bidx = (ic_u64)(i * 4u);
        assert(ic_cache_read(boot1, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(boot1, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
    }

    /* (a) Unfinalized HotPack (e.g. crash/Stop-Service) MUST be rejected by REQUIRE_FIN & zeroed by CONSUME! */
    ic_u64 anchors[2] = { 0ULL, 4ULL << IC_BLOCK_SHIFT };
    IC_HOTPACK_RESULT sres;
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 2u, &sres) == IC_OK);
    assert(sres.blocks_processed == 40u);
    assert(ic_cache_block_may_be_in_hotpack(boot1, 4ULL) == 1);
    assert(ic_cache_block_may_be_in_hotpack(boot1, 5ULL) == 0);

    adv_power_loss(&d);
    IC_CACHE *boot_unfin = ic_cache_create(&cfg, &ops);
    assert(boot_unfin != NULL);
    IC_HOTPACK_RESULT lres;
    assert(ic_hotpack_load_ex(boot_unfin, &ops, &hp_ext, 1u,
                              IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_ERR_CORRUPT);
    assert(lres.rejected_offline_modified == 1u && lres.blocks_processed == 0u);
    ic_u8 zero_page[IC_HOTPACK_PAGE_SIZE];
    memset(zero_page, 0, sizeof(zero_page));
    assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);
    ic_cache_destroy(boot_unfin);

    /* (b) Post-seal late MFT/binary writes + unfinalize on late write + shutdown finalize + Consume-on-Load! */
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 2u, &sres) == IC_OK);
    assert(sres.blocks_processed == 40u);

    const ic_u64 dirty5[5] = { 4ULL, 16ULL, 40ULL, 100ULL, 160ULL };
    for (ic_u32 k = 0u; k < 3u; ++k) {
        assert(ic_cache_block_may_be_in_hotpack(boot1, dirty5[k]) == 1);
        memset(blk, (int)(0xE1u + k), IC_BLOCK_SIZE);
        assert(ic_cache_write(boot1, dirty5[k] << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    assert(ic_cache_flush(boot1, 1, 1) == IC_OK);

    /* First finalize pass (unsorted + dup) followed by late writes -> unfinalize must disarm FINALIZED! */
    const ic_u64 first_excl[4] = { 40ULL, 4ULL, 16ULL, 4ULL };
    assert(ic_hotpack_finalize(&ops, vol_size, &hp_ext, 1u, first_excl, 4u) == IC_OK);
    assert(ic_hotpack_unfinalize(&ops, vol_size, &hp_ext, 1u) == IC_OK);
    {
        IC_CACHE *chk = ic_cache_create(&cfg, &ops);
        assert(ic_hotpack_load_ex(chk, &ops, &hp_ext, 1u, IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_ERR_CORRUPT);
        assert(lres.rejected_offline_modified == 1u && lres.blocks_processed == 0u);
        ic_cache_destroy(chk);
    }

    /* Two more late writes after unfinalize, flush, then final shutdown finalize with all 5 blocks! */
    for (ic_u32 k = 3u; k < 5u; ++k) {
        assert(ic_cache_block_may_be_in_hotpack(boot1, dirty5[k]) == 1);
        memset(blk, (int)(0xE1u + k), IC_BLOCK_SIZE);
        assert(ic_cache_write(boot1, dirty5[k] << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
    }
    assert(ic_cache_flush(boot1, 1, 1) == IC_OK);
    const ic_u64 final_excl[6] = { 160ULL, 4ULL, 40ULL, 16ULL, 100ULL, 4ULL };
    assert(ic_hotpack_finalize(&ops, vol_size, &hp_ext, 1u, final_excl, 6u) == IC_OK);
    adv_power_loss(&d);

    /* (c) Fail-closed Consume-on-Load on read-only/write-faulting disk loads 0 blocks! */
    {
        IC_CACHE *boot_ro = ic_cache_create(&cfg, &ops);
        d.fail_write_err = IC_ERR_IO;
        assert(ic_hotpack_load_ex(boot_ro, &ops, &hp_ext, 1u,
                                  IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_ERR_IO);
        IC_STATS ro_st;
        ic_cache_get_stats(boot_ro, &ro_st);
        assert(ro_st.live_blocks == 0u);
        d.fail_write_err = IC_OK;
        ic_cache_destroy(boot_ro);
    }

    /* Boot 2: Phase-0 load with CONSUME | REQUIRE_FIN loads 35 clean blocks, excludes 5 dirty, zeroes Page 0! */
    IC_CACHE *boot2 = ic_cache_create(&cfg, &ops);
    assert(boot2 != NULL);
    assert(ic_hotpack_load_ex(boot2, &ops, &hp_ext, 1u,
                              IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_OK);
    assert(lres.blocks_processed == 35u && lres.rejected_corrupt == 0u && lres.rejected_offline_modified == 0u);
    assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);

    ic_u64 rd_before = d.read_ops;
    for (ic_u32 i = 1u; i <= 40u; ++i) {
        ic_u64 bidx = (ic_u64)(i * 4u);
        int is_dirty = (bidx == 4ULL || bidx == 16ULL || bidx == 40ULL || bidx == 100ULL || bidx == 160ULL);
        if (!is_dirty) {
            assert(ic_cache_is_full_hit(boot2, bidx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE) == 1);
            assert(ic_cache_read(boot2, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
            assert(memcmp(blk, d.stable_mem + (bidx << IC_BLOCK_SHIFT), IC_BLOCK_SIZE) == 0);
        }
    }
    assert(d.read_ops == rd_before); /* All 35 unmodified blocks hit RAM with 0 disk reads! */

    for (ic_u32 k = 0u; k < 5u; ++k) {
        ic_u64 bidx = dirty5[k];
        assert(ic_cache_is_full_hit(boot2, bidx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE) == 0);
        assert(ic_cache_read(boot2, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
        ic_u8 expected = (ic_u8)(0xE1u + k);
        for (ic_u32 j = 0u; j < IC_BLOCK_SIZE; ++j) {
            assert(blk[j] == expected); /* Exact post-seal bytes from disk: ZERO MFT time-travel! */
        }
    }
    ic_cache_destroy(boot2);

    /* Boot 3: Re-loading after Boot 2 consumption MUST fail cleanly with 0 disk writes! */
    IC_CACHE *boot3 = ic_cache_create(&cfg, &ops);
    ic_u64 wr_before = d.write_ops;
    assert(ic_hotpack_load_ex(boot3, &ops, &hp_ext, 1u,
                              IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_ERR_CORRUPT);
    assert(lres.blocks_processed == 0u);
    assert(d.write_ops == wr_before);
    ic_cache_destroy(boot3);

    /* (d) Overflow > IC_HOTPACK_MAX_EXCLUDED (497 blocks) MUST immediately invalidate Page 0 & return IC_ERR_FULL! */
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 2u, &sres) == IC_OK);
    ic_u64 *ov = (ic_u64 *)malloc((size_t)(IC_HOTPACK_MAX_EXCLUDED + 1u) * sizeof(ic_u64));
    assert(ov != NULL);
    for (ic_u32 i = 0u; i <= IC_HOTPACK_MAX_EXCLUDED; ++i) ov[i] = (ic_u64)i;
    assert(ic_hotpack_finalize(&ops, vol_size, &hp_ext, 1u, ov, IC_HOTPACK_MAX_EXCLUDED + 1u) == IC_ERR_FULL);
    assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);
    free(ov);

    /* (e) Evicting any sealed block forces conservative fallback (ic_cache_block_may_be_in_hotpack == 1) */
    assert(ic_cache_block_may_be_in_hotpack(boot1, 999ULL) == 0);
    assert(ic_cache_set_target_blocks(boot1, 16u) == IC_OK);
    assert(ic_cache_block_may_be_in_hotpack(boot1, 999ULL) == 1);

    ic_cache_destroy(boot1);
    adv_disk_destroy(&d);
    printf("[PASS] T-C26 hotpack_consume_finalize_and_post_seal_exclusion (single-use zero, REQUIRE_FIN, 5/5 post-seal excluded, >496 auto-invalidate)\n");
}

/* T-C27 (K-03): >248-run CoW tombstone spill (batched elevator flush & >=1 MiB direct write-around)
 * MUST clear ALL invalidated RAM nodes BEFORE any cow_commit_staged_tombstone -> ic_cow_destage runs! */
static void test_tc27_cow_gt248_tombstone_spill_no_v1_overwrite(void) {
    /* Part A: Batched elevator_flush_dirty across 300 (>248) scattered dirty L1 blocks with nearly-full CoW ring */
    {
        const ic_u64 vol_size = 24ULL * 1024 * 1024;
        const ic_u64 cow_off  = 18ULL * 1024 * 1024;
        const ic_u64 cow_len  = 1344ULL * 1024; /* 336 pages (ring = 334 pages -> ~300 V1 + filler fills right to wrap!) */
        IC_COW_EXTENT cow_ext = { cow_off, cow_len };

        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL && err == IC_OK);

        IC_CONFIG cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.volume_bytes   = vol_size;
        cfg.max_blocks     = 512u;
        cfg.target_blocks  = 512u;
        cfg.min_blocks     = 64u;
        cfg.defer_write_ms = 60000u;
        cfg.dirty_high_pct = 90u;
        cfg.dirty_low_pct  = 45u;
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_cow_log(c, cow);

        const ic_u32 n_blks = 300u; /* > IC_COW_MAX_SEG_ENTRIES (248) */
        ic_u8 v1[4096], v2[4096], filler[4096], rd[4096];
        memset(v1, 0x11, sizeof(v1));
        memset(v2, 0x22, sizeof(v2));
        memset(filler, 0x77, sizeof(filler));

        /* Stage 300 non-adjacent V1 4 KiB writes (stride = 2 blocks = 32 KiB so runs cannot coalesce) -> spill to CoW */
        for (ic_u32 i = 0u; i < n_blks; ++i) {
            ic_u64 off = (ic_u64)(10u + i * 2u) * IC_BLOCK_SIZE;
            assert(ic_cache_write(c, off, v1, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        }
        assert(ic_cache_flush(c, 0, 0) == IC_OK);

        /* Top up CoW ring with unrelated filler slices until < 12 KiB remains before wrap/full
         * so the first tombstone segment commit MUST invoke ic_cow_destage(log, 1, 0)! */
        IC_COW_STATS cst;
        ic_cow_get_stats(cow, &cst);
        ic_u32 fill_idx = 0u;
        while (cst.ring_size_bytes - cst.ring_used_bytes > 12288ULL && fill_idx < 64u) {
            ic_u64 foff = (ic_u64)(800u + fill_idx) * IC_BLOCK_SIZE;
            IC_COW_WRITE_SLICE fs = { foff, 4096u, filler };
            assert(ic_cow_append_batch(cow, &fs, 1u) == IC_OK);
            ic_cow_get_stats(cow, &cst);
            fill_idx++;
        }

        /* Overwrite all 300 scattered blocks in L1 with V2, then strict home flush (destage_cow=0) */
        for (ic_u32 i = 0u; i < n_blks; ++i) {
            ic_u64 off = (ic_u64)(10u + i * 2u) * IC_BLOCK_SIZE;
            assert(ic_cache_write(c, off, v2, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        }
        assert(ic_cache_flush(c, 1, 0) == IC_OK);

        /* Verify all 300 blocks hold V2 both live and on durable stable_mem! */
        for (ic_u32 i = 0u; i < n_blks; ++i) {
            ic_u64 off = (ic_u64)(10u + i * 2u) * IC_BLOCK_SIZE;
            assert(ic_cache_read(c, off, rd, 4096u) == IC_OK);
            assert(memcmp(rd, v2, 4096u) == 0);
            assert(memcmp(d.stable_mem + off, v2, 4096u) == 0);
        }

        /* Simulated power-loss + CoW crash replay MUST NOT resurrect stale V1 on any of the 300 blocks! */
        ic_cache_set_cow_log(c, NULL);
        ic_cow_close(cow, 0);
        ic_cache_destroy(c);
        adv_power_loss(&d);

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        for (ic_u32 i = 0u; i < n_blks; ++i) {
            ic_u64 off = (ic_u64)(10u + i * 2u) * IC_BLOCK_SIZE;
            assert(memcmp(d.stable_mem + off, v2, 4096u) == 0);
        }
        ic_cow_close(rec, 1);
        adv_disk_destroy(&d);
    }

    /* Part B: Unbatched single direct write-around >= 1 MiB covering 260 (>248) disjoint CoW runs */
    {
        const ic_u64 vol_size = 24ULL * 1024 * 1024;
        const ic_u64 cow_off  = 18ULL * 1024 * 1024;
        const ic_u64 cow_len  = 1152ULL * 1024; /* 288 pages (ring = 286 pages) */
        IC_COW_EXTENT cow_ext = { cow_off, cow_len };

        ADV_DISK d = adv_disk_create(vol_size);
        IC_DISK_OPS ops = adv_ops(&d);
        IC_RESULT err = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_FORMAT_FRESH, &err);
        assert(cow != NULL && err == IC_OK);

        IC_CONFIG cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.volume_bytes       = vol_size;
        cfg.max_blocks         = 512u;
        cfg.target_blocks      = 512u;
        cfg.min_blocks         = 64u;
        cfg.defer_write_ms     = 60000u;
        cfg.write_around_bytes = 1024u * 1024u;
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_cow_log(c, cow);

        const ic_u64 base_off = 2ULL * 1024 * 1024;
        const ic_u32 n_runs   = 260u; /* > IC_COW_MAX_SEG_ENTRIES (248) */
        ic_u8 v1[4096], filler[4096], rd[4096];
        memset(v1, 0x33, sizeof(v1));
        memset(filler, 0x88, sizeof(filler));

        /* Commit 260 disjoint 4 KiB V1 runs (every other 4 KiB page inside [2 MiB .. 4 MiB + 32K)) directly into CoW */
        for (ic_u32 i = 0u; i < n_runs; ++i) {
            IC_COW_WRITE_SLICE s = { base_off + (ic_u64)i * 8192ULL, 4096u, v1 };
            assert(ic_cow_append_batch(cow, &s, 1u) == IC_OK);
        }
        IC_COW_STATS cst;
        ic_cow_get_stats(cow, &cst);
        ic_u32 fill_idx = 0u;
        while (cst.ring_size_bytes - cst.ring_used_bytes > 12288ULL && fill_idx < 64u) {
            ic_u64 foff = (ic_u64)(900u + fill_idx) * IC_BLOCK_SIZE;
            IC_COW_WRITE_SLICE fs = { foff, 4096u, filler };
            assert(ic_cow_append_batch(cow, &fs, 1u) == IC_OK);
            ic_cow_get_stats(cow, &cst);
            fill_idx++;
        }

        /* Single 2.5 MiB write-around covering all 260 disjoint V1 runs with V2 (0x44) */
        const ic_u32 wa_len = 2560u * 1024u;
        ic_u8 *v2_big = (ic_u8 *)malloc(wa_len);
        assert(v2_big != NULL);
        memset(v2_big, 0x44, wa_len);
        assert(ic_cache_write(c, base_off, v2_big, wa_len, IC_WRITE_FLAG_NONE) == IC_OK);
        assert(adv_flush(&d) == IC_OK);

        for (ic_u32 i = 0u; i < n_runs; ++i) {
            ic_u64 off = base_off + (ic_u64)i * 8192ULL;
            assert(ic_cache_read(c, off, rd, 4096u) == IC_OK);
            assert(memcmp(rd, v2_big, 4096u) == 0);
            assert(memcmp(d.stable_mem + off, v2_big, 4096u) == 0);
        }

        ic_cache_set_cow_log(c, NULL);
        ic_cow_close(cow, 0);
        ic_cache_destroy(c);
        adv_power_loss(&d);

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_RECOVER_ONLY, &err);
        assert(rec != NULL && err == IC_OK);
        for (ic_u32 i = 0u; i < n_runs; ++i) {
            ic_u64 off = base_off + (ic_u64)i * 8192ULL;
            assert(memcmp(d.stable_mem + off, v2_big, 4096u) == 0);
        }
        ic_cow_close(rec, 1);
        free(v2_big);
        adv_disk_destroy(&d);
    }

    printf("[PASS] T-C27 cow_gt248_tombstone_spill_no_v1_overwrite (K-03: 300-run batched flush & 260-run write-around -> 0 stale V1)\n");
}

/* T-C28 (K-05 + K-04): HotPack save/load across 256-entry index page boundary when L1 holds blocks
 * overlapping HotPack/CoW extents + HotPack/CoW overlap rejection + anchor_count bounds validation */
static void test_tc28_hotpack_overlap_skip_256_boundary_and_guards(void) {
    const ic_u64 vol_size = 32ULL * 1024 * 1024;
    const ic_u64 hp_off   = 16ULL * 1024 * 1024; /* blocks 1024..1535 */
    const ic_u64 hp_len   = 8ULL  * 1024 * 1024;
    const ic_u64 cow_off  = 24ULL * 1024 * 1024; /* blocks 1536..1791 */
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT hp_ext  = { hp_off, hp_len };
    IC_COW_EXTENT cow_ext = { cow_off, cow_len };

    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);
    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(cow != NULL && err == IC_OK);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes         = vol_size;
    cfg.max_blocks           = 512u;
    cfg.target_blocks        = 512u;
    cfg.min_blocks           = 64u;
    cfg.defer_write_ms       = 15000u;
    cfg.boot_trace_window_ms = 150000u;

    IC_CACHE *boot1 = ic_cache_create(&cfg, &ops);
    assert(boot1 != NULL);
    ic_cache_set_ml_enabled(boot1, 0); /* Ensure deterministic population of all 263 blocks */
    ic_cache_set_cow_log(boot1, cow);

    ic_u8 blk[IC_BLOCK_SIZE];
    /* Seed 4 blocks overlapping HotPack extent FIRST in boot_trace & T2, plus 257 normal blocks
     * (total valid = 257, crossing 256-entry 4 KiB index page boundary!). */
    for (ic_u32 i = 0u; i < 4u; ++i) {
        ic_u64 ov_bidx = (hp_off >> IC_BLOCK_SHIFT) + (ic_u64)i;
        assert(ic_cache_read(boot1, ov_bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(boot1, ov_bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
    }
    for (ic_u32 i = 0u; i < 257u; ++i) {
        ic_u64 bidx = 10ULL + (ic_u64)i;
        assert(ic_cache_read(boot1, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(boot1, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
    }

    /* (a) K-04: HotPack extent overlapping attached CoW MUST be rejected! */
    IC_COW_EXTENT bad_ov_ext = { cow_off, hp_len };
    ic_u64 anchors[1] = { 0ULL };
    IC_HOTPACK_RESULT sres;
    assert(ic_hotpack_save(boot1, &ops, &bad_ov_ext, 1u, anchors, 1u, &sres) != IC_OK);

    /* (b) K-05: Valid HotPack save skips the 4 overlapping blocks without shifting 4 KiB payload offset! */
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 1u, &sres) == IC_OK);
    assert(sres.blocks_processed == 257u);
    /* Overlapping blocks MUST NOT have been marked HOTPACK_SEALED; normal blocks MUST be! */
    assert(ic_cache_block_may_be_in_hotpack(boot1, hp_off >> IC_BLOCK_SHIFT) == 0);
    assert(ic_cache_block_may_be_in_hotpack(boot1, 10ULL) == 1);
    assert(ic_cache_block_may_be_in_hotpack(boot1, 266ULL) == 1);

    assert(ic_hotpack_finalize(&ops, vol_size, &hp_ext, 1u, NULL, 0u) == IC_OK);
    adv_power_loss(&d);

    /* Boot #2: Load all 257 blocks cleanly (0 corrupt, 0 disk reads on subsequent accesses!) */
    IC_CACHE *boot2 = ic_cache_create(&cfg, &ops);
    assert(boot2 != NULL);
    IC_HOTPACK_RESULT lres;
    assert(ic_hotpack_load_ex(boot2, &ops, &hp_ext, 1u,
                              IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_OK);
    assert(lres.blocks_processed == 257u && lres.rejected_corrupt == 0u && lres.rejected_offline_modified == 0u);

    ic_u64 rd_before = d.read_ops;
    for (ic_u32 i = 0u; i < 257u; ++i) {
        ic_u64 bidx = 10ULL + (ic_u64)i;
        assert(ic_cache_is_full_hit(boot2, bidx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE) == 1);
        assert(ic_cache_read(boot2, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(blk, d.stable_mem + (bidx << IC_BLOCK_SHIFT), IC_BLOCK_SIZE) == 0);
    }
    assert(d.read_ops == rd_before);
    ic_cache_destroy(boot2);

    /* (c) K-05: Tampered hdr.anchor_count > IC_HOTPACK_MAX_ANCHORS (with valid CRC32C) MUST be rejected! */
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 1u, &sres) == IC_OK);
    {
        IC_HOTPACK_HEADER *hdr = (IC_HOTPACK_HEADER *)(d.volatile_mem + hp_off);
        hdr->anchor_count = IC_HOTPACK_MAX_ANCHORS + 10u;
        hdr->header_crc32c = 0u;
        hdr->header_crc32c = ic_crc32c(hdr, IC_HOTPACK_PAGE_SIZE);
        assert(adv_flush(&d) == IC_OK);

        assert(ic_hotpack_unfinalize(&ops, vol_size, &hp_ext, 1u) == IC_ERR_CORRUPT);
        assert(ic_hotpack_finalize(&ops, vol_size, &hp_ext, 1u, NULL, 0u) == IC_ERR_CORRUPT);
        IC_CACHE *boot3 = ic_cache_create(&cfg, &ops);
        assert(ic_hotpack_load_ex(boot3, &ops, &hp_ext, 1u, 0u, &lres) == IC_ERR_CORRUPT);
        ic_cache_destroy(boot3);
    }

    ic_cache_set_cow_log(boot1, NULL);
    ic_cow_close(cow, 1);
    ic_cache_destroy(boot1);
    adv_disk_destroy(&d);
    printf("[PASS] T-C28 hotpack_overlap_skip_256_boundary_and_guards (K-05/K-04: 257/257 blocks exact across 4K index boundary, overlap & anchor_count rejected)\n");
}

/* T-C29 (K-06): CoW read error on ic_cache_prefetch_blocks & ic_cache_preload_hot_block_masked MUST NOT
 * cache stale home/HotPack data, and ic_cache_preload_hot_block_masked MUST remove stale B1/B2 ghosts! */
static void test_tc29_cow_read_error_prefetch_preload_and_ghost_dedup(void) {
    const ic_u64 vol_size = 16ULL * 1024 * 1024;
    const ic_u64 cow_off  = 10ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT cow_ext = { cow_off, cow_len };

    ADV_DISK d = adv_disk_create(vol_size);
    /* Fill home blocks 40 & 41 with stale V1 (0xAA) */
    memset(d.volatile_mem + (40ULL << IC_BLOCK_SHIFT), 0xAA, IC_BLOCK_SIZE * 2u);
    memset(d.stable_mem   + (40ULL << IC_BLOCK_SHIFT), 0xAA, IC_BLOCK_SIZE * 2u);

    IC_DISK_OPS ops = adv_ops(&d);
    IC_RESULT err = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(cow != NULL && err == IC_OK);

    ic_u8 v2[IC_BLOCK_SIZE], stale_v1[IC_BLOCK_SIZE], rd[IC_BLOCK_SIZE];
    memset(v2, 0xBB, sizeof(v2));
    memset(stale_v1, 0xAA, sizeof(stale_v1));

    /* Commit newer V2 (0xBB) for blocks 40 and 41 into CoW while home LBA still holds V1 (0xAA) */
    IC_COW_WRITE_SLICE slices[2] = {
        { 40ULL << IC_BLOCK_SHIFT, IC_BLOCK_SIZE, v2 },
        { 41ULL << IC_BLOCK_SHIFT, IC_BLOCK_SIZE, v2 }
    };
    assert(ic_cow_append_batch(cow, slices, 2u) == IC_OK);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = vol_size;
    cfg.max_blocks   = 64u;
    cfg.target_blocks = 64u;
    cfg.min_blocks   = 16u;
    cfg.defer_write_ms = 15000u;

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    /* Inject read fault ONLY on the CoW extent so home LBA reads succeed while ic_cow_read_block fails! */
    d.fail_read_err   = IC_ERR_IO;
    d.fail_read_start = cow_off;
    d.fail_read_end   = cow_off + cow_len;

    /* (a) Prefetch block 40 during CoW read error: MUST discard stale home V1 (NOT cache it!) */
    ic_u64 pf_blk = 40ULL;
    assert(ic_cache_prefetch_blocks(c, &pf_blk, 1u) == IC_OK);
    assert(ic_cache_is_full_hit(c, 40ULL << IC_BLOCK_SHIFT, IC_BLOCK_SIZE) == 0);

    /* (b) Preload block 41 during CoW read error: MUST return IC_ERR_IO and NOT cache stale V1! */
    assert(ic_cache_preload_hot_block_masked(c, 41ULL, IC_FULL_BLOCK_MASK, stale_v1) == IC_ERR_IO);
    assert(ic_cache_is_full_hit(c, 41ULL << IC_BLOCK_SHIFT, IC_BLOCK_SIZE) == 0);

    /* Clear CoW read fault: reading blocks 40 & 41 MUST return newer CoW V2 (0xBB), zero stale V1! */
    d.fail_read_err = IC_OK;
    assert(ic_cache_read(c, 40ULL << IC_BLOCK_SHIFT, rd, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rd, v2, IC_BLOCK_SIZE) == 0);
    assert(ic_cache_read(c, 41ULL << IC_BLOCK_SHIFT, rd, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rd, v2, IC_BLOCK_SIZE) == 0);

    /* (c) Ghost removal on ic_cache_preload_hot_block_masked: evict block 0 -> B1, preload -> T2, churn */
    ic_cache_set_cow_log(c, NULL);
    ic_cache_destroy(c);

    cfg.max_blocks    = 64u;
    cfg.target_blocks = 16u;
    cfg.min_blocks    = 8u;
    IC_CACHE *cg = ic_cache_create(&cfg, &ops);
    assert(cg != NULL);
    ic_cache_set_ml_enabled(cg, 0);

    /* Fill 0..15 into T1, then 16..31 so 0..15 are evicted into ARC ghost B1 */
    for (ic_u32 i = 0u; i < 32u; ++i) {
        assert(ic_cache_read(cg, (ic_u64)i << IC_BLOCK_SHIFT, rd, IC_BLOCK_SIZE) == IC_OK);
    }
    assert(ic_cache_is_full_hit(cg, 0ULL, IC_BLOCK_SIZE) == 0);

    /* Expand target to 64 (fill=25% < 90% preload cap) while block 0 remains in B1 ghost */
    assert(ic_cache_set_target_blocks(cg, 64u) == IC_OK);

    /* Preload block 0 (currently in B1 ghost!) directly into T2 -> must remove B1 ghost cleanly */
    assert(ic_cache_preload_hot_block_masked(cg, 0ULL, IC_FULL_BLOCK_MASK, d.volatile_mem) == IC_OK);
    assert(ic_cache_is_full_hit(cg, 0ULL, IC_BLOCK_SIZE) == 1);
    assert(ic_cache_read(cg, 0ULL, rd, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rd, d.volatile_mem, IC_BLOCK_SIZE) == 0);

    /* Shrink back to 16 & churn 32..63 + re-read block 0 to exercise eviction & ghost re-insertion under ASan/UBSan */
    assert(ic_cache_set_target_blocks(cg, 16u) == IC_OK);
    for (ic_u32 i = 32u; i < 64u; ++i) {
        assert(ic_cache_read(cg, (ic_u64)i << IC_BLOCK_SHIFT, rd, IC_BLOCK_SIZE) == IC_OK);
    }
    assert(ic_cache_read(cg, 0ULL, rd, IC_BLOCK_SIZE) == IC_OK);
    assert(memcmp(rd, d.volatile_mem, IC_BLOCK_SIZE) == 0);

    ic_cache_destroy(cg);
    ic_cow_close(cow, 1);
    adv_disk_destroy(&d);
    printf("[PASS] T-C29 cow_read_error_prefetch_preload_and_ghost_dedup (K-06: 0 stale V1 on CoW read fault, B1/B2 ghost dedup verified)\n");
}

/* T-C30 (K-14): ic_hotpack_load_ex with CONSUME | REQUIRE_FIN when hp_ext Page 0 / payload has dirty L1
 * or active L2 CoW sectors MUST observe latest bytes and consumed Page 0 MUST NEVER resurrect on flush/destage/replay! */
static void test_tc30_hotpack_load_dirty_l1_and_cow_no_resurrect(void) {
    const ic_u64 vol_size = 24ULL * 1024 * 1024;
    const ic_u64 hp_off   = 10ULL * 1024 * 1024;
    const ic_u64 hp_len   = 4ULL  * 1024 * 1024;
    const ic_u64 cow_off  = 16ULL * 1024 * 1024;
    const ic_u64 cow_len  = 4ULL  * 1024 * 1024;
    IC_COW_EXTENT hp_ext  = { hp_off, hp_len };
    IC_COW_EXTENT cow_ext = { cow_off, cow_len };

    ADV_DISK d = adv_disk_create(vol_size);
    IC_DISK_OPS ops = adv_ops(&d);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes         = vol_size;
    cfg.max_blocks           = 256u;
    cfg.target_blocks        = 256u;
    cfg.min_blocks           = 32u;
    cfg.defer_write_ms       = 60000u;
    cfg.boot_trace_window_ms = 150000u;

    /* Create and finalize a valid 20-block HotPack on platter */
    IC_CACHE *boot1 = ic_cache_create(&cfg, &ops);
    assert(boot1 != NULL);
    ic_u8 blk[IC_BLOCK_SIZE];
    for (ic_u32 i = 0u; i < 20u; ++i) {
        ic_u64 bidx = 10ULL + (ic_u64)i * 3ULL;
        assert(ic_cache_read(boot1, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(boot1, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
    }
    ic_u64 anchors[1] = { 0ULL };
    IC_HOTPACK_RESULT sres;
    assert(ic_hotpack_save(boot1, &ops, &hp_ext, 1u, anchors, 1u, &sres) == IC_OK);
    assert(sres.blocks_processed == 20u);
    assert(ic_hotpack_finalize(&ops, vol_size, &hp_ext, 1u, NULL, 0u) == IC_OK);
    ic_cache_destroy(boot1);

    /* Snapshot the valid finalized Page 0 and first payload page for Part B */
    ic_u8 saved_hdr[IC_HOTPACK_PAGE_SIZE];
    ic_u8 saved_payload[IC_HOTPACK_PAGE_SIZE];
    ic_u8 zero_page[IC_HOTPACK_PAGE_SIZE];
    memcpy(saved_hdr, d.stable_mem + hp_off, IC_HOTPACK_PAGE_SIZE);
    memcpy(saved_payload, d.stable_mem + hp_off + 2ULL * IC_HOTPACK_PAGE_SIZE, IC_HOTPACK_PAGE_SIZE);
    memset(zero_page, 0, IC_HOTPACK_PAGE_SIZE);

    /* Part A: Dirty L1 write zeroes hp_ext Page 0 while platter STILL holds old FINALIZED header ->
     * ic_hotpack_load_ex MUST flush dirty L1, observe the latest zeroed Page 0, and reject (0 blocks loaded)! */
    {
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        assert(ic_cache_write(c, hp_off, zero_page, IC_HOTPACK_PAGE_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
        /* Platter still has old finalized header before load */
        assert(memcmp(d.stable_mem + hp_off, saved_hdr, IC_HOTPACK_PAGE_SIZE) == 0);

        IC_HOTPACK_RESULT lres;
        assert(ic_hotpack_load_ex(c, &ops, &hp_ext, 1u,
                                  IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_ERR_CORRUPT);
        assert(lres.blocks_processed == 0u);
        assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);
        ic_cache_destroy(c);
    }

    /* Part B: Valid FINALIZED Page 0 lives ONLY in active L2 CoW + payload page in dirty L1 RAM ->
     * ic_hotpack_load_ex MUST flush L1+CoW, load all 20 blocks, consume/zero Page 0, and NEVER allow
     * subsequent flush/destage/power-loss CoW replay to resurrect the consumed Page 0! */
    {
        /* Wipe Page 0 and first payload page directly on platter so platter alone is invalid */
        memset(d.volatile_mem + hp_off, 0, IC_HOTPACK_PAGE_SIZE);
        memset(d.stable_mem   + hp_off, 0, IC_HOTPACK_PAGE_SIZE);
        memset(d.volatile_mem + hp_off + 2ULL * IC_HOTPACK_PAGE_SIZE, 0xFF, IC_HOTPACK_PAGE_SIZE);
        memset(d.stable_mem   + hp_off + 2ULL * IC_HOTPACK_PAGE_SIZE, 0xFF, IC_HOTPACK_PAGE_SIZE);

        IC_RESULT cerr = IC_OK;
        IC_COW_LOG *cow = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_FORMAT_FRESH, &cerr);
        assert(cow != NULL && cerr == IC_OK);

        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_cow_log(c, cow);

        /* Spill valid finalized Page 0 into active L2 CoW (platter Page 0 remains all zeros!) */
        assert(ic_cache_write(c, hp_off, saved_hdr, IC_HOTPACK_PAGE_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);
        assert(ic_cache_flush(c, 0, 0) == IC_OK);
        assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);

        /* Place valid first payload page in dirty L1 RAM (platter payload page remains 0xFF!) */
        assert(ic_cache_write(c, hp_off + 2ULL * IC_HOTPACK_PAGE_SIZE, saved_payload,
                              IC_HOTPACK_PAGE_SIZE, IC_WRITE_FLAG_NONE) == IC_OK);

        IC_HOTPACK_RESULT lres;
        assert(ic_hotpack_load_ex(c, &ops, &hp_ext, 1u,
                                  IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_OK);
        assert(lres.blocks_processed == 20u && lres.rejected_corrupt == 0u && lres.rejected_offline_modified == 0u);
        /* Consumed Page 0 MUST be zeroed on durable platter! */
        assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);

        /* Verify all 20 preloaded blocks hit RAM byte-for-byte with 0 disk reads */
        ic_u64 rd_before = d.read_ops;
        for (ic_u32 i = 0u; i < 20u; ++i) {
            ic_u64 bidx = 10ULL + (ic_u64)i * 3ULL;
            assert(ic_cache_is_full_hit(c, bidx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE) == 1);
            assert(ic_cache_read(c, bidx << IC_BLOCK_SHIFT, blk, IC_BLOCK_SIZE) == IC_OK);
            assert(memcmp(blk, d.stable_mem + (bidx << IC_BLOCK_SHIFT), IC_BLOCK_SIZE) == 0);
        }
        assert(d.read_ops == rd_before);

        /* Subsequent flush + CoW destage + simulated power-loss + RECOVER_ONLY MUST NOT resurrect Page 0! */
        assert(ic_cache_flush(c, 1, 1) == IC_OK);
        assert(ic_cow_destage(cow, 1, 0) == IC_OK);
        assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);

        ic_cache_set_cow_log(c, NULL);
        ic_cow_close(cow, 0);
        ic_cache_destroy(c);
        adv_power_loss(&d);

        IC_COW_LOG *rec = ic_cow_open(&ops, vol_size, &cow_ext, 1u, IC_COW_OPEN_RECOVER_ONLY, &cerr);
        assert(rec != NULL && cerr == IC_OK);
        assert(memcmp(d.stable_mem + hp_off, zero_page, IC_HOTPACK_PAGE_SIZE) == 0);
        ic_cow_close(rec, 1);

        /* Second load attempt MUST fail cleanly (single-use consumption preserved!) */
        IC_CACHE *boot_again = ic_cache_create(&cfg, &ops);
        assert(boot_again != NULL);
        assert(ic_hotpack_load_ex(boot_again, &ops, &hp_ext, 1u,
                                  IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &lres) == IC_ERR_CORRUPT);
        assert(lres.blocks_processed == 0u);
        ic_cache_destroy(boot_again);
    }

    adv_disk_destroy(&d);
    printf("[PASS] T-C30 hotpack_load_dirty_l1_and_cow_no_resurrect (K-14: latest dirty L1/CoW observed, consumed Page 0 never resurrected)\n");
}

int main(void) {
    printf("=== Anertia Zero-Inertia Storage Engine Verification Suite ===\n");
    test_auto_ram_budget();
    test_zero_rmw_partial_sector_bitmap();
    test_arc_scan_resistance();
    run_fuzz_suite(0);
    run_fuzz_suite(1);
    test_cow_crash_recovery();
    test_boot_trace_and_prefetch();
    test_hotpack_cold_boot_and_offline_guard();
    test_online_resize_invalidate_and_limits();
    test_adversarial_shadow_oracle_50k();
    test_pause_resume_and_phase0_cow_replay();

    printf("\n--- Exhaustive Adversarial Failure-Mode Suite (T-C01 .. T-C30) ---\n");
    test_tc01_strict_flush_no_cow_power_loss();
    test_tc02_flush_when_dirty_zero_commits_volatile_disk();
    test_tc03_flush_error_propagation_preserves_dirty();
    test_tc04_cow_commit_barrier_and_staged_power_loss();
    test_tc05_cow_waw_tombstone_all_5_bypass_paths();
    test_tc06_cow_recover_only_zero_writes_on_raw_data();
    test_tc07_dual_superblock_corruption_matrix();
    test_tc08_cow_torn_write_every_stage();
    test_tc09_cow_malicious_valid_crc_and_gt_2tb_lba();
    test_tc10_cow_sliding_tail_over_3x_ring_size();
    test_tc11_unaligned_read_l1_dirty_and_l2_cow();
    test_tc12_paging_write_oom_preserves_l1_and_dirty_mask();
    test_tc13_4kn_strict_alignment_every_io();
    test_tc14_u64_offset_len_wraparound_rejected();
    test_tc15_online_shrink_flushes_dirty_tail_and_extend();
    test_tc16_arc_low_memory_halving_shadow_stress();
    test_tc17_hotpack_atomic_tamper_extents_single_pass_crc();
    test_tc18_crc32c_s8_bit_exact_and_throughput();
    test_tc19_multi_hdd_conservative_ram_budget();
    test_tc20_cold_read_around_coalesce_and_async_helpers();
    test_tc21_batched_elevator_tombstones();
    test_tc22_populate_clean_skips_cow_and_dirty();
    test_tc23_zero_caller_buffer_readback_mmdummypage();
    test_tc24_batched_cow_destage_coalesce_and_rollback();
    test_tc25_partial_sector_hotpack_and_boot_priority();
    test_tc26_hotpack_consume_finalize_and_post_seal_exclusion();
    test_tc27_cow_gt248_tombstone_spill_no_v1_overwrite();
    test_tc28_hotpack_overlap_skip_256_boundary_and_guards();
    test_tc29_cow_read_error_prefetch_preload_and_ghost_dedup();
    test_tc30_hotpack_load_dirty_l1_and_cow_no_resurrect();

    run_hdd_benchmark();
    printf("\nALL ANERTIA CORE & ADVERSARIAL TESTS (T-C01..T-C30) PASSED!\n");
    return 0;
}
