#include "ml_cache.h"

/* Compile-time ABI size guards (identical across ARM64, x64, Windows WDK & macOS/Linux) */
#ifdef _KERNEL_MODE
C_ASSERT(sizeof(IC_ML_NODE) == 8);
C_ASSERT(sizeof(IC_ML_TREE) == 256);
C_ASSERT(sizeof(IC_ML_MODEL_BLOB) == 4128);
C_ASSERT(sizeof(IC_ML_SET_MODEL_REQUEST) == 4144);
C_ASSERT(sizeof(IC_ML_TRACE_EVENT) == 16);
C_ASSERT(sizeof(IC_ML_TRACE_REQUEST) == 8);
C_ASSERT(sizeof(IC_ML_TRACE_RESPONSE) == 40);
C_ASSERT(sizeof(IC_ML_STATS_REQUEST) == 8);
C_ASSERT(sizeof(IC_ML_STATS) == 88);
#else
_Static_assert(sizeof(IC_ML_NODE) == 8, "IC_ML_NODE ABI size mismatch");
_Static_assert(sizeof(IC_ML_TREE) == 256, "IC_ML_TREE ABI size mismatch");
_Static_assert(sizeof(IC_ML_MODEL_BLOB) == 4128, "IC_ML_MODEL_BLOB ABI size mismatch");
_Static_assert(sizeof(IC_ML_SET_MODEL_REQUEST) == 4144, "IC_ML_SET_MODEL_REQUEST ABI size mismatch");
_Static_assert(sizeof(IC_ML_TRACE_EVENT) == 16, "IC_ML_TRACE_EVENT ABI size mismatch");
_Static_assert(sizeof(IC_ML_TRACE_REQUEST) == 8, "IC_ML_TRACE_REQUEST ABI size mismatch");
_Static_assert(sizeof(IC_ML_TRACE_RESPONSE) == 40, "IC_ML_TRACE_RESPONSE ABI size mismatch");
_Static_assert(sizeof(IC_ML_STATS_REQUEST) == 8, "IC_ML_STATS_REQUEST ABI size mismatch");
_Static_assert(sizeof(IC_ML_STATS) == 88, "IC_ML_STATS ABI size mismatch");
#endif

#define IC_ML_SCORE_LEAF_LIMIT   1048576  /* +/- 1024.0 in Q10 -> 16 trees never overflow i32 */
#define IC_ML_I32_MIN_VAL        (-2147483647 - 1)
#define IC_ML_I32_MAX_VAL        (2147483647)
#define IC_ML_TRACE_RING_MASK    (IC_ML_TRACE_RING_CAPACITY - 1u)

#if defined(_MSC_VER) && !defined(__clang__)
/* MSVC cl.exe /kernel /O2 has no -mno-sse / -mgeneral-regs-only switch and SLP-merges
 * adjacent scalar stores into SSE2 (xmm0) on x64 and NEON (v0/q0) on ARM64.
 * Disable MSVC optimizer on this small pure-integer TU so dumpbin /disasm guarantees
 * strictly 0 FP/SSE/AVX/NEON instructions on Windows WDK x64 & ARM64 builds, while
 * Clang/GCC builds continue running at full -O2 with explicit -mno-sse / -mgeneral-regs-only. */
#pragma optimize("", off)
#endif

struct _IC_ML_STATE {
    int               ml_enabled;
    int               model_active;
    IC_ML_MODEL_BLOB  model;
    IC_ML_SKETCH      sketch;

    /* Interleaved sequential stream tracker (detects concurrent Defender/backup scans!) */
    ic_u64            stream_lbas[IC_ML_STREAM_TRACKER_SLOTS];
    ic_u64            stream_seq[IC_ML_STREAM_TRACKER_SLOTS];
    ic_u64            last_block_idx;
    ic_u8             has_last_block;

    /* Monotonic op counter */
    ic_u64            total_ops;

    /* Online safety circuit-breaker state */
    ic_u32            cb_level;
    ic_u32            cb_window_bypassed;
    ic_u32            cb_window_false_bypass;
    ic_u32            cb_pause_remaining;
    ic_u32            cb_clean_admits;
    ic_i32            effective_admit_thr;

    /* Lock-free 4096-entry per-volume trace ring buffer (64 KiB) */
    ic_u64            ring_head;
    ic_u64            ring_tail;
    ic_u32            sample_pos;
    ic_u32            demand_count;
    ic_u32            context_left;
    ic_u16            gap_pending;
    IC_ML_TRACE_EVENT ring[IC_ML_TRACE_RING_CAPACITY];

    /* Telemetry counters */
    IC_ML_STATS       stats;
};

/* ==================== Strict Scalar Helpers (Zero SIMD / Zero FP) ==================== */

static void ml_zero_u32(void *dst, ic_u32 word_count) {
    volatile ic_u32 *p = (volatile ic_u32 *)dst;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (ic_u32 i = 0u; i < word_count; ++i) {
        p[i] = 0u;
    }
}

static void ml_copy_u32(void *dst, const void *src, ic_u32 word_count) {
    volatile ic_u32 *d = (volatile ic_u32 *)dst;
    const ic_u32 *s = (const ic_u32 *)src;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (ic_u32 i = 0u; i < word_count; ++i) {
        d[i] = s[i];
    }
}

static ic_u32 ml_hash_row0(ic_u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (ic_u32)(x & (IC_ML_SKETCH_ROW_SLOTS - 1u));
}

static ic_u32 ml_hash_row1(ic_u64 x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return (ic_u32)(x & (IC_ML_SKETCH_ROW_SLOTS - 1u));
}

/* ==================== Pure-Integer Math & Feature Helpers ==================== */

ic_u32 ic_ml_ilog2_u64(ic_u64 v) {
    if (v <= 1ULL) return 0u;
    ic_u32 r = 0u;
    if (v >= (1ULL << 32)) { v >>= 32; r += 32u; }
    if (v >= (1ULL << 16)) { v >>= 16; r += 16u; }
    if (v >= (1ULL << 8))  { v >>= 8;  r += 8u;  }
    if (v >= (1ULL << 4))  { v >>= 4;  r += 4u;  }
    if (v >= (1ULL << 2))  { v >>= 2;  r += 2u;  }
    if (v >= (1ULL << 1))  { r += 1u; }
    return (r > 31u) ? 31u : r;
}

ic_u32 ic_ml_compute_zone_pct(ic_u64 block_idx, ic_u64 total_blocks) {
    if (total_blocks == 0ULL) return 0u;
    if (block_idx >= total_blocks) return 100u;
    /* Overflow-safe integer percentage even for multi-petabyte block indices */
    ic_u64 pct;
    if (block_idx <= ((~0ULL) / 100ULL)) {
        pct = (block_idx * 100ULL) / total_blocks;
    } else {
        ic_u64 denom = total_blocks / 100ULL;
        pct = (denom > 0ULL) ? (block_idx / denom) : 100ULL;
    }
    return (pct > 100ULL) ? 100u : (ic_u32)pct;
}

ic_u32 ic_ml_clamp_io_blocks(ic_u32 byte_len) {
    if (byte_len == 0u) return 1u;
    ic_u32 blks = (byte_len + 16383u) >> 14;
    if (blks < 1u) blks = 1u;
    if (blks > 256u) blks = 256u;
    return blks;
}

/* ==================== 64 KiB 4-bit Saturating TinyLFU Sketch ==================== */

void ic_ml_sketch_reset(IC_ML_SKETCH *sk) {
    if (!sk) return;
    ml_zero_u32(sk->counters, IC_ML_SKETCH_BYTES / 4u);
    sk->access_count = 0u;
    sk->halve_count = 0u;
}

static void ml_sketch_halve(IC_ML_SKETCH *sk) {
    /* Pure scalar 64-bit SWAR halving: shifts all 16 4-bit nibbles right by 1 in one register op */
    ic_u64 *words = sk->counters_u64;
    const ic_u32 nwords = IC_ML_SKETCH_BYTES / 8u;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (ic_u32 i = 0u; i < nwords; ++i) {
        words[i] = (words[i] >> 1) & 0x7777777777777777ULL;
    }
    sk->halve_count++;
}

static void ml_sketch_inc_nibble(ic_u8 *row, ic_u32 slot) {
    ic_u32 byte_idx = slot >> 1;
    ic_u32 shift = (slot & 1u) << 2;
    ic_u8 b = row[byte_idx];
    ic_u8 val = (ic_u8)(((ic_u32)b >> shift) & 0x0Fu);
    if (val < 15u) {
        val++;
        b = (ic_u8)(((ic_u32)b & (0xFFu ^ (0x0Fu << shift))) | ((ic_u32)val << shift));
        row[byte_idx] = b;
    }
}

static ic_u8 ml_sketch_get_nibble(const ic_u8 *row, ic_u32 slot) {
    ic_u32 byte_idx = slot >> 1;
    ic_u32 shift = (slot & 1u) << 2;
    return (ic_u8)(((ic_u32)row[byte_idx] >> shift) & 0x0Fu);
}

void ic_ml_sketch_increment(IC_ML_SKETCH *sk, ic_u64 block_idx) {
    if (!sk) return;
    ic_u32 h0 = ml_hash_row0(block_idx);
    ic_u32 h1 = ml_hash_row1(block_idx);
    ml_sketch_inc_nibble(sk->counters, h0);
    ml_sketch_inc_nibble(sk->counters + IC_ML_SKETCH_ROW_BYTES, h1);

    ic_u32 interval = (sk->halve_interval >= 4096u && sk->halve_interval <= IC_ML_SKETCH_HALVE_INTERVAL)
                      ? sk->halve_interval : IC_ML_SKETCH_HALVE_INTERVAL;
    sk->access_count++;
    if (sk->access_count >= interval) {
        sk->access_count = 0u;
        ml_sketch_halve(sk);
    }
}

ic_u8 ic_ml_sketch_estimate(const IC_ML_SKETCH *sk, ic_u64 block_idx) {
    if (!sk) return 0u;
    ic_u32 h0 = ml_hash_row0(block_idx);
    ic_u32 h1 = ml_hash_row1(block_idx);
    ic_u8 c0 = ml_sketch_get_nibble(sk->counters, h0);
    ic_u8 c1 = ml_sketch_get_nibble(sk->counters + IC_ML_SKETCH_ROW_BYTES, h1);
    return (c0 < c1) ? c0 : c1;
}

/* ==================== Model CRC32C, Validation & Default Built-In GBDT ==================== */

ic_u32 ic_ml_model_compute_crc32c(const IC_ML_MODEL_BLOB *blob) {
    if (!blob) return 0u;
    const ic_u8 *bytes = (const ic_u8 *)blob;
    ic_u32 zero4 = 0u;
    /* Stack-free 3-part streaming CRC32C over entire 4128B blob with crc32c @ [8..12) zeroed */
    ic_u32 c = ic_crc32c_update(0u, bytes, 8u);
    c = ic_crc32c_update(c, &zero4, 4u);
    c = ic_crc32c_update(c, bytes + 12u, (ic_u64)(sizeof(IC_ML_MODEL_BLOB) - 12u));
    return c;
}

IC_RESULT ic_ml_validate_model(const IC_ML_MODEL_BLOB *blob) {
    if (!blob) return IC_ERR_INVALID_ARG;
    if (blob->magic != IC_ML_MODEL_MAGIC) return IC_ERR_CORRUPT;
    if (blob->tree_count == 0u || blob->tree_count > IC_ML_MAX_TREES) return IC_ERR_INVALID_ARG;
    if (blob->evict_k == 0u || blob->evict_k > IC_ML_MAX_EVICT_K) return IC_ERR_INVALID_ARG;
    if ((blob->flags & ~IC_ML_MODEL_FLAG_ALL) != 0u) return IC_ERR_INVALID_ARG;
    if (blob->base_score < -IC_ML_SCORE_LEAF_LIMIT || blob->base_score > IC_ML_SCORE_LEAF_LIMIT) {
        return IC_ERR_INVALID_ARG;
    }

    ic_u32 expected_crc = ic_ml_model_compute_crc32c(blob);
    if (expected_crc != blob->crc32c) {
        return IC_ERR_CORRUPT;
    }

    /* Validate every active tree: bounds, acyclicity (child > parent), feature_idx < 8, depth <= 4 */
    volatile ic_u8 depth[IC_ML_MAX_NODES_PER_TREE];
    for (ic_u32 t = 0u; t < blob->tree_count; ++t) {
        const IC_ML_TREE *tr = &blob->trees[t];
        ic_u32 nc = tr->node_count;
        if (nc == 0u || nc > IC_ML_MAX_NODES_PER_TREE) {
            return IC_ERR_INVALID_ARG;
        }
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
        for (ic_u32 i = 0u; i < IC_ML_MAX_NODES_PER_TREE; ++i) {
            depth[i] = 0xFFu;
        }
        depth[0] = 0u;

        for (ic_u32 i = 0u; i < nc; ++i) {
            const IC_ML_NODE *nd = &tr->nodes[i];
            if (nd->feature_idx == IC_ML_NODE_LEAF) {
                if (nd->threshold_or_leaf < -IC_ML_SCORE_LEAF_LIMIT ||
                    nd->threshold_or_leaf > IC_ML_SCORE_LEAF_LIMIT) {
                    return IC_ERR_INVALID_ARG;
                }
            } else {
                if (nd->feature_idx >= IC_ML_NUM_FEATURES) {
                    return IC_ERR_INVALID_ARG;
                }
                if (nd->left_child <= i || nd->left_child >= nc ||
                    nd->right_child <= i || nd->right_child >= nc) {
                    return IC_ERR_INVALID_ARG;
                }
                if (depth[i] != 0xFFu) {
                    if (depth[i] >= IC_ML_MAX_TREE_DEPTH) {
                        return IC_ERR_INVALID_ARG;
                    }
                    ic_u8 next_d = (ic_u8)(depth[i] + 1u);
                    if (depth[nd->left_child] == 0xFFu || next_d > depth[nd->left_child]) {
                        depth[nd->left_child] = next_d;
                    }
                    if (depth[nd->right_child] == 0xFFu || next_d > depth[nd->right_child]) {
                        depth[nd->right_child] = next_d;
                    }
                }
            }
        }
    }

    return IC_OK;
}

static void ml_set_split(IC_ML_TREE *t, ic_u8 idx, ic_u8 feat, ic_i32 thr, ic_u8 left, ic_u8 right) {
    IC_ML_NODE *n = &t->nodes[idx];
    n->threshold_or_leaf = thr;
    n->feature_idx = feat;
    n->left_child = left;
    n->right_child = right;
    n->reserved = 0u;
}

static void ml_set_leaf(IC_ML_TREE *t, ic_u8 idx, ic_i32 val) {
    IC_ML_NODE *n = &t->nodes[idx];
    n->threshold_or_leaf = val;
    n->feature_idx = IC_ML_NODE_LEAF;
    n->left_child = 0u;
    n->right_child = 0u;
    n->reserved = 0u;
}

/*
 * Built-in Boot-Active Pure-Integer Q10 GBDT Model (6 shallow trees, depth <= 4):
 *   - Tree 0: TinyLFU frequency value gradient (freq 0 -> -300 .. freq >= 8 -> +1024)
 *   - Tree 1: Ghost / recency reuse-distance gradient (recent <= 64 ops -> +768 .. unseen -> -128)
 *   - Tree 2: Fill gate (<85% always admit) + one-shot sequential/large scan pollution bypass
 *   - Tree 3: Write retention, large-chunk penalty, boot-window bonus, strict +1 seq penalty
 *   - Tree 4: Platter ZBR zone x frequency value (protects hot outer OS & hot slow-inner blocks)
 *   - Tree 5: Tail eviction tie-breaker (separates cold one-shotters from warm/hot blocks)
 */
void ic_ml_init_default_model(IC_ML_MODEL_BLOB *out_blob) {
    if (!out_blob) return;
    ml_zero_u32(out_blob, (ic_u32)(sizeof(IC_ML_MODEL_BLOB) / 4u));

    out_blob->magic           = IC_ML_MODEL_MAGIC;
    out_blob->version         = 0u; /* 0 = built-in default model */
    out_blob->flags           = IC_ML_MODEL_FLAG_ALL;
    out_blob->base_score      = 0;
    out_blob->admit_threshold = 0;
    out_blob->evict_k         = IC_ML_DEFAULT_EVICT_K;
    out_blob->tree_count      = 6u;

    /* Tree 0: TinyLFU Frequency Signal */
    {
        IC_ML_TREE *t = &out_blob->trees[0];
        t->node_count = 9u;
        ml_set_split(t, 0u, IC_ML_FEAT_FREQ_SKETCH, 0, 1u, 2u);
        ml_set_leaf (t, 1u, -300);
        ml_set_split(t, 2u, IC_ML_FEAT_FREQ_SKETCH, 1, 3u, 4u);
        ml_set_leaf (t, 3u,  120);
        ml_set_split(t, 4u, IC_ML_FEAT_FREQ_SKETCH, 3, 5u, 6u);
        ml_set_leaf (t, 5u,  420);
        ml_set_split(t, 6u, IC_ML_FEAT_FREQ_SKETCH, 7, 7u, 8u);
        ml_set_leaf (t, 7u,  720);
        ml_set_leaf (t, 8u, 1024);
    }

    /* Tree 1: Ghost / Recency Reuse-Distance Signal */
    {
        IC_ML_TREE *t = &out_blob->trees[1];
        t->node_count = 9u;
        ml_set_split(t, 0u, IC_ML_FEAT_GHOST_REUSE_LOG2, 6, 1u, 2u);
        ml_set_leaf (t, 1u,  768);
        ml_set_split(t, 2u, IC_ML_FEAT_GHOST_REUSE_LOG2, 10, 3u, 4u);
        ml_set_leaf (t, 3u,  512);
        ml_set_split(t, 4u, IC_ML_FEAT_GHOST_REUSE_LOG2, 14, 5u, 6u);
        ml_set_leaf (t, 5u,  256);
        ml_set_split(t, 6u, IC_ML_FEAT_GHOST_REUSE_LOG2, 20, 7u, 8u);
        ml_set_leaf (t, 7u,   64);
        ml_set_leaf (t, 8u, -128);
    }

    /* Tree 2: Fill Headroom Gate + Cold Sequential / Large Scan Pollution Filter */
    {
        IC_ML_TREE *t = &out_blob->trees[2];
        t->node_count = 9u;
        ml_set_split(t, 0u, IC_ML_FEAT_FILL_PCT, 84, 1u, 2u);
        ml_set_leaf (t, 1u, 1024);
        ml_set_split(t, 2u, IC_ML_FEAT_FREQ_SKETCH, 0, 3u, 4u);
        ml_set_split(t, 3u, IC_ML_FEAT_IO_BLOCKS, 1, 5u, 6u);
        ml_set_leaf (t, 4u,  400);
        ml_set_split(t, 5u, IC_ML_FEAT_LBA_DELTA_LOG2, 2, 7u, 8u);
        ml_set_leaf (t, 6u, -900);
        ml_set_leaf (t, 7u, -768);
        ml_set_leaf (t, 8u,  560);
    }

    /* Tree 3: Write Protection, Large-Chunk Penalty, Boot Window & Strict Sequentiality */
    {
        IC_ML_TREE *t = &out_blob->trees[3];
        t->node_count = 9u;
        ml_set_split(t, 0u, IC_ML_FEAT_IS_WRITE, 0, 1u, 2u);
        ml_set_split(t, 1u, IC_ML_FEAT_IO_BLOCKS, 3, 3u, 4u);
        ml_set_leaf (t, 2u,  512);
        ml_set_split(t, 3u, IC_ML_FEAT_IN_BOOT_WINDOW, 0, 5u, 6u);
        ml_set_leaf (t, 4u, -320);
        ml_set_split(t, 5u, IC_ML_FEAT_LBA_DELTA_LOG2, 1, 7u, 8u);
        ml_set_leaf (t, 6u,  128);
        ml_set_leaf (t, 7u, -128);
        ml_set_leaf (t, 8u,   64);
    }

    /* Tree 4: Platter ZBR Zone x Frequency (Outer OS Metadata & Hot Inner Seek Rescue) */
    {
        IC_ML_TREE *t = &out_blob->trees[4];
        t->node_count = 9u;
        ml_set_split(t, 0u, IC_ML_FEAT_LBA_ZONE_PCT, 25, 1u, 2u);
        ml_set_split(t, 1u, IC_ML_FEAT_FREQ_SKETCH, 0, 3u, 4u);
        ml_set_split(t, 2u, IC_ML_FEAT_LBA_ZONE_PCT, 75, 5u, 6u);
        ml_set_leaf (t, 3u,  -32);
        ml_set_leaf (t, 4u,   96);
        ml_set_leaf (t, 5u,    0);
        ml_set_split(t, 6u, IC_ML_FEAT_FREQ_SKETCH, 1, 7u, 8u);
        ml_set_leaf (t, 7u,  -64);
        ml_set_leaf (t, 8u,  128);
    }

    /* Tree 5: Eviction Rescue Frequency x Chunk-Size Sharpener */
    {
        IC_ML_TREE *t = &out_blob->trees[5];
        t->node_count = 7u;
        ml_set_split(t, 0u, IC_ML_FEAT_FREQ_SKETCH, 1, 1u, 2u);
        ml_set_split(t, 1u, IC_ML_FEAT_IO_BLOCKS, 1, 3u, 4u);
        ml_set_split(t, 2u, IC_ML_FEAT_FREQ_SKETCH, 5, 5u, 6u);
        ml_set_leaf (t, 3u,  -64);
        ml_set_leaf (t, 4u, -192);
        ml_set_leaf (t, 5u,  192);
        ml_set_leaf (t, 6u,  384);
    }

    out_blob->crc32c = ic_ml_model_compute_crc32c(out_blob);
}

/* ==================== O(1) Pure-Integer GBDT Inference ==================== */

ic_i32 ic_ml_score(const IC_ML_MODEL_BLOB *model, const ic_i32 features[IC_ML_NUM_FEATURES]) {
    if (!model || !features) return 0;
    ic_u32 ntrees = model->tree_count;
    if (ntrees > IC_ML_MAX_TREES) ntrees = IC_ML_MAX_TREES;

    ic_i64 acc = (ic_i64)model->base_score;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (ic_u32 t = 0u; t < ntrees; ++t) {
        const IC_ML_TREE *tr = &model->trees[t];
        ic_u32 nc = tr->node_count;
        if (nc == 0u || nc > IC_ML_MAX_NODES_PER_TREE) continue;

        ic_u32 idx = 0u;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
        for (ic_u32 step = 0u; step <= IC_ML_MAX_TREE_DEPTH; ++step) {
            const IC_ML_NODE *nd = &tr->nodes[idx];
            ic_u8 fidx = nd->feature_idx;
            if (fidx == IC_ML_NODE_LEAF) {
                acc += (ic_i64)nd->threshold_or_leaf;
                break;
            }
            if (fidx >= IC_ML_NUM_FEATURES) {
                break;
            }
            ic_u32 next_idx = (features[fidx] <= nd->threshold_or_leaf)
                              ? (ic_u32)nd->left_child
                              : (ic_u32)nd->right_child;
            if (next_idx >= nc) {
                break;
            }
            idx = next_idx;
        }
    }

    if (acc < (ic_i64)IC_ML_I32_MIN_VAL) return IC_ML_I32_MIN_VAL;
    if (acc > (ic_i64)IC_ML_I32_MAX_VAL) return IC_ML_I32_MAX_VAL;
    return (ic_i32)acc;
}

/* ==================== Online Safety Circuit-Breaker ==================== */

static void ml_recompute_effective_threshold(IC_ML_STATE *ml) {
    ic_i64 thr = (ic_i64)ml->model.admit_threshold;
    switch (ml->cb_level) {
        case 0u:
            break;
        case 1u:
            thr -= 512;
            break;
        case 2u:
            thr -= 1024;
            break;
        case 3u:
            thr -= 2048;
            break;
        case 4u:
            thr -= 4096;
            break;
        default:
            /* Level 5: bypass paused -> pure ARC admission */
            ml->effective_admit_thr = IC_ML_I32_MIN_VAL;
            return;
    }
    if (thr < (ic_i64)IC_ML_I32_MIN_VAL) thr = (ic_i64)IC_ML_I32_MIN_VAL;
    if (thr > (ic_i64)IC_ML_I32_MAX_VAL) thr = (ic_i64)IC_ML_I32_MAX_VAL;
    ml->effective_admit_thr = (ic_i32)thr;
}

static void ml_cb_reset(IC_ML_STATE *ml) {
    ml->cb_level = 0u;
    ml->cb_window_bypassed = 0u;
    ml->cb_window_false_bypass = 0u;
    ml->cb_pause_remaining = 0u;
    ml->cb_clean_admits = 0u;
    ml_recompute_effective_threshold(ml);
}

static void ml_cb_trip_up(IC_ML_STATE *ml) {
    if (ml->cb_level < IC_ML_CB_MAX_LEVEL) {
        ml->cb_level++;
    }
    if (ml->cb_level >= IC_ML_CB_MAX_LEVEL) {
        ml->cb_level = IC_ML_CB_MAX_LEVEL;
        ml->cb_pause_remaining = IC_ML_CB_PAUSE_COOLDOWN_OPS;
    }
    ml->cb_window_bypassed = 0u;
    ml->cb_window_false_bypass = 0u;
    ml->cb_clean_admits = 0u;
    ml_recompute_effective_threshold(ml);
}

/* ==================== Engine Lifecycle & Control-Plane Hooks ==================== */

IC_ML_STATE *ic_ml_create(void) {
    IC_ML_STATE *ml = (IC_ML_STATE *)ic_alloc_zero(sizeof(IC_ML_STATE), IC_POOL_TAG_META);
    if (!ml) return NULL;

    ic_ml_init_default_model(&ml->model);
    ml->ml_enabled = 1;
    ml->model_active = 1;
    ml_cb_reset(ml);
    return ml;
}

void ic_ml_destroy(IC_ML_STATE *ml) {
    if (!ml) return;
    ic_free(ml, IC_POOL_TAG_META);
}

void ic_ml_reset_runtime(IC_ML_STATE *ml) {
    if (!ml) return;
    ic_ml_sketch_reset(&ml->sketch);
    ml_zero_u32(ml->stream_lbas, (ic_u32)(sizeof(ml->stream_lbas) / 4u));
    ml_zero_u32(ml->stream_seq, (ic_u32)(sizeof(ml->stream_seq) / 4u));
    ml->last_block_idx = 0ULL;
    ml->has_last_block = 0u;
    ml_cb_reset(ml);
}

void ic_ml_set_cache_capacity(IC_ML_STATE *ml, ic_u32 target_blocks) {
    if (!ml) return;
    /* Scale TinyLFU halving interval proportionally to cache capacity (4x target_blocks, clamped [4096..65536])
     * so dead prior-phase working sets decay rapidly during distribution shifts while staying 64K at >=256 MiB! */
    ic_u64 scaled = (ic_u64)target_blocks * 4ULL;
    if (scaled < 4096ULL) scaled = 4096ULL;
    if (scaled > (ic_u64)IC_ML_SKETCH_HALVE_INTERVAL) scaled = (ic_u64)IC_ML_SKETCH_HALVE_INTERVAL;
    ml->sketch.halve_interval = (ic_u32)scaled;
}

void ic_ml_set_enabled(IC_ML_STATE *ml, int enabled) {
    if (!ml) return;
    if ((enabled != 0) != (ml->ml_enabled != 0)) {
        ml->ring_tail = ml->ring_head;
        ml->sample_pos = 0u;
        ml->demand_count = 0u;
        ml->context_left = 0u;
        ml->gap_pending = IC_ML_EVT_GAP_BEFORE;
    }
    ml->ml_enabled = enabled ? 1 : 0;
}

int ic_ml_is_enabled(const IC_ML_STATE *ml) {
    if (!ml) return 0;
    return ml->ml_enabled;
}

IC_RESULT ic_ml_set_model(IC_ML_STATE *ml, const IC_ML_MODEL_BLOB *blob) {
    if (!ml || !blob) return IC_ERR_INVALID_ARG;
    IC_RESULT vr = ic_ml_validate_model(blob);
    if (vr != IC_OK) return vr;

    ml_copy_u32(&ml->model, blob, (ic_u32)(sizeof(IC_ML_MODEL_BLOB) / 4u));
    ml->model_active = 1;
    ml_cb_reset(ml);
    return IC_OK;
}

void ic_ml_reset_default_model(IC_ML_STATE *ml) {
    if (!ml) return;
    ic_ml_init_default_model(&ml->model);
    ml->model_active = 1;
    ml_cb_reset(ml);
}

const IC_ML_MODEL_BLOB *ic_ml_get_model(const IC_ML_STATE *ml) {
    return ml ? &ml->model : NULL;
}

IC_ML_SKETCH *ic_ml_get_sketch(IC_ML_STATE *ml) {
    return ml ? &ml->sketch : NULL;
}

/* ==================== Fast-Path Stream Tracker & Feature Extractor ==================== */

ic_u32 ic_ml_track_lba_delta_log2(IC_ML_STATE *ml, ic_u64 block_idx, int commit_update) {
    if (!ml) return 31u;
    if (!ml->has_last_block) {
        if (commit_update) {
            ml->last_block_idx = block_idx;
            ml->has_last_block = 1u;
            ml->stream_lbas[0] = block_idx;
            ml->stream_seq[0] = ml->total_ops + 1ULL;
        }
        return 31u;
    }

    /* Check up to 8 concurrent stream heads for nearby sequential/strided continuation (delta <= 8) */
    ic_u64 best_delta = (block_idx >= ml->last_block_idx)
                        ? (block_idx - ml->last_block_idx)
                        : (ml->last_block_idx - block_idx);
    ic_u32 matched_slot = IC_ML_STREAM_TRACKER_SLOTS;
    ic_u32 oldest_slot = 0u;
    ic_u64 oldest_seq = ml->stream_seq[0];

#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (ic_u32 i = 0u; i < IC_ML_STREAM_TRACKER_SLOTS; ++i) {
        if (ml->stream_seq[i] != 0ULL) {
            ic_u64 d = (block_idx >= ml->stream_lbas[i])
                       ? (block_idx - ml->stream_lbas[i])
                       : (ml->stream_lbas[i] - block_idx);
            if (d <= 8ULL && d <= best_delta) {
                best_delta = d;
                matched_slot = i;
            }
        }
        if (ml->stream_seq[i] < oldest_seq) {
            oldest_seq = ml->stream_seq[i];
            oldest_slot = i;
        }
    }

    if (commit_update) {
        ic_u32 dst = (matched_slot < IC_ML_STREAM_TRACKER_SLOTS) ? matched_slot : oldest_slot;
        ml->stream_lbas[dst] = block_idx;
        ml->stream_seq[dst] = ml->total_ops + 1ULL;
        ml->last_block_idx = block_idx;
    }

    if (best_delta == (~0ULL)) return 31u;
    return ic_ml_ilog2_u64(best_delta + 1ULL);
}

void ic_ml_extract_features(
    const IC_ML_STATE *ml,
    ic_u64 block_idx,
    ic_u32 io_blocks,
    ic_u32 is_write,
    ic_u64 total_blocks,
    ic_u32 lba_delta_log2,
    ic_u64 reuse_ops,
    ic_u32 in_boot_window,
    ic_u32 fill_pct,
    ic_i32 out_features[IC_ML_NUM_FEATURES]
) {
    if (!out_features) return;
    if (io_blocks < 1u) io_blocks = 1u;
    if (io_blocks > 256u) io_blocks = 256u;
    if (lba_delta_log2 > 31u) lba_delta_log2 = 31u;
    if (fill_pct > 100u) fill_pct = 100u;

    ic_u32 ghost_reuse_log2 = 31u;
    if (reuse_ops != (~0ULL)) {
        ghost_reuse_log2 = ic_ml_ilog2_u64(reuse_ops + 1ULL);
    }

    ic_u8 freq = ml ? ic_ml_sketch_estimate(&ml->sketch, block_idx) : 0u;

    out_features[IC_ML_FEAT_IO_BLOCKS]        = (ic_i32)io_blocks;
    out_features[IC_ML_FEAT_IS_WRITE]         = is_write ? 1 : 0;
    out_features[IC_ML_FEAT_LBA_ZONE_PCT]     = (ic_i32)ic_ml_compute_zone_pct(block_idx, total_blocks);
    out_features[IC_ML_FEAT_LBA_DELTA_LOG2]   = (ic_i32)lba_delta_log2;
    out_features[IC_ML_FEAT_GHOST_REUSE_LOG2] = (ic_i32)ghost_reuse_log2;
    out_features[IC_ML_FEAT_FREQ_SKETCH]      = (ic_i32)freq;
    out_features[IC_ML_FEAT_IN_BOOT_WINDOW]   = in_boot_window ? 1 : 0;
    out_features[IC_ML_FEAT_FILL_PCT]         = (ic_i32)fill_pct;
}

/* ==================== Admission Gate & Eviction Candidate Scoring ==================== */

int ic_ml_decide_admission(
    IC_ML_STATE *ml,
    const ic_i32 features[IC_ML_NUM_FEATURES],
    int in_ghost_shadow,
    int peek_only,
    ic_i32 *out_score
) {
    if (out_score) *out_score = 0;
    if (!ml || !ml->ml_enabled || !ml->model_active) {
        return 1;
    }
    if ((ml->model.flags & IC_ML_MODEL_FLAG_USE_ADMISSION) == 0u) {
        return 1;
    }

    /* Handle level-5 circuit-breaker pause cooldown */
    if (!peek_only && ml->cb_level >= IC_ML_CB_MAX_LEVEL &&
        (ml->model.flags & IC_ML_MODEL_FLAG_CIRCUIT_BREAKER) != 0u) {
        if (ml->cb_pause_remaining > 0u) {
            ml->cb_pause_remaining--;
        }
        if (ml->cb_pause_remaining == 0u) {
            ml->cb_level = IC_ML_CB_MAX_LEVEL - 1u;
            ml->cb_window_bypassed = 0u;
            ml->cb_window_false_bypass = 0u;
            ml->cb_clean_admits = 0u;
            ml_recompute_effective_threshold(ml);
        }
    }

    ic_i32 score = ic_ml_score(&ml->model, features);
    if (out_score) *out_score = score;
    if (!peek_only) {
        ml->stats.total_inferences++;
    }

    /*
     * Hard Kernel Safety Invariants (enforced regardless of user-mode uploaded GBDT weights!):
     *   1. B1/B2 ghost shadow hit -> always auto-admit (prevents double false bypass).
     *   2. Cache fill < 85% -> NEVER bypass while free RAM headroom remains!
     *   3. Recurring block (TinyLFU freq >= 2) -> proven reuse, NEVER bypass!
     *   4. Active boot window -> NEVER bypass small/random OS boot reads (only allow unmistakable
     *      cold multi-block sequential scans >= 32 KiB with freq == 0 & delta <= 3 once fill >= 85%!).
     *   5. Circuit-breaker level 5 -> bypass paused (pure ARC admission).
     */
    int boot_protect = (features[IC_ML_FEAT_IN_BOOT_WINDOW] != 0) &&
                       !(features[IC_ML_FEAT_IO_BLOCKS] >= 2 &&
                         features[IC_ML_FEAT_LBA_DELTA_LOG2] <= 2 &&
                         features[IC_ML_FEAT_FREQ_SKETCH] == 0);
    int admit;
    if (in_ghost_shadow ||
        features[IC_ML_FEAT_FILL_PCT] < 85 ||
        features[IC_ML_FEAT_FREQ_SKETCH] >= 2 ||
        boot_protect) {
        admit = 1;
    } else if ((ml->model.flags & IC_ML_MODEL_FLAG_CIRCUIT_BREAKER) != 0u &&
               ml->cb_level >= IC_ML_CB_MAX_LEVEL) {
        admit = 1;
    } else {
        admit = (score >= ml->effective_admit_thr) ? 1 : 0;
    }

    if (!peek_only) {
        if (admit) {
            ml->stats.admitted++;
            /* Prevent permanent deadlock at cb_level 1..4 when softened threshold admits 100%:
             * after IC_ML_CB_CLEAN_ADMIT_HEAL clean admissions with zero false bypass, step down! */
            if ((ml->model.flags & IC_ML_MODEL_FLAG_CIRCUIT_BREAKER) != 0u &&
                ml->cb_level > 0u && ml->cb_level < IC_ML_CB_MAX_LEVEL) {
                ml->cb_clean_admits++;
                if (ml->cb_clean_admits >= IC_ML_CB_CLEAN_ADMIT_HEAL) {
                    ml->cb_level--;
                    ml->cb_clean_admits = 0u;
                    ml->cb_window_bypassed = 0u;
                    ml->cb_window_false_bypass = 0u;
                    ml_recompute_effective_threshold(ml);
                }
            }
        } else {
            ml->stats.bypassed++;
            if ((ml->model.flags & IC_ML_MODEL_FLAG_CIRCUIT_BREAKER) != 0u) {
                ml->cb_clean_admits = 0u;
                ml->cb_window_bypassed++;
                if (ml->cb_window_bypassed >= IC_ML_CB_EVAL_WINDOW) {
                    if (ml->cb_window_false_bypass * 100u >= ml->cb_window_bypassed * IC_ML_CB_TRIP_PCT) {
                        ml_cb_trip_up(ml);
                    } else {
                        /* Clean scan window (< 5% false bypass) -> heal softened level back down */
                        if (ml->cb_window_false_bypass * 100u < ml->cb_window_bypassed * 5u &&
                            ml->cb_level > 0u) {
                            ml->cb_level--;
                            ml_recompute_effective_threshold(ml);
                        }
                        ml->cb_window_bypassed = 0u;
                        ml->cb_window_false_bypass = 0u;
                    }
                }
            }
        }
    }
    return admit;
}

ic_i32 ic_ml_score_evict_candidate(
    IC_ML_STATE *ml,
    const ic_i32 features[IC_ML_NUM_FEATURES]
) {
    if (!ml || !ml->ml_enabled || !ml->model_active) return 0;
    ml->stats.total_inferences++;
    return ic_ml_score(&ml->model, features);
}

ic_u32 ic_ml_get_evict_k(const IC_ML_STATE *ml) {
    if (!ml || !ml->ml_enabled || !ml->model_active) return 1u;
    if ((ml->model.flags & IC_ML_MODEL_FLAG_USE_EVICTION) == 0u) return 1u;
    /* When circuit-breaker detects active workload turmoil (lvl >= 2), fall back to pure ARC LRU eviction */
    if ((ml->model.flags & IC_ML_MODEL_FLAG_CIRCUIT_BREAKER) != 0u && ml->cb_level >= 2u) {
        return 1u;
    }
    ic_u32 k = ml->model.evict_k;
    if (k < 1u) k = 1u;
    if (k > IC_ML_MAX_EVICT_K) k = IC_ML_MAX_EVICT_K;
    return k;
}

void ic_ml_record_evict_rescue(IC_ML_STATE *ml) {
    if (!ml) return;
    ml->stats.evict_rescues++;
}

void ic_ml_record_shadow_false_bypass(IC_ML_STATE *ml) {
    if (!ml) return;
    ml->stats.shadow_false_bypass++;
    if ((ml->model.flags & IC_ML_MODEL_FLAG_CIRCUIT_BREAKER) == 0u) return;

    ml->cb_clean_admits = 0u;
    ml->cb_window_false_bypass++;
    if (ml->cb_window_false_bypass >= IC_ML_CB_FAST_TRIP_COUNT ||
        (ml->cb_window_bypassed >= IC_ML_CB_MIN_WINDOW &&
         ml->cb_window_false_bypass * 100u >= ml->cb_window_bypassed * IC_ML_CB_TRIP_PCT)) {
        ml_cb_trip_up(ml);
    }
}

void ic_ml_record_prefetch_issued(IC_ML_STATE *ml) {
    if (!ml) return;
    ml->stats.prefetch_issued++;
}

void ic_ml_record_prefetch_hit(IC_ML_STATE *ml) {
    if (!ml) return;
    ml->stats.prefetch_hits++;
}

ic_u64 ic_ml_next_op(IC_ML_STATE *ml) {
    if (!ml) return 0ULL;
    ml->total_ops++;
    return ml->total_ops;
}

ic_u64 ic_ml_total_ops(const IC_ML_STATE *ml) {
    return ml ? ml->total_ops : 0ULL;
}

/* ==================== 4096-Entry Per-Volume Trace Ring Buffer ==================== */

void ic_ml_trace_push(
    IC_ML_STATE *ml,
    ic_u64 block_idx,
    ic_u32 sectors,
    ic_u16 flags,
    ic_u64 reuse_ops,
    ic_u32 zone_pct,
    ic_u32 fill_pct
) {
    if (!ml || !ml->ml_enabled) return;
    const ic_u64 used = ml->ring_head - ml->ring_tail;
    if (used >= IC_ML_TRACE_SAMPLE_START) {
        /* Eviction notifications are never I/O in either the Markov or
         * Belady stream. Suppress only metadata, keeping any real gap
         * pending until a retained I/O can carry it. */
        if ((flags & (IC_ML_EVT_EVICT | IC_ML_EVT_READ | IC_ML_EVT_WRITE)) == IC_ML_EVT_EVICT) {
            if (flags & IC_ML_EVT_GAP_BEFORE) ml->gap_pending = IC_ML_EVT_GAP_BEFORE;
            return;
        }
        /* The worker is the only producer and consumer. Occupancy provides
         * backpressure without a clock read or a lock in the I/O path.
         * Keep demand misses and reuse evidence even in a hot-hit flood. */
        const int demand = (flags & IC_ML_EVT_READ) != 0u &&
            (flags & IC_ML_EVT_BYPASS) == 0u &&
            ((flags & (IC_ML_EVT_MISS | IC_ML_EVT_PARTIAL_HIT | IC_ML_EVT_SHADOW_HIT)) != 0u ||
             (flags & (IC_ML_EVT_HIT | IC_ML_EVT_PREFETCH)) == (IC_ML_EVT_HIT | IC_ML_EVT_PREFETCH));
        if (ml->context_left) {
            /* Once started, retain the entire run across partial drains. */
            --ml->context_left;
        } else if (demand) {
            /* Mixed traffic near saturation can otherwise leave only isolated
             * misses. At most 511 extra records per 2048 high-water demands.
             * A contiguous miss stream needs no additional context. */
            if (used >= IC_ML_TRACE_HIGH_WATER) {
                if (ml->demand_count < IC_ML_TRACE_CONTEXT_EVERY) ++ml->demand_count;
                if (ml->demand_count == IC_ML_TRACE_CONTEXT_EVERY && ml->gap_pending) {
                    ml->demand_count = 0u;
                    ml->context_left = IC_ML_TRACE_SAMPLE_RUN - 1u;
                }
            }
        } else if (used >= IC_ML_TRACE_HIGH_WATER ||
                   (ml->sample_pos++ & (IC_ML_TRACE_SAMPLE_PERIOD - 1u)) >= IC_ML_TRACE_SAMPLE_RUN) {
            /* Carry the boundary across partial drains and empty polls. */
            ml->gap_pending = IC_ML_EVT_GAP_BEFORE;
            return;
        }
    }
    if (used >= (ic_u64)IC_ML_TRACE_RING_CAPACITY) {
        ml->ring_tail++;
        ml->stats.trace_dropped++;
    }

    IC_ML_TRACE_EVENT *ev = &ml->ring[ml->ring_head & (ic_u64)IC_ML_TRACE_RING_MASK];
    ev->block_idx = block_idx;
    ev->sectors   = (sectors == 0u) ? 1u : ((sectors > 65535u) ? 65535u : (ic_u16)sectors);
    ev->flags     = (ic_u16)(flags | ml->gap_pending);
    ml->gap_pending = 0u;
    if (reuse_ops == (~0ULL) || reuse_ops >= 65535ULL) {
        ev->delta_ops_bucket = 0xFFFFu;
    } else {
        ev->delta_ops_bucket = (ic_u16)reuse_ops;
    }
    ev->zone_pct  = (zone_pct > 100u) ? 100u : (ic_u8)zone_pct;
    ev->reserved  = (fill_pct > 100u) ? 100u : (ic_u8)fill_pct;
    ml->ring_head++;
}

ic_u32 ic_ml_trace_drain(
    IC_ML_STATE *ml,
    IC_ML_TRACE_EVENT *out_events,
    ic_u32 max_entries
) {
    if (!ml || !out_events || max_entries == 0u) return 0u;
    ic_u64 avail = ml->ring_head - ml->ring_tail;
    ic_u32 take = (avail < (ic_u64)max_entries) ? (ic_u32)avail : max_entries;

#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (ic_u32 i = 0u; i < take; ++i) {
        const IC_ML_TRACE_EVENT *src = &ml->ring[(ml->ring_tail + (ic_u64)i) & (ic_u64)IC_ML_TRACE_RING_MASK];
        IC_ML_TRACE_EVENT *dst = &out_events[i];
        dst->block_idx        = src->block_idx;
        dst->sectors          = src->sectors;
        dst->flags            = src->flags;
        dst->delta_ops_bucket = src->delta_ops_bucket;
        dst->zone_pct         = src->zone_pct;
        dst->reserved         = src->reserved;
    }
    ml->ring_tail += (ic_u64)take;
    if (avail - take < IC_ML_TRACE_SAMPLE_START) {
        /* A new pressure episode starts with a full ordinary window. A
         * pending gap must still mark the first event after the drain. */
        ml->sample_pos = 0u;
        ml->demand_count = 0u;
        ml->context_left = 0u;
    }
    return take;
}

void ic_ml_get_stats(const IC_ML_STATE *ml, IC_ML_STATS *out_stats) {
    if (!out_stats) return;
    ml_zero_u32(out_stats, (ic_u32)(sizeof(IC_ML_STATS) / 4u));
    if (!ml) return;

    out_stats->volume_id           = 0u;
    out_stats->ml_enabled          = ml->ml_enabled ? 1u : 0u;
    out_stats->model_version       = ml->model.version;
    out_stats->model_active        = ml->model_active ? 1u : 0u;
    out_stats->effective_admit_thr = ml->effective_admit_thr;
    out_stats->circuit_breaker_lvl = ml->cb_level;
    out_stats->trace_dropped       = ml->stats.trace_dropped;
    out_stats->admitted            = ml->stats.admitted;
    out_stats->bypassed            = ml->stats.bypassed;
    out_stats->shadow_false_bypass = ml->stats.shadow_false_bypass;
    out_stats->evict_rescues       = ml->stats.evict_rescues;
    out_stats->prefetch_issued     = ml->stats.prefetch_issued;
    out_stats->prefetch_hits       = ml->stats.prefetch_hits;
    out_stats->total_inferences    = ml->stats.total_inferences;
}

#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", on)
#endif
