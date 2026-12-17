#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * Anertia ML Cache Engine — Unit, Adversarial, Parity, Latency & Zero-FP Audit Suite
 *
 * Compiled with:
 *   -std=c11 -Wall -Wextra -Wconversion -Werror -O2 -Wframe-larger-than=1024 -fsanitize=address,undefined
 *
 * Covers:
 *   T-ML01  ABI struct size/IOCTL guards & built-in default GBDT sanity
 *   T-ML02  Adversarial model CRC32C corruption rejection (every header & tree field)
 *   T-ML03  Adversarial out-of-bounds feature/tree/child/cycle/depth/leaf rejection
 *   T-ML04  Toggle OFF (ml_enabled=0) == exact pure ARC parity + ON/OFF/ON integrity
 *   T-ML05  64 KiB 4-bit saturating TinyLFU sketch & 64K periodic SWAR halving decay
 *   T-ML06  shadow_false_bypass circuit breaker escalation (0..5), pause & healing
 *   T-ML07  4096-entry lock-free trace ring wrap-around, drops & partial/full drain
 *   T-ML08  Prefetch hit accounting (exact count, non-double-counting, full-cache batch)
 *   T-ML09  4-way Relaxed Belady-MIN tail eviction rescue verification
 *   T-ML10  Latency microbenchmark asserting ic_ml_score() < 200 ns/op (6-tree & worst-case 16-tree)
 *   T-ML11  Disassembly audit verifying 0 FP/SSE/AVX/NEON instructions in compiled ml_cache.o/.obj
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <time.h>
#include <assert.h>

#include "../cache_core.h"
#include "../ml_cache.h"
#include "../cow_log.h"

#if defined(__GNUC__) || defined(__clang__)
#define ML_TEST_NOINLINE __attribute__((noinline))
#else
#define ML_TEST_NOINLINE
#endif

/* ==================== Compile-Time ABI Guards ==================== */

_Static_assert(sizeof(IC_ML_NODE) == 8, "IC_ML_NODE != 8");
_Static_assert(sizeof(IC_ML_TREE) == 256, "IC_ML_TREE != 256");
_Static_assert(sizeof(IC_ML_MODEL_BLOB) == 4128, "IC_ML_MODEL_BLOB != 4128");
_Static_assert(sizeof(IC_ML_SET_MODEL_REQUEST) == 4144, "IC_ML_SET_MODEL_REQUEST != 4144");
_Static_assert(sizeof(IC_ML_TRACE_EVENT) == 16, "IC_ML_TRACE_EVENT != 16");
_Static_assert(sizeof(IC_ML_TRACE_REQUEST) == 8, "IC_ML_TRACE_REQUEST != 8");
_Static_assert(sizeof(IC_ML_TRACE_RESPONSE) == 40, "IC_ML_TRACE_RESPONSE != 40");
_Static_assert(sizeof(IC_ML_STATS_REQUEST) == 8, "IC_ML_STATS_REQUEST != 8");
_Static_assert(sizeof(IC_ML_STATS) == 88, "IC_ML_STATS != 88");

/* ==================== Deterministic Mock Disk ==================== */

typedef struct _ML_MOCK_DISK {
    ic_u8 *mem;
    ic_u64 size;
    ic_u64 clock_ms;
    ic_u64 read_ops;
    ic_u64 write_ops;
    ic_u64 flush_ops;
    ic_u64 read_bytes;
    ic_u64 write_bytes;
} ML_MOCK_DISK;

static ic_u64 xorshift64(ic_u64 *s) {
    ic_u64 x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static IC_RESULT mock_read(void *ctx, ic_u64 off, void *buf, ic_u32 len) {
    ML_MOCK_DISK *d = (ML_MOCK_DISK *)ctx;
    if (off > d->size || (ic_u64)len > d->size - off) return IC_ERR_OUT_OF_RANGE;
    memcpy(buf, d->mem + off, len);
    d->read_ops++;
    d->read_bytes += len;
    return IC_OK;
}

static IC_RESULT mock_write(void *ctx, ic_u64 off, const void *buf, ic_u32 len) {
    ML_MOCK_DISK *d = (ML_MOCK_DISK *)ctx;
    if (off > d->size || (ic_u64)len > d->size - off) return IC_ERR_OUT_OF_RANGE;
    memcpy(d->mem + off, buf, len);
    d->write_ops++;
    d->write_bytes += len;
    return IC_OK;
}

static IC_RESULT mock_flush(void *ctx) {
    ML_MOCK_DISK *d = (ML_MOCK_DISK *)ctx;
    d->flush_ops++;
    return IC_OK;
}

static int mock_waiters(void *ctx) {
    (void)ctx;
    return 0;
}

static ic_u64 mock_now_ms(void *ctx) {
    ML_MOCK_DISK *d = (ML_MOCK_DISK *)ctx;
    return d->clock_ms;
}

static ML_MOCK_DISK *mock_disk_create(ic_u64 size_bytes) {
    ML_MOCK_DISK *d = (ML_MOCK_DISK *)calloc(1, sizeof(ML_MOCK_DISK));
    assert(d != NULL);
    d->size = size_bytes;
    d->mem = (ic_u8 *)malloc((size_t)size_bytes);
    assert(d->mem != NULL);
    for (ic_u64 i = 0; i < size_bytes; ++i) {
        d->mem[i] = (ic_u8)(((i * 131ULL) ^ (i >> 9) * 29ULL) & 0xFFULL);
    }
    return d;
}

static void mock_disk_destroy(ML_MOCK_DISK *d) {
    if (!d) return;
    free(d->mem);
    free(d);
}

static IC_DISK_OPS make_mock_ops(ML_MOCK_DISK *d) {
    IC_DISK_OPS ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = d;
    ops.read_bytes = mock_read;
    ops.write_bytes = mock_write;
    ops.flush_disk = mock_flush;
    ops.has_foreground_waiters = mock_waiters;
    ops.now_ms = mock_now_ms;
    return ops;
}

static IC_CONFIG make_test_cfg(ic_u64 vol_bytes, ic_u32 cap_blocks, ic_u32 boot_win_ms) {
    IC_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.volume_bytes = vol_bytes;
    cfg.max_blocks = cap_blocks;
    cfg.target_blocks = cap_blocks;
    cfg.min_blocks = (cap_blocks >= 16u) ? (cap_blocks / 4u) : cap_blocks;
    cfg.defer_write_ms = 5000u;
    cfg.boot_trace_window_ms = boot_win_ms;
    return cfg;
}

static double monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* ==================== T-ML01: ABI & Default Model Sanity ==================== */

static ML_TEST_NOINLINE void test_ml01_abi_and_default_model(void) {
    assert(IOCTL_ANERTIA_SET_ML_MODEL == 0x8055A02Cu);
    assert(IOCTL_ANERTIA_READ_ML_TRACE == 0x80556030u);
    assert(IOCTL_ANERTIA_GET_ML_STATS == 0x80556034u);
    assert(IC_VOL_FLAG_ML_ENABLED == (1u << 17));

    IC_ML_MODEL_BLOB *m = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(m != NULL);
    ic_ml_init_default_model(m);

    assert(m->magic == IC_ML_MODEL_MAGIC);
    assert(m->version == 0u);
    assert(m->evict_k == IC_ML_DEFAULT_EVICT_K);
    assert(m->tree_count == 6u);
    assert(m->crc32c == ic_ml_model_compute_crc32c(m));
    assert(ic_ml_validate_model(m) == IC_OK);

    /* Feature contract checks */
    assert(ic_ml_ilog2_u64(0) == 0u);
    assert(ic_ml_ilog2_u64(1) == 0u);
    assert(ic_ml_ilog2_u64(2) == 1u);
    assert(ic_ml_ilog2_u64(3) == 1u);
    assert(ic_ml_ilog2_u64(4) == 2u);
    assert(ic_ml_ilog2_u64(1ULL << 40) == 31u);
    assert(ic_ml_compute_zone_pct(0, 1000) == 0u);
    assert(ic_ml_compute_zone_pct(500, 1000) == 50u);
    assert(ic_ml_compute_zone_pct(1000, 1000) == 100u);
    assert(ic_ml_clamp_io_blocks(4096) == 1u);
    assert(ic_ml_clamp_io_blocks(65536) == 4u);
    assert(ic_ml_clamp_io_blocks(16u * 1024u * 1024u) == 256u);

    /* Scoring semantics: cold sequential scan @ 95% fill MUST score < 0 (BYPASS) */
    ic_i32 f_scan[IC_ML_NUM_FEATURES] = { 1, 0, 50, 1, 31, 0, 0, 95 };
    ic_i32 s_scan = ic_ml_score(m, f_scan);
    assert(s_scan < m->admit_threshold);

    /* Large 64K cold scan @ 90% fill MUST score strongly negative */
    ic_i32 f_bigscan[IC_ML_NUM_FEATURES] = { 4, 0, 60, 1, 31, 0, 0, 90 };
    ic_i32 s_bigscan = ic_ml_score(m, f_bigscan);
    assert(s_bigscan < s_scan);

    /* Hot frequent random block MUST score strongly positive */
    ic_i32 f_hot[IC_ML_NUM_FEATURES] = { 1, 0, 10, 12, 4, 10, 0, 95 };
    ic_i32 s_hot = ic_ml_score(m, f_hot);
    assert(s_hot > 1000);

    /* Cold block when cache fill < 85% MUST still admit */
    ic_i32 f_lowfill[IC_ML_NUM_FEATURES] = { 1, 0, 50, 1, 31, 0, 0, 50 };
    ic_i32 s_lowfill = ic_ml_score(m, f_lowfill);
    assert(s_lowfill >= m->admit_threshold);

    free(m);
    printf("[PASS] T-ML01: ABI sizes, IOCTL codes & default GBDT semantics (scan=%d, bigscan=%d, hot=%d, lowfill=%d)\n",
           s_scan, s_bigscan, s_hot, s_lowfill);
}

/* ==================== T-ML02: Adversarial Model CRC32C Corruption ==================== */

static ML_TEST_NOINLINE void test_ml02_crc32c_corruption_rejection(void) {
    IC_ML_MODEL_BLOB *good = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    IC_ML_MODEL_BLOB *bad  = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(good && bad);

    ic_ml_init_default_model(good);
    good->version = 7u;
    good->crc32c = ic_ml_model_compute_crc32c(good);
    assert(ic_ml_validate_model(good) == IC_OK);

    assert(ic_ml_validate_model(NULL) == IC_ERR_INVALID_ARG);

    /* Flip bits across magic, header, crc32c, tree 0, tree 5, and tail bytes */
    const size_t offsets[] = {
        0u, 3u, 4u, 8u, 11u, 12u, 16u, 20u, 24u, 28u,
        32u, 40u, 100u, 512u, 1500u, sizeof(IC_ML_MODEL_BLOB) - 1u
    };
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        memcpy(bad, good, sizeof(IC_ML_MODEL_BLOB));
        ic_u8 *raw = (ic_u8 *)bad;
        raw[offsets[i]] ^= 0x01u;
        IC_RESULT r = ic_ml_validate_model(bad);
        assert(r != IC_OK);
        if (offsets[i] >= 32u || offsets[i] == 4u || offsets[i] == 8u || offsets[i] == 11u || offsets[i] == 20u) {
            assert(r == IC_ERR_CORRUPT);
        }
    }

    /* End-to-end IC_CACHE upload must reject corrupt model & keep prior active model intact */
    ML_MOCK_DISK *disk = mock_disk_create(4ULL * 1024ULL * 1024ULL);
    IC_DISK_OPS ops = make_mock_ops(disk);
    IC_CONFIG cfg = make_test_cfg(disk->size, 64u, 0u);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    assert(ic_cache_set_ml_model(c, good) == IC_OK);
    IC_ML_STATS st;
    ic_cache_get_ml_stats(c, &st);
    assert(st.model_version == 7u && st.model_active == 1u);

    memcpy(bad, good, sizeof(IC_ML_MODEL_BLOB));
    bad->version = 99u; /* CRC NOT recomputed -> corrupt! */
    assert(ic_cache_set_ml_model(c, bad) == IC_ERR_CORRUPT);

    /* Prior version 7 must remain active untouched */
    ic_cache_get_ml_stats(c, &st);
    assert(st.model_version == 7u && st.model_active == 1u);

    ic_cache_destroy(c);
    mock_disk_destroy(disk);
    free(good);
    free(bad);
    printf("[PASS] T-ML02: Model CRC32C bit-flip corruption rejected across all 16 byte offsets (active model preserved)\n");
}

/* ==================== T-ML03: Adversarial Out-of-Bounds Feature / Tree Rejection ==================== */

static void seal_model(IC_ML_MODEL_BLOB *m) {
    m->crc32c = ic_ml_model_compute_crc32c(m);
}

static ML_TEST_NOINLINE void test_ml03_oob_feature_and_tree_rejection(void) {
    IC_ML_MODEL_BLOB *base = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    IC_ML_MODEL_BLOB *mut  = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(base && mut);
    ic_ml_init_default_model(base);

    /* 1. tree_count == 0 and > IC_ML_MAX_TREES */
    memcpy(mut, base, sizeof(*mut));
    mut->tree_count = 0u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    memcpy(mut, base, sizeof(*mut));
    mut->tree_count = IC_ML_MAX_TREES + 1u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 2. evict_k == 0 and > IC_ML_MAX_EVICT_K */
    memcpy(mut, base, sizeof(*mut));
    mut->evict_k = 0u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    memcpy(mut, base, sizeof(*mut));
    mut->evict_k = IC_ML_MAX_EVICT_K + 1u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 3. Unknown flags bit */
    memcpy(mut, base, sizeof(*mut));
    mut->flags = IC_ML_MODEL_FLAG_ALL | (1u << 12);
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 4. base_score out of Q10 safety bounds */
    memcpy(mut, base, sizeof(*mut));
    mut->base_score = 2000000;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    memcpy(mut, base, sizeof(*mut));
    mut->base_score = -2000000;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 5. node_count == 0 and > 31 */
    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].node_count = 0u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].node_count = IC_ML_MAX_NODES_PER_TREE + 1u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 6. Out-of-bounds feature_idx (8 and 254; valid are 0..7 and 0xFF) */
    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].nodes[0].feature_idx = IC_ML_NUM_FEATURES; /* 8 */
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    memcpy(mut, base, sizeof(*mut));
    mut->trees[2].nodes[2].feature_idx = 0xFEu;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 7. Cyclic child pointers: self-loop (left == self) & back-edge (right < self) */
    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].nodes[2].left_child = 2u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].nodes[4].right_child = 0u;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 8. Child index >= node_count */
    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].nodes[6].right_child = (ic_u8)mut->trees[0].node_count;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 9. Tree depth > IC_ML_MAX_TREE_DEPTH (depth 5 chain: 0->2->4->6->8->10) */
    memcpy(mut, base, sizeof(*mut));
    {
        IC_ML_TREE *tr = &mut->trees[0];
        memset(tr, 0, sizeof(*tr));
        tr->node_count = 11u;
        for (ic_u8 lvl = 0u; lvl < 5u; ++lvl) {
            ic_u8 p = (ic_u8)(lvl * 2u);
            tr->nodes[p].feature_idx = 0u;
            tr->nodes[p].threshold_or_leaf = 10;
            tr->nodes[p].left_child = (ic_u8)(p + 1u);
            tr->nodes[p].right_child = (ic_u8)(p + 2u);
            tr->nodes[p + 1u].feature_idx = IC_ML_NODE_LEAF;
            tr->nodes[p + 1u].threshold_or_leaf = 0;
        }
        tr->nodes[10].feature_idx = IC_ML_NODE_LEAF;
        tr->nodes[10].threshold_or_leaf = 100;
    }
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 10. Leaf score out of safe Q10 range */
    memcpy(mut, base, sizeof(*mut));
    mut->trees[0].nodes[1].threshold_or_leaf = 5000000;
    seal_model(mut);
    assert(ic_ml_validate_model(mut) == IC_ERR_INVALID_ARG);

    /* 11. Defensive runtime bounds check inside ic_ml_score() on unvalidated corrupt blob */
    memcpy(mut, base, sizeof(*mut));
    mut->tree_count = 999u;
    mut->trees[0].nodes[0].feature_idx = 200u;
    mut->trees[1].nodes[0].left_child = 250u;
    ic_i32 feats[IC_ML_NUM_FEATURES] = { 1, 0, 50, 1, 31, 0, 0, 95 };
    volatile ic_i32 safe_sc = ic_ml_score(mut, feats);
    (void)safe_sc;

    free(base);
    free(mut);
    printf("[PASS] T-ML03: All 10 structural/OOB/cycle/depth/leaf attacks rejected + runtime ic_ml_score defensive guard OK\n");
}

/* ==================== T-ML04: Toggle OFF == Exact Pure ARC Parity ==================== */

/* Independent clean-room textbook ARC reference model (Megiddo & Modha 2003, clean blocks) */
typedef struct _REF_ARC {
    ic_u32 cap;
    ic_u32 p;
    ic_u64 *t1; ic_u32 t1_n;
    ic_u64 *t2; ic_u32 t2_n;
    ic_u64 *b1; ic_u32 b1_n;
    ic_u64 *b2; ic_u32 b2_n;
    ic_u64 hits;
    ic_u64 misses;
} REF_ARC;

static int arr_find(const ic_u64 *a, ic_u32 n, ic_u64 k) {
    for (ic_u32 i = 0; i < n; ++i) {
        if (a[i] == k) return (int)i;
    }
    return -1;
}

static void arr_remove_at(ic_u64 *a, ic_u32 *n, ic_u32 idx) {
    for (ic_u32 i = idx; i + 1u < *n; ++i) a[i] = a[i + 1u];
    (*n)--;
}

static void arr_push_head(ic_u64 *a, ic_u32 *n, ic_u32 max_n, ic_u64 k) {
    if (*n >= max_n) (*n) = max_n - 1u;
    for (ic_u32 i = *n; i > 0u; --i) a[i] = a[i - 1u];
    a[0] = k;
    (*n)++;
}

static void ref_arc_init(REF_ARC *r, ic_u32 cap) {
    memset(r, 0, sizeof(*r));
    r->cap = cap;
    r->p = cap / 2u;
    r->t1 = (ic_u64 *)calloc(cap + 2u, sizeof(ic_u64));
    r->t2 = (ic_u64 *)calloc(cap + 2u, sizeof(ic_u64));
    r->b1 = (ic_u64 *)calloc(cap * 2u + 4u, sizeof(ic_u64));
    r->b2 = (ic_u64 *)calloc(cap * 2u + 4u, sizeof(ic_u64));
    assert(r->t1 && r->t2 && r->b1 && r->b2);
}

static void ref_arc_free(REF_ARC *r) {
    free(r->t1); free(r->t2); free(r->b1); free(r->b2);
}

static void ref_arc_ghost_add(REF_ARC *r, ic_u64 vic, int to_b2) {
    int i1 = arr_find(r->b1, r->b1_n, vic);
    if (i1 >= 0) arr_remove_at(r->b1, &r->b1_n, (ic_u32)i1);
    int i2 = arr_find(r->b2, r->b2_n, vic);
    if (i2 >= 0) arr_remove_at(r->b2, &r->b2_n, (ic_u32)i2);
    if (to_b2) arr_push_head(r->b2, &r->b2_n, r->cap, vic);
    else       arr_push_head(r->b1, &r->b1_n, r->cap, vic);
}

static void ref_arc_replace(REF_ARC *r, int in_b2) {
    int from_t1 = (r->t1_n > 0u) &&
                  ((r->t1_n > r->p) || (in_b2 && r->t1_n == r->p) || r->t2_n == 0u);
    if (from_t1) {
        ic_u64 vic = r->t1[r->t1_n - 1u];
        r->t1_n--;
        ref_arc_ghost_add(r, vic, 0);
    } else {
        ic_u64 vic = r->t2[r->t2_n - 1u];
        r->t2_n--;
        ref_arc_ghost_add(r, vic, 1);
    }
}

static void ref_arc_access(REF_ARC *r, ic_u64 bidx) {
    int idx;
    if ((idx = arr_find(r->t1, r->t1_n, bidx)) >= 0) {
        arr_remove_at(r->t1, &r->t1_n, (ic_u32)idx);
        arr_push_head(r->t2, &r->t2_n, r->cap, bidx);
        r->hits++;
        return;
    }
    if ((idx = arr_find(r->t2, r->t2_n, bidx)) >= 0) {
        if (idx != 0) {
            arr_remove_at(r->t2, &r->t2_n, (ic_u32)idx);
            arr_push_head(r->t2, &r->t2_n, r->cap, bidx);
        }
        r->hits++;
        return;
    }
    r->misses++;
    int b1_idx = arr_find(r->b1, r->b1_n, bidx);
    int b2_idx = arr_find(r->b2, r->b2_n, bidx);
    int in_b2 = 0;
    if (b1_idx >= 0) {
        ic_u32 delta = (r->b1_n >= r->b2_n || r->b1_n == 0u) ? 1u : (r->b2_n / r->b1_n);
        r->p = (r->p + delta > r->cap) ? r->cap : (r->p + delta);
        arr_remove_at(r->b1, &r->b1_n, (ic_u32)b1_idx);
    } else if (b2_idx >= 0) {
        ic_u32 delta = (r->b2_n >= r->b1_n || r->b2_n == 0u) ? 1u : (r->b1_n / r->b2_n);
        r->p = (delta >= r->p) ? 0u : (r->p - delta);
        arr_remove_at(r->b2, &r->b2_n, (ic_u32)b2_idx);
        in_b2 = 1;
    }
    if (r->t1_n + r->t2_n >= r->cap) {
        ref_arc_replace(r, in_b2);
    }
    if (b1_idx >= 0 || b2_idx >= 0) {
        arr_push_head(r->t2, &r->t2_n, r->cap, bidx);
    } else {
        arr_push_head(r->t1, &r->t1_n, r->cap, bidx);
    }
}

static ML_TEST_NOINLINE void test_ml04_toggle_off_pure_arc_parity(void) {
    const ic_u32 cap = 64u;
    const ic_u32 total_blks = 512u;
    const ic_u32 n_ops = 8000u;

    ML_MOCK_DISK *d_off  = mock_disk_create((ic_u64)total_blks * IC_BLOCK_SIZE);
    ML_MOCK_DISK *d_noop = mock_disk_create((ic_u64)total_blks * IC_BLOCK_SIZE);
    IC_DISK_OPS ops_off  = make_mock_ops(d_off);
    IC_DISK_OPS ops_noop = make_mock_ops(d_noop);

    IC_CONFIG cfg = make_test_cfg(d_off->size, cap, 0u);
    IC_CACHE *c_off  = ic_cache_create(&cfg, &ops_off);
    IC_CACHE *c_noop = ic_cache_create(&cfg, &ops_noop);
    assert(c_off && c_noop);

    /* Cache A: ml_enabled = 0 (Toggle OFF) */
    ic_cache_set_ml_enabled(c_off, 0);
    assert(ic_cache_get_ml_enabled(c_off) == 0);

    /* Cache B: ml_enabled = 1 but model has USE_ADMISSION=0 and USE_EVICTION=0 (strictly pure ARC) */
    IC_ML_MODEL_BLOB *noop_m = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(noop_m != NULL);
    ic_ml_init_default_model(noop_m);
    noop_m->version = 1u;
    noop_m->flags = 0u; /* neither admission nor eviction active */
    noop_m->evict_k = 1u;
    seal_model(noop_m);
    assert(ic_cache_set_ml_model(c_noop, noop_m) == IC_OK);

    REF_ARC ref;
    ref_arc_init(&ref, cap);

    ic_u8 *buf_a = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    ic_u8 *buf_b = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(buf_a && buf_b);

    ic_u64 rng = 0xCAFEBABE12345678ULL;
    ic_u64 scan_cursor = 200u;
    for (ic_u32 i = 0; i < n_ops; ++i) {
        ic_u64 bidx;
        ic_u64 r = xorshift64(&rng) % 100u;
        if (i >= 2000u && i < 3000u && (i % 2u) == 0u) {
            /* Mid-run cold sequential scan */
            bidx = scan_cursor++;
            if (scan_cursor >= total_blks) scan_cursor = 200u;
        } else if (r < 70u) {
            bidx = xorshift64(&rng) % 48u; /* Hot working set */
        } else {
            bidx = xorshift64(&rng) % total_blks; /* Random scatter */
        }

        assert(ic_cache_read(c_off,  bidx * IC_BLOCK_SIZE, buf_a, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(c_noop, bidx * IC_BLOCK_SIZE, buf_b, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf_a, buf_b, IC_BLOCK_SIZE) == 0);
        assert(memcmp(buf_a, d_off->mem + bidx * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);

        ref_arc_access(&ref, bidx);
    }

    IC_STATS st_off, st_noop;
    IC_ML_STATS ml_off;
    ic_cache_get_stats(c_off, &st_off);
    ic_cache_get_stats(c_noop, &st_noop);
    ic_cache_get_ml_stats(c_off, &ml_off);

    /* Exact bit-for-bit parity with both reference ARC and zero-intervention cache */
    assert(ml_off.ml_enabled == 0u);
    assert(ml_off.bypassed == 0u);
    assert(ml_off.evict_rescues == 0u);
    assert(ml_off.total_inferences == 0u);
    assert(ml_off.shadow_false_bypass == 0u);

    assert(st_off.read_hits   == st_noop.read_hits);
    assert(st_off.read_misses == st_noop.read_misses);
    assert(st_off.t1_blocks   == st_noop.t1_blocks);
    assert(st_off.t2_blocks   == st_noop.t2_blocks);
    assert(st_off.live_blocks == st_noop.live_blocks);
    assert(d_off->read_ops    == d_noop->read_ops);
    assert(d_off->read_bytes  == d_noop->read_bytes);

    assert(st_off.read_hits   == ref.hits);
    assert(st_off.read_misses == ref.misses);
    assert(st_off.t1_blocks   == ref.t1_n);
    assert(st_off.t2_blocks   == ref.t2_n);

    /* Runtime toggle ON -> OFF -> ON preserves byte-exact data integrity */
    ic_cache_set_ml_enabled(c_off, 1);
    assert(ic_cache_get_ml_enabled(c_off) == 1);
    for (ic_u32 i = 0; i < 200u; ++i) {
        ic_u64 bidx = 200u + (i % 150u);
        assert(ic_cache_read(c_off, bidx * IC_BLOCK_SIZE, buf_a, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf_a, d_off->mem + bidx * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }
    ic_cache_set_ml_enabled(c_off, 0);
    for (ic_u32 i = 0; i < 100u; ++i) {
        ic_u64 bidx = i % 48u;
        assert(ic_cache_read(c_off, bidx * IC_BLOCK_SIZE, buf_a, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf_a, d_off->mem + bidx * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }

    ref_arc_free(&ref);
    free(buf_a);
    free(buf_b);
    free(noop_m);
    ic_cache_destroy(c_off);
    ic_cache_destroy(c_noop);
    mock_disk_destroy(d_off);
    mock_disk_destroy(d_noop);
    printf("[PASS] T-ML04: Toggle OFF == exact pure ARC parity (hits=%llu/%u, misses=%llu, T1=%u, T2=%u matched clean-room ARC 100%%)\n",
           (unsigned long long)st_off.read_hits, n_ops,
           (unsigned long long)st_off.read_misses, st_off.t1_blocks, st_off.t2_blocks);
}

/* ==================== T-ML05: TinyLFU Sketch Saturation & Halving Decay ==================== */

static ML_TEST_NOINLINE void test_ml05_tinylfu_sketch_decay(void) {
    IC_ML_SKETCH *sk = (IC_ML_SKETCH *)calloc(1, sizeof(IC_ML_SKETCH));
    assert(sk != NULL);
    ic_ml_sketch_reset(sk);

    const ic_u64 blk_hot  = 100001ULL;
    const ic_u64 blk_med  = 200002ULL;
    const ic_u64 blk_cold = 300003ULL;
    const ic_u64 blk_zero = 400004ULL;

    assert(ic_ml_sketch_estimate(sk, blk_hot) == 0u);
    assert(ic_ml_sketch_estimate(sk, blk_zero) == 0u);

    /* Saturating 4-bit counter: 25 increments must saturate cleanly at 15 */
    for (ic_u32 i = 0; i < 25u; ++i) {
        ic_ml_sketch_increment(sk, blk_hot);
    }
    assert(ic_ml_sketch_estimate(sk, blk_hot) == 15u);

    for (ic_u32 i = 0; i < 6u; ++i) {
        ic_ml_sketch_increment(sk, blk_med);
    }
    assert(ic_ml_sketch_estimate(sk, blk_med) == 6u);

    ic_ml_sketch_increment(sk, blk_cold);
    assert(ic_ml_sketch_estimate(sk, blk_cold) == 1u);
    assert(ic_ml_sketch_estimate(sk, blk_zero) == 0u);

    /* Drive remaining accesses to hit IC_ML_SKETCH_HALVE_INTERVAL (65,536) using a single unrelated block
     * so there is ZERO hash collision noise on blk_hot/blk_med/blk_cold! */
    const ic_u64 filler = 999999999ULL;
    ic_u32 already = 25u + 6u + 1u;
    for (ic_u32 i = already; i < IC_ML_SKETCH_HALVE_INTERVAL; ++i) {
        ic_ml_sketch_increment(sk, filler);
    }
    assert(sk->halve_count == 1u);
    assert(sk->access_count == 0u);

    /* Exact nibble-halving verification: 15->7, 6->3, 1->0, 0->0 */
    assert(ic_ml_sketch_estimate(sk, blk_hot)  == 7u);
    assert(ic_ml_sketch_estimate(sk, blk_med)  == 3u);
    assert(ic_ml_sketch_estimate(sk, blk_cold) == 0u);
    assert(ic_ml_sketch_estimate(sk, blk_zero) == 0u);

    /* Second full halving cycle: 7->3, 3->1 */
    for (ic_u32 i = 0; i < IC_ML_SKETCH_HALVE_INTERVAL; ++i) {
        ic_ml_sketch_increment(sk, filler);
    }
    assert(sk->halve_count == 2u);
    assert(ic_ml_sketch_estimate(sk, blk_hot) == 3u);
    assert(ic_ml_sketch_estimate(sk, blk_med) == 1u);

    ic_ml_sketch_reset(sk);
    assert(sk->halve_count == 0u && sk->access_count == 0u);
    assert(ic_ml_sketch_estimate(sk, blk_hot) == 0u);

    free(sk);
    printf("[PASS] T-ML05: TinyLFU 4-bit saturation (25->15) & SWAR 64K periodic halving (15->7->3, 6->3->1, 1->0)\n");
}

/* ==================== T-ML06: shadow_false_bypass Circuit Breaker ==================== */

static ML_TEST_NOINLINE void test_ml06_shadow_false_bypass_circuit_breaker(void) {
    /* Part A: End-to-end IC_CACHE shadow bypass -> re-access -> auto-admit + circuit breaker trip */
    const ic_u32 cap = 64u;
    const ic_u32 total_blks = 1024u;
    ML_MOCK_DISK *disk = mock_disk_create((ic_u64)total_blks * IC_BLOCK_SIZE);
    IC_DISK_OPS ops = make_mock_ops(disk);
    IC_CONFIG cfg = make_test_cfg(disk->size, cap, 0u); /* boot_window=0 so scan filter active immediately */
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 *buf = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(buf != NULL);

    /* Fill cache to 100% with hot blocks [0..63] (2 passes -> T2) before engaging ML test */
    ic_cache_set_ml_enabled(c, 0);
    for (int pass = 0; pass < 2; ++pass) {
        for (ic_u32 b = 0; b < cap; ++b) {
            assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        }
    }
    ic_cache_set_ml_enabled(c, 1);

    /* Drain initial fill trace */
    IC_ML_TRACE_EVENT *ev = (IC_ML_TRACE_EVENT *)malloc(sizeof(IC_ML_TRACE_EVENT) * 1024u);
    assert(ev != NULL);
    (void)ic_cache_read_ml_trace(c, ev, 1024u, NULL);

    /* Stream 20 cold sequential blocks [300..319] -> MUST bypass (fill=100%, freq=0, seq delta=1) */
    for (ic_u32 b = 300u; b < 320u; ++b) {
        assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }

    IC_ML_STATS st1;
    ic_cache_get_ml_stats(c, &st1);
    assert(st1.bypassed >= 16u);
    assert(st1.shadow_false_bypass == 0u);

    /* Now IMMEDIATELY re-read those bypassed blocks [301..318] -> triggers shadow_false_bypass + auto-admit! */
    for (ic_u32 b = 301u; b < 319u; ++b) {
        assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }

    IC_ML_STATS st2;
    ic_cache_get_ml_stats(c, &st2);
    assert(st2.shadow_false_bypass >= 16u);
    assert(st2.circuit_breaker_lvl >= 1u);
    assert(st2.effective_admit_thr < 0);

    /* Verify trace recorded BOTH IC_ML_EVT_BYPASS and IC_ML_EVT_SHADOW_HIT */
    ic_u32 got = ic_cache_read_ml_trace(c, ev, 1024u, NULL);
    ic_u32 seen_bypass = 0u, seen_shadow_hit = 0u;
    for (ic_u32 i = 0; i < got; ++i) {
        if ((ev[i].flags & IC_ML_EVT_BYPASS) != 0u) seen_bypass++;
        if ((ev[i].flags & IC_ML_EVT_SHADOW_HIT) != 0u) seen_shadow_hit++;
    }
    assert(seen_bypass >= 16u);
    assert(seen_shadow_hit >= 16u);

    /* Re-read block 310 -> must now be a RAM hit (zero extra disk reads) because shadow hit auto-admitted it! */
    ic_u64 rd_before = disk->read_ops;
    assert(ic_cache_read(c, 310ULL * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    assert(disk->read_ops == rd_before);

    /* Part B: Unit test full escalation to level 5 (bypass pause), cooldown & clean-scan healing */
    IC_ML_STATE *ml = ic_ml_create();
    assert(ml != NULL);
    ic_i32 f_scan[IC_ML_NUM_FEATURES] = { 1, 0, 50, 1, 31, 0, 0, 95 };

    /* Trigger 5 rapid false-bypass bursts to escalate cb_level 0 -> 1 -> 2 -> 3 -> 4 -> 5 */
    for (ic_u32 lvl = 1u; lvl <= IC_ML_CB_MAX_LEVEL; ++lvl) {
        for (ic_u32 k = 0; k < IC_ML_CB_FAST_TRIP_COUNT; ++k) {
            ic_ml_record_shadow_false_bypass(ml);
        }
        IC_ML_STATS ms;
        ic_ml_get_stats(ml, &ms);
        assert(ms.circuit_breaker_lvl == lvl);
    }

    /* At level 5, even a pure cold sequential scan MUST be admitted (pure ARC fallback!) */
    IC_ML_STATS ms_lvl5;
    ic_ml_get_stats(ml, &ms_lvl5);
    assert(ms_lvl5.circuit_breaker_lvl == 5u);
    assert(ms_lvl5.effective_admit_thr == (-2147483647 - 1));
    assert(ic_ml_decide_admission(ml, f_scan, 0, 0, NULL) == 1);

    /* Advance cooldown (IC_ML_CB_PAUSE_COOLDOWN_OPS) -> drops from level 5 to level 4 */
    for (ic_u32 i = 0; i < IC_ML_CB_PAUSE_COOLDOWN_OPS; ++i) {
        (void)ic_ml_decide_admission(ml, f_scan, 0, 0, NULL);
    }
    ic_ml_get_stats(ml, &ms_lvl5);
    assert(ms_lvl5.circuit_breaker_lvl == 4u);

    /* Upload a model whose scan score (-10000) still bypasses at level 4 to verify healing down to 0 */
    IC_ML_MODEL_BLOB *heal_m = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(heal_m != NULL);
    ic_ml_init_default_model(heal_m);
    heal_m->version = 2u;
    heal_m->admit_threshold = 4500; /* at cb_level 1..4 thr=3988..404, scan=-1388 still bypasses */
    seal_model(heal_m);
    assert(ic_ml_set_model(ml, heal_m) == IC_OK);
    for (ic_u32 k = 0; k < IC_ML_CB_FAST_TRIP_COUNT * 2u; ++k) {
        ic_ml_record_shadow_false_bypass(ml);
    }
    ic_ml_get_stats(ml, &ms_lvl5);
    assert(ms_lvl5.circuit_breaker_lvl == 2u);

    /* Feed 2 clean evaluation windows (2 * 64 clean bypasses with 0 false bypasses) -> heals 2 -> 1 -> 0 */
    for (ic_u32 i = 0; i < IC_ML_CB_EVAL_WINDOW * 2u; ++i) {
        int adm = ic_ml_decide_admission(ml, f_scan, 0, 0, NULL);
        assert(adm == 0);
    }
    ic_ml_get_stats(ml, &ms_lvl5);
    assert(ms_lvl5.circuit_breaker_lvl == 0u);

    free(heal_m);
    ic_ml_destroy(ml);
    free(ev);
    free(buf);
    ic_cache_destroy(c);
    mock_disk_destroy(disk);
    printf("[PASS] T-ML06: shadow_false_bypass circuit breaker (bypass=%llu, false=%llu, lvl 0->5 pause->cooldown->heal 0)\n",
           (unsigned long long)st2.bypassed, (unsigned long long)st2.shadow_false_bypass);
}

/* ==================== T-ML07: Trace Ring Wrap-Around & Drain ==================== */

static ML_TEST_NOINLINE void test_ml07_pressure_windows(void) {
    const ic_u16 hit = IC_ML_EVT_READ | IC_ML_EVT_HIT;
    const ic_u16 miss = IC_ML_EVT_READ | IC_ML_EVT_MISS;
    IC_ML_STATE *ml = ic_ml_create();
    IC_ML_TRACE_EVENT *events = (IC_ML_TRACE_EVENT *)malloc(sizeof(*events) * IC_ML_TRACE_RING_CAPACITY);
    assert(ml && events);
    IC_ML_STATS st;
    ic_u64 seq = 0u;

    /* Keep enough contiguous I/O for complete GBDT labels, while retaining
     * exactly 1/16 of ordinary events between half and 3/4 occupancy. */
    for (ic_u32 i = 0; i < IC_ML_TRACE_SAMPLE_START + 2u * IC_ML_TRACE_SAMPLE_PERIOD; ++i)
        ic_ml_trace_push(ml, ++seq, 32u, hit, 1u, 0u, 0u);
    ic_u32 n = ic_ml_trace_drain(ml, events, IC_ML_TRACE_RING_CAPACITY);
    assert(n == IC_ML_TRACE_HIGH_WATER);
    assert(IC_ML_TRACE_SAMPLE_RUN > 64u + 256u);
    for (ic_u32 i = IC_ML_TRACE_SAMPLE_START; i < n; ++i) {
        ic_u32 j = i - IC_ML_TRACE_SAMPLE_START;
        assert(events[i].block_idx == IC_ML_TRACE_SAMPLE_START + 1u +
            j / IC_ML_TRACE_SAMPLE_RUN * IC_ML_TRACE_SAMPLE_PERIOD + j % IC_ML_TRACE_SAMPLE_RUN);
        assert(((events[i].flags & IC_ML_EVT_GAP_BEFORE) != 0) == (j == IC_ML_TRACE_SAMPLE_RUN));
    }

    /* A backlog of isolated demand reads starts exactly one bounded window.
     * Keep the whole run even across a partial drain. A later hit-only flood
     * must not earn another window, or the oldest demand data would be lost. */
    for (ic_u32 i = 0; i < IC_ML_TRACE_HIGH_WATER; ++i)
        ic_ml_trace_push(ml, ++seq, 32u, miss, ~0ULL, 0u, 0u);
    for (ic_u32 i = 0; i < IC_ML_TRACE_CONTEXT_EVERY; ++i) {
        ic_ml_trace_push(ml, ++seq, 32u, hit, 1u, 0u, 0u);
        ic_ml_trace_push(ml, 0u, 32u, IC_ML_EVT_EVICT, 0u, 0u, 0u);
        ic_ml_trace_push(ml, ++seq, 32u, miss, ~0ULL, 0u, 0u);
    }
    const ic_u64 first = seq;
    for (ic_u32 i = 0; i < 31u; ++i) {
        ic_ml_trace_push(ml, 0u, 32u, IC_ML_EVT_EVICT, 0u, 0u, 0u);
        ic_ml_trace_push(ml, ++seq, 32u, hit, 1u, 0u, 0u);
    }
    assert(ic_ml_trace_drain(ml, events, 129u) == 129u);
    for (ic_u32 i = 0; i < 100000u; ++i)
        ic_ml_trace_push(ml, ++seq, 32u, hit, 1u, 0u, 0u);
    ic_ml_get_stats(ml, &st);
    assert(st.trace_dropped == IC_ML_TRACE_HIGH_WATER + IC_ML_TRACE_CONTEXT_EVERY +
        IC_ML_TRACE_SAMPLE_RUN - 1u - 129u - IC_ML_TRACE_RING_CAPACITY);
    n = ic_ml_trace_drain(ml, events, IC_ML_TRACE_RING_CAPACITY);
    assert(n == IC_ML_TRACE_RING_CAPACITY);
    assert((events[n - IC_ML_TRACE_SAMPLE_RUN - 1u].flags & IC_ML_EVT_GAP_BEFORE) != 0u);
    for (ic_u32 i = 0; i < IC_ML_TRACE_SAMPLE_RUN; ++i) {
        IC_ML_TRACE_EVENT *ev = &events[n - IC_ML_TRACE_SAMPLE_RUN + i];
        assert(ev->block_idx == first + i);
        assert(((ev->flags & IC_ML_EVT_GAP_BEFORE) != 0) == (i == 0));
    }
    free(events);
    ic_ml_destroy(ml);
}

static ML_TEST_NOINLINE void test_ml07_trace_ring_wrap_and_drain(void) {
    IC_ML_STATE *ml = ic_ml_create();
    assert(ml != NULL);

    /* Push 5,000 events into 4096-entry ring -> 904 oldest dropped, surviving are 904..4999 */
    const ic_u32 total_push = 5000u;
    for (ic_u32 i = 0; i < total_push; ++i) {
        ic_ml_trace_push(ml, (ic_u64)i + 1000ULL, (i % 64u) + 1u,
                         (ic_u16)(IC_ML_EVT_READ | IC_ML_EVT_MISS),
                         (ic_u64)(i % 500u), i % 101u, (i * 3u) % 101u);
    }

    IC_ML_STATS st;
    ic_ml_get_stats(ml, &st);
    assert(st.trace_dropped == (ic_u64)(total_push - IC_ML_TRACE_RING_CAPACITY));

    IC_ML_TRACE_EVENT *out = (IC_ML_TRACE_EVENT *)malloc(sizeof(IC_ML_TRACE_EVENT) * IC_ML_TRACE_RING_CAPACITY);
    assert(out != NULL);

    /* Partial drain #1: 1000 entries -> 904..1903 */
    ic_u32 n1 = ic_ml_trace_drain(ml, out, 1000u);
    assert(n1 == 1000u);
    for (ic_u32 i = 0; i < n1; ++i) {
        ic_u32 orig = 904u + i;
        assert(out[i].block_idx == (ic_u64)orig + 1000ULL);
        assert(out[i].sectors == (ic_u16)((orig % 64u) + 1u));
        assert(out[i].flags == (ic_u16)(IC_ML_EVT_READ | IC_ML_EVT_MISS));
        assert(out[i].delta_ops_bucket == (ic_u16)(orig % 500u));
        assert(out[i].zone_pct == (ic_u8)(orig % 101u));
        assert(out[i].reserved == (ic_u8)((orig * 3u) % 101u));
    }

    /* Partial drain #2: remaining 3096 entries -> 1904..4999 */
    ic_u32 n2 = ic_ml_trace_drain(ml, out, IC_ML_TRACE_RING_CAPACITY);
    assert(n2 == 3096u);
    assert(out[0].block_idx == 1904ULL + 1000ULL);
    assert(out[n2 - 1u].block_idx == 4999ULL + 1000ULL);

    /* Empty drain returns 0 */
    assert(ic_ml_trace_drain(ml, out, 128u) == 0u);

    /* Multi-wrap interleaving: 20 rounds x push 1500 / drain 700, verifying monotonic FIFO order */
    ic_u64 seq = 0ULL;
    ic_u64 last_seen = 0ULL;
    int have_seen = 0;
    for (ic_u32 r = 0; r < 20u; ++r) {
        for (ic_u32 k = 0; k < 1500u; ++k) {
            ic_ml_trace_push(ml, ++seq, 32u, IC_ML_EVT_READ | IC_ML_EVT_HIT, (~0ULL), 20u, 80u);
        }
        ic_u32 got = ic_ml_trace_drain(ml, out, 700u);
        assert(got == 700u);
        for (ic_u32 i = 0; i < got; ++i) {
            if (have_seen) assert(out[i].block_idx > last_seen);
            if (have_seen) {
                int sampled_gap = (out[i].flags & IC_ML_EVT_GAP_BEFORE) != 0u;
                assert(sampled_gap == (out[i].block_idx != last_seen + 1ULL));
            }
            assert(out[i].delta_ops_bucket == 0xFFFFu);
            last_seen = out[i].block_idx;
            have_seen = 1;
        }
    }

    /* A hit-heavy burst must neither overwrite the oldest demand read nor
     * consume the reserve for upcoming cold reads. */
    (void)ic_ml_trace_drain(ml, out, IC_ML_TRACE_RING_CAPACITY);
    ic_ml_trace_push(ml, 1ULL, 8u, IC_ML_EVT_READ | IC_ML_EVT_MISS, ~0ULL, 0u, 0u);
    for (ic_u32 i = 0; i < 100000u; ++i) {
        ic_ml_trace_push(ml, 2ULL, 8u, IC_ML_EVT_READ | IC_ML_EVT_HIT, 2u, 0u, 0u);
    }
    ic_ml_trace_push(ml, 3ULL, 8u, IC_ML_EVT_READ | IC_ML_EVT_MISS, ~0ULL, 0u, 0u);
    ic_ml_trace_push(ml, 4ULL, 8u, IC_ML_EVT_READ | IC_ML_EVT_PARTIAL_HIT, 1u, 0u, 0u);
    ic_ml_trace_push(ml, 5ULL, 8u, IC_ML_EVT_READ | IC_ML_EVT_MISS | IC_ML_EVT_BYPASS, ~0ULL, 0u, 0u);
    ic_u32 burst = ic_ml_trace_drain(ml, out, IC_ML_TRACE_RING_CAPACITY);
    assert(burst == IC_ML_TRACE_HIGH_WATER + 2u);
    assert(out[0].block_idx == 1ULL);
    assert(out[burst - 2u].block_idx == 3ULL && (out[burst - 2u].flags & IC_ML_EVT_GAP_BEFORE));
    assert(out[burst - 1u].block_idx == 4ULL && !(out[burst - 1u].flags & IC_ML_EVT_GAP_BEFORE));
    ic_ml_get_stats(ml, &st);
    assert(st.trace_dropped == (ic_u64)(total_push - IC_ML_TRACE_RING_CAPACITY));
    /* Pending gaps survive a full drain and are consumed exactly once. */
    ic_ml_trace_push(ml, 6ULL, 8u, IC_ML_EVT_WRITE, 1u, 0u, 0u);
    assert(ic_ml_trace_drain(ml, out, 1u) == 1u);
    assert(out[0].flags == (IC_ML_EVT_WRITE | IC_ML_EVT_GAP_BEFORE));
    ic_ml_set_enabled(ml, 0);
    ic_ml_trace_push(ml, 7ULL, 8u, IC_ML_EVT_READ | IC_ML_EVT_MISS, ~0ULL, 0u, 0u);
    assert(ic_ml_trace_drain(ml, out, 1u) == 0u);

    /* End-to-end IC_CACHE trace drain metadata check */
    ML_MOCK_DISK *disk = mock_disk_create(4ULL * 1024ULL * 1024ULL);
    IC_DISK_OPS ops = make_mock_ops(disk);
    disk->clock_ms = 1234ULL;
    IC_CONFIG cfg = make_test_cfg(disk->size, 64u, 60000u);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);
    ic_u8 *buf = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(buf != NULL);

    for (ic_u32 i = 0; i < 20u; ++i) {
        assert(ic_cache_read(c, (ic_u64)i * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    IC_ML_TRACE_RESPONSE meta;
    memset(&meta, 0, sizeof(meta));
    ic_u32 drained = ic_cache_read_ml_trace(c, out, 100u, &meta);
    assert(drained == 20u);
    assert(meta.count == 20u);
    assert(meta.dropped_total == 0ULL);
    assert(meta.total_ops == 20ULL);
    assert(meta.timestamp_ms == 1234ULL);
    assert(meta.in_boot_window == 1u);
    assert((out[0].flags & IC_ML_EVT_BOOT_WINDOW) != 0u);

    free(buf);
    ic_cache_destroy(c);
    mock_disk_destroy(disk);
    free(out);
    ic_ml_destroy(ml);
    printf("[PASS] T-ML07: 4096-entry trace ring wrap-around, drops (904), 100K hot burst sampled, gap markers & IC_CACHE metadata OK\n");
}

/* ==================== T-ML08: Prefetch Hit Accounting ==================== */

static ML_TEST_NOINLINE void test_ml08_prefetch_hit_accounting(void) {
    const ic_u32 cap = 128u;
    const ic_u32 total_blks = 512u;
    ML_MOCK_DISK *disk = mock_disk_create((ic_u64)total_blks * IC_BLOCK_SIZE);
    IC_DISK_OPS ops = make_mock_ops(disk);
    IC_CONFIG cfg = make_test_cfg(disk->size, cap, 0u);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 *buf = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(buf != NULL);

    /* Prefetch 32 scattered + contiguous blocks (unsorted input -> elevator sorted internally) */
    ic_u64 pf_list[32];
    for (ic_u32 i = 0; i < 32u; ++i) {
        pf_list[i] = 400ULL - (ic_u64)i * 3ULL; /* reverse order! */
    }
    assert(ic_cache_prefetch_blocks(c, pf_list, 32u) == IC_OK);

    IC_ML_STATS st;
    ic_cache_get_ml_stats(c, &st);
    assert(st.prefetch_issued == 32u);
    assert(st.prefetch_hits == 0u);

    /* Read 20 of the 32 prefetched blocks -> MUST be 0 disk reads and prefetch_hits == 20 */
    ic_u64 disk_reads_before = disk->read_ops;
    for (ic_u32 i = 0; i < 20u; ++i) {
        assert(ic_cache_read(c, pf_list[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf, disk->mem + pf_list[i] * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }
    assert(disk->read_ops == disk_reads_before);

    ic_cache_get_ml_stats(c, &st);
    assert(st.prefetch_hits == 20u);

    /* Re-reading the SAME 20 blocks MUST NOT double-count prefetch_hits! */
    for (ic_u32 i = 0; i < 20u; ++i) {
        assert(ic_cache_read(c, pf_list[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    ic_cache_get_ml_stats(c, &st);
    assert(st.prefetch_hits == 20u);

    /* Fill cache to 100%, then issue a targeted Markov batch (<= 256 blocks) -> MUST still prefetch! */
    for (ic_u32 b = 0; b < cap; ++b) {
        assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    ic_u64 batch2[16];
    for (ic_u32 i = 0; i < 16u; ++i) batch2[i] = 450ULL + i * 2ULL;
    assert(ic_cache_prefetch_blocks(c, batch2, 16u) == IC_OK);
    ic_cache_get_ml_stats(c, &st);
    assert(st.prefetch_issued == 48u);

    disk_reads_before = disk->read_ops;
    for (ic_u32 i = 0; i < 16u; ++i) {
        assert(ic_cache_read(c, batch2[i] * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        assert(memcmp(buf, disk->mem + batch2[i] * IC_BLOCK_SIZE, IC_BLOCK_SIZE) == 0);
    }
    assert(disk->read_ops == disk_reads_before);
    ic_cache_get_ml_stats(c, &st);
    assert(st.prefetch_hits == 36u);

    free(buf);
    ic_cache_destroy(c);
    mock_disk_destroy(disk);
    printf("[PASS] T-ML08: Prefetch hit accounting (issued=%llu, hits=%llu, zero double-counting, full-cache Markov batch OK)\n",
           (unsigned long long)st.prefetch_issued, (unsigned long long)st.prefetch_hits);
}

/* ==================== T-ML09: 4-Way Belady-MIN Tail Eviction Rescue ==================== */

static ML_TEST_NOINLINE void test_ml09_eviction_rescue(void) {
    const ic_u32 cap = 32u;
    const ic_u32 total_blks = 256u;
    ML_MOCK_DISK *disk = mock_disk_create((ic_u64)total_blks * IC_BLOCK_SIZE);
    IC_DISK_OPS ops = make_mock_ops(disk);
    IC_CONFIG cfg = make_test_cfg(disk->size, cap, 0u);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 *buf = (ic_u8 *)malloc(IC_BLOCK_SIZE);
    assert(buf != NULL);

    /* Make block 10 ultra-hot (freq = 12 in TinyLFU), then push 31 colder blocks so block 10 sits at T2 LRU tail! */
    for (int rep = 0; rep < 12; ++rep) {
        assert(ic_cache_read(c, 10ULL * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    /* Promote 31 other blocks into T2 (only 2 touches each -> freq = 2 << 12) */
    for (ic_u32 b = 20u; b < 51u; ++b) {
        assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
        assert(ic_cache_read(c, (ic_u64)b * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }
    /* Now T2 has 32 blocks with ultra-hot block 10 right at LRU tail!
     * Insert random cold misses (admitted because random 1-block miss) to force T2 tail evictions. */
    for (ic_u32 k = 0; k < 3u; ++k) {
        ic_u64 cold = 100ULL + (ic_u64)k * 37ULL;
        assert(ic_cache_read(c, cold * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    }

    IC_ML_STATS st;
    ic_cache_get_ml_stats(c, &st);
    assert(st.evict_rescues >= 1u);

    /* Verify ultra-hot block 10 was RESCUED (still a RAM hit -> 0 disk read!) */
    ic_u64 rd_before = disk->read_ops;
    assert(ic_cache_read(c, 10ULL * IC_BLOCK_SIZE, buf, IC_BLOCK_SIZE) == IC_OK);
    assert(disk->read_ops == rd_before);

    free(buf);
    ic_cache_destroy(c);
    mock_disk_destroy(disk);
    printf("[PASS] T-ML09: 4-way Belady tail eviction rescue (evict_rescues=%llu, hot LRU-tail block 10 survived!)\n",
           (unsigned long long)st.evict_rescues);
}

/* ==================== T-ML10: ic_ml_score() Latency Microbenchmark (< 200 ns/op) ==================== */

static void build_worst_case_16tree_model(IC_ML_MODEL_BLOB *m) {
    memset(m, 0, sizeof(*m));
    m->magic = IC_ML_MODEL_MAGIC;
    m->version = 42u;
    m->flags = IC_ML_MODEL_FLAG_ALL;
    m->base_score = 0;
    m->admit_threshold = 0;
    m->evict_k = 4u;
    m->tree_count = IC_ML_MAX_TREES; /* Full 16 trees */

    /* Complete binary tree of depth 4: 15 internal nodes [0..14], 16 leaves [15..30] */
    for (ic_u32 t = 0u; t < IC_ML_MAX_TREES; ++t) {
        IC_ML_TREE *tr = &m->trees[t];
        tr->node_count = IC_ML_MAX_NODES_PER_TREE;
        for (ic_u32 i = 0u; i < 15u; ++i) {
            tr->nodes[i].feature_idx = (ic_u8)((i + t) % IC_ML_NUM_FEATURES);
            tr->nodes[i].threshold_or_leaf = (ic_i32)((i * 7u + t) % 50u);
            tr->nodes[i].left_child = (ic_u8)(2u * i + 1u);
            tr->nodes[i].right_child = (ic_u8)(2u * i + 2u);
        }
        for (ic_u32 i = 15u; i < 31u; ++i) {
            tr->nodes[i].feature_idx = IC_ML_NODE_LEAF;
            tr->nodes[i].threshold_or_leaf = (ic_i32)((int)(i - 23) * 16);
        }
    }
    seal_model(m);
    assert(ic_ml_validate_model(m) == IC_OK);
}

static ML_TEST_NOINLINE void test_ml10_latency_microbenchmark(void) {
    IC_ML_MODEL_BLOB *m_def = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    IC_ML_MODEL_BLOB *m_max = (IC_ML_MODEL_BLOB *)calloc(1, sizeof(IC_ML_MODEL_BLOB));
    assert(m_def && m_max);
    ic_ml_init_default_model(m_def);
    build_worst_case_16tree_model(m_max);

    /* 64 varied feature vectors (heap-allocated to keep stack frame < 256B even under -O2 inlining) */
    ic_i32 (*feat_bank)[IC_ML_NUM_FEATURES] =
        (ic_i32 (*)[IC_ML_NUM_FEATURES])calloc(64u, sizeof(ic_i32[IC_ML_NUM_FEATURES]));
    assert(feat_bank != NULL);
    ic_u64 rng = 0xDEADBEEFCAFE0001ULL;
    for (int i = 0; i < 64; ++i) {
        feat_bank[i][0] = (ic_i32)((xorshift64(&rng) % 16u) + 1u);
        feat_bank[i][1] = (ic_i32)(xorshift64(&rng) & 1u);
        feat_bank[i][2] = (ic_i32)(xorshift64(&rng) % 101u);
        feat_bank[i][3] = (ic_i32)(xorshift64(&rng) % 32u);
        feat_bank[i][4] = (ic_i32)(xorshift64(&rng) % 32u);
        feat_bank[i][5] = (ic_i32)(xorshift64(&rng) % 16u);
        feat_bank[i][6] = (ic_i32)(xorshift64(&rng) & 1u);
        feat_bank[i][7] = (ic_i32)(xorshift64(&rng) % 101u);
    }

    const ic_u32 iters = 2000000u;
    volatile ic_i64 sink = 0;

    /* Warmup */
    for (ic_u32 i = 0; i < 10000u; ++i) {
        sink += ic_ml_score(m_def, feat_bank[i & 63u]);
    }

    double t0 = monotonic_ns();
    ic_i64 acc = 0;
    for (ic_u32 i = 0; i < iters; ++i) {
        acc += ic_ml_score(m_def, feat_bank[i & 63u]);
    }
    double t1 = monotonic_ns();
    sink += acc;
    double ns_def = (t1 - t0) / (double)iters;

    double t2 = monotonic_ns();
    acc = 0;
    for (ic_u32 i = 0; i < iters; ++i) {
        acc += ic_ml_score(m_max, feat_bank[i & 63u]);
    }
    double t3 = monotonic_ns();
    sink += acc;
    double ns_max = (t3 - t2) / (double)iters;

#if defined(__SANITIZE_ADDRESS__)
    const double limit_ns = 1000.0; /* ASan/UBSan instruments every array load (~4-5x overhead on shared CI VMs) */
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    const double limit_ns = 1000.0; /* ASan/UBSan instruments every array load (~4-5x overhead on shared CI VMs) */
#else
    const double limit_ns = 200.0;
#endif
#else
    const double limit_ns = 200.0;
#endif
    printf("[PASS] T-ML10: ic_ml_score() latency: default(6-tree)=%.2f ns/op, worst-case(16-tree x depth-4)=%.2f ns/op (limit < %.0f ns/op)\n",
           ns_def, ns_max, limit_ns);
    assert(ns_def < limit_ns);
    assert(ns_max < limit_ns);

    free(feat_bank);
    free(m_def);
    free(m_max);
}

/* ==================== T-ML11: Zero FP/SSE/AVX/NEON Disassembly Audit ==================== */

static int token_is_fp_or_simd(const char *tok, int is_arm64, int tok_idx) {
    if (!tok || !tok[0]) return 0;

    /* Exact forbidden mnemonics (x86 FP/SSE/AVX + ARM64 FP/NEON) checked on opcode token */
    if (tok_idx == 0) {
        /* Exact match for NEON "ext" so ARM64 scalar integer "extr" is never flagged */
        if (strcmp(tok, "ext") == 0) {
            return 1;
        }
        static const char *const k_bad_prefix[] = {
            "fadd", "fsub", "fmul", "fdiv", "fmov", "fcmp", "fcvt", "fmadd", "fmsub",
            "fnmadd", "fnmsub", "fsqrt", "fabs", "fneg", "fmin", "fmax", "scvtf", "ucvtf",
            "movss", "movsd", "movaps", "movups", "movapd", "movupd", "movdqa", "movdqu",
            "addss", "addsd", "subss", "subsd", "mulss", "mulsd", "divss", "divsd",
            "cvtsi2", "cvtsd2", "cvtss2", "cvttsd", "cvttss", "ucomis", "comis",
            "pxor", "por", "pand", "padd", "psub", "pmul", "pshuf", "punpck", "pcmpeq",
            "xorps", "xorpd",
            "vmov", "vadd", "vsub", "vmul", "vdiv", "vpxor", "vzeroupper",
            "fld", "fst", "fstp", "fild", "fist", "fxch", "fucom",
            "fcsel", "movi", "dup", "tbl", "zip1", "zip2", "uzp1", "uzp2",
            "ld1", "ld2", "ld3", "ld4", "st1", "st2", "st3", "st4",
            NULL
        };
        for (int i = 0; k_bad_prefix[i] != NULL; ++i) {
            size_t n = strlen(k_bad_prefix[i]);
            if (strncmp(tok, k_bad_prefix[i], n) == 0) {
                return 1;
            }
        }
        return 0;
    }

    /* Forbidden x86 SIMD/FP register names: xmmN, ymmN, zmmN, mmN */
    if (!is_arm64) {
        if ((strncmp(tok, "xmm", 3) == 0 || strncmp(tok, "ymm", 3) == 0 || strncmp(tok, "zmm", 3) == 0) &&
            isdigit((unsigned char)tok[3])) {
            return 1;
        }
        if (strncmp(tok, "mm", 2) == 0 && isdigit((unsigned char)tok[2])) {
            return 1;
        }
        return 0;
    }

    /* Forbidden ARM64 FP/NEON register names: qN, dN, sN, hN, vN.* */
    if ((tok[0] == 'q' || tok[0] == 'd' || tok[0] == 's' || tok[0] == 'h') &&
        isdigit((unsigned char)tok[1])) {
        const char *p = tok + 1;
        while (isdigit((unsigned char)*p)) p++;
        if (*p == '\0') return 1;
    }
    if (tok[0] == 'v' && isdigit((unsigned char)tok[1])) {
        const char *p = tok + 1;
        while (isdigit((unsigned char)*p)) p++;
        if (*p == '.') return 1; /* ARM64 NEON vector register e.g. v0.16b */
    }
    return 0;
}

static int audit_object_disasm(const char *objdump_bin, const char *obj_path) {
    FILE *probe = fopen(obj_path, "rb");
    if (!probe) return -1; /* file not present */
    fclose(probe);

    char *scratch = (char *)malloc(1536u);
    assert(scratch != NULL);
    char *cmd  = scratch;
    char *line = scratch + 512u;
    char *copy = scratch + 1024u;

    snprintf(cmd, 512u, "%s -d --no-show-raw-insn \"%s\" 2>/dev/null", objdump_bin, obj_path);
    FILE *fp = popen(cmd, "r");
    assert(fp != NULL);

    int insn_count = 0;
    int bad_count = 0;
    int is_arm64 = 0;
    while (fgets(line, 512, fp) != NULL) {
        /* Detect object architecture from objdump's file format header */
        if (strstr(line, "file format") != NULL) {
            if (strstr(line, "arm64") != NULL || strstr(line, "aarch64") != NULL) {
                is_arm64 = 1;
            } else {
                is_arm64 = 0;
            }
            continue;
        }
        /* Instruction lines contain ':' followed by '\t' then mnemonic/operands */
        char *colon = strchr(line, ':');
        if (!colon) continue;
        /* Skip symbol headers like "0000000000000000 <_ic_ml_score>:" */
        if (strchr(line, '<') != NULL && strchr(line, '<') < colon) continue;
        char *tab = strchr(colon + 1, '\t');
        if (!tab) continue;
        char *asm_part = tab + 1;
        /* Strip comments starting with ';', '//', or ' # ' (preserving ARM64 #imm) */
        char *semi = strchr(asm_part, ';');
        if (semi) *semi = '\0';
        char *slash = strstr(asm_part, "//");
        if (slash) *slash = '\0';
        char *hash_cmt = strstr(asm_part, " # ");
        if (hash_cmt) *hash_cmt = '\0';
        /* Strip call/branch target symbol names in '<...>' */
        char *lt = strchr(asm_part, '<');
        if (lt) *lt = '\0';

        /* Trim leading whitespace */
        while (*asm_part == ' ' || *asm_part == '\t') asm_part++;
        if (*asm_part == '\0' || *asm_part == '\n') continue;

        /* Skip directives or blank encodings */
        if (asm_part[0] == '.') continue;
        insn_count++;

        /* Tokenize mnemonic and operands (lower-cased) */
        size_t len = strlen(asm_part);
        if (len >= 512u) len = 511u;
        for (size_t i = 0; i < len; ++i) {
            copy[i] = (char)tolower((unsigned char)asm_part[i]);
        }
        copy[len] = '\0';

        char *p = copy;
        int tok_idx = 0;
        while (*p) {
            while (*p && (*p == ' ' || *p == '\t' || *p == ',' || *p == '[' || *p == ']' ||
                          *p == '{' || *p == '}' || *p == '(' || *p == ')' ||
                          *p == '\r' || *p == '\n' || *p == '%')) {
                p++;
            }
            if (!*p) break;
            char *start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != ',' && *p != '[' && *p != ']' &&
                   *p != '{' && *p != '}' && *p != '(' && *p != ')' &&
                   *p != '\r' && *p != '\n') {
                p++;
            }
            char saved = *p;
            *p = '\0';
            /* Ignore hex immediates (#0x..., 0x..., $...) */
            if (start[0] != '#' && strncmp(start, "0x", 2) != 0 && start[0] != '$') {
                if (token_is_fp_or_simd(start, is_arm64, tok_idx)) {
                    fprintf(stderr, "  [FAIL] Forbidden FP/SIMD token '%s' in %s: %s\n",
                            start, obj_path, asm_part);
                    bad_count++;
                }
            }
            *p = saved;
            tok_idx++;
        }
    }
    int rc = pclose(fp);
    (void)rc;
    free(scratch);
    assert(insn_count > 100);
    assert(bad_count == 0);
    return insn_count;
}

static ML_TEST_NOINLINE void test_ml11_zero_fp_simd_disassembly(void) {
    int audited = 0;
    int n;

    n = audit_object_disasm("objdump", "build/test_obj/ml_cache.o");
    if (n > 0) {
        printf("  [AUDIT] build/test_obj/ml_cache.o (host): %d instructions, 0 FP/SSE/AVX/NEON\n", n);
        audited++;
    }
    n = audit_object_disasm("objdump", "build/bench_obj/ml_cache.o");
    if (n > 0) {
        printf("  [AUDIT] build/bench_obj/ml_cache.o (host -O2): %d instructions, 0 FP/SSE/AVX/NEON\n", n);
        audited++;
    }
    n = audit_object_disasm("/opt/homebrew/opt/llvm/bin/llvm-objdump", "build/mac_obj_x64/ml_cache.obj");
    if (n > 0) {
        printf("  [AUDIT] build/mac_obj_x64/ml_cache.obj (Win x64): %d instructions, 0 FP/SSE/AVX/x87\n", n);
        audited++;
    }
    n = audit_object_disasm("/opt/homebrew/opt/llvm/bin/llvm-objdump", "build/mac_obj_arm64/ml_cache.obj");
    if (n > 0) {
        printf("  [AUDIT] build/mac_obj_arm64/ml_cache.obj (Win ARM64): %d instructions, 0 FP/NEON\n", n);
        audited++;
    }
    assert(audited >= 2);
    printf("[PASS] T-ML11: Zero FP/SSE/AVX/NEON disassembly audit passed across %d compiled ml_cache object(s)\n", audited);
}

/* ==================== T-ML12 (K-08 / U-02 / K-02): Async Populate Partial-Hit, Trace Parent io_blocks & Range Clamp ==================== */

static ML_TEST_NOINLINE void test_ml12_async_populate_partial_hit_and_trace_io_blocks(void) {
    const ic_u64 vol_size = 8ULL * 1024ULL * 1024ULL;
    ML_MOCK_DISK *disk = mock_disk_create(vol_size);
    IC_DISK_OPS ops = make_mock_ops(disk);
    IC_CONFIG cfg = make_test_cfg(vol_size, 128u, 0u);
    IC_CACHE *c = ic_cache_create(&cfg, &ops);
    assert(c != NULL);

    ic_u8 *buf128k = (ic_u8 *)malloc(128u * 1024u);
    IC_ML_TRACE_EVENT *ev = (IC_ML_TRACE_EVENT *)malloc(sizeof(IC_ML_TRACE_EVENT) * 128u);
    assert(buf128k != NULL && ev != NULL);

    /* (a) K-08: ic_cache_populate_clean partial-hit MUST promote T1 -> T2, bump read_partial_hits & push PARTIAL_HIT trace */
    const ic_u64 bidx = 5ULL;
    const ic_u64 off0 = bidx * IC_BLOCK_SIZE;
    const ic_u64 off1 = off0 + 4096ULL;
    memcpy(buf128k, disk->mem + off0, 8192u);

    ic_cache_populate_clean(c, off0, buf128k, 4096u);
    IC_STATS st1;
    ic_cache_get_stats(c, &st1);
    assert(st1.t1_blocks == 1u && st1.t2_blocks == 0u && st1.read_partial_hits == 0u);
    ic_u32 n1 = ic_cache_read_ml_trace(c, ev, 128u, NULL);
    assert(n1 == 1u);
    assert(ev[0].block_idx == bidx);
    assert(ev[0].sectors == 8u); /* 4 KiB -> 8 sectors -> io_blocks == 1 */
    assert((ev[0].flags & (IC_ML_EVT_READ | IC_ML_EVT_MISS)) == (IC_ML_EVT_READ | IC_ML_EVT_MISS));

    /* Second 4 KiB slice into the SAME block -> partial hit! */
    ic_cache_populate_clean(c, off1, buf128k + 4096u, 4096u);
    IC_STATS st2;
    ic_cache_get_stats(c, &st2);
    assert(st2.t1_blocks == 0u && st2.t2_blocks == 1u && st2.read_partial_hits == 1u);
    ic_u32 n2 = ic_cache_read_ml_trace(c, ev, 128u, NULL);
    assert(n2 == 1u);
    assert(ev[0].block_idx == bidx);
    assert((ev[0].flags & (IC_ML_EVT_READ | IC_ML_EVT_PARTIAL_HIT)) == (IC_ML_EVT_READ | IC_ML_EVT_PARTIAL_HIT));

    /* (b) K-08 / U-02: Parent request io_blocks preserved in IC_ML_TRACE_EVENT.sectors! */
    /* 64 KiB read (4 blocks = 128 sectors) */
    assert(ic_cache_read(c, 32ULL * IC_BLOCK_SIZE, buf128k, 64u * 1024u) == IC_OK);
    ic_u32 n3 = ic_cache_read_ml_trace(c, ev, 128u, NULL);
    assert(n3 == 4u);
    for (ic_u32 i = 0u; i < n3; ++i) {
        assert(ev[i].sectors == 128u);
        assert(((ev[i].sectors + 31u) >> 5) == 4u); /* Exact userspace gbdt.go formula! */
    }

    /* 128 KiB ic_cache_populate_clean (8 blocks = 256 sectors) */
    memcpy(buf128k, disk->mem + 64ULL * IC_BLOCK_SIZE, 128u * 1024u);
    ic_cache_populate_clean(c, 64ULL * IC_BLOCK_SIZE, buf128k, 128u * 1024u);
    ic_u32 n4 = ic_cache_read_ml_trace(c, ev, 128u, NULL);
    assert(n4 == 8u);
    for (ic_u32 i = 0u; i < n4; ++i) {
        assert(ev[i].sectors == 256u);
        assert(((ev[i].sectors + 31u) >> 5) == 8u);
    }

    /* 64 KiB write (4 blocks = 128 sectors) */
    memset(buf128k, 0x5A, 64u * 1024u);
    assert(ic_cache_write(c, 96ULL * IC_BLOCK_SIZE, buf128k, 64u * 1024u, IC_WRITE_FLAG_NONE) == IC_OK);
    ic_u32 n5 = ic_cache_read_ml_trace(c, ev, 128u, NULL);
    assert(n5 == 4u);
    for (ic_u32 i = 0u; i < n5; ++i) {
        assert((ev[i].flags & IC_ML_EVT_WRITE) != 0u);
        assert(ev[i].sectors == 128u);
        assert(((ev[i].sectors + 31u) >> 5) == 4u);
    }

    /* (c) K-02: ic_cache_invalidate_clean_range clamps ranges overshooting volume_bytes instead of skipping */
    ic_u64 last_off = vol_size - IC_BLOCK_SIZE;
    assert(ic_cache_read(c, last_off, buf128k, IC_BLOCK_SIZE) == IC_OK);
    assert(ic_cache_is_full_hit(c, last_off, IC_BLOCK_SIZE) == 1);
    ic_cache_invalidate_clean_range(c, last_off, IC_BLOCK_SIZE * 4u);
    assert(ic_cache_is_full_hit(c, last_off, IC_BLOCK_SIZE) == 0);

    free(ev);
    free(buf128k);
    ic_cache_destroy(c);
    mock_disk_destroy(disk);
    printf("[PASS] T-ML12: Async populate partial-hit T1->T2 + trace parent io_blocks (4/8/4 exact) + range-clamp invalidate OK\n");
}

/* ==================== Main Runner ==================== */

int main(void) {
    printf("=== Anertia ML Cache Engine Unit, Adversarial & Zero-FP Audit Suite ===\n");
    test_ml01_abi_and_default_model();
    test_ml02_crc32c_corruption_rejection();
    test_ml03_oob_feature_and_tree_rejection();
    test_ml04_toggle_off_pure_arc_parity();
    test_ml05_tinylfu_sketch_decay();
    test_ml06_shadow_false_bypass_circuit_breaker();
    test_ml07_pressure_windows();
    test_ml07_trace_ring_wrap_and_drain();
    test_ml08_prefetch_hit_accounting();
    test_ml09_eviction_rescue();
    test_ml10_latency_microbenchmark();
    test_ml11_zero_fp_simd_disassembly();
    test_ml12_async_populate_partial_hit_and_trace_io_blocks();
    printf("=== ALL 12 ML UNIT / ADVERSARIAL / PARITY / LATENCY / ZERO-FP TESTS PASSED ===\n");
    return 0;
}
