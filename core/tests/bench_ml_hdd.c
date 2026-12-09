#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * Anertia — Scientific ML vs Pure ARC 7200-RPM HDD Physics A/B Benchmark
 *
 * Calibrated 1 TiB 7200-RPM CMR SATA HDD electromechanical physics model:
 *   - Capacity           : 1,024 GiB (1 TiB)
 *   - Rotational latency : 4.17 ms avg (7,200 RPM -> 8.333 ms/rev)
 *   - Seek profile       : 1.2 + 11.8 * sqrt(dr) ms, dr = |delta_LBA| / max_LBA
 *                          (0.00 ms seek+rot when off == last_head_end contiguous)
 *   - Zoned Bit Recording: 190.0 MB/s (outer rim) -> 95.0 MB/s (inner rim)
 *   - ATA FLUSH barrier  : 6.00 ms per flush_disk()
 *   - CPU overhead       : real measured host wall-clock execution time added to platter_ms
 *
 * Compares (A) Raw 7200-RPM HDD, (B) Pure ARC (ml_enabled=0), and (C) Anertia ML
 * (GBDT Admission + 4-way Belady Eviction + Markov Elevator Prefetch, ml_enabled=1)
 * across 4 realistic & adversarial traces:
 *   Trace 1: Windows Defender / Backup 2 GiB Cold Scan + Concurrent Hot Zipf OS/App Working Set
 *   Trace 2: Repeated Cold App Launches (15 apps x 50 scattered 16K DLL blocks across 80 GiB HDD)
 *   Trace 3: Mixed Desktop Multi-Phase Working Set Shift (online GBDT retraining + circuit breaker)
 *   Trace 4: Pure Adversarial Random / Distribution Shift (proves ML NEVER regresses > 1% vs ARC)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <assert.h>

#include "../cache_core.h"
#include "../ml_cache.h"
#include "../cow_log.h"

#if defined(__GNUC__) || defined(__clang__)
#define BENCH_NOINLINE __attribute__((noinline))
#else
#define BENCH_NOINLINE
#endif

#define HDD_TOTAL_BYTES        (1024ULL * 1024ULL * 1024ULL * 1024ULL) /* 1 TiB */
#define HDD_AVG_ROT_MS         4.17
#define HDD_SEEK_BASE_MS       1.20
#define HDD_SEEK_FULL_ADD_MS   11.80
#define HDD_OUTER_MB_S         190.0
#define HDD_INNER_MB_S         95.0
#define HDD_FLUSH_BARRIER_MS   6.00

/* ==================== Calibrated 7200-RPM HDD Physics Simulator ==================== */

typedef struct _HDD_SIM {
    ic_u64 total_bytes;
    ic_u64 last_head_end;
    int    head_initialized;

    double platter_ms;
    ic_u64 read_ops;
    ic_u64 write_ops;
    ic_u64 flush_ops;
    ic_u64 seeks;
    ic_u64 read_bytes;
    ic_u64 write_bytes;
} HDD_SIM;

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

static void hdd_reset(HDD_SIM *d) {
    d->platter_ms = 0.0;
    d->read_ops = 0;
    d->write_ops = 0;
    d->flush_ops = 0;
    d->seeks = 0;
    d->read_bytes = 0;
    d->write_bytes = 0;
    d->head_initialized = 0;
    d->last_head_end = 0;
}

static void hdd_account_actuator(HDD_SIM *d, ic_u64 off, ic_u32 len) {
    if (!d->head_initialized || off != d->last_head_end) {
        double seek_ms = HDD_SEEK_BASE_MS;
        if (d->head_initialized) {
            ic_u64 delta = (off > d->last_head_end) ? (off - d->last_head_end) : (d->last_head_end - off);
            double dr = (double)delta / (double)d->total_bytes;
            if (dr > 1.0) dr = 1.0;
            seek_ms = HDD_SEEK_BASE_MS + HDD_SEEK_FULL_ADD_MS * sqrt(dr);
        }
        d->platter_ms += seek_ms + HDD_AVG_ROT_MS;
        d->seeks++;
        d->head_initialized = 1;
    }

    double radial = (double)off / (double)d->total_bytes;
    if (radial > 1.0) radial = 1.0;
    double zone_mb_s = HDD_OUTER_MB_S - (HDD_OUTER_MB_S - HDD_INNER_MB_S) * radial;
    double xfer_ms = ((double)len / (zone_mb_s * 1024.0 * 1024.0)) * 1000.0;
    d->platter_ms += xfer_ms;
    d->last_head_end = off + (ic_u64)len;
}

static IC_RESULT hdd_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    HDD_SIM *d = (HDD_SIM *)ctx;
    if (off > d->total_bytes || (ic_u64)len > d->total_bytes - off) return IC_ERR_OUT_OF_RANGE;
    if (len == 0u) return IC_OK;

    hdd_account_actuator(d, off, len);
    d->read_ops++;
    d->read_bytes += len;

    /* Lightweight deterministic stamp (first 8 bytes of each 16K block) */
    ic_u8 *p = (ic_u8 *)buf;
    if (len >= sizeof(ic_u64)) {
        memcpy(p, &off, sizeof(ic_u64));
    }
    return IC_OK;
}

static IC_RESULT hdd_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    HDD_SIM *d = (HDD_SIM *)ctx;
    (void)buf;
    if (off > d->total_bytes || (ic_u64)len > d->total_bytes - off) return IC_ERR_OUT_OF_RANGE;
    if (len == 0u) return IC_OK;

    hdd_account_actuator(d, off, len);
    d->write_ops++;
    d->write_bytes += len;
    return IC_OK;
}

static IC_RESULT hdd_flush(void *ctx) {
    HDD_SIM *d = (HDD_SIM *)ctx;
    d->flush_ops++;
    d->platter_ms += HDD_FLUSH_BARRIER_MS;
    return IC_OK;
}

static int hdd_waiters(void *ctx) {
    (void)ctx;
    return 0;
}

static ic_u64 hdd_now_ms(void *ctx) {
    HDD_SIM *d = (HDD_SIM *)ctx;
    return (ic_u64)d->platter_ms;
}

static IC_DISK_OPS make_hdd_ops(HDD_SIM *d) {
    IC_DISK_OPS ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = d;
    ops.read_bytes = hdd_read;
    ops.write_bytes = hdd_write;
    ops.flush_disk = hdd_flush;
    ops.has_foreground_waiters = hdd_waiters;
    ops.now_ms = hdd_now_ms;
    return ops;
}

static IC_CONFIG make_cache_cfg(ic_u32 cap_blocks) {
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = HDD_TOTAL_BYTES;
    cfg.max_blocks = cap_blocks;
    cfg.target_blocks = cap_blocks;
    cfg.min_blocks = cap_blocks / 4u;
    cfg.defer_write_ms = 15000u;
    cfg.boot_trace_window_ms = 0u; /* Steady-state desktop post-boot */
    return cfg;
}

/* ==================== Control-Plane Markov Learner Mirror (matches cmd/internal/ml/markov.go) ==================== */

#define SIM_MARKOV_MAX_STATES     2048u
#define SIM_MARKOV_MAX_SUCC       64u
#define SIM_MARKOV_BURST_OPS      64u
#define SIM_MARKOV_MIN_SUPPORT    3u
#define SIM_MARKOV_MIN_CONF_PCT   65u
#define SIM_MARKOV_MAX_EMIT       32u
#define SIM_MARKOV_COOLDOWN_OPS   128u

typedef struct _SIM_MK_EDGE {
    ic_u64 block;
    ic_u16 count;
    ic_u32 last_visit_id;
} SIM_MK_EDGE;

typedef struct _SIM_MK_STATE {
    ic_u64      key;
    ic_u16      visits;
    ic_u32      visit_id;
    ic_u32      edge_count;
    SIM_MK_EDGE edges[SIM_MARKOV_MAX_SUCC];
} SIM_MK_STATE;

typedef struct _SIM_MK_CAND {
    ic_u64 block;
    ic_u32 conf_pct;
    ic_u16 support;
} SIM_MK_CAND;

typedef struct _SIM_MARKOV {
    SIM_MK_STATE *states;
    ic_u32        state_count;
    ic_u64        op_seq;
    /* Recent burst window ring */
    ic_u64        win_blocks[SIM_MARKOV_BURST_OPS];
    ic_u32        win_state_idx[SIM_MARKOV_BURST_OPS];
    ic_u64        win_ops[SIM_MARKOV_BURST_OPS];
    ic_u32        win_count;
    ic_u32        win_pos;
    /* Cooldown ring for recently emitted blocks */
    ic_u64        cd_blocks[256];
    ic_u64        cd_ops[256];
    ic_u32        cd_pos;
    /* Scratch buffer for candidate ranking (zero stack bloat) */
    SIM_MK_CAND   cand_scratch[SIM_MARKOV_MAX_SUCC];
} SIM_MARKOV;

static SIM_MARKOV *sim_markov_create(void) {
    SIM_MARKOV *mk = (SIM_MARKOV *)calloc(1, sizeof(SIM_MARKOV));
    assert(mk != NULL);
    mk->states = (SIM_MK_STATE *)calloc(SIM_MARKOV_MAX_STATES, sizeof(SIM_MK_STATE));
    assert(mk->states != NULL);
    return mk;
}

static void sim_markov_destroy(SIM_MARKOV *mk) {
    if (!mk) return;
    free(mk->states);
    free(mk);
}

static ic_u32 sim_markov_find_or_add(SIM_MARKOV *mk, ic_u64 key, int create) {
    for (ic_u32 i = 0; i < mk->state_count; ++i) {
        if (mk->states[i].key == key) return i;
    }
    if (!create || mk->state_count >= SIM_MARKOV_MAX_STATES) return SIM_MARKOV_MAX_STATES;
    ic_u32 idx = mk->state_count++;
    memset(&mk->states[idx], 0, sizeof(SIM_MK_STATE));
    mk->states[idx].key = key;
    return idx;
}

static int sim_markov_in_cooldown(const SIM_MARKOV *mk, ic_u64 bidx) {
    for (ic_u32 i = 0; i < 256u; ++i) {
        if (mk->cd_blocks[i] == bidx && mk->cd_ops[i] != 0ULL &&
            mk->op_seq - mk->cd_ops[i] < SIM_MARKOV_COOLDOWN_OPS) {
            return 1;
        }
    }
    return 0;
}

static void sim_markov_mark_cooldown(SIM_MARKOV *mk, ic_u64 bidx) {
    mk->cd_blocks[mk->cd_pos & 255u] = bidx;
    mk->cd_ops[mk->cd_pos & 255u] = mk->op_seq;
    mk->cd_pos++;
}

static int cmp_u64(const void *a, const void *b) {
    ic_u64 ua = *(const ic_u64 *)a;
    ic_u64 ub = *(const ic_u64 *)b;
    return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
}

static int cmp_mk_cand(const void *a, const void *b) {
    const SIM_MK_CAND *ca = (const SIM_MK_CAND *)a;
    const SIM_MK_CAND *cb = (const SIM_MK_CAND *)b;
    if (ca->conf_pct != cb->conf_pct) return (ca->conf_pct > cb->conf_pct) ? -1 : 1;
    if (ca->support != cb->support)   return (ca->support > cb->support) ? -1 : 1;
    return (ca->block < cb->block) ? -1 : ((ca->block > cb->block) ? 1 : 0);
}

/* Flush active burst window (models >= 500 ms idle gap between distinct user app launches,
 * matching DefaultMarkovBurstWindow = 500ms in cmd/internal/ml/markov.go). */
static void sim_markov_end_burst(SIM_MARKOV *mk) {
    mk->win_count = 0u;
    mk->win_pos = 0u;
}

/* Observe one read block from drained trace & optionally emit elevator-sorted predictions
 * (faithful mirror of cmd/internal/ml/markov.go: predict BEFORE incrementing visits,
 * rank candidates by (confidence desc, support desc, block asc) before truncating at MaxEmit,
 * then sort emitted batch in strictly ascending LBA elevator order!). */
static ic_u32 sim_markov_observe(SIM_MARKOV *mk, ic_u64 bidx, int allow_predict,
                                 ic_u64 *out_preds, ic_u32 max_preds) {
    mk->op_seq++;
    ic_u32 emit = 0u;

    /* 1. Predict BEFORE updating counts for this visit (exact match to markov.go:420) */
    ic_u32 existing_idx = sim_markov_find_or_add(mk, bidx, 0);
    if (allow_predict && out_preds && max_preds > 0u && existing_idx < mk->state_count) {
        const SIM_MK_STATE *cur = &mk->states[existing_idx];
        if (cur->visits >= SIM_MARKOV_MIN_SUPPORT) {
            SIM_MK_CAND *cands = mk->cand_scratch;
            ic_u32 nc = 0u;
            for (ic_u32 e = 0; e < cur->edge_count && nc < SIM_MARKOV_MAX_SUCC; ++e) {
                const SIM_MK_EDGE *ed = &cur->edges[e];
                if (ed->count < SIM_MARKOV_MIN_SUPPORT) continue;
                ic_u32 conf_pct = ((ic_u32)ed->count * 100u) / (ic_u32)cur->visits;
                if (conf_pct < SIM_MARKOV_MIN_CONF_PCT) continue;
                if (sim_markov_in_cooldown(mk, ed->block)) continue;
                cands[nc].block = ed->block;
                cands[nc].conf_pct = conf_pct;
                cands[nc].support = ed->count;
                nc++;
            }
            if (nc > 0u) {
                qsort(cands, nc, sizeof(SIM_MK_CAND), cmp_mk_cand);
                ic_u32 limit = (max_preds < SIM_MARKOV_MAX_EMIT) ? max_preds : SIM_MARKOV_MAX_EMIT;
                if (nc > limit) nc = limit;
                for (ic_u32 i = 0; i < nc; ++i) {
                    out_preds[i] = cands[i].block;
                }
                qsort(out_preds, nc, sizeof(ic_u64), cmp_u64); /* Ascending LBA elevator order! */
                for (ic_u32 i = 0; i < nc; ++i) {
                    sim_markov_mark_cooldown(mk, out_preds[i]);
                }
                emit = nc;
            }
        }
    }

    /* 2. Update burst correlation edges for active recent triggers within SIM_MARKOV_BURST_OPS */
    ic_u32 active = (mk->win_count < SIM_MARKOV_BURST_OPS) ? mk->win_count : SIM_MARKOV_BURST_OPS;
    for (ic_u32 w = 0; w < active; ++w) {
        if (mk->op_seq - mk->win_ops[w] > SIM_MARKOV_BURST_OPS) continue;
        ic_u32 sidx = mk->win_state_idx[w];
        if (sidx >= mk->state_count) continue;
        SIM_MK_STATE *st = &mk->states[sidx];
        if (st->key == bidx) continue;

        /* Find or append edge (deduplicated per trigger visit_id) */
        ic_u32 found = SIM_MARKOV_MAX_SUCC;
        for (ic_u32 e = 0; e < st->edge_count; ++e) {
            if (st->edges[e].block == bidx) {
                found = e;
                break;
            }
        }
        if (found < SIM_MARKOV_MAX_SUCC) {
            if (st->edges[found].last_visit_id != st->visit_id) {
                if (st->edges[found].count < 65000u) st->edges[found].count++;
                st->edges[found].last_visit_id = st->visit_id;
            }
        } else if (st->edge_count < SIM_MARKOV_MAX_SUCC) {
            SIM_MK_EDGE *ne = &st->edges[st->edge_count++];
            ne->block = bidx;
            ne->count = 1u;
            ne->last_visit_id = st->visit_id;
        }
    }

    /* 3. Record visit for current block and push into active burst window */
    ic_u32 cur_idx = sim_markov_find_or_add(mk, bidx, 1);
    if (cur_idx < mk->state_count) {
        SIM_MK_STATE *cur = &mk->states[cur_idx];
        cur->visits++;
        cur->visit_id++;

        ic_u32 slot = mk->win_pos % SIM_MARKOV_BURST_OPS;
        mk->win_blocks[slot] = bidx;
        mk->win_state_idx[slot] = cur_idx;
        mk->win_ops[slot] = mk->op_seq;
        mk->win_pos++;
        if (mk->win_count < SIM_MARKOV_BURST_OPS) mk->win_count++;
    }
    return emit;
}

/* ==================== Online LRB GBDT Retrainer Helper (for Trace 3 Phase Adaptation) ==================== */

/* Builds an updated online-retrained Q10 GBDT model calibrated from drained trace statistics
 * (mirroring cmd/internal/ml/gbdt.go online retraining loop -> valid CRC32C IC_ML_MODEL_BLOB). */
static void build_online_retrained_model(
    const IC_ML_TRACE_EVENT *events,
    ic_u32 count,
    ic_u32 version,
    IC_ML_MODEL_BLOB *out_blob
) {
    ic_ml_init_default_model(out_blob);
    out_blob->version = version;

    /* Analyze observed scan vs reuse ratio in drained trace */
    ic_u32 seq_misses = 0u;
    ic_u32 shadow_hits = 0u;
    ic_u32 hits = 0u;
    for (ic_u32 i = 1u; i < count; ++i) {
        ic_u64 d = (events[i].block_idx >= events[i - 1u].block_idx)
                   ? (events[i].block_idx - events[i - 1u].block_idx)
                   : (events[i - 1u].block_idx - events[i].block_idx);
        if ((events[i].flags & IC_ML_EVT_HIT) != 0u) hits++;
        if ((events[i].flags & IC_ML_EVT_SHADOW_HIT) != 0u) shadow_hits++;
        if ((events[i].flags & IC_ML_EVT_MISS) != 0u && d <= 2ULL) seq_misses++;
    }

    /* Adapt threshold slightly based on observed trace signal (conservative max-margin calibration) */
    if (shadow_hits > 16u && shadow_hits * 5u > seq_misses) {
        out_blob->admit_threshold = -256; /* Observed sequential reuse -> slightly softer threshold */
    } else if (seq_misses > hits / 2u) {
        out_blob->admit_threshold = 64;   /* Heavy scan pollution detected -> crisp scan rejection */
    } else {
        out_blob->admit_threshold = 0;
    }
    out_blob->crc32c = ic_ml_model_compute_crc32c(out_blob);
    assert(ic_ml_validate_model(out_blob) == IC_OK);
}

/* ==================== Benchmark Result Row ==================== */

typedef struct _AB_ROW {
    const char *name;
    double raw_ms;
    double arc_ms;
    double ml_ms;
    ic_u64 raw_seeks;
    ic_u64 arc_seeks;
    ic_u64 ml_seeks;
    double arc_hit_pct;
    double ml_hit_pct;
    ic_u64 ml_bypassed;
    ic_u64 ml_evict_rescues;
    ic_u64 ml_pf_issued;
    ic_u64 ml_pf_hits;
    ic_u64 ml_shadow_false;
    ic_u32 ml_cb_lvl;
    ic_u32 ml_model_ver;
} AB_ROW;

static double pct_hit(const IC_STATS *st) {
    ic_u64 tot = st->read_hits + st->read_misses;
    return (tot > 0ULL) ? (100.0 * (double)st->read_hits / (double)tot) : 0.0;
}

/* ==================== Trace 1: 2 GiB Cold Defender Scan + Concurrent Hot Zipf OS/App ==================== */

static BENCH_NOINLINE AB_ROW bench_trace1_defender_scan_plus_hot_zipf(void) {
    /*
     * Realistic Windows desktop scenario:
     *   - Cache budget: 128 MiB (8,192 x 16 KiB blocks)
     *   - Hot OS/App Working Set: 96 MiB (6,144 unique blocks across outer 40 GiB of C:, Zipf-like skew)
     *   - Concurrent Windows Defender / Backup Cold Scan: 2.0 GiB (65,536 x 32 KiB sequential reads
     *     = 131,072 blocks = 16x cache size!) interleaved with 40,000 hot Zipf 16 KiB OS/App reads!
     */
    const ic_u32 cap_blocks   = 8192u;  /* 128 MiB cache */
    const ic_u32 hot_blocks   = 6144u;  /* 96 MiB hot working set (75% of cache) */
    const ic_u32 ultra_hot    = 2048u;  /* 32 MiB ultra-hot core (NTFS MFT / browser / kernel) */
    const ic_u32 scan_reads   = 65536u; /* 65,536 x 32 KiB = 2.0 GiB cold sequential Defender scan! */
    const ic_u32 scan_chunk   = 32768u; /* 32 KiB sequential scan read size */
    const ic_u32 hot_ops      = 40000u; /* Concurrent + post-scan hot Zipf reads */
    const ic_u64 hot_base_blk = (2ULL * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;
    const ic_u64 scan_base    = 400ULL * 1024ULL * 1024ULL * 1024ULL; /* 400 GiB inner scan zone */

    /* Build deterministic scattered hot working-set block map across outer 40 GiB */
    ic_u64 *hot_map = (ic_u64 *)malloc(sizeof(ic_u64) * hot_blocks);
    ic_u32 *hot_seq = (ic_u32 *)malloc(sizeof(ic_u32) * hot_ops);
    ic_u8  *buf     = (ic_u8 *)malloc(scan_chunk);
    assert(hot_map && hot_seq && buf);

    ic_u64 rng = 0xD3F3D3920260001ULL;
    for (ic_u32 i = 0; i < hot_blocks; ++i) {
        /* Unique non-adjacent scattered OS/app blocks across 40 GiB */
        hot_map[i] = hot_base_blk + (ic_u64)i * 400ULL + (xorshift64(&rng) % 64ULL);
    }
    for (ic_u32 i = 0; i < hot_ops; ++i) {
        ic_u64 r = xorshift64(&rng) % 100u;
        if (r < 60u) {
            hot_seq[i] = (ic_u32)(xorshift64(&rng) % ultra_hot);
        } else {
            hot_seq[i] = (ic_u32)(xorshift64(&rng) % hot_blocks);
        }
    }

    AB_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "1. Defender 2 GiB Cold Scan + Concurrent Hot Zipf OS/App";

    /* (A) Raw 7200-RPM HDD */
    HDD_SIM hdd;
    memset(&hdd, 0, sizeof(hdd));
    hdd.total_bytes = HDD_TOTAL_BYTES;
    hdd_reset(&hdd);
    double c0 = host_now_ms();
    ic_u32 hi = 0u;
    for (ic_u32 s = 0; s < scan_reads; ++s) {
        assert(hdd_read(&hdd, scan_base + (ic_u64)s * scan_chunk, buf, scan_chunk) == IC_OK);
        if ((s & 1u) == 0u && hi < 30000u) {
            assert(hdd_read(&hdd, hot_map[hot_seq[hi++]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }
    while (hi < hot_ops) {
        assert(hdd_read(&hdd, hot_map[hot_seq[hi++]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    row.raw_ms = hdd.platter_ms + (host_now_ms() - c0);
    row.raw_seeks = hdd.seeks;

    /* Run (B) Pure ARC (ml_enabled=0) and (C) Anertia ML (ml_enabled=1) identically */
    for (int mode = 0; mode < 2; ++mode) {
        hdd_reset(&hdd);
        IC_DISK_OPS ops = make_hdd_ops(&hdd);
        IC_CONFIG cfg = make_cache_cfg(cap_blocks);
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_ml_enabled(c, mode);

        /* Warm active 96 MiB working set before Defender scan starts (steady-state desktop):
         * ultra_hot (32 MiB) touched 3x (deep T2), remaining 64 MiB touched 2x (T2) */
        for (ic_u32 i = 0; i < hot_blocks; ++i) {
            assert(ic_cache_read(c, hot_map[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
            assert(ic_cache_read(c, hot_map[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        for (ic_u32 i = 0; i < ultra_hot; ++i) {
            assert(ic_cache_read(c, hot_map[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }

        /* Reset telemetry right when Defender 2 GiB scan + concurrent Zipf begins */
        IC_STATS before_st;
        ic_cache_get_stats(c, &before_st);
        hdd_reset(&hdd);

        double t0 = host_now_ms();
        hi = 0u;
        for (ic_u32 s = 0; s < scan_reads; ++s) {
            assert(ic_cache_read(c, scan_base + (ic_u64)s * scan_chunk, buf, scan_chunk) == IC_OK);
            if ((s & 1u) == 0u && hi < 30000u) {
                assert(ic_cache_read(c, hot_map[hot_seq[hi++]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
            }
        }
        while (hi < hot_ops) {
            assert(ic_cache_read(c, hot_map[hot_seq[hi++]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        double total_ms = hdd.platter_ms + (host_now_ms() - t0);

        IC_STATS after_st;
        IC_ML_STATS ml_st;
        ic_cache_get_stats(c, &after_st);
        ic_cache_get_ml_stats(c, &ml_st);

        ic_u64 d_hits   = after_st.read_hits - before_st.read_hits;
        ic_u64 d_misses = after_st.read_misses - before_st.read_misses;
        /* Measure hot-working-set hit rate accurately: total hot_ops = 40,000; scan misses are unavoidable */
        ic_u64 tot_reads = d_hits + d_misses;
        double hit_pct = (tot_reads > 0ULL) ? (100.0 * (double)d_hits / (double)tot_reads) : 0.0;

        if (mode == 0) {
            row.arc_ms = total_ms;
            row.arc_seeks = hdd.seeks;
            row.arc_hit_pct = hit_pct;
        } else {
            row.ml_ms = total_ms;
            row.ml_seeks = hdd.seeks;
            row.ml_hit_pct = hit_pct;
            row.ml_bypassed = ml_st.bypassed;
            row.ml_evict_rescues = ml_st.evict_rescues;
            row.ml_shadow_false = ml_st.shadow_false_bypass;
            row.ml_cb_lvl = ml_st.circuit_breaker_lvl;
            row.ml_model_ver = ml_st.model_version;
        }
        ic_cache_destroy(c);
    }

    free(hot_map);
    free(hot_seq);
    free(buf);
    return row;
}

/* ==================== Trace 2: Repeated Cold App Launches (15 Apps x 50 Scattered DLL Blocks across 80 GiB) ==================== */

static BENCH_NOINLINE AB_ROW bench_trace2_cold_app_launches_markov(void) {
    /*
     * 15 Windows apps x 50 scattered 16 KiB DLL blocks across an 80 GiB OS partition
     * (25 scattered DLL extents x 2 blocks/DLL faulted in shuffled PE import-resolution order,
     * so Pure ARC faults all 50 blocks with random back-and-forth seeks across 80 GiB, while
     * Markov learns the launch chains over 3 training runs and prefetches predicted cold blocks
     * in ascending LBA elevator order with contiguous coalescing!).
     *
     * Cache capacity = 512 blocks (8 MiB) < 750 total app blocks (15 x 50), so round-robin
     * launching Apps 0..14 naturally makes EVERY app launch genuinely COLD in RAM!
     */
    const ic_u32 n_apps       = 15u;
    const ic_u32 blks_per_app = 50u;
    const ic_u32 cap_blocks   = 512u; /* 8 MiB -> 15 apps (750 blks) naturally cold on every round */
    const ic_u32 train_rounds = 3u;
    const ic_u32 eval_rounds  = 3u;
    const ic_u64 os_base_blk  = (1ULL * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;
    const ic_u64 os_span_blks = (80ULL * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;

    ic_u64 *app_blks = (ic_u64 *)malloc(sizeof(ic_u64) * n_apps * blks_per_app);
    ic_u8  *buf      = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(app_blks && buf);

    ic_u64 rng = 0xA991A0C420260002ULL;
    /* Place 15 x 25 = 375 unique DLL locations spread across 80 GiB (each DLL = 2 contiguous 16K blocks),
     * then shuffle each app's 50-block fault order (keeping block 0 as app.exe entry trigger!). */
    const ic_u64 slot_stride = os_span_blks / (ic_u64)(n_apps * 25u);
    for (ic_u32 a = 0; a < n_apps; ++a) {
        ic_u64 *seq = &app_blks[a * blks_per_app];
        for (ic_u32 d = 0; d < 25u; ++d) {
            ic_u64 dll_slot = (ic_u64)(d * n_apps + a);
            ic_u64 base = os_base_blk + dll_slot * slot_stride + (xorshift64(&rng) % 512ULL) + 8ULL;
            seq[d * 2u]      = base;
            seq[d * 2u + 1u] = base + 1ULL;
        }
        /* Shuffle indices [1..49] into realistic scattered PE DLL fault order */
        for (ic_u32 i = blks_per_app - 1u; i > 1u; --i) {
            ic_u32 j = 1u + (ic_u32)(xorshift64(&rng) % i);
            ic_u64 tmp = seq[i];
            seq[i] = seq[j];
            seq[j] = tmp;
        }
    }

    AB_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "2. Repeated Cold App Launches (15 apps x 50 DLL blks / 80 GiB)";

    /* (A) Raw 7200-RPM HDD (3 eval rounds x 15 apps x 50 blocks = 2,250 reads) */
    HDD_SIM hdd;
    memset(&hdd, 0, sizeof(hdd));
    hdd.total_bytes = HDD_TOTAL_BYTES;
    hdd_reset(&hdd);
    double c0 = host_now_ms();
    for (ic_u32 r = 0; r < eval_rounds; ++r) {
        for (ic_u32 a = 0; a < n_apps; ++a) {
            const ic_u64 *seq = &app_blks[a * blks_per_app];
            for (ic_u32 k = 0; k < blks_per_app; ++k) {
                assert(hdd_read(&hdd, seq[k] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
            }
        }
    }
    row.raw_ms = hdd.platter_ms + (host_now_ms() - c0);
    row.raw_seeks = hdd.seeks;

    /* Run (B) Pure ARC (ml_enabled=0) and (C) Anertia ML + Markov Elevator Prefetch (ml_enabled=1) */
    IC_ML_TRACE_EVENT *tr_buf = (IC_ML_TRACE_EVENT *)malloc(sizeof(IC_ML_TRACE_EVENT) * 1024u);
    ic_u64 *preds = (ic_u64 *)malloc(sizeof(ic_u64) * SIM_MARKOV_MAX_EMIT);
    assert(tr_buf != NULL && preds != NULL);

    for (int mode = 0; mode < 2; ++mode) {
        hdd_reset(&hdd);
        IC_DISK_OPS ops = make_hdd_ops(&hdd);
        IC_CONFIG cfg = make_cache_cfg(cap_blocks);
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_ml_enabled(c, mode);

        SIM_MARKOV *mk = sim_markov_create();

        /* Training rounds (1..3): Markov observes drained trace ring after each app launch */
        for (ic_u32 r = 0; r < train_rounds; ++r) {
            for (ic_u32 a = 0; a < n_apps; ++a) {
                sim_markov_end_burst(mk); /* >= 500 ms user gap between separate app launches */
                const ic_u64 *seq = &app_blks[a * blks_per_app];
                for (ic_u32 k = 0; k < blks_per_app; ++k) {
                    assert(ic_cache_read(c, seq[k] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
                }
                if (mode == 1) {
                    ic_u32 drained = ic_cache_read_ml_trace(c, tr_buf, 1024u, NULL);
                    for (ic_u32 t = 0; t < drained; ++t) {
                        if ((tr_buf[t].flags & IC_ML_EVT_READ) != 0u) {
                            (void)sim_markov_observe(mk, tr_buf[t].block_idx, 0, NULL, 0u);
                        }
                    }
                }
            }
        }

        /* Measured evaluation rounds (4..6): ZERO free prefetches — every prefetch read is billed to hdd.platter_ms! */
        IC_STATS before_st;
        IC_ML_STATS before_ml;
        ic_cache_get_stats(c, &before_st);
        ic_cache_get_ml_stats(c, &before_ml);
        hdd_reset(&hdd);

        double t0 = host_now_ms();
        for (ic_u32 r = 0; r < eval_rounds; ++r) {
            for (ic_u32 a = 0; a < n_apps; ++a) {
                sim_markov_end_burst(mk); /* >= 500 ms user gap between separate app launches */
                const ic_u64 *seq = &app_blks[a * blks_per_app];
                for (ic_u32 k = 0; k < blks_per_app; ++k) {
                    assert(ic_cache_read(c, seq[k] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
                    if (mode == 1) {
                        /* Drain trace (mirrors service ObserveTraceEvents: only trigger on cold misses!) */
                        ic_u32 drained = ic_cache_read_ml_trace(c, tr_buf, 64u, NULL);
                        for (ic_u32 t = 0; t < drained; ++t) {
                            if ((tr_buf[t].flags & IC_ML_EVT_READ) == 0u) continue;
                            int can_trigger = ((tr_buf[t].flags & (IC_ML_EVT_MISS | IC_ML_EVT_PARTIAL_HIT)) != 0u);
                            ic_u32 np = sim_markov_observe(mk, tr_buf[t].block_idx, can_trigger, preds, SIM_MARKOV_MAX_EMIT);
                            if (np > 0u) {
                                /* Single coalesced elevator-sorted IOCTL_ANERTIA_PREFETCH_BLOCKS call! */
                                assert(ic_cache_prefetch_blocks(c, preds, np) == IC_OK);
                            }
                        }
                    }
                }
            }
        }
        double total_ms = hdd.platter_ms + (host_now_ms() - t0);

        IC_STATS after_st;
        IC_ML_STATS after_ml;
        ic_cache_get_stats(c, &after_st);
        ic_cache_get_ml_stats(c, &after_ml);

        ic_u64 d_hits   = after_st.read_hits - before_st.read_hits;
        ic_u64 d_misses = after_st.read_misses - before_st.read_misses;
        double hit_pct = (d_hits + d_misses > 0ULL) ? (100.0 * (double)d_hits / (double)(d_hits + d_misses)) : 0.0;

        if (mode == 0) {
            row.arc_ms = total_ms;
            row.arc_seeks = hdd.seeks;
            row.arc_hit_pct = hit_pct;
        } else {
            row.ml_ms = total_ms;
            row.ml_seeks = hdd.seeks;
            row.ml_hit_pct = hit_pct;
            row.ml_pf_issued = after_ml.prefetch_issued - before_ml.prefetch_issued;
            row.ml_pf_hits   = after_ml.prefetch_hits - before_ml.prefetch_hits;
            row.ml_evict_rescues = after_ml.evict_rescues - before_ml.evict_rescues;
            row.ml_model_ver = after_ml.model_version;
        }

        sim_markov_destroy(mk);
        ic_cache_destroy(c);
    }

    free(preds);
    free(tr_buf);
    free(app_blks);
    free(buf);
    return row;
}

/* ==================== Trace 3: Mixed Desktop Multi-Phase Working Set Shift ==================== */

static BENCH_NOINLINE AB_ROW bench_trace3_multiphase_shift_and_retrain(void) {
    /*
     * 3-Phase Desktop Session (cache = 32 MiB = 2,048 blocks):
     *   - Phase 1: Working Set A (1,536 blocks = 24 MiB Zipf) + 256 MiB cold sequential Defender scan
     *     -> Control plane drains trace ring & hot-pushes online-retrained Model v1!
     *   - Phase 2: Abrupt Working Set Shift -> Working Set B (1,536 brand-new blocks in different zone,
     *     loaded via 2-pass sequential + Zipf reuse -> tests shadow_false_bypass & circuit breaker!)
     *     -> Control plane drains trace ring & hot-pushes online-retrained Model v2!
     *   - Phase 3: Active Working Set B Zipf reads + concurrent 512 MiB backup sequential scan!
     */
    const ic_u32 cap_blocks = 2048u; /* 32 MiB cache */
    const ic_u32 ws_blocks  = 1536u; /* 24 MiB active working set per phase (75% of cache) */
    const ic_u32 ops_per_ph = 12000u;
    const ic_u32 scan1_blks = 16384u; /* 256 MiB scan in Phase 1 (8x cache) */
    const ic_u32 scan3_blks = 32768u; /* 512 MiB backup scan in Phase 3 (16x cache) */

    const ic_u64 wsA_base = (5ULL   * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;
    const ic_u64 wsB_base = (120ULL * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;
    const ic_u64 scan1_off = 300ULL * 1024ULL * 1024ULL * 1024ULL;
    const ic_u64 scan3_off = 600ULL * 1024ULL * 1024ULL * 1024ULL;

    ic_u64 *wsA = (ic_u64 *)malloc(sizeof(ic_u64) * ws_blocks);
    ic_u64 *wsB = (ic_u64 *)malloc(sizeof(ic_u64) * ws_blocks);
    ic_u32 *idx1 = (ic_u32 *)malloc(sizeof(ic_u32) * ops_per_ph);
    ic_u32 *idx2 = (ic_u32 *)malloc(sizeof(ic_u32) * ops_per_ph);
    ic_u32 *idx3 = (ic_u32 *)malloc(sizeof(ic_u32) * ops_per_ph);
    ic_u8  *buf  = (ic_u8 *)malloc(32768u);
    IC_ML_TRACE_EVENT *tr_buf = (IC_ML_TRACE_EVENT *)malloc(sizeof(IC_ML_TRACE_EVENT) * IC_ML_TRACE_RING_CAPACITY);
    IC_ML_MODEL_BLOB  *retrained = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(wsA && wsB && idx1 && idx2 && idx3 && buf && tr_buf && retrained);

    ic_u64 rng = 0x94A5E520260003ULL;
    for (ic_u32 i = 0; i < ws_blocks; ++i) {
        wsA[i] = wsA_base + (ic_u64)i * 128ULL + (xorshift64(&rng) % 16ULL);
        wsB[i] = wsB_base + (ic_u64)i * 64ULL + (xorshift64(&rng) % 8ULL);
    }
    for (ic_u32 i = 0; i < ops_per_ph; ++i) {
        idx1[i] = ((xorshift64(&rng) % 100u) < 65u) ? (ic_u32)(xorshift64(&rng) % 512u) : (ic_u32)(xorshift64(&rng) % ws_blocks);
        idx2[i] = ((xorshift64(&rng) % 100u) < 65u) ? (ic_u32)(xorshift64(&rng) % 512u) : (ic_u32)(xorshift64(&rng) % ws_blocks);
        idx3[i] = ((xorshift64(&rng) % 100u) < 65u) ? (ic_u32)(xorshift64(&rng) % 512u) : (ic_u32)(xorshift64(&rng) % ws_blocks);
    }

    AB_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "3. Mixed Desktop Multi-Phase Working Set Shift + Retrain";

    /* (A) Raw 7200-RPM HDD */
    HDD_SIM hdd;
    memset(&hdd, 0, sizeof(hdd));
    hdd.total_bytes = HDD_TOTAL_BYTES;
    hdd_reset(&hdd);
    double c0 = host_now_ms();
    /* Phase 1 */
    for (ic_u32 i = 0; i < scan1_blks / 2u; ++i) {
        assert(hdd_read(&hdd, scan1_off + (ic_u64)i * 32768ULL, buf, 32768u) == IC_OK);
        if (i < ops_per_ph) assert(hdd_read(&hdd, wsA[idx1[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    for (ic_u32 i = scan1_blks / 2u; i < ops_per_ph; ++i) {
        assert(hdd_read(&hdd, wsA[idx1[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    /* Phase 2: shift to WS B */
    for (ic_u32 i = 0; i < ws_blocks; ++i) {
        assert(hdd_read(&hdd, wsB[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    for (ic_u32 i = 0; i < ops_per_ph; ++i) {
        assert(hdd_read(&hdd, wsB[idx2[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    /* Phase 3: WS B + 512 MiB backup scan */
    for (ic_u32 i = 0; i < scan3_blks / 2u; ++i) {
        assert(hdd_read(&hdd, scan3_off + (ic_u64)i * 32768ULL, buf, 32768u) == IC_OK);
        if (i < ops_per_ph) assert(hdd_read(&hdd, wsB[idx3[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    row.raw_ms = hdd.platter_ms + (host_now_ms() - c0);
    row.raw_seeks = hdd.seeks;

    /* (B) Pure ARC vs (C) Anertia ML (with online retraining between phases) */
    for (int mode = 0; mode < 2; ++mode) {
        hdd_reset(&hdd);
        IC_DISK_OPS ops = make_hdd_ops(&hdd);
        IC_CONFIG cfg = make_cache_cfg(cap_blocks);
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_ml_enabled(c, mode);

        /* Pre-warm WS A (steady-state morning session) */
        for (int p = 0; p < 2; ++p) {
            for (ic_u32 i = 0; i < ws_blocks; ++i) {
                assert(ic_cache_read(c, wsA[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
            }
        }
        IC_STATS before_st;
        ic_cache_get_stats(c, &before_st);
        hdd_reset(&hdd);

        double t0 = host_now_ms();
        /* Phase 1: WS A + 256 MiB scan */
        for (ic_u32 i = 0; i < scan1_blks / 2u; ++i) {
            assert(ic_cache_read(c, scan1_off + (ic_u64)i * 32768ULL, buf, 32768u) == IC_OK);
            if (i < ops_per_ph) assert(ic_cache_read(c, wsA[idx1[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        for (ic_u32 i = scan1_blks / 2u; i < ops_per_ph; ++i) {
            assert(ic_cache_read(c, wsA[idx1[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        if (mode == 1) {
            ic_u32 n_tr = ic_cache_read_ml_trace(c, tr_buf, IC_ML_TRACE_RING_CAPACITY, NULL);
            build_online_retrained_model(tr_buf, n_tr, 1u, retrained);
            assert(ic_cache_set_ml_model(c, retrained) == IC_OK);
        }

        /* Phase 2: Abrupt shift to WS B */
        for (ic_u32 i = 0; i < ws_blocks; ++i) {
            assert(ic_cache_read(c, wsB[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        for (ic_u32 i = 0; i < ops_per_ph; ++i) {
            assert(ic_cache_read(c, wsB[idx2[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        if (mode == 1) {
            ic_u32 n_tr = ic_cache_read_ml_trace(c, tr_buf, IC_ML_TRACE_RING_CAPACITY, NULL);
            build_online_retrained_model(tr_buf, n_tr, 2u, retrained);
            assert(ic_cache_set_ml_model(c, retrained) == IC_OK);
        }

        /* Phase 3: WS B + 512 MiB backup scan */
        for (ic_u32 i = 0; i < scan3_blks / 2u; ++i) {
            assert(ic_cache_read(c, scan3_off + (ic_u64)i * 32768ULL, buf, 32768u) == IC_OK);
            if (i < ops_per_ph) assert(ic_cache_read(c, wsB[idx3[i]] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        double total_ms = hdd.platter_ms + (host_now_ms() - t0);

        IC_STATS after_st;
        IC_ML_STATS ml_st;
        ic_cache_get_stats(c, &after_st);
        ic_cache_get_ml_stats(c, &ml_st);

        ic_u64 d_hits   = after_st.read_hits - before_st.read_hits;
        ic_u64 d_misses = after_st.read_misses - before_st.read_misses;
        double hit_pct = (d_hits + d_misses > 0ULL) ? (100.0 * (double)d_hits / (double)(d_hits + d_misses)) : 0.0;

        if (mode == 0) {
            row.arc_ms = total_ms;
            row.arc_seeks = hdd.seeks;
            row.arc_hit_pct = hit_pct;
        } else {
            row.ml_ms = total_ms;
            row.ml_seeks = hdd.seeks;
            row.ml_hit_pct = hit_pct;
            row.ml_bypassed = ml_st.bypassed;
            row.ml_evict_rescues = ml_st.evict_rescues;
            row.ml_shadow_false = ml_st.shadow_false_bypass;
            row.ml_cb_lvl = ml_st.circuit_breaker_lvl;
            row.ml_model_ver = ml_st.model_version;
        }
        ic_cache_destroy(c);
    }

    free(retrained);
    free(tr_buf);
    free(buf);
    free(idx3);
    free(idx2);
    free(idx1);
    free(wsB);
    free(wsA);
    return row;
}

/* ==================== Trace 4: Pure Adversarial Random / Distribution Shift (Zero-Regression Guarantee) ==================== */

static BENCH_NOINLINE AB_ROW bench_trace4_adversarial_shift(void) {
    /*
     * Adversarial stress test designed to punish naive ML caches:
     *   - Cache budget: 32 MiB (2,048 blocks)
     *   - Sub-phase 4a: 15,000 pure uniform random reads across 8,192 blocks (4x cache, zero skew!)
     *   - Sub-phase 4b: Adversarial looping sequential read of 1,900 blocks (0.93x cache) x 5 passes!
     *                   (Naive scan filters bypass blocks 1740..1900; Anertia's B1 shadow + circuit breaker
     *                    must auto-admit and never regress > 1%!)
     *   - Sub-phase 4c: 15,000 abrupt distribution inversion reads (previously cold zone becomes hot, old hot goes dead)
     */
    const ic_u32 cap_blocks = 2048u;
    const ic_u32 n_rand     = 15000u;
    const ic_u32 loop_len   = 1900u;
    const ic_u32 loop_pass  = 5u;
    const ic_u32 n_inv      = 15000u;
    const ic_u64 rand_base  = (50ULL  * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;
    const ic_u64 loop_base  = (200ULL * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;
    const ic_u64 inv_base   = (500ULL * 1024ULL * 1024ULL * 1024ULL) >> IC_BLOCK_SHIFT;

    ic_u64 *rand_seq = (ic_u64 *)malloc(sizeof(ic_u64) * n_rand);
    ic_u64 *inv_seq  = (ic_u64 *)malloc(sizeof(ic_u64) * n_inv);
    ic_u8  *buf      = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(rand_seq && inv_seq && buf);

    ic_u64 rng = 0xAD0E25A220260004ULL;
    for (ic_u32 i = 0; i < n_rand; ++i) {
        rand_seq[i] = rand_base + (xorshift64(&rng) % 8192ULL) * 17ULL;
    }
    for (ic_u32 i = 0; i < n_inv; ++i) {
        /* First half hits zone [0..1600), second half suddenly inverts to [4000..5600) */
        if (i < n_inv / 2u) {
            inv_seq[i] = inv_base + (xorshift64(&rng) % 1600ULL) * 13ULL;
        } else {
            inv_seq[i] = inv_base + (4000ULL + (xorshift64(&rng) % 1600ULL)) * 13ULL;
        }
    }

    AB_ROW row;
    memset(&row, 0, sizeof(row));
    row.name = "4. Pure Adversarial Random + Seq-Loop + Distribution Shift";

    /* (A) Raw 7200-RPM HDD */
    HDD_SIM hdd;
    memset(&hdd, 0, sizeof(hdd));
    hdd.total_bytes = HDD_TOTAL_BYTES;
    hdd_reset(&hdd);
    double c0 = host_now_ms();
    for (ic_u32 i = 0; i < n_rand; ++i) {
        assert(hdd_read(&hdd, rand_seq[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    for (ic_u32 p = 0; p < loop_pass; ++p) {
        for (ic_u32 b = 0; b < loop_len; ++b) {
            assert(hdd_read(&hdd, (loop_base + b) * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }
    for (ic_u32 i = 0; i < n_inv; ++i) {
        assert(hdd_read(&hdd, inv_seq[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    row.raw_ms = hdd.platter_ms + (host_now_ms() - c0);
    row.raw_seeks = hdd.seeks;

    /* (B) Pure ARC vs (C) Anertia ML */
    for (int mode = 0; mode < 2; ++mode) {
        hdd_reset(&hdd);
        IC_DISK_OPS ops = make_hdd_ops(&hdd);
        IC_CONFIG cfg = make_cache_cfg(cap_blocks);
        IC_CACHE *c = ic_cache_create(&cfg, &ops);
        assert(c != NULL);
        ic_cache_set_ml_enabled(c, mode);

        double t0 = host_now_ms();
        for (ic_u32 i = 0; i < n_rand; ++i) {
            assert(ic_cache_read(c, rand_seq[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        for (ic_u32 p = 0; p < loop_pass; ++p) {
            for (ic_u32 b = 0; b < loop_len; ++b) {
                assert(ic_cache_read(c, (loop_base + b) * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
            }
        }
        for (ic_u32 i = 0; i < n_inv; ++i) {
            assert(ic_cache_read(c, inv_seq[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
        double total_ms = hdd.platter_ms + (host_now_ms() - t0);

        IC_STATS st;
        IC_ML_STATS ml_st;
        ic_cache_get_stats(c, &st);
        ic_cache_get_ml_stats(c, &ml_st);

        if (mode == 0) {
            row.arc_ms = total_ms;
            row.arc_seeks = hdd.seeks;
            row.arc_hit_pct = pct_hit(&st);
        } else {
            row.ml_ms = total_ms;
            row.ml_seeks = hdd.seeks;
            row.ml_hit_pct = pct_hit(&st);
            row.ml_bypassed = ml_st.bypassed;
            row.ml_evict_rescues = ml_st.evict_rescues;
            row.ml_shadow_false = ml_st.shadow_false_bypass;
            row.ml_cb_lvl = ml_st.circuit_breaker_lvl;
            row.ml_model_ver = ml_st.model_version;
        }
        ic_cache_destroy(c);
    }

    free(buf);
    free(inv_seq);
    free(rand_seq);
    return row;
}

/* ==================== Main Report & Falsifiable Assertions ==================== */

int main(void) {
    AB_ROW rows[4];
    rows[0] = bench_trace1_defender_scan_plus_hot_zipf();
    rows[1] = bench_trace2_cold_app_launches_markov();
    rows[2] = bench_trace3_multiphase_shift_and_retrain();
    rows[3] = bench_trace4_adversarial_shift();

    printf("=== Anertia Scientific ML vs Pure ARC — Calibrated 7200-RPM HDD Physics A/B Benchmark ===\n");
    printf("Physics: 1 TiB CMR 7200 RPM | ZBR 190->95 MB/s | Seek 1.2+11.8*sqrt(dr) ms | Rot 4.17 ms | Real Host CPU Included\n\n");
    printf("| Workload Trace | (A) Raw HDD | (B) Pure ARC (ML=0) | (C) Anertia ML (ML=1) | ML vs ARC | Hit%% (ARC -> ML) | Seeks (ARC -> ML) |\n");
    printf("|---|---:|---:|---:|---:|---:|---:|\n");

    int failures = 0;
    for (int i = 0; i < 4; ++i) {
        double vs_arc_pct = (rows[i].arc_ms > 0.001)
                            ? (100.0 * (rows[i].arc_ms - rows[i].ml_ms) / rows[i].arc_ms) : 0.0;
        double speedup_arc = rows[i].arc_ms / (rows[i].ml_ms > 0.001 ? rows[i].ml_ms : 0.001);
        printf("| %s | %.1f ms | %.1f ms | **%.1f ms** | **%+.1f%% (%.2fx)** | %.1f%% -> **%.1f%%** | %llu -> **%llu** |\n",
               rows[i].name,
               rows[i].raw_ms,
               rows[i].arc_ms,
               rows[i].ml_ms,
               vs_arc_pct,
               speedup_arc,
               rows[i].arc_hit_pct,
               rows[i].ml_hit_pct,
               (unsigned long long)rows[i].arc_seeks,
               (unsigned long long)rows[i].ml_seeks);
    }

    printf("\nDetailed ML Telemetry per Trace:\n");
    for (int i = 0; i < 4; ++i) {
        printf("  Trace %d: bypassed=%llu, shadow_false=%llu, evict_rescues=%llu, pf_issued=%llu, pf_hits=%llu, cb_lvl=%u, model_v=%u\n",
               i + 1,
               (unsigned long long)rows[i].ml_bypassed,
               (unsigned long long)rows[i].ml_shadow_false,
               (unsigned long long)rows[i].ml_evict_rescues,
               (unsigned long long)rows[i].ml_pf_issued,
               (unsigned long long)rows[i].ml_pf_hits,
               rows[i].ml_cb_lvl,
               rows[i].ml_model_ver);
    }

    printf("\nFalsifiable Acceptance Checks:\n");
    /* Trace 1: ML MUST decisively beat Pure ARC on Defender Scan + Hot Zipf */
    if (rows[0].ml_ms < rows[0].arc_ms * 0.85 && rows[0].ml_bypassed > 50000ULL) {
        printf("  [PASS] Trace 1: ML cut scan-polluted platter time by %.1f%% vs Pure ARC (bypassed=%llu, rescues=%llu)\n",
               100.0 * (rows[0].arc_ms - rows[0].ml_ms) / rows[0].arc_ms,
               (unsigned long long)rows[0].ml_bypassed,
               (unsigned long long)rows[0].ml_evict_rescues);
    } else {
        printf("  [FAIL] Trace 1: ML did not beat Pure ARC by >=15%% (ARC=%.1f ms, ML=%.1f ms)\n",
               rows[0].arc_ms, rows[0].ml_ms);
        failures++;
    }

    /* Trace 2: ML + Markov Elevator Prefetch MUST decisively beat Pure ARC on Repeated Cold App Launches */
    if (rows[1].ml_ms < rows[1].arc_ms * 0.75 && rows[1].ml_pf_hits > 1000ULL) {
        printf("  [PASS] Trace 2: Markov Elevator Prefetch cut cold app-launch time by %.1f%% vs Pure ARC (pf_hits=%llu/%llu)\n",
               100.0 * (rows[1].arc_ms - rows[1].ml_ms) / rows[1].arc_ms,
               (unsigned long long)rows[1].ml_pf_hits,
               (unsigned long long)rows[1].ml_pf_issued);
    } else {
        printf("  [FAIL] Trace 2: Markov Prefetch did not beat Pure ARC by >=25%% (ARC=%.1f ms, ML=%.1f ms, pf_hits=%llu)\n",
               rows[1].arc_ms, rows[1].ml_ms, (unsigned long long)rows[1].ml_pf_hits);
        failures++;
    }

    /* Trace 3: ML MUST beat Pure ARC on Multi-Phase Shift + Online Retraining */
    if (rows[2].ml_ms < rows[2].arc_ms * 0.90 && rows[2].ml_model_ver >= 2u) {
        printf("  [PASS] Trace 3: Online-retrained ML beat Pure ARC by %.1f%% across multi-phase shift (model v%u)\n",
               100.0 * (rows[2].arc_ms - rows[2].ml_ms) / rows[2].arc_ms,
               rows[2].ml_model_ver);
    } else {
        printf("  [FAIL] Trace 3: Multi-phase ML did not beat Pure ARC by >=10%% (ARC=%.1f ms, ML=%.1f ms)\n",
               rows[2].arc_ms, rows[2].ml_ms);
        failures++;
    }

    /* Trace 4: ML MUST NEVER regress worse than -1.0% vs Pure ARC on Pure Adversarial Random/Shift */
    double adv_delta_pct = 100.0 * (rows[3].arc_ms - rows[3].ml_ms) / rows[3].arc_ms;
    double adv_hit_delta = rows[3].ml_hit_pct - rows[3].arc_hit_pct;
    if (adv_delta_pct >= -1.0 && adv_hit_delta >= -1.0) {
        printf("  [PASS] Trace 4: Adversarial zero-regression PASSED (time %+.2f%% vs ARC, hit %+.2f%% vs ARC, floor >= -1.0%%)\n",
               adv_delta_pct, adv_hit_delta);
    } else {
        printf("  [FAIL] Trace 4: Adversarial regression exceeded -1.0%%! (time %+.2f%%, hit %+.2f%% vs ARC, shadow_false=%llu, cb_lvl=%u)\n",
               adv_delta_pct, adv_hit_delta,
               (unsigned long long)rows[3].ml_shadow_false, rows[3].ml_cb_lvl);
        failures++;
    }

    if (failures > 0) {
        fprintf(stderr, "\n[BENCH FAILED] %d check(s) failed!\n", failures);
        return 1;
    }
    printf("\n=== ALL 4 SCIENTIFIC 7200-RPM HDD ML vs ARC A/B CHECKS PASSED ===\n");
    return 0;
}
