#ifndef ANERTIA_ML_CACHE_H
#define ANERTIA_ML_CACHE_H

#include "cache_platform.h"

/*
 * Anertia "Control-Plane ML, O(1) Integer Data-Plane" Cache Engine
 *
 * Strict Kernel-Mode Invariants:
 *   - 100% pure integer arithmetic (ic_i32 / ic_u32 / ic_i64 / ic_u64).
 *   - ZERO floating-point, SSE, AVX, or NEON instructions in compiled object code.
 *   - O(1) bounded inference (< 200 ns/call): tree_count <= 16, depth <= 4.
 *   - Stack frame strictly <= 512 B (passes -Wframe-larger-than=1024 on ARM64 & x64).
 *   - Zero internal locks (exclusively owned by per-volume PASSIVE_LEVEL worker thread).
 */

/* 64 KiB 4-bit saturating 2-hash Count-Min TinyLFU sketch */
#define IC_ML_SKETCH_BYTES           65536u
#define IC_ML_SKETCH_ROW_BYTES       32768u
#define IC_ML_SKETCH_ROW_SLOTS       65536u /* 2 nibbles/byte -> 65,536 4-bit counters per row */
#define IC_ML_SKETCH_HALVE_INTERVAL  65536u /* Periodic halving every 64K accesses */
#define IC_ML_STREAM_TRACKER_SLOTS   8u     /* Interleaved sequential stream tracker */

/* Online safety circuit-breaker tuning (guarantees ML never regresses below pure ARC) */
#define IC_ML_CB_MAX_LEVEL           5u     /* Level 5 = bypass paused (pure ARC admission) */
#define IC_ML_CB_MIN_WINDOW          16u    /* Min bypasses before evaluating rate */
#define IC_ML_CB_EVAL_WINDOW         64u    /* Rolling evaluation / healing window */
#define IC_ML_CB_TRIP_PCT            15u    /* >= 15% shadow_false_bypass rate trips level up */
#define IC_ML_CB_FAST_TRIP_COUNT     8u     /* Immediate trip on burst of >= 8 false bypasses */
#define IC_ML_CB_PAUSE_COOLDOWN_OPS  4096u  /* Cooldown ops before level 5 probes level 4 */
#define IC_ML_CB_CLEAN_ADMIT_HEAL    1024u  /* Clean admits without false bypass to heal lvl 1..4 */

/* 64 KiB TinyLFU frequency sketch (8-byte aligned for scalar 64-bit SWAR halving) */
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4201) /* C11 anonymous union for 8-byte alignment */
#endif
typedef struct _IC_ML_SKETCH {
    union {
        ic_u8  counters[IC_ML_SKETCH_BYTES];
        ic_u64 counters_u64[IC_ML_SKETCH_BYTES / 8u];
    };
    ic_u32 access_count;
    ic_u32 halve_count;
    ic_u32 halve_interval; /* 0 = default IC_ML_SKETCH_HALVE_INTERVAL (65536) */
} IC_ML_SKETCH;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

/* Opaque per-volume ML data-plane engine state */
typedef struct _IC_ML_STATE IC_ML_STATE;

/* ==================== Pure-Integer Math & Feature Helpers ==================== */

ic_u32 ic_ml_ilog2_u64(ic_u64 v);
ic_u32 ic_ml_compute_zone_pct(ic_u64 block_idx, ic_u64 total_blocks);
ic_u32 ic_ml_clamp_io_blocks(ic_u32 byte_len);

/* ==================== Model Validation, Default Builder & O(1) Inference ==================== */

ic_u32    ic_ml_model_compute_crc32c(const IC_ML_MODEL_BLOB *blob);
IC_RESULT ic_ml_validate_model(const IC_ML_MODEL_BLOB *blob);
void      ic_ml_init_default_model(IC_ML_MODEL_BLOB *out_blob);

/* Pure-integer O(1) fixed-point Q10 GBDT score (higher = higher predicted reuse value) */
ic_i32    ic_ml_score(const IC_ML_MODEL_BLOB *model, const ic_i32 features[IC_ML_NUM_FEATURES]);

/* ==================== TinyLFU Sketch Direct API ==================== */

void  ic_ml_sketch_reset(IC_ML_SKETCH *sk);
void  ic_ml_sketch_increment(IC_ML_SKETCH *sk, ic_u64 block_idx);
ic_u8 ic_ml_sketch_estimate(const IC_ML_SKETCH *sk, ic_u64 block_idx);

/* ==================== Engine Lifecycle & Control-Plane Hooks ==================== */

IC_ML_STATE *ic_ml_create(void);
void         ic_ml_destroy(IC_ML_STATE *ml);
void         ic_ml_reset_runtime(IC_ML_STATE *ml);
void         ic_ml_set_cache_capacity(IC_ML_STATE *ml, ic_u32 target_blocks);

void         ic_ml_set_enabled(IC_ML_STATE *ml, int enabled);
int          ic_ml_is_enabled(const IC_ML_STATE *ml);
IC_RESULT    ic_ml_set_model(IC_ML_STATE *ml, const IC_ML_MODEL_BLOB *blob);
void         ic_ml_reset_default_model(IC_ML_STATE *ml);

const IC_ML_MODEL_BLOB *ic_ml_get_model(const IC_ML_STATE *ml);
IC_ML_SKETCH           *ic_ml_get_sketch(IC_ML_STATE *ml);

/* ==================== Fast-Path Decision & Telemetry Hooks ==================== */

/* Track up to 8 concurrent sequential streams & return IC_ML_FEAT_LBA_DELTA_LOG2 [0..31] */
ic_u32 ic_ml_track_lba_delta_log2(IC_ML_STATE *ml, ic_u64 block_idx, int commit_update);

/* Extract the 8 canonical integer features matching shared/anertia_ioctl.h */
void ic_ml_extract_features(
    const IC_ML_STATE *ml,
    ic_u64 block_idx,
    ic_u32 io_blocks,
    ic_u32 is_write,
    ic_u64 total_blocks,
    ic_u32 lba_delta_log2,
    ic_u64 reuse_ops,       /* (~0ULL) if never seen in ghost/L1 */
    ic_u32 in_boot_window,
    ic_u32 fill_pct,
    ic_i32 out_features[IC_ML_NUM_FEATURES]
);

/* Cold read miss admission gate: returns 1 = ADMIT, 0 = BYPASS.
 * When peek_only != 0, evaluates without mutating counters or circuit breaker. */
int ic_ml_decide_admission(
    IC_ML_STATE *ml,
    const ic_i32 features[IC_ML_NUM_FEATURES],
    int in_ghost_shadow,
    int peek_only,
    ic_i32 *out_score
);

/* Score a resident tail block candidate for k-way Belady eviction rescue */
ic_i32 ic_ml_score_evict_candidate(
    IC_ML_STATE *ml,
    const ic_i32 features[IC_ML_NUM_FEATURES]
);

ic_u32 ic_ml_get_evict_k(const IC_ML_STATE *ml);
void   ic_ml_record_evict_rescue(IC_ML_STATE *ml);
void   ic_ml_record_shadow_false_bypass(IC_ML_STATE *ml);
void   ic_ml_record_prefetch_issued(IC_ML_STATE *ml);
void   ic_ml_record_prefetch_hit(IC_ML_STATE *ml);
ic_u64 ic_ml_next_op(IC_ML_STATE *ml);
ic_u64 ic_ml_total_ops(const IC_ML_STATE *ml);

/* Capture complete 512-I/O windows for 256 labels with a 256-op horizon.
 * Dropped eviction metadata doesn't consume this I/O budget.
 * Ordinary events keep the 1/16 sampling rate at moderate pressure.
 * At high pressure only demand I/O can earn another context window.
 * trace_dropped counts actual FIFO overwrites, not intentional sampling. */
#define IC_ML_TRACE_SAMPLE_START   (IC_ML_TRACE_RING_CAPACITY / 2u)
#define IC_ML_TRACE_HIGH_WATER     (IC_ML_TRACE_RING_CAPACITY * 3u / 4u)
#define IC_ML_TRACE_SAMPLE_PERIOD  8192u
#define IC_ML_TRACE_SAMPLE_RUN     512u
#define IC_ML_TRACE_CONTEXT_EVERY  2048u

/* Lock-free 4096-entry per-volume trace ring buffer */
void ic_ml_trace_push(
    IC_ML_STATE *ml,
    ic_u64 block_idx,
    ic_u32 sectors,
    ic_u16 flags,
    ic_u64 reuse_ops,
    ic_u32 zone_pct,
    ic_u32 fill_pct
);
ic_u32 ic_ml_trace_drain(
    IC_ML_STATE *ml,
    IC_ML_TRACE_EVENT *out_events,
    ic_u32 max_entries
);

/* Snapshot ML statistics */
void ic_ml_get_stats(const IC_ML_STATE *ml, IC_ML_STATS *out_stats);

#endif /* ANERTIA_ML_CACHE_H */
