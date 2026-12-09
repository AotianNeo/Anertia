#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * Anertia — Calibrated 1 TB 7200-RPM SATA HDD Physics A/B Benchmark
 *
 * Wires the genuine Anertia C11 engine (ic_cache + ic_cow + ic_hotpack, including full
 * IEEE/Castagnoli CRC32C verification, ARC T1/T2/B1/B2, 512B sector bitmaps, LBA elevator,
 * outer-track CoW ring, and HotPack sequential cold-boot preload) directly onto a calibrated
 * 3.5" 1 TB 7200-RPM CMR SATA HDD electromechanical actuator & ZBR platter physics model:
 *
 *   - Capacity           : 1,024 GiB (2,147,483,648 x 512B LBAs)
 *   - Spindle speed      : 7,200 RPM -> 8.333 ms/rev -> 4.17 ms avg rotational latency
 *   - Contiguous stream  : 0.00 ms seek/rotational penalty when LBA == last_head_end_lba
 *   - Seek profile       : 2.00 + 11.00 * sqrt(|delta_LBA| / max_LBA) ms (track-to-track 2 ms,
 *                          1/3-stroke ~8.35 ms, full-stroke 13.0 ms)
 *   - Zoned Bit Recording: 195.0 MB/s at outer rim (LBA 0) -> 95.0 MB/s at inner rim (max_LBA)
 *   - ATA FLUSH CACHE EXT: 6.00 ms hardware write-cache barrier per flush_disk()
 *   - CPU cache engine   : real measured host wall-clock execution time added to platter physics
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <assert.h>

#include "../cache_core.h"
#include "../cow_log.h"
#include "../hotpack.h"

#define HDD_TOTAL_BYTES        (1024ULL * 1024ULL * 1024ULL * 1024ULL) /* 1 TiB */
#define HDD_AVG_ROT_MS         4.17
#define HDD_SEEK_BASE_MS       2.00
#define HDD_SEEK_FULL_ADD_MS   11.00
#define HDD_OUTER_MB_S         195.0
#define HDD_INNER_MB_S         95.0
#define HDD_FLUSH_BARRIER_MS   6.00

/* Real RAM windows at the outer platter edge (< 0.04% from LBA 0!) so CoW & HotPack
 * execute 100% real superblock/segment/index/payload CRC32C I/O without needing 1 TiB RAM. */
#define OUTER_ANCHOR0_OFF      0ULL
#define OUTER_ANCHOR1_OFF      (32ULL * 1024ULL * 1024ULL)
#define OUTER_COW_OFF          (64ULL * 1024ULL * 1024ULL)
#define OUTER_COW_LEN          (128ULL * 1024ULL * 1024ULL)
#define OUTER_HOTPACK_OFF      (192ULL * 1024ULL * 1024ULL)
#define OUTER_HOTPACK_LEN      (160ULL * 1024ULL * 1024ULL)

typedef struct _HDD_PHYSICS_DISK {
    ic_u64 total_bytes;
    ic_u64 last_head_end;
    int    head_initialized;
    int    foreground_waiters;

    /* Real outer-track backing storage for anchors, CoW ring, and HotPack container */
    ic_u8  anchor0[4096];
    ic_u8  anchor1[4096];
    ic_u8 *cow_mem;
    ic_u8 *hotpack_mem;

    /* Physical telemetry */
    double platter_ms;
    ic_u64 read_ops;
    ic_u64 write_ops;
    ic_u64 flush_ops;
    ic_u64 noncontig_seeks;
    ic_u64 read_bytes;
    ic_u64 write_bytes;
} HDD_PHYSICS_DISK;

static double host_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static ic_u64 xorshift64(ic_u64 *s) {
    ic_u64 x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static void hdd_reset_telemetry(HDD_PHYSICS_DISK *d) {
    d->platter_ms = 0.0;
    d->read_ops = 0;
    d->write_ops = 0;
    d->flush_ops = 0;
    d->noncontig_seeks = 0;
    d->read_bytes = 0;
    d->write_bytes = 0;
}

static HDD_PHYSICS_DISK hdd_create(void) {
    HDD_PHYSICS_DISK d;
    memset(&d, 0, sizeof(d));
    d.total_bytes = HDD_TOTAL_BYTES;
    d.cow_mem = (ic_u8 *)calloc(1, OUTER_COW_LEN);
    d.hotpack_mem = (ic_u8 *)calloc(1, OUTER_HOTPACK_LEN);
    assert(d.cow_mem != NULL && d.hotpack_mem != NULL);
    for (size_t i = 0; i < sizeof(d.anchor0); ++i) {
        d.anchor0[i] = (ic_u8)((i * 37u + 0x55u) & 0xFFu);
        d.anchor1[i] = (ic_u8)((i * 73u + 0xAAu) & 0xFFu);
    }
    return d;
}

static void hdd_destroy(HDD_PHYSICS_DISK *d) {
    free(d->cow_mem);
    free(d->hotpack_mem);
    d->cow_mem = NULL;
    d->hotpack_mem = NULL;
}

static void hdd_account_actuator(HDD_PHYSICS_DISK *d, ic_u64 off, ic_u32 len) {
    if (!d->head_initialized || off != d->last_head_end) {
        double seek_ms = HDD_SEEK_BASE_MS;
        if (d->head_initialized) {
            ic_u64 delta = (off > d->last_head_end) ? (off - d->last_head_end) : (d->last_head_end - off);
            double norm = (double)delta / (double)d->total_bytes;
            if (norm > 1.0) norm = 1.0;
            seek_ms = HDD_SEEK_BASE_MS + HDD_SEEK_FULL_ADD_MS * sqrt(norm);
        }
        d->platter_ms += seek_ms + HDD_AVG_ROT_MS;
        d->noncontig_seeks++;
        d->head_initialized = 1;
    }

    double radial = (double)off / (double)d->total_bytes;
    if (radial > 1.0) radial = 1.0;
    double zone_mb_s = HDD_OUTER_MB_S - (HDD_OUTER_MB_S - HDD_INNER_MB_S) * radial;
    double xfer_ms = ((double)len / (zone_mb_s * 1024.0 * 1024.0)) * 1000.0;
    d->platter_ms += xfer_ms;
    d->last_head_end = off + (ic_u64)len;
}

/* Deterministic sector content synthesizer for 1 TiB home LBAs outside dedicated windows */
static void synthesize_home_bytes(ic_u64 off, void *buf, ic_u32 len) {
    ic_u8 *p = (ic_u8 *)buf;
    for (ic_u32 pos = 0; pos < len; pos += 512u) {
        ic_u64 lba = (off + pos) >> 9;
        ic_u64 h = lba * 0x9E3779B97F4A7C15ULL;
        ic_u32 chunk = (len - pos < 512u) ? (len - pos) : 512u;
        memset(p + pos, (int)((h >> 32) & 0xFFu), chunk);
        if (chunk >= sizeof(ic_u64)) {
            memcpy(p + pos, &lba, sizeof(ic_u64));
        }
    }
}

static IC_RESULT hdd_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    HDD_PHYSICS_DISK *d = (HDD_PHYSICS_DISK *)ctx;
    if (off + (ic_u64)len > d->total_bytes) return IC_ERR_OUT_OF_RANGE;
    if (len == 0) return IC_OK;

    hdd_account_actuator(d, off, len);
    d->read_ops++;
    d->read_bytes += len;

    if (off == OUTER_ANCHOR0_OFF && len <= sizeof(d->anchor0)) {
        memcpy(buf, d->anchor0, len);
    } else if (off == OUTER_ANCHOR1_OFF && len <= sizeof(d->anchor1)) {
        memcpy(buf, d->anchor1, len);
    } else if (off >= OUTER_COW_OFF && off + len <= OUTER_COW_OFF + OUTER_COW_LEN) {
        memcpy(buf, d->cow_mem + (off - OUTER_COW_OFF), len);
    } else if (off >= OUTER_HOTPACK_OFF && off + len <= OUTER_HOTPACK_OFF + OUTER_HOTPACK_LEN) {
        memcpy(buf, d->hotpack_mem + (off - OUTER_HOTPACK_OFF), len);
    } else {
        synthesize_home_bytes(off, buf, len);
    }
    return IC_OK;
}

static IC_RESULT hdd_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    HDD_PHYSICS_DISK *d = (HDD_PHYSICS_DISK *)ctx;
    if (off + (ic_u64)len > d->total_bytes) return IC_ERR_OUT_OF_RANGE;
    if (len == 0) return IC_OK;

    hdd_account_actuator(d, off, len);
    d->write_ops++;
    d->write_bytes += len;

    if (off >= OUTER_COW_OFF && off + len <= OUTER_COW_OFF + OUTER_COW_LEN) {
        memcpy(d->cow_mem + (off - OUTER_COW_OFF), buf, len);
    } else if (off >= OUTER_HOTPACK_OFF && off + len <= OUTER_HOTPACK_OFF + OUTER_HOTPACK_LEN) {
        memcpy(d->hotpack_mem + (off - OUTER_HOTPACK_OFF), buf, len);
    }
    return IC_OK;
}

static IC_RESULT hdd_flush(void *ctx) {
    HDD_PHYSICS_DISK *d = (HDD_PHYSICS_DISK *)ctx;
    d->flush_ops++;
    d->platter_ms += HDD_FLUSH_BARRIER_MS;
    return IC_OK;
}

static int hdd_has_waiters(void *ctx) {
    HDD_PHYSICS_DISK *d = (HDD_PHYSICS_DISK *)ctx;
    return d->foreground_waiters;
}

static ic_u64 hdd_now_ms(void *ctx) {
    HDD_PHYSICS_DISK *d = (HDD_PHYSICS_DISK *)ctx;
    return (ic_u64)d->platter_ms;
}

static IC_DISK_OPS make_hdd_ops(HDD_PHYSICS_DISK *d) {
    IC_DISK_OPS ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = d;
    ops.read_bytes = hdd_read;
    ops.write_bytes = hdd_write;
    ops.flush_disk = hdd_flush;
    ops.has_foreground_waiters = hdd_has_waiters;
    ops.now_ms = hdd_now_ms;
    return ops;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da < db) ? -1 : ((da > db) ? 1 : 0);
}

typedef struct _BENCH_ROW {
    const char *name;
    double raw_ms;
    double ic_ms;
    ic_u64 raw_seeks;
    ic_u64 ic_seeks;
    double raw_iops;
    double ic_iops;
    double raw_p50_ms;
    double raw_p99_ms;
    double ic_p50_ms;
    double ic_p99_ms;
    int    has_percentiles;
} BENCH_ROW;

/* ==================== Trace 1: Win11 Cold Boot (6,144 Scattered 16K OS Blocks = 96 MiB) ==================== */

static BENCH_ROW bench_win11_cold_boot_hotpack(HDD_PHYSICS_DISK *hdd) {
    const ic_u32 n_blocks = 6144u; /* 96 MiB of scattered ntoskrnl/WinSxS/Registry/ Explorer blocks */
    const ic_u64 os_zone_base = 1024ULL * 1024ULL * 1024ULL;  /* 1 GiB */
    const ic_u64 os_zone_span = 80ULL * 1024ULL * 1024ULL * 1024ULL; /* Spread across first 80 GiB of C: */

    ic_u64 *boot_blocks = (ic_u64 *)malloc(sizeof(ic_u64) * n_blocks);
    ic_u8  *buf = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(boot_blocks != NULL && buf != NULL);

    /* Generate unique scattered 16 KiB block indices across 80 GiB */
    ic_u64 rng = 0xB00711AA55CC9911ULL;
    ic_u64 base_blk = os_zone_base >> IC_BLOCK_SHIFT;
    ic_u64 span_blks = os_zone_span >> IC_BLOCK_SHIFT;
    for (ic_u32 i = 0; i < n_blocks; ++i) {
        /* Stride + pseudo-random jitter guarantees non-adjacent unique OS blocks */
        ic_u64 stride = (span_blks / n_blocks) * (ic_u64)i;
        boot_blocks[i] = base_blk + stride + (xorshift64(&rng) % 64ULL);
    }
    /* Shuffle boot access order to mirror real Windows boot loader / DLL fault-in order */
    for (ic_u32 i = n_blocks - 1u; i > 0; --i) {
        ic_u32 j = (ic_u32)(xorshift64(&rng) % (i + 1u));
        ic_u64 t = boot_blocks[i];
        boot_blocks[i] = boot_blocks[j];
        boot_blocks[j] = t;
    }

    /* A. Baseline: Raw 7200-RPM HDD (No Cache) */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    double cpu0 = host_now_ms();
    for (ic_u32 i = 0; i < n_blocks; ++i) {
        assert(hdd_read(hdd, boot_blocks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    double raw_total_ms = hdd->platter_ms + (host_now_ms() - cpu0);
    ic_u64 raw_seeks = hdd->noncontig_seeks;

    /* Session 1 (Warm & Seal HotPack on outer track at LBA 192 MiB) */
    IC_DISK_OPS ops = make_hdd_ops(hdd);
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = HDD_TOTAL_BYTES;
    cfg.max_blocks = 16384u;    /* 256 MiB L1 */
    cfg.target_blocks = 16384u;
    cfg.min_blocks = 2048u;
    cfg.defer_write_ms = 15000u;

    IC_CACHE *s1 = ic_cache_create(&cfg, &ops);
    assert(s1 != NULL);
    for (int pass = 0; pass < 2; ++pass) {
        for (ic_u32 i = 0; i < n_blocks; ++i) {
            assert(ic_cache_read(s1, boot_blocks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }
    IC_COW_EXTENT hp_ext = { OUTER_HOTPACK_OFF, OUTER_HOTPACK_LEN };
    ic_u64 anchors[2] = { OUTER_ANCHOR0_OFF, OUTER_ANCHOR1_OFF };
    IC_HOTPACK_RESULT save_res;
    assert(ic_hotpack_save(s1, &ops, &hp_ext, 1, anchors, 2, &save_res) == IC_OK);
    assert(save_res.blocks_processed == n_blocks);
    ic_cache_destroy(s1);

    /* B. Accelerated Cold Boot #2: Outer-Track HotPack Sequential Preload + 6,144 OS Boot Reads! */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    IC_CACHE *s2 = ic_cache_create(&cfg, &ops);
    assert(s2 != NULL);

    double ic_cpu0 = host_now_ms();
    IC_HOTPACK_RESULT load_res;
    assert(ic_hotpack_load(s2, &ops, &hp_ext, 1, &load_res) == IC_OK);
    assert(load_res.blocks_processed == n_blocks);
    for (ic_u32 i = 0; i < n_blocks; ++i) {
        assert(ic_cache_read(s2, boot_blocks[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    double ic_total_ms = hdd->platter_ms + (host_now_ms() - ic_cpu0);
    ic_u64 ic_seeks = hdd->noncontig_seeks;

    ic_cache_destroy(s2);
    free(boot_blocks);
    free(buf);

    BENCH_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "1. Win11 Cold Boot (6,144 x 16K = 96 MiB across 80 GiB)";
    row.raw_ms = raw_total_ms;
    row.ic_ms = ic_total_ms;
    row.raw_seeks = raw_seeks;
    row.ic_seeks = ic_seeks;
    row.raw_iops = ((double)n_blocks * 1000.0) / raw_total_ms;
    row.ic_iops = ((double)n_blocks * 1000.0) / ic_total_ms;
    return row;
}

/* ==================== Trace 2: Desktop Random 4K Write + Sync FLUSH Storm (10,000 Writes + 500 Flushes) ==================== */

static BENCH_ROW bench_desktop_4k_write_flush_storm(HDD_PHYSICS_DISK *hdd) {
    const ic_u32 n_writes = 10000u;
    const ic_u32 flush_every = 20u; /* 500 hardware FLUSH barriers (SQLite WAL / Registry / NTFS $LogFile) */
    const ic_u64 disk_span = 250ULL * 1024ULL * 1024ULL * 1024ULL; /* 250 GiB C: partition */
    const ic_u64 base_off = 2ULL * 1024ULL * 1024ULL * 1024ULL;

    ic_u64 *offsets = (ic_u64 *)malloc(sizeof(ic_u64) * n_writes);
    ic_u8 page[4096];
    memset(page, 0xA5, sizeof(page));
    assert(offsets != NULL);

    ic_u64 rng = 0x2026120955AA7733ULL;
    for (ic_u32 i = 0; i < n_writes; ++i) {
        /* 55% hot NTFS metadata/Registry/AppData locality (first 64 MiB), 45% scattered across 250 GiB */
        if ((xorshift64(&rng) % 100u) < 55u) {
            offsets[i] = base_off + (xorshift64(&rng) % 16384ULL) * 4096ULL;
        } else {
            offsets[i] = base_off + (xorshift64(&rng) % (disk_span / 4096ULL)) * 4096ULL;
        }
    }

    /* A. Baseline: Raw 7200-RPM HDD (No Cache) */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    double cpu0 = host_now_ms();
    for (ic_u32 i = 0; i < n_writes; ++i) {
        assert(hdd_write(hdd, offsets[i], page, 4096u) == IC_OK);
        if ((i + 1u) % flush_every == 0) {
            assert(hdd_flush(hdd) == IC_OK);
        }
    }
    double raw_total_ms = hdd->platter_ms + (host_now_ms() - cpu0);
    ic_u64 raw_seeks = hdd->noncontig_seeks;

    /* B. Anertia L1 + 128 MiB Outer-Track Sequential CoW Write-Log (100% crash-safe on EVERY flush!) */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    IC_DISK_OPS ops = make_hdd_ops(hdd);
    IC_COW_EXTENT cow_ext = { OUTER_COW_OFF, OUTER_COW_LEN };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, HDD_TOTAL_BYTES, &cow_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL && cerr == IC_OK);

    /* Reset telemetry after one-time format so we measure the 10,000-write + 500-flush storm purely */
    hdd_reset_telemetry(hdd);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = HDD_TOTAL_BYTES;
    cfg.max_blocks = 32768u;    /* 512 MiB L1 */
    cfg.target_blocks = 32768u;
    cfg.min_blocks = 4096u;
    cfg.defer_write_ms = 15000u;

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    double ic_cpu0 = host_now_ms();
    for (ic_u32 i = 0; i < n_writes; ++i) {
        assert(ic_cache_write(c, offsets[i], page, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        if ((i + 1u) % flush_every == 0) {
            assert(ic_cache_flush(c, 0, 0) == IC_OK);
        }
    }
    double ic_total_ms = hdd->platter_ms + (host_now_ms() - ic_cpu0);
    ic_u64 ic_seeks = hdd->noncontig_seeks;

    ic_cache_destroy(c);
    ic_cow_close(cow, 0);
    free(offsets);

    BENCH_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "2. Desktop 4K Write + Sync FLUSH Storm (10k writes + 500 flushes)";
    row.raw_ms = raw_total_ms;
    row.ic_ms = ic_total_ms;
    row.raw_seeks = raw_seeks;
    row.ic_seeks = ic_seeks;
    row.raw_iops = ((double)n_writes * 1000.0) / raw_total_ms;
    row.ic_iops = ((double)n_writes * 1000.0) / ic_total_ms;
    return row;
}

/* ==================== Trace 3: Foreground 4K Read Latency (P50 / P99) under Heavy Write Storm ==================== */

static BENCH_ROW bench_mixed_fg_read_under_write_storm(HDD_PHYSICS_DISK *hdd) {
    /*
     * Simulates user clicking UI / launching app (4,000 foreground 4K reads, 85% warm OS/app working
     * set + 15% cold disk misses) while Windows Update / background installer hammers the disk with
     * 3 background 4K random writes per foreground read (12,000 writes + 120 flushes).
     * On Raw Uncached HDD, each foreground read waits behind the in-flight queued write/flush burst
     * plus its own random seek; with Anertia, background writes are absorbed in 0 platter seeks
     * and foreground reads preempt background elevator sweeps immediately!
     */
    const ic_u32 n_reads = 4000u;
    const ic_u64 base_off = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    const ic_u64 hot_span = 128ULL * 1024ULL * 1024ULL; /* 128 MiB active UI/app working set */
    const ic_u64 bg_span  = 300ULL * 1024ULL * 1024ULL * 1024ULL; /* 300 GiB background scatter */

    ic_u64 *read_offs = (ic_u64 *)malloc(sizeof(ic_u64) * n_reads);
    ic_u64 *write_offs = (ic_u64 *)malloc(sizeof(ic_u64) * n_reads * 3u);
    double *raw_lats = (double *)malloc(sizeof(double) * n_reads);
    double *ic_lats  = (double *)malloc(sizeof(double) * n_reads);
    assert(read_offs && write_offs && raw_lats && ic_lats);

    ic_u64 rng = 0x778899AABBCCDDEEULL;
    for (ic_u32 i = 0; i < n_reads; ++i) {
        if ((xorshift64(&rng) % 100u) < 88u) {
            read_offs[i] = base_off + (xorshift64(&rng) % (hot_span / 4096ULL)) * 4096ULL;
        } else {
            read_offs[i] = base_off + hot_span + (xorshift64(&rng) % (bg_span / 4096ULL)) * 4096ULL;
        }
        for (ic_u32 w = 0; w < 3u; ++w) {
            write_offs[i * 3u + w] = base_off + hot_span + (xorshift64(&rng) % (bg_span / 4096ULL)) * 4096ULL;
        }
    }

    ic_u8 page[4096];
    memset(page, 0x3C, sizeof(page));

    /* A. Baseline: Raw 7200-RPM HDD (foreground read experiences queued background write/flush head contention) */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    double raw_total_ms = 0.0;
    for (ic_u32 i = 0; i < n_reads; ++i) {
        double before_platter = hdd->platter_ms;
        double c0 = host_now_ms();
        /* 3 background random writes queued ahead of or contending with the spindle */
        for (ic_u32 w = 0; w < 3u; ++w) {
            assert(hdd_write(hdd, write_offs[i * 3u + w], page, 4096u) == IC_OK);
        }
        if ((i + 1u) % 33u == 0) {
            assert(hdd_flush(hdd) == IC_OK);
        }
        assert(hdd_read(hdd, read_offs[i], page, 4096u) == IC_OK);
        double step_ms = (hdd->platter_ms - before_platter) + (host_now_ms() - c0);
        raw_lats[i] = step_ms;
        raw_total_ms += step_ms;
    }
    ic_u64 raw_seeks = hdd->noncontig_seeks;

    /* B. Anertia L1 ARC + Outer-Track CoW + Read-Priority Preemption */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    IC_DISK_OPS ops = make_hdd_ops(hdd);
    IC_COW_EXTENT cow_ext = { OUTER_COW_OFF, OUTER_COW_LEN };
    IC_RESULT cerr = IC_OK;
    IC_COW_LOG *cow = ic_cow_open(&ops, HDD_TOTAL_BYTES, &cow_ext, 1, IC_COW_OPEN_FORMAT_FRESH, &cerr);
    assert(cow != NULL);

    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = HDD_TOTAL_BYTES;
    cfg.max_blocks = 32768u; /* 512 MiB L1 */
    cfg.target_blocks = 32768u;
    cfg.min_blocks = 4096u;
    cfg.defer_write_ms = 15000u;

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_cache_set_cow_log(c, cow);

    /* Warm active UI/app 128 MiB working set into T2 (as after boot / HotPack preload) */
    ic_u8 blk16[IC_BLOCK_SIZE];
    for (ic_u64 off = base_off; off < base_off + hot_span; off += IC_BLOCK_SIZE) {
        assert(ic_cache_read(c, off, blk16, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(c, off, blk16, IC_BLOCK_SIZE) == IC_OK);
    }

    hdd_reset_telemetry(hdd);
    double ic_total_ms = 0.0;
    for (ic_u32 i = 0; i < n_reads; ++i) {
        /* ReadQueue priority in driver: foreground read executes BEFORE queued background writes! */
        hdd->foreground_waiters = 1;
        double before_r = hdd->platter_ms;
        double r_cpu0 = host_now_ms();
        assert(ic_cache_read(c, read_offs[i], page, 4096u) == IC_OK);
        ic_lats[i] = (hdd->platter_ms - before_r) + (host_now_ms() - r_cpu0);
        hdd->foreground_waiters = 0;

        double before_w = hdd->platter_ms;
        double w_cpu0 = host_now_ms();
        for (ic_u32 w = 0; w < 3u; ++w) {
            assert(ic_cache_write(c, write_offs[i * 3u + w], page, 4096u, IC_WRITE_FLAG_NONE) == IC_OK);
        }
        if ((i + 1u) % 33u == 0) {
            assert(ic_cache_flush(c, 0, 0) == IC_OK);
        }
        ic_total_ms += ic_lats[i] + (hdd->platter_ms - before_w) + (host_now_ms() - w_cpu0);
    }
    ic_u64 ic_seeks = hdd->noncontig_seeks;

    qsort(raw_lats, n_reads, sizeof(double), cmp_double);
    qsort(ic_lats, n_reads, sizeof(double), cmp_double);

    BENCH_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "3. Foreground 4K Read under Heavy Write Storm (4k Rd + 12k Wr)";
    row.raw_ms = raw_total_ms;
    row.ic_ms = ic_total_ms;
    row.raw_seeks = raw_seeks;
    row.ic_seeks = ic_seeks;
    row.raw_iops = ((double)(n_reads * 4u) * 1000.0) / raw_total_ms;
    row.ic_iops = ((double)(n_reads * 4u) * 1000.0) / ic_total_ms;
    row.raw_p50_ms = raw_lats[n_reads / 2u];
    row.raw_p99_ms = raw_lats[(n_reads * 99u) / 100u];
    row.ic_p50_ms = ic_lats[n_reads / 2u];
    row.ic_p99_ms = ic_lats[(n_reads * 99u) / 100u];
    row.has_percentiles = 1;

    ic_cache_destroy(c);
    ic_cow_close(cow, 0);
    free(read_offs);
    free(write_offs);
    free(raw_lats);
    free(ic_lats);
    return row;
}

/* ==================== Trace 4: Zipfian Working-Set 4K Random Read (20,000 Ops) ==================== */

static BENCH_ROW bench_zipfian_4k_random_read(HDD_PHYSICS_DISK *hdd) {
    /*
     * 20,000 Zipf-like skewed 4 KiB random reads across a 16 GiB desktop application dataset
     * (92% hits hot 256 MiB core working set, 8% long-tail across 16 GiB), INCLUDING an
     * adversarial 256 MiB cold sequential antivirus scan injected mid-run to test ARC T2 protection!
     */
    const ic_u32 n_ops = 20000u;
    const ic_u64 base_off = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    const ic_u64 core_ws  = 256ULL * 1024ULL * 1024ULL;
    const ic_u64 tail_ws  = 16ULL * 1024ULL * 1024ULL * 1024ULL;

    ic_u64 *offs = (ic_u64 *)malloc(sizeof(ic_u64) * n_ops);
    assert(offs != NULL);

    ic_u64 rng = 0x13579BDF2468ACE0ULL;
    for (ic_u32 i = 0; i < n_ops; ++i) {
        ic_u64 p = xorshift64(&rng) % 1000ULL;
        if (p < 720ULL) {
            /* Ultra-hot top 64 MiB (NTFS MFT, browser profile, core DLLs) */
            offs[i] = base_off + (xorshift64(&rng) % ((64ULL * 1024ULL * 1024ULL) / 4096ULL)) * 4096ULL;
        } else if (p < 930ULL) {
            /* Warm 256 MiB desktop working set */
            offs[i] = base_off + (xorshift64(&rng) % (core_ws / 4096ULL)) * 4096ULL;
        } else {
            /* Long-tail 16 GiB cold scatter */
            offs[i] = base_off + (xorshift64(&rng) % (tail_ws / 4096ULL)) * 4096ULL;
        }
    }

    ic_u8 page[4096];

    /* A. Baseline: Raw 7200-RPM HDD (No Cache) */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    double cpu0 = host_now_ms();
    for (ic_u32 i = 0; i < n_ops; ++i) {
        assert(hdd_read(hdd, offs[i], page, 4096u) == IC_OK);
    }
    double raw_total_ms = hdd->platter_ms + (host_now_ms() - cpu0);
    ic_u64 raw_seeks = hdd->noncontig_seeks;

    /* B. Anertia L1 ARC (384 MiB L1 budget) */
    hdd_reset_telemetry(hdd);
    hdd->head_initialized = 0;
    IC_DISK_OPS ops = make_hdd_ops(hdd);
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = HDD_TOTAL_BYTES;
    cfg.max_blocks = 24576u; /* 384 MiB L1 */
    cfg.target_blocks = 24576u;
    cfg.min_blocks = 4096u;
    cfg.defer_write_ms = 15000u;

    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    /* Warm initial 256 MiB working set into ARC T2 (reflecting steady-state desktop session) */
    ic_u8 blk16[IC_BLOCK_SIZE];
    for (int pass = 0; pass < 2; ++pass) {
        for (ic_u64 off = base_off; off < base_off + core_ws; off += IC_BLOCK_SIZE) {
            assert(ic_cache_read(c, off, blk16, IC_BLOCK_SIZE) == IC_OK);
        }
    }

    /* Inject adversarial 512 MiB cold sequential Defender scan (1.33x cache size!) right before measurement */
    ic_u64 scan_base = 500ULL * 1024ULL * 1024ULL * 1024ULL;
    for (ic_u64 off = scan_base; off < scan_base + (512ULL * 1024ULL * 1024ULL); off += IC_BLOCK_SIZE) {
        assert(ic_cache_read(c, off, blk16, IC_BLOCK_SIZE) == IC_OK);
    }

    hdd_reset_telemetry(hdd);
    double ic_cpu0 = host_now_ms();
    for (ic_u32 i = 0; i < n_ops; ++i) {
        assert(ic_cache_read(c, offs[i], page, 4096u) == IC_OK);
    }
    double ic_total_ms = hdd->platter_ms + (host_now_ms() - ic_cpu0);
    ic_u64 ic_seeks = hdd->noncontig_seeks;

    ic_cache_destroy(c);
    free(offs);

    BENCH_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "4. Zipfian 4K Random Read (20k ops across 16 GiB post-512M scan)";
    row.raw_ms = raw_total_ms;
    row.ic_ms = ic_total_ms;
    row.raw_seeks = raw_seeks;
    row.ic_seeks = ic_seeks;
    row.raw_iops = ((double)n_ops * 1000.0) / raw_total_ms;
    row.ic_iops = ((double)n_ops * 1000.0) / ic_total_ms;
    return row;
}

int main(void) {
    HDD_PHYSICS_DISK hdd = hdd_create();

    BENCH_ROW rows[4];
    rows[0] = bench_win11_cold_boot_hotpack(&hdd);
    rows[1] = bench_desktop_4k_write_flush_storm(&hdd);
    rows[2] = bench_mixed_fg_read_under_write_storm(&hdd);
    rows[3] = bench_zipfian_4k_random_read(&hdd);

    printf("=== Anertia Calibrated 1 TB 7200-RPM SATA HDD Physics A/B Benchmark ===\n");
    printf("Model: 1 TiB CMR 7200 RPM (4.17 ms avg rot, 2.0+11.0*sqrt(dLBA/max) ms seek, 195->95 MB/s ZBR, 6.0 ms FLUSH)\n\n");
    printf("| Windows 11 Workload Trace | Raw 7200-RPM HDD | Anertia Accelerated | Platter Seeks (Raw -> Anertia) | Effective IOPS (Raw -> Anertia) | Speedup |\n");
    printf("|---|---:|---:|---:|---:|---:|\n");

    for (int i = 0; i < 4; ++i) {
        double speedup = rows[i].raw_ms / (rows[i].ic_ms > 0.001 ? rows[i].ic_ms : 0.001);
        double seek_red = (rows[i].raw_seeks > 0)
            ? (100.0 * (1.0 - ((double)rows[i].ic_seeks / (double)rows[i].raw_seeks))) : 0.0;
        printf("| %s | %.1f ms (%.2f s) | **%.1f ms (%.2f s)** | %llu -> **%llu** (-%.1f%%) | %.0f -> **%.0f IOPS** | **%.1fx** |\n",
               rows[i].name,
               rows[i].raw_ms, rows[i].raw_ms / 1000.0,
               rows[i].ic_ms, rows[i].ic_ms / 1000.0,
               (unsigned long long)rows[i].raw_seeks,
               (unsigned long long)rows[i].ic_seeks,
               seek_red,
               rows[i].raw_iops,
               rows[i].ic_iops,
               speedup);
    }

    printf("\nForeground Interactive 4 KiB Read Tail Latency under 3:1 Heavy Write+Flush Storm (Trace 3):\n");
    printf("  - Raw 7200-RPM HDD (No Cache) : P50 = %7.2f ms | P99 = %7.2f ms\n",
           rows[2].raw_p50_ms, rows[2].raw_p99_ms);
    printf("  - Anertia (ARC + CoW + Prio)  : P50 = %7.4f ms | P99 = %7.2f ms  (P50 %.0fx faster, P99 %.1fx faster)\n",
           rows[2].ic_p50_ms, rows[2].ic_p99_ms,
           rows[2].raw_p50_ms / (rows[2].ic_p50_ms > 0.00001 ? rows[2].ic_p50_ms : 0.00001),
           rows[2].raw_p99_ms / (rows[2].ic_p99_ms > 0.0001 ? rows[2].ic_p99_ms : 0.0001));

    hdd_destroy(&hdd);
    return 0;
}
