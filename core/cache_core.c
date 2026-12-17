#include "cache_core.h"
#include "cow_log.h"
#include "crc32c_s8.h"

/* ==================== Fast Slicing-by-8 Castagnoli CRC32C ==================== */

ic_u32 ic_crc32c_update(ic_u32 crc, const void *data, ic_u64 len) {
    if (!data || len == 0u) return crc;
    const ic_u8 *p = (const ic_u8 *)data;
    ic_u32 c = ~crc;
    while (len >= 8u) {
        ic_u64 v;
        memcpy(&v, p, 8u);
        ic_u32 w0 = (ic_u32)v ^ c;
        ic_u32 w1 = (ic_u32)(v >> 32);
        c = k_crc32c_s8[7][w0 & 0xFFu] ^
            k_crc32c_s8[6][(w0 >> 8) & 0xFFu] ^
            k_crc32c_s8[5][(w0 >> 16) & 0xFFu] ^
            k_crc32c_s8[4][(w0 >> 24) & 0xFFu] ^
            k_crc32c_s8[3][w1 & 0xFFu] ^
            k_crc32c_s8[2][(w1 >> 8) & 0xFFu] ^
            k_crc32c_s8[1][(w1 >> 16) & 0xFFu] ^
            k_crc32c_s8[0][(w1 >> 24) & 0xFFu];
        p += 8u;
        len -= 8u;
    }
    while (len > 0u) {
        c = (c >> 8) ^ k_crc32c_s8[0][(c ^ (ic_u32)(*p++)) & 0xFFu];
        len--;
    }
    return ~c;
}

#define IC_HASH_MIN_BUCKETS    1024u
#define IC_HASH_MAX_BUCKETS    262144u /* 256K buckets -> O(1) even at 4.5 GB (294K blocks) */
#define IC_GHOST_BUCKETS       8192u
#define IC_GHOST_MASK          (IC_GHOST_BUCKETS - 1u)

typedef enum _IC_ARC_LIST {
    IC_LIST_NONE = 0,
    IC_LIST_T1   = 1,
    IC_LIST_T2   = 2
} IC_ARC_LIST;

#define IC_BLK_FLAG_HP_VISITED     (1u << 0)
#define IC_BLK_FLAG_PREFETCHED     (1u << 1)
#define IC_BLK_FLAG_LAST_WRITE     (1u << 2)
#define IC_BLK_FLAG_IDLE_HINT      (1u << 4) /* Not promoted by a live access */
#define IC_BLK_FLAG_HOTPACK_SEALED (1u << 3) /* Exported into current HotPack seal */

typedef struct _IC_BLOCK {
    ic_u64 block_idx;
    ic_u32 valid_mask;
    ic_u32 dirty_mask;
    ic_u64 first_dirty_ms;
    ic_u64 last_access_op;
    ic_u16 last_io_blocks;
    ic_u8  last_lba_delta_log2;
    ic_u8  list_id;
    ic_u8  in_dirty_list;
    ic_u8  rescue_count; /* Bounded tail-rescue count (reset on any hit; capped at evict_k - 1) */
    ic_u16 reserved; /* IC_BLK_FLAG_* bitmask */
    ic_u8 *data;

    struct _IC_BLOCK *hash_next;
    struct _IC_BLOCK *lru_prev;
    struct _IC_BLOCK *lru_next;
    struct _IC_BLOCK *dirty_prev;
    struct _IC_BLOCK *dirty_next;
} IC_BLOCK;

typedef struct _IC_GHOST {
    ic_u64 block_idx;
    ic_u64 op_seq;
    ic_u8  is_b2;
    ic_u8  was_bypassed;
    struct _IC_GHOST *hash_next;
    struct _IC_GHOST *lru_prev;
    struct _IC_GHOST *lru_next;
} IC_GHOST;

typedef struct _IC_BLOCK_LIST {
    IC_BLOCK *head; /* MRU */
    IC_BLOCK *tail; /* LRU */
    ic_u32    count;
} IC_BLOCK_LIST;

typedef struct _IC_GHOST_LIST {
    IC_GHOST *head;
    IC_GHOST *tail;
    ic_u32    count;
} IC_GHOST_LIST;

struct _IC_CACHE {
    IC_CONFIG   cfg;
    IC_DISK_OPS ops;
    IC_COW_LOG *cow;

    ic_u64 created_ms;
    ic_u32 hash_buckets;
    ic_u32 hash_mask;
    IC_BLOCK **hash_table;

    /* Adaptive Replacement Cache (ARC) */
    IC_BLOCK_LIST t1;
    IC_BLOCK_LIST t2;
    IC_GHOST_LIST b1;
    IC_GHOST_LIST b2;
    IC_GHOST *ghost_table[IC_GHOST_BUCKETS];
    ic_u32 arc_p; /* Target size of T1 (0 .. cfg.target_blocks) */

    /* Dedicated dirty list for O(D) elevator flush */
    IC_BLOCK *dirty_head;
    IC_BLOCK *dirty_tail;
    ic_u32    dirty_count;

    /* Scratch buffer for coalesced elevator writes (256 KiB) & 16 KiB I/O scratch (zero kernel stack bloat!) */
    ic_u8 *flush_buf;
    ic_u8 *io_scratch_buf;

    /* Boot hotset tracer (first 60s unique read blocks) */
    ic_u64 *boot_trace;
    ic_u32  boot_trace_count;
    ic_u32  boot_trace_cap;

    /* Verified source LBAs in saved order, consumed by the volume worker. */
    ic_u64 *hint_blocks;
    ic_u32  hint_next;
    ic_u32  hint_count;
    ic_u64  hint_created_ms;

    /* Control-Plane ML / Integer Data-Plane engine (owned by worker thread, zero locks!) */
    IC_ML_STATE *ml;

    /* Set to 1 if any block exported into the current HotPack seal was later evicted from L1 */
    ic_u8        hotpack_sealed_evicted;

    IC_STATS stats;
};

/* ==================== Auto RAM Budget Policy ==================== */

IC_RAM_BUDGET ic_compute_auto_ram_budget(ic_u64 total_physical_ram_bytes, ic_u32 active_hdd_count) {
    IC_RAM_BUDGET b;
    ic_u64 ram_mb = total_physical_ram_bytes / (1024ULL * 1024ULL);
    if (active_hdd_count == 0) active_hdd_count = 1;

    ic_u64 max_mb, target_mb, min_mb;
    if (ram_mb <= 4608ULL) {
        /* 4 GB class system: conservative NonPagedPoolNx cap */
        max_mb = 384ULL;
        target_mb = 256ULL;
        min_mb = 64ULL;
    } else if (ram_mb <= 10240ULL) {
        /* 8 GB class system */
        max_mb = 1024ULL;
        target_mb = 768ULL;
        min_mb = 128ULL;
    } else if (ram_mb <= 20480ULL) {
        /* 16 GB class system: min(20% RAM, 2.0 GiB) NonPagedPoolNx cap */
        max_mb = ram_mb / 5ULL;
        if (max_mb > 2048ULL) max_mb = 2048ULL;
        target_mb = (max_mb * 75ULL) / 100ULL; /* 1536 MiB @ 16 GB */
        min_mb = 256ULL;
    } else {
        /* 32 GB+ system: up to 20% of RAM strictly capped at 4.0 GiB NonPagedPoolNx */
        max_mb = ram_mb / 5ULL;
        if (max_mb > 4096ULL) max_mb = 4096ULL;
        target_mb = (max_mb * 80ULL) / 100ULL;
        min_mb = 512ULL;
    }

    ic_u64 per_max_mb    = max_mb / active_hdd_count;
    ic_u64 per_target_mb = target_mb / active_hdd_count;
    ic_u64 per_min_mb    = min_mb / active_hdd_count;

    /* Guarantee active_hdd_count * per_min_mb <= global max_mb even on 16+ partitions */
    ic_u64 floor_cap = max_mb / active_hdd_count;
    if (floor_cap < 16ULL) floor_cap = 16ULL;
    ic_u64 desired_floor = (floor_cap < 64ULL) ? floor_cap : 64ULL;
    if (per_min_mb < desired_floor) per_min_mb = desired_floor;
    if (per_min_mb > floor_cap) per_min_mb = floor_cap;
    if (per_target_mb < per_min_mb) per_target_mb = per_min_mb;
    if (per_max_mb < per_target_mb) per_max_mb = per_target_mb;

    b.max_blocks    = (ic_u32)((per_max_mb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE);
    b.target_blocks = (ic_u32)((per_target_mb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE);
    b.min_blocks    = (ic_u32)((per_min_mb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE);
    return b;
}

/* ==================== Internal Helpers ==================== */

static void discard_cached_block(IC_CACHE *c, IC_BLOCK *blk);

static ic_u32 hash_u64(ic_u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (ic_u32)x;
}

static ic_u64 cache_now_ms(const IC_CACHE *c) {
    return c->ops.now_ms ? c->ops.now_ms(c->ops.ctx) : 0ULL;
}

static ic_u32 make_sector_mask(ic_u32 start_sec, ic_u32 count) {
    if (count >= 32u) return IC_FULL_BLOCK_MASK;
    if (count == 0u) return 0u;
    return ((1u << count) - 1u) << start_sec;
}

static int range_within_volume(ic_u64 volume_bytes, ic_u64 byte_offset, ic_u32 len) {
    return (byte_offset <= volume_bytes) && ((ic_u64)len <= (volume_bytes - byte_offset));
}

static ic_u32 expand_mask_to_sector_size(ic_u32 mask, ic_u32 sector_size) {
    if (sector_size <= IC_SECTOR_SIZE || mask == 0u) return mask;
    ic_u32 out = 0u;
    for (ic_u32 g = 0u; g < 4u; ++g) {
        ic_u32 gmask = 0xFFu << (g * 8u);
        if ((mask & gmask) != 0u) out |= gmask;
    }
    return out;
}

static IC_RESULT read_sectors_from_disk(IC_CACHE *c, ic_u64 block_idx, ic_u32 mask, ic_u8 *block_buf);

static ic_u32 choose_bucket_count(ic_u32 max_blocks) {
    ic_u32 b = IC_HASH_MIN_BUCKETS;
    while (b < max_blocks && b < IC_HASH_MAX_BUCKETS) {
        b <<= 1;
    }
    return b;
}

static void blist_push_head(IC_BLOCK_LIST *lst, IC_BLOCK *blk, ic_u8 list_id) {
    blk->list_id = list_id;
    blk->lru_prev = NULL;
    blk->lru_next = lst->head;
    if (lst->head) lst->head->lru_prev = blk;
    else lst->tail = blk;
    lst->head = blk;
    lst->count++;
}

static void blist_remove(IC_BLOCK_LIST *lst, IC_BLOCK *blk) {
    if (blk->lru_prev) blk->lru_prev->lru_next = blk->lru_next;
    else lst->head = blk->lru_next;
    if (blk->lru_next) blk->lru_next->lru_prev = blk->lru_prev;
    else lst->tail = blk->lru_prev;
    blk->lru_prev = NULL;
    blk->lru_next = NULL;
    blk->list_id = IC_LIST_NONE;
    if (lst->count > 0) lst->count--;
}

static void dirty_list_add(IC_CACHE *c, IC_BLOCK *blk, ic_u64 now) {
    if (blk->in_dirty_list) return;
    blk->in_dirty_list = 1;
    blk->first_dirty_ms = now;
    blk->dirty_prev = c->dirty_tail;
    blk->dirty_next = NULL;
    if (c->dirty_tail) c->dirty_tail->dirty_next = blk;
    else c->dirty_head = blk;
    c->dirty_tail = blk;
    c->dirty_count++;
}

static void dirty_list_remove(IC_CACHE *c, IC_BLOCK *blk) {
    if (!blk->in_dirty_list) return;
    if (blk->dirty_prev) blk->dirty_prev->dirty_next = blk->dirty_next;
    else c->dirty_head = blk->dirty_next;
    if (blk->dirty_next) blk->dirty_next->dirty_prev = blk->dirty_prev;
    else c->dirty_tail = blk->dirty_prev;
    blk->dirty_prev = NULL;
    blk->dirty_next = NULL;
    blk->in_dirty_list = 0;
    blk->first_dirty_ms = 0;
    if (c->dirty_count > 0) c->dirty_count--;
}

static IC_BLOCK *block_hash_find(const IC_CACHE *c, ic_u64 block_idx) {
    ic_u32 h = hash_u64(block_idx) & c->hash_mask;
    IC_BLOCK *b = c->hash_table[h];
    while (b) {
        if (b->block_idx == block_idx) return b;
        b = b->hash_next;
    }
    return NULL;
}

static void block_hash_insert(IC_CACHE *c, IC_BLOCK *blk) {
    ic_u32 h = hash_u64(blk->block_idx) & c->hash_mask;
    blk->hash_next = c->hash_table[h];
    c->hash_table[h] = blk;
}

static void block_hash_remove(IC_CACHE *c, IC_BLOCK *blk) {
    ic_u32 h = hash_u64(blk->block_idx) & c->hash_mask;
    IC_BLOCK **pp = &c->hash_table[h];
    while (*pp) {
        if (*pp == blk) {
            *pp = blk->hash_next;
            blk->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

/* ==================== ARC Ghost Lists (B1 / B2) ==================== */

static IC_GHOST *ghost_find(const IC_CACHE *c, ic_u64 block_idx) {
    ic_u32 h = hash_u64(block_idx) & IC_GHOST_MASK;
    IC_GHOST *g = c->ghost_table[h];
    while (g) {
        if (g->block_idx == block_idx) return g;
        g = g->hash_next;
    }
    return NULL;
}

static void ghost_remove(IC_CACHE *c, IC_GHOST *g) {
    IC_GHOST_LIST *lst = g->is_b2 ? &c->b2 : &c->b1;
    if (g->lru_prev) g->lru_prev->lru_next = g->lru_next;
    else lst->head = g->lru_next;
    if (g->lru_next) g->lru_next->lru_prev = g->lru_prev;
    else lst->tail = g->lru_prev;
    if (lst->count > 0) lst->count--;

    ic_u32 h = hash_u64(g->block_idx) & IC_GHOST_MASK;
    IC_GHOST **pp = &c->ghost_table[h];
    while (*pp) {
        if (*pp == g) {
            *pp = g->hash_next;
            break;
        }
        pp = &(*pp)->hash_next;
    }
    ic_free(g, IC_POOL_TAG_META);
}

static void ghost_add_ex(IC_CACHE *c, ic_u64 block_idx, ic_u8 is_b2, ic_u8 was_bypassed, ic_u64 op_seq) {
    IC_GHOST *existing = ghost_find(c, block_idx);
    if (existing) ghost_remove(c, existing);

    IC_GHOST_LIST *lst = is_b2 ? &c->b2 : &c->b1;
    ic_u32 cap = c->cfg.target_blocks;
    if (cap < 16u) cap = 16u;
    if (cap > 32768u) cap = 32768u;
    while (lst->count >= cap && lst->tail != NULL) {
        ghost_remove(c, lst->tail);
    }

    IC_GHOST *g = (IC_GHOST *)ic_alloc_zero(sizeof(IC_GHOST), IC_POOL_TAG_META);
    if (!g) return;
    g->block_idx = block_idx;
    g->op_seq = op_seq;
    g->is_b2 = is_b2;
    g->was_bypassed = was_bypassed;
    g->lru_next = lst->head;
    if (lst->head) lst->head->lru_prev = g;
    else lst->tail = g;
    lst->head = g;
    lst->count++;

    ic_u32 h = hash_u64(block_idx) & IC_GHOST_MASK;
    g->hash_next = c->ghost_table[h];
    c->ghost_table[h] = g;
}

static ic_u64 cache_total_blocks(const IC_CACHE *c) {
    ic_u64 tb = c->cfg.volume_bytes >> IC_BLOCK_SHIFT;
    return (tb == 0ULL) ? 1ULL : tb;
}

static ic_u32 cache_fill_pct(const IC_CACHE *c) {
    ic_u32 live = c->t1.count + c->t2.count;
    if (c->cfg.target_blocks == 0u) return 100u;
    ic_u32 pct = (ic_u32)(((ic_u64)live * 100ULL) / (ic_u64)c->cfg.target_blocks);
    return (pct > 100u) ? 100u : pct;
}

static ic_u32 cache_in_boot_window(const IC_CACHE *c) {
    if (c->cfg.boot_trace_window_ms == 0u) return 0u;
    ic_u64 now = cache_now_ms(c);
    if (now >= c->created_ms && (now - c->created_ms) <= (ic_u64)c->cfg.boot_trace_window_ms) {
        return 1u;
    }
    return 0u;
}

/* Report parent-request sector count in trace so userspace GBDT (ev.Sectors + 31) >> 5 matches kernel io_blocks */
static ic_u32 ml_trace_sectors(ic_u32 io_blocks, ic_u32 sec_cnt) {
    return (io_blocks > 1u) ? (io_blocks << (IC_BLOCK_SHIFT - IC_SECTOR_SHIFT)) : sec_cnt;
}

static void cache_ml_on_read_hit(IC_CACHE *c, IC_BLOCK *blk, ic_u32 io_blocks, ic_u32 sec_cnt, int is_partial) {
    if (!c->ml) return;
    int prefetched = (blk->reserved & IC_BLK_FLAG_PREFETCHED) != 0u;
    if (prefetched) {
        blk->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_PREFETCHED);
        ic_ml_record_prefetch_hit(c->ml);
    }
    ic_u64 op = ic_ml_next_op(c->ml);
    ic_u64 reuse_ops = (blk->last_access_op != 0ULL && op > blk->last_access_op)
                       ? (op - blk->last_access_op) : (~0ULL);
    ic_u32 dlog2 = ic_ml_track_lba_delta_log2(c->ml, blk->block_idx, 1);
    ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), blk->block_idx);

    blk->last_access_op = op;
    blk->last_io_blocks = (ic_u16)io_blocks;
    blk->last_lba_delta_log2 = (ic_u8)dlog2;
    blk->rescue_count = 0u;
    blk->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_LAST_WRITE);

    ic_u32 in_boot = cache_in_boot_window(c);
    ic_u16 ev_flags = (ic_u16)(IC_ML_EVT_READ | (is_partial ? IC_ML_EVT_PARTIAL_HIT : IC_ML_EVT_HIT));
    if (in_boot) ev_flags |= IC_ML_EVT_BOOT_WINDOW;
    if (prefetched) ev_flags |= IC_ML_EVT_PREFETCH;
    ic_ml_trace_push(
        c->ml,
        blk->block_idx,
        ml_trace_sectors(io_blocks, sec_cnt),
        ev_flags,
        reuse_ops,
        ic_ml_compute_zone_pct(blk->block_idx, cache_total_blocks(c)),
        cache_fill_pct(c)
    );
}

static void cache_ml_on_write_access(IC_CACHE *c, IC_BLOCK *blk, ic_u64 bidx, ic_u32 io_blocks, ic_u32 sec_cnt, int is_hit) {
    if (!c->ml) return;
    ic_u64 op = ic_ml_next_op(c->ml);
    ic_u64 reuse_ops = (~0ULL);
    if (blk != NULL && blk->last_access_op != 0ULL && op > blk->last_access_op) {
        reuse_ops = op - blk->last_access_op;
    }
    ic_u32 dlog2 = ic_ml_track_lba_delta_log2(c->ml, bidx, 1);
    ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), bidx);

    if (blk != NULL) {
        blk->last_access_op = op;
        blk->last_io_blocks = (ic_u16)io_blocks;
        blk->last_lba_delta_log2 = (ic_u8)dlog2;
        blk->rescue_count = 0u;
        blk->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_PREFETCHED);
        blk->reserved |= IC_BLK_FLAG_LAST_WRITE;
    }

    ic_u32 in_boot = cache_in_boot_window(c);
    ic_u16 ev_flags = (ic_u16)(IC_ML_EVT_WRITE | (is_hit ? IC_ML_EVT_HIT : IC_ML_EVT_MISS));
    if (in_boot) ev_flags |= IC_ML_EVT_BOOT_WINDOW;
    ic_ml_trace_push(
        c->ml,
        bidx,
        ml_trace_sectors(io_blocks, sec_cnt),
        ev_flags,
        reuse_ops,
        ic_ml_compute_zone_pct(bidx, cache_total_blocks(c)),
        cache_fill_pct(c)
    );
}

/*
 * TinyLFU Victim-Value Guard:
 * Only bypass cold single-block sequential reads when T2 genuinely holds a dominant warm
 * recurring working set worth protecting (T2 >= 50% of target_blocks and >= 3/4 of T2 tail
 * candidates have TinyLFU freq >= 2). Prevents Pass-1 bypass after uniform-random churn!
 */
static int cache_has_warm_working_set(const IC_CACHE *c) {
    if (!c || !c->ml) return 0;
    ic_u32 min_t2 = c->cfg.target_blocks / 2u;
    if (min_t2 < 4u) min_t2 = 4u;
    if (c->t2.count < min_t2) return 0;

    const IC_ML_SKETCH *sk = ic_ml_get_sketch(c->ml);
    ic_u32 warm = 0u;
    ic_u32 checked = 0u;
    const IC_BLOCK *b = c->t2.tail;
    while (b != NULL && checked < 4u) {
        if (ic_ml_sketch_estimate(sk, b->block_idx) >= 2u) {
            warm++;
        }
        checked++;
        b = b->lru_prev;
    }
    return (checked > 0u && warm * 4u >= checked * 3u) ? 1 : 0;
}

/*
 * Evaluate cold read miss against ML admission gate (returns 1 = ADMIT, 0 = BYPASS).
 * When ml_enabled == 0, strictly returns 1 (100% pure ARC parity) while recording passive trace.
 */
static int cache_ml_eval_read_miss(
    IC_CACHE *c,
    ic_u64 bidx,
    ic_u32 io_blocks,
    ic_u32 sec_cnt,
    ic_u64 *out_op,
    ic_u32 *out_dlog2
) {
    if (out_op) *out_op = 0ULL;
    if (out_dlog2) *out_dlog2 = 31u;
    if (!c->ml) return 1;

    ic_u64 op = ic_ml_next_op(c->ml);
    ic_u32 dlog2 = ic_ml_track_lba_delta_log2(c->ml, bidx, 1);
    if (out_op) *out_op = op;
    if (out_dlog2) *out_dlog2 = dlog2;

    IC_GHOST *g = ghost_find(c, bidx);
    ic_u64 reuse_ops = (~0ULL);
    int in_ghost = 0;
    int was_shadow_bypass = 0;
    if (g != NULL) {
        in_ghost = 1;
        reuse_ops = (g->op_seq != 0ULL && op > g->op_seq) ? (op - g->op_seq) : 1ULL;
        was_shadow_bypass = (g->was_bypassed != 0u) ? 1 : 0;
    }

    ic_u64 total_blks = cache_total_blocks(c);
    ic_u32 zone_pct = ic_ml_compute_zone_pct(bidx, total_blks);
    ic_u32 fill_pct = cache_fill_pct(c);
    ic_u32 in_boot = cache_in_boot_window(c);

    ic_u32 trace_secs = ml_trace_sectors(io_blocks, sec_cnt);
    if (!ic_ml_is_enabled(c->ml)) {
        ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), bidx);
        ic_u16 ev_flags = (ic_u16)(IC_ML_EVT_READ | IC_ML_EVT_MISS);
        if (in_boot) ev_flags |= IC_ML_EVT_BOOT_WINDOW;
        ic_ml_trace_push(c->ml, bidx, trace_secs, ev_flags, reuse_ops, zone_pct, fill_pct);
        return 1;
    }

    if (was_shadow_bypass) {
        ic_ml_record_shadow_false_bypass(c->ml);
    }

    /* Extract 8 pure-integer features BEFORE incrementing TinyLFU so 1st-touch sees freq == 0! */
    ic_i32 feats[IC_ML_NUM_FEATURES];
    ic_ml_extract_features(c->ml, bidx, io_blocks, 0u, total_blks, dlog2, reuse_ops, in_boot, fill_pct, feats);

    /* Guard single-block cold sequential bypass: only reject when T2 actually holds a warm working set! */
    int protect_warm = (io_blocks >= 2u) ? 1 : cache_has_warm_working_set(c);
    int force_admit = (in_ghost || !protect_warm) ? 1 : 0;
    int admit = ic_ml_decide_admission(c->ml, feats, force_admit, 0, NULL);

    /* Always update TinyLFU sketch so any 2nd touch sees freq >= 1 */
    ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), bidx);

    ic_u16 ev_flags = (ic_u16)(IC_ML_EVT_READ | IC_ML_EVT_MISS);
    if (in_boot) ev_flags |= IC_ML_EVT_BOOT_WINDOW;
    if (!admit) {
        /* Shadow track bypassed block in B1 so re-accesses count as shadow_false_bypass & auto-admit! */
        ghost_add_ex(c, bidx, 0u, 1u, op);
        ev_flags |= IC_ML_EVT_BYPASS;
        ic_ml_trace_push(c->ml, bidx, trace_secs, ev_flags, reuse_ops, zone_pct, fill_pct);
        return 0;
    }

    if (was_shadow_bypass) {
        ev_flags |= IC_ML_EVT_SHADOW_HIT;
    }
    ic_ml_trace_push(c->ml, bidx, trace_secs, ev_flags, reuse_ops, zone_pct, fill_pct);
    return 1;
}

static void arc_promote_hit(IC_CACHE *c, IC_BLOCK *blk) {
    blk->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_IDLE_HINT);
    if (blk->list_id == IC_LIST_T1) {
        blist_remove(&c->t1, blk);
        blist_push_head(&c->t2, blk, IC_LIST_T2);
    } else if (blk->list_id == IC_LIST_T2 && c->t2.head != blk) {
        blist_remove(&c->t2, blk);
        blist_push_head(&c->t2, blk, IC_LIST_T2);
    }
}

static void boot_trace_record(IC_CACHE *c, ic_u64 block_idx) {
    if (!c->boot_trace || c->boot_trace_count >= c->boot_trace_cap) return;
    if (c->cfg.boot_trace_window_ms == 0) return;
    ic_u64 now = cache_now_ms(c);
    if (now >= c->created_ms && (now - c->created_ms) > (ic_u64)c->cfg.boot_trace_window_ms) {
        return;
    }
    /* Quick dedup against recent 8 entries to avoid adjacent-sector spam */
    ic_u32 lookback = (c->boot_trace_count < 8u) ? c->boot_trace_count : 8u;
    for (ic_u32 i = 0; i < lookback; ++i) {
        if (c->boot_trace[c->boot_trace_count - 1u - i] == block_idx) return;
    }
    c->boot_trace[c->boot_trace_count++] = block_idx;
}

/* ==================== LBA-Sorted Elevator Flush & CoW Spill ==================== */

static void heapsort_blocks(IC_BLOCK **arr, ic_u32 n) {
    if (n < 2) return;
    for (ic_u32 start = n / 2; start > 0; --start) {
        ic_u32 root = start - 1;
        while (root * 2 + 1 < n) {
            ic_u32 child = root * 2 + 1;
            if (child + 1 < n && arr[child]->block_idx < arr[child + 1]->block_idx) child++;
            if (arr[root]->block_idx < arr[child]->block_idx) {
                IC_BLOCK *t = arr[root]; arr[root] = arr[child]; arr[child] = t;
                root = child;
            } else break;
        }
    }
    for (ic_u32 end = n - 1; end > 0; --end) {
        IC_BLOCK *t = arr[0]; arr[0] = arr[end]; arr[end] = t;
        ic_u32 root = 0;
        while (root * 2 + 1 < end) {
            ic_u32 child = root * 2 + 1;
            if (child + 1 < end && arr[child]->block_idx < arr[child + 1]->block_idx) child++;
            if (arr[root]->block_idx < arr[child]->block_idx) {
                IC_BLOCK *t2 = arr[root]; arr[root] = arr[child]; arr[child] = t2;
                root = child;
            } else break;
        }
    }
}

/* Keep dirty masks intact until all required home and journal barriers have completed. */
static IC_RESULT write_block_home(IC_CACHE *c, IC_BLOCK *blk) {
    ic_u32 dm = blk->dirty_mask;
    if (dm == 0) {
        dirty_list_remove(c, blk);
        return IC_OK;
    }

    ic_u32 write_mask = expand_mask_to_sector_size(dm, c->cfg.sector_size);
    ic_u32 missing_clean = write_mask & ~blk->valid_mask;
    if (missing_clean != 0u) {
        if (c->cow) {
            ic_u32 cow_filled = 0;
            IC_RESULT cr = ic_cow_read_block(c->cow, blk->block_idx, missing_clean, blk->data, &cow_filled);
            if (cr != IC_OK) return cr;
            blk->valid_mask |= cow_filled;
            missing_clean &= ~cow_filled;
        }
        if (missing_clean != 0u) {
            IC_RESULT rr = read_sectors_from_disk(c, blk->block_idx, missing_clean, blk->data);
            if (rr != IC_OK) return rr;
            blk->valid_mask |= missing_clean;
        }
    }

    ic_u32 s = 0;
    while (s < IC_SECTORS_PER_BLOCK) {
        if ((write_mask & (1u << s)) == 0) {
            s++;
            continue;
        }
        ic_u32 run_s = s;
        ic_u32 run_n = 1;
        while (s + run_n < IC_SECTORS_PER_BLOCK && (write_mask & (1u << (s + run_n))) != 0) {
            run_n++;
        }
        ic_u64 off = (blk->block_idx << IC_BLOCK_SHIFT) + ((ic_u64)run_s << IC_SECTOR_SHIFT);
        ic_u32 len = run_n << IC_SECTOR_SHIFT;
        if (off >= c->cfg.volume_bytes) break;
        if ((ic_u64)len > c->cfg.volume_bytes - off) {
            len = (ic_u32)(c->cfg.volume_bytes - off);
        }
        IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, off, blk->data + ((ic_u64)run_s << IC_SECTOR_SHIFT), len);
        if (wr != IC_OK) return wr;
        s += run_n;
    }

    return IC_OK;
}

/* With a NULL sort array, the first count items on dirty_head were written
 * in place. Both modes invalidate only the modified 512-byte sectors. */
static IC_RESULT finish_home_writes(IC_CACHE *c, IC_BLOCK **list, ic_u32 count, int barrier) {
    if (barrier && c->ops.flush_disk) {
        IC_RESULT fr = c->ops.flush_disk(c->ops.ctx);
        if (fr != IC_OK) return fr;
    }
    if (c->cow && count != 0u) {
        IC_BLOCK *cur = c->dirty_head;
        ic_cow_invalidate_begin_batch(c->cow);
        for (ic_u32 i = 0; i < count; ++i) {
            IC_BLOCK *blk = list ? list[i] : cur;
            if (!list) cur = blk->dirty_next;
            ic_u32 mask = blk->dirty_mask;
            ic_u32 s = 0;
            while (s < IC_SECTORS_PER_BLOCK) {
                if ((mask & (1u << s)) == 0u) { ++s; continue; }
                ic_u32 first = s++;
                while (s < IC_SECTORS_PER_BLOCK && (mask & (1u << s))) ++s;
                ic_u64 off = (blk->block_idx << IC_BLOCK_SHIFT) + ((ic_u64)first << IC_SECTOR_SHIFT);
                ic_u32 len = (s - first) << IC_SECTOR_SHIFT;
                if (off >= c->cfg.volume_bytes) break;
                if (len > c->cfg.volume_bytes - off) len = (ic_u32)(c->cfg.volume_bytes - off);
                IC_RESULT r = ic_cow_invalidate_range(c->cow, off, len);
                if (r != IC_OK) return r;
            }
        }
        IC_RESULT ir = barrier ? ic_cow_invalidate_end_batch_durable(c->cow)
                               : ic_cow_invalidate_end_batch(c->cow);
        if (ir != IC_OK) return ir;
    }
    for (ic_u32 i = 0; i < count; ++i) {
        IC_BLOCK *blk = list ? list[i] : c->dirty_head;
        blk->dirty_mask = 0;
        dirty_list_remove(c, blk);
        c->stats.elevator_blocks_flushed++;
    }
    return IC_OK;
}

static IC_RESULT flush_single_block_home(IC_CACHE *c, IC_BLOCK *blk) {
    IC_RESULT wr = write_block_home(c, blk);
    if (wr != IC_OK) return wr;
    return finish_home_writes(c, &blk, 1, 0);
}

/*
 * Spill a batch of dirty blocks into the Sequential CoW Write-Log in ONE sequential write!
 * Keeps blocks clean & hot in L1 RAM while persisting them safely in the outer-track CoW ring.
 */
static IC_RESULT spill_dirty_to_cow(IC_CACHE *c, IC_BLOCK **blocks, ic_u32 count) {
    if (!c->cow || count == 0) return IC_OK;

    /* Worst case each 16 KiB block has <= 16 disjoint dirty runs; typically 1 run per block */
    ic_u32 slice_cap = count * 2u + 32u;
    IC_COW_WRITE_SLICE *slices = (IC_COW_WRITE_SLICE *)ic_alloc_uninit(sizeof(IC_COW_WRITE_SLICE) * slice_cap, IC_POOL_TAG_COW);
    if (!slices) return IC_ERR_NO_MEMORY;

    ic_u32 sc = 0;
    ic_u32 i = 0;
    while (i < count) {
        IC_BLOCK *blk = blocks[i];
        ic_u32 dm = blk->dirty_mask;
        ic_u32 s = 0;
        while (s < IC_SECTORS_PER_BLOCK) {
            if ((dm & (1u << s)) == 0) { s++; continue; }
            ic_u32 run_s = s;
            ic_u32 run_n = 1;
            while (s + run_n < IC_SECTORS_PER_BLOCK && (dm & (1u << (s + run_n))) != 0) run_n++;

            if (sc >= slice_cap) {
                IC_RESULT ar = ic_cow_append_batch(c->cow, slices, sc);
                if (ar != IC_OK) { ic_free(slices, IC_POOL_TAG_COW); return ar; }
                sc = 0;
            }
            ic_u64 off = (blk->block_idx << IC_BLOCK_SHIFT) + ((ic_u64)run_s << IC_SECTOR_SHIFT);
            ic_u32 len = run_n << IC_SECTOR_SHIFT;
            if (off < c->cfg.volume_bytes) {
                if ((ic_u64)len > c->cfg.volume_bytes - off) len = (ic_u32)(c->cfg.volume_bytes - off);
                slices[sc].target_byte_offset = off;
                slices[sc].length_bytes = len;
                slices[sc].data = blk->data + ((ic_u64)run_s << IC_SECTOR_SHIFT);
                sc++;
            }
            s += run_n;
        }
        i++;
    }

    if (sc > 0) {
        IC_RESULT ar = ic_cow_append_batch(c->cow, slices, sc);
        if (ar != IC_OK) {
            ic_free(slices, IC_POOL_TAG_COW);
            return ar;
        }
    }
    ic_free(slices, IC_POOL_TAG_COW);

    for (ic_u32 k = 0; k < count; ++k) {
        blocks[k]->dirty_mask = 0;
        dirty_list_remove(c, blocks[k]);
    }
    return IC_OK;
}

/*
 * Core LBA-Sorted Elevator Sweeper:
 * Collects dirty blocks (optionally only those older than defer_write_ms),
 * sorts ascending by LBA, merges contiguous full-block runs up to 256 KiB into a single write,
 * and yields to foreground reads only for background work without a barrier.
 * When with_disk_barrier != 0, executes ops.flush_disk() BEFORE clearing any dirty_mask so
 * a failing hardware flush NEVER silently drops dirty state!
 */
static IC_RESULT elevator_flush_dirty(
    IC_CACHE *c,
    int strict_barrier,
    int aged_only,
    int prefer_cow,
    ic_u32 max_blocks,
    int with_disk_barrier
) {
    if (c->dirty_count == 0) {
        if (with_disk_barrier && c->ops.flush_disk) {
            return c->ops.flush_disk(c->ops.ctx);
        }
        return IC_OK;
    }

    ic_u64 now = cache_now_ms(c);
    ic_u32 cap = c->dirty_count;
    if (max_blocks > 0 && max_blocks < cap) cap = max_blocks;

    IC_BLOCK **list = (IC_BLOCK **)ic_alloc_uninit(sizeof(IC_BLOCK *) * cap, IC_POOL_TAG_META);
    if (!list) {
        /* No sort array. Retain the dirty list until the entire batch commits. */
        ic_u32 done = 0;
        IC_BLOCK *cur_blk = c->dirty_head;
        while (cur_blk && done < cap) {
            IC_RESULT r = write_block_home(c, cur_blk);
            if (r != IC_OK) return r;
            cur_blk = cur_blk->dirty_next;
            ++done;
        }
        c->stats.elevator_flushes++;
        return finish_home_writes(c, NULL, done, with_disk_barrier);
    }

    ic_u32 n = 0;
    IC_BLOCK *cur = c->dirty_head;
    while (cur != NULL && n < cap) {
        if (!aged_only || c->cfg.defer_write_ms == 0 ||
            (now >= cur->first_dirty_ms && (now - cur->first_dirty_ms) >= (ic_u64)c->cfg.defer_write_ms)) {
            list[n++] = cur;
        }
        cur = cur->dirty_next;
    }

    if (n == 0) {
        ic_free(list, IC_POOL_TAG_META);
        if (with_disk_barrier && c->ops.flush_disk) {
            return c->ops.flush_disk(c->ops.ctx);
        }
        return IC_OK;
    }

    /* If CoW log is attached and caller prefers fast sequential CoW commit (non-home flush) */
    if (prefer_cow && c->cow != NULL && !strict_barrier) {
        heapsort_blocks(list, n);
        IC_RESULT cr = spill_dirty_to_cow(c, list, n);
        ic_free(list, IC_POOL_TAG_META);
        if (cr == IC_OK) return IC_OK;
        /* Preserve dirty_mask & propagate hard I/O / flush errors immediately; only fall back on ring full / OOM */
        if (cr != IC_ERR_FULL && cr != IC_ERR_NO_MEMORY) return cr;
        return elevator_flush_dirty(c, strict_barrier, aged_only, 0, max_blocks, with_disk_barrier);
    }

    heapsort_blocks(list, n);
    c->stats.elevator_flushes++;

    ic_u32 i = 0;
    while (i < n) {
        if (!strict_barrier && !with_disk_barrier && c->ops.has_foreground_waiters &&
            c->ops.has_foreground_waiters(c->ops.ctx)) {
            break; /* Yield immediately to foreground reads! */
        }

        /* Try coalescing contiguous full-dirty blocks into one large sequential write (up to 256 KiB) */
        if (list[i]->dirty_mask == IC_FULL_BLOCK_MASK && c->flush_buf != NULL) {
            ic_u32 run = 1;
            while (i + run < n && run < IC_MAX_ELEVATOR_RUN_BLOCKS &&
                   list[i + run]->dirty_mask == IC_FULL_BLOCK_MASK &&
                   list[i + run]->block_idx == list[i]->block_idx + run) {
                run++;
            }
            if (run > 1) {
                ic_u64 start_off = list[i]->block_idx << IC_BLOCK_SHIFT;
                ic_u32 total_len = run * IC_BLOCK_SIZE;
                if (start_off < c->cfg.volume_bytes && (ic_u64)total_len > c->cfg.volume_bytes - start_off) {
                    total_len = (ic_u32)(c->cfg.volume_bytes - start_off);
                }
                for (ic_u32 r = 0; r < run; ++r) {
                    memcpy(c->flush_buf + ((ic_u64)r * IC_BLOCK_SIZE), list[i + r]->data, IC_BLOCK_SIZE);
                }
                IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, start_off, c->flush_buf, total_len);
                if (wr != IC_OK) {
                    ic_free(list, IC_POOL_TAG_META);
                    return wr;
                }
                i += run;
                continue;
            }
        }

        /* Partial dirty block or non-contiguous single block */
        IC_RESULT wr = write_block_home(c, list[i]);
        if (wr != IC_OK) {
            ic_free(list, IC_POOL_TAG_META);
            return wr;
        }
        i++;
    }
    IC_RESULT result = finish_home_writes(c, list, i, with_disk_barrier);
    ic_free(list, IC_POOL_TAG_META);
    return result;
}

/* ==================== ARC + Relaxed Belady-MIN Eviction & Allocation ==================== */

static IC_BLOCK *pick_victim_from_list(IC_CACHE *c, IC_BLOCK_LIST *lst, int allow_dirty) {
    ic_u32 k = ic_ml_get_evict_k(c->ml);
    if (k <= 1u) {
        IC_BLOCK *b = lst->tail;
        while (b != NULL) {
            if (allow_dirty || b->dirty_mask == 0u) return b;
            b = b->lru_prev;
        }
        return NULL;
    }

    /* Inspect up to evict_k clean (or allow_dirty) candidates at LRU tail; evict lowest predicted reuse score.
     * Bounded-Rescue + Staleness Guard:
     *   - If the LRU tail block was already rescued (k - 1) times without receiving a hit, OR has gone
     *     untouched for > max(target_blocks * 2, 128) ops (dead prior-phase working set!), evict it
     *     immediately so stale blocks NEVER sit pinned at tail assassinating fresh blocks!
     *   - Already-resident T2 blocks pass neutral delta=8 so recurring sequential loops aren't penalized. */
    IC_BLOCK *first_cand = NULL;
    IC_BLOCK *best_victim = NULL;
    ic_i32 best_score = 0;
    ic_u32 inspected = 0u;
    ic_u32 max_rescues = (k > 1u) ? (k - 1u) : 1u;
    ic_u64 cur_op = ic_ml_total_ops(c->ml);
    ic_u64 total_blks = cache_total_blocks(c);
    ic_u32 in_boot = cache_in_boot_window(c);
    ic_u32 fill_pct = cache_fill_pct(c);
    ic_u64 stale_limit = (ic_u64)c->cfg.target_blocks * 2ULL;
    if (stale_limit < 128ULL) stale_limit = 128ULL;

    IC_BLOCK *b = lst->tail;
    while (b != NULL && inspected < k) {
        if (allow_dirty || b->dirty_mask == 0u) {
            ic_u64 age_ops = (b->last_access_op != 0ULL && cur_op >= b->last_access_op)
                             ? (cur_op - b->last_access_op)
                             : (~0ULL);
            if (first_cand == NULL) {
                if ((ic_u32)b->rescue_count >= max_rescues ||
                    (age_ops != (~0ULL) && age_ops > stale_limit)) {
                    return b;
                }
            }
            ic_u32 is_wr = (b->dirty_mask != 0u || (b->reserved & IC_BLK_FLAG_LAST_WRITE) != 0u) ? 1u : 0u;
            ic_u32 ioblks = (b->last_io_blocks > 0u) ? (ic_u32)b->last_io_blocks : 1u;
            ic_u32 eff_dlog2 = (b->list_id == IC_LIST_T2) ? 8u : (ic_u32)b->last_lba_delta_log2;
            /* Scale staleness penalty when candidate exceeds target_blocks ops without a hit */
            ic_u64 eff_age = (age_ops != (~0ULL) && age_ops > (ic_u64)c->cfg.target_blocks)
                             ? (~0ULL) : age_ops;
            ic_i32 feats[IC_ML_NUM_FEATURES];
            ic_ml_extract_features(
                c->ml, b->block_idx, ioblks, is_wr, total_blks,
                eff_dlog2, eff_age, in_boot, fill_pct, feats
            );
            ic_i32 sc = ic_ml_score_evict_candidate(c->ml, feats);
            if (first_cand == NULL) {
                first_cand = b;
                best_victim = b;
                best_score = sc;
            } else if (sc < best_score) {
                best_score = sc;
                best_victim = b;
            }
            inspected++;
        }
        b = b->lru_prev;
    }

    if (best_victim != NULL && first_cand != NULL && best_victim != first_cand) {
        if (first_cand->rescue_count < 255u) first_cand->rescue_count++;
        ic_ml_record_evict_rescue(c->ml);
    }
    return best_victim;
}

static IC_RESULT evict_one_block_ex(IC_CACHE *c, int ghost_in_b2, int clean_only, IC_BLOCK **out_reused_blk) {
    if (out_reused_blk) *out_reused_blk = NULL;

    int from_t1 = (c->t1.count > 0) &&
                  ((c->t1.count > c->arc_p) || (ghost_in_b2 && c->t1.count == c->arc_p) || c->t2.count == 0);
    IC_BLOCK_LIST *primary = from_t1 ? &c->t1 : &c->t2;
    IC_BLOCK_LIST *secondary = from_t1 ? &c->t2 : &c->t1;

    /* Prefer evicting a clean block (zero I/O latency!) before touching any dirty block */
    IC_BLOCK *victim = pick_victim_from_list(c, primary, 0);
    if (!victim) victim = pick_victim_from_list(c, secondary, 0);

    if (!victim) {
        if (clean_only) {
            return IC_ERR_NO_MEMORY;
        }
        /* Every live block is dirty -> spill/flush a batch first, then pick cleanly */
        IC_RESULT fr = elevator_flush_dirty(c, 0, 0, (c->cow != NULL), 64u, 0);
        if (fr != IC_OK) return fr;
        victim = pick_victim_from_list(c, primary, 1);
        if (!victim) victim = pick_victim_from_list(c, secondary, 1);
        if (!victim) return IC_ERR_NO_MEMORY;
    }

    if (victim->dirty_mask != 0) {
        if (c->cow != NULL) {
            IC_RESULT cr = spill_dirty_to_cow(c, &victim, 1);
            if (cr != IC_OK) {
                if (cr != IC_ERR_FULL && cr != IC_ERR_NO_MEMORY) return cr;
                IC_RESULT fr = flush_single_block_home(c, victim);
                if (fr != IC_OK) return fr;
            }
        } else {
            IC_RESULT fr = flush_single_block_home(c, victim);
            if (fr != IC_OK) return fr;
        }
    }

    ic_u8 was_t2 = (victim->list_id == IC_LIST_T2) ? 1u : 0u;
    if ((victim->reserved & IC_BLK_FLAG_HOTPACK_SEALED) != 0u) {
        c->hotpack_sealed_evicted = 1u;
    }
    ic_u64 cur_op = ic_ml_total_ops(c->ml);
    ic_u64 age_ops = (victim->last_access_op != 0ULL && cur_op >= victim->last_access_op)
                     ? (cur_op - victim->last_access_op) : (~0ULL);
    if (c->ml) {
        ic_u16 ev_flags = IC_ML_EVT_EVICT;
        if (cache_in_boot_window(c)) ev_flags |= IC_ML_EVT_BOOT_WINDOW;
        ic_ml_trace_push(
            c->ml,
            victim->block_idx,
            IC_SECTORS_PER_BLOCK,
            ev_flags,
            age_ops,
            ic_ml_compute_zone_pct(victim->block_idx, cache_total_blocks(c)),
            cache_fill_pct(c)
        );
    }

    IC_BLOCK_LIST *owner = was_t2 ? &c->t2 : &c->t1;
    blist_remove(owner, victim);
    block_hash_remove(c, victim);
    ghost_add_ex(c, victim->block_idx, was_t2, 0u, cur_op);

    if (out_reused_blk) {
        victim->valid_mask = 0;
        victim->dirty_mask = 0;
        victim->first_dirty_ms = 0;
        victim->last_access_op = 0;
        victim->last_io_blocks = 1u;
        victim->last_lba_delta_log2 = 31u;
        victim->in_dirty_list = 0;
        victim->rescue_count = 0u;
        victim->reserved = 0u;
        *out_reused_blk = victim;
    } else {
        ic_free(victim->data, IC_POOL_TAG_DATA);
        ic_free(victim, IC_POOL_TAG_META);
    }
    return IC_OK;
}

static IC_RESULT evict_one_block(IC_CACHE *c, int ghost_in_b2, IC_BLOCK **out_reused_blk) {
    return evict_one_block_ex(c, ghost_in_b2, 0, out_reused_blk);
}

static IC_RESULT acquire_block_ex(IC_CACHE *c, ic_u64 block_idx, int clean_evict_only, IC_BLOCK **out_blk) {
    *out_blk = NULL;

    /* ARC adaptation check against ghost lists B1/B2 */
    IC_GHOST *g = ghost_find(c, block_idx);
    int ghost_in_b2 = 0;
    ic_u8 dest_list = IC_LIST_T1;
    if (g != NULL) {
        if (!g->is_b2) {
            /* Hit in B1 -> increase recency target p */
            ic_u32 delta = (c->b1.count >= c->b2.count || c->b1.count == 0) ? 1u : (c->b2.count / c->b1.count);
            if (c->arc_p + delta > c->cfg.target_blocks) c->arc_p = c->cfg.target_blocks;
            else c->arc_p += delta;
        } else {
            /* Hit in B2 -> decrease recency target p (favor frequency T2!) */
            ghost_in_b2 = 1;
            ic_u32 delta = (c->b2.count >= c->b1.count || c->b2.count == 0) ? 1u : (c->b1.count / c->b2.count);
            if (delta >= c->arc_p) c->arc_p = 0;
            else c->arc_p -= delta;
        }
        ghost_remove(c, g);
        dest_list = IC_LIST_T2;
    }

    IC_BLOCK *blk = NULL;
    ic_u32 live = c->t1.count + c->t2.count;
    if (live >= c->cfg.target_blocks && live > 0) {
        IC_RESULT er = evict_one_block_ex(c, ghost_in_b2, clean_evict_only, &blk);
        if (er != IC_OK) return er;
    }

    if (blk == NULL) {
        blk = (IC_BLOCK *)ic_alloc_zero(sizeof(IC_BLOCK), IC_POOL_TAG_META);
        if (!blk) return IC_ERR_NO_MEMORY;
        blk->data = (ic_u8 *)ic_alloc_uninit(IC_BLOCK_SIZE, IC_POOL_TAG_DATA);
        if (!blk->data) {
            ic_free(blk, IC_POOL_TAG_META);
            return IC_ERR_NO_MEMORY;
        }
    }

    blk->block_idx = block_idx;
    blk->valid_mask = 0;
    blk->dirty_mask = 0;
    blk->in_dirty_list = 0;
    blk->first_dirty_ms = 0;
    blk->last_access_op = ic_ml_total_ops(c->ml);
    blk->last_io_blocks = 1u;
    blk->last_lba_delta_log2 = 31u;
    blk->rescue_count = 0u;
    blk->reserved = 0u;
    block_hash_insert(c, blk);
    if (dest_list == IC_LIST_T2) blist_push_head(&c->t2, blk, IC_LIST_T2);
    else blist_push_head(&c->t1, blk, IC_LIST_T1);

    *out_blk = blk;
    return IC_OK;
}

static IC_RESULT acquire_block(IC_CACHE *c, ic_u64 block_idx, IC_BLOCK **out_blk) {
    return acquire_block_ex(c, block_idx, 0, out_blk);
}

static IC_RESULT maybe_enforce_dirty_watermark(IC_CACHE *c) {
    if (c->cfg.target_blocks == 0 || c->dirty_count == 0) return IC_OK;
    ic_u32 high = (c->cfg.target_blocks * c->cfg.dirty_high_pct) / 100u;
    if (high < 4u) high = 4u;
    if (c->dirty_count < high) return IC_OK;

    ic_u32 low = (c->cfg.target_blocks * c->cfg.dirty_low_pct) / 100u;
    ic_u32 to_flush = (c->dirty_count > low) ? (c->dirty_count - low) : 16u;
    if (to_flush > 512u) to_flush = 512u;
    return elevator_flush_dirty(c, 0, 0, (c->cow != NULL), to_flush, 0);
}

/* ==================== Public Lifecycle ==================== */

IC_CACHE *ic_cache_create(const IC_CONFIG *cfg, const IC_DISK_OPS *ops) {
    if (!cfg || !ops || !ops->read_bytes || !ops->write_bytes) return NULL;
    ic_u32 sec_sz = (cfg->sector_size == 0u) ? IC_SECTOR_SIZE : cfg->sector_size;
    if (sec_sz != IC_SECTOR_SIZE && sec_sz != 4096u) return NULL;
    if (cfg->volume_bytes < (ic_u64)sec_sz || cfg->max_blocks == 0) return NULL;

    IC_CACHE *c = (IC_CACHE *)ic_alloc_zero(sizeof(IC_CACHE), IC_POOL_TAG_META);
    if (!c) return NULL;

    c->cfg = *cfg;
    c->cfg.sector_size = sec_sz;
    if (c->cfg.target_blocks == 0 || c->cfg.target_blocks > c->cfg.max_blocks) {
        c->cfg.target_blocks = c->cfg.max_blocks;
    }
    if (c->cfg.min_blocks == 0 || c->cfg.min_blocks > c->cfg.target_blocks) {
        c->cfg.min_blocks = (c->cfg.target_blocks > 16u) ? (c->cfg.target_blocks / 8u) : 1u;
    }
    if (c->cfg.dirty_high_pct == 0 || c->cfg.dirty_high_pct > 90u) c->cfg.dirty_high_pct = 65u;
    if (c->cfg.dirty_low_pct == 0 || c->cfg.dirty_low_pct >= c->cfg.dirty_high_pct) {
        c->cfg.dirty_low_pct = c->cfg.dirty_high_pct / 2u;
    }
    if (c->cfg.write_around_bytes == 0) c->cfg.write_around_bytes = IC_WRITE_AROUND_THRESHOLD;

    c->ops = *ops;
    c->created_ms = cache_now_ms(c);
    c->arc_p = c->cfg.target_blocks / 2u;

    c->hash_buckets = choose_bucket_count(c->cfg.max_blocks);
    c->hash_mask = c->hash_buckets - 1u;
    c->hash_table = (IC_BLOCK **)ic_alloc_zero(sizeof(IC_BLOCK *) * c->hash_buckets, IC_POOL_TAG_META);
    c->flush_buf = (ic_u8 *)ic_alloc_uninit(IC_MAX_ELEVATOR_RUN_BYTES, IC_POOL_TAG_DATA);
    c->io_scratch_buf = (ic_u8 *)ic_alloc_uninit(IC_BLOCK_SIZE, IC_POOL_TAG_DATA);

    ic_u32 bt_cap = c->cfg.target_blocks;
    if (bt_cap < 16384u) bt_cap = 16384u;
    if (bt_cap > IC_MAX_PREFETCH_BLOCKS) bt_cap = IC_MAX_PREFETCH_BLOCKS;
    c->boot_trace_cap = bt_cap;
    c->boot_trace = (ic_u64 *)ic_alloc_zero(sizeof(ic_u64) * c->boot_trace_cap, IC_POOL_TAG_META);
    c->ml = ic_ml_create();

    if (!c->hash_table || !c->flush_buf || !c->io_scratch_buf || !c->ml) {
        ic_cache_destroy(c);
        return NULL;
    }
    ic_ml_set_cache_capacity(c->ml, c->cfg.target_blocks);
    return c;
}

void ic_cache_destroy(IC_CACHE *c) {
    if (!c) return;
    if (c->dirty_count > 0) {
        (void)ic_cache_flush(c, 1, 0);
    }
    if (c->hash_table) {
        for (ic_u32 i = 0; i < c->hash_buckets; ++i) {
            IC_BLOCK *b = c->hash_table[i];
            while (b) {
                IC_BLOCK *next = b->hash_next;
                ic_free(b->data, IC_POOL_TAG_DATA);
                ic_free(b, IC_POOL_TAG_META);
                b = next;
            }
        }
        ic_free(c->hash_table, IC_POOL_TAG_META);
    }
    for (ic_u32 i = 0; i < IC_GHOST_BUCKETS; ++i) {
        IC_GHOST *g = c->ghost_table[i];
        while (g) {
            IC_GHOST *next = g->hash_next;
            ic_free(g, IC_POOL_TAG_META);
            g = next;
        }
    }
    ic_ml_destroy(c->ml);
    ic_free(c->flush_buf, IC_POOL_TAG_DATA);
    ic_free(c->io_scratch_buf, IC_POOL_TAG_DATA);
    ic_cache_cancel_hot_hints(c);
    ic_free(c->boot_trace, IC_POOL_TAG_META);
    ic_free(c, IC_POOL_TAG_META);
}

void ic_cache_set_cow_log(IC_CACHE *c, IC_COW_LOG *cow) {
    if (!c) return;
    c->cow = cow;
}

IC_COW_LOG *ic_cache_get_cow_log(IC_CACHE *c) {
    return c ? c->cow : NULL;
}

/* ==================== Core Block Read ==================== */

static IC_RESULT read_sectors_from_disk(IC_CACHE *c, ic_u64 block_idx, ic_u32 mask, ic_u8 *block_buf) {
    ic_u32 phys_mask = expand_mask_to_sector_size(mask, c->cfg.sector_size);
    int use_scratch = (phys_mask != mask && block_buf != c->io_scratch_buf);
    ic_u8 *dst = use_scratch ? c->io_scratch_buf : block_buf;

    ic_u32 s = 0;
    while (s < IC_SECTORS_PER_BLOCK) {
        if ((phys_mask & (1u << s)) == 0) { s++; continue; }
        ic_u32 run_s = s;
        ic_u32 run_n = 1;
        while (s + run_n < IC_SECTORS_PER_BLOCK && (phys_mask & (1u << (s + run_n))) != 0) run_n++;

        ic_u64 off = (block_idx << IC_BLOCK_SHIFT) + ((ic_u64)run_s << IC_SECTOR_SHIFT);
        ic_u32 len = run_n << IC_SECTOR_SHIFT;
        if (off >= c->cfg.volume_bytes) break;
        if ((ic_u64)len > c->cfg.volume_bytes - off) len = (ic_u32)(c->cfg.volume_bytes - off);
        IC_RESULT r = c->ops.read_bytes(c->ops.ctx, off, dst + ((ic_u64)run_s << IC_SECTOR_SHIFT), len);
        if (r != IC_OK) return r;
        s += run_n;
    }

    if (use_scratch) {
        for (ic_u32 i = 0; i < IC_SECTORS_PER_BLOCK; ++i) {
            if ((mask & (1u << i)) != 0u) {
                memcpy(block_buf + ((ic_u64)i << IC_SECTOR_SHIFT),
                       c->io_scratch_buf + ((ic_u64)i << IC_SECTOR_SHIFT),
                       IC_SECTOR_SIZE);
            }
        }
    }
    return IC_OK;
}

/* Flush any overlapping dirty L1 blocks and CoW entries before an unaligned / CoW-overlapping direct read */
static IC_RESULT flush_range_for_direct_read(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    ic_u64 first_blk = byte_offset >> IC_BLOCK_SHIFT;
    ic_u64 last_blk  = (byte_offset + (ic_u64)len - 1ULL) >> IC_BLOCK_SHIFT;
    for (ic_u64 bidx = first_blk; bidx <= last_blk; ++bidx) {
        IC_BLOCK *blk = block_hash_find(c, bidx);
        if (blk != NULL && blk->dirty_mask != 0u) {
            IC_RESULT fr = flush_single_block_home(c, blk);
            if (fr != IC_OK) return fr;
        }
    }
    if (c->cow && ic_cow_has_active_range(c->cow, byte_offset, len)) {
        IC_RESULT dr = ic_cow_destage(c->cow, 1, 0);
        if (dr != IC_OK) return dr;
    }
    return IC_OK;
}

#define IC_READ_AROUND_THRESHOLD (256u * 1024u)

int ic_cache_range_is_clean_disk(const IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    if (!c || len == 0) return 0;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return 0;
    ic_u32 align_mask = c->cfg.sector_size - 1u;
    if ((byte_offset & align_mask) != 0u || (len & align_mask) != 0u) return 0;
    if (c->cow) {
        if (ic_cow_overlaps_region(c->cow, byte_offset, len)) return 0;
        if (ic_cow_has_active_range(c->cow, byte_offset, len)) return 0;
    }
    if (c->dirty_count == 0) return 1;

    ic_u64 cur = byte_offset;
    ic_u32 rem = len;
    while (rem > 0) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;
        ic_u32 req_mask = make_sector_mask(off_in_blk >> IC_SECTOR_SHIFT, chunk >> IC_SECTOR_SHIFT);

        IC_BLOCK *blk = block_hash_find((IC_CACHE *)c, bidx);
        if (blk != NULL && (blk->dirty_mask & req_mask) != 0u) {
            return 0;
        }
        cur += chunk;
        rem -= chunk;
    }
    return 1;
}

int ic_cache_is_full_hit(const IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    if (!c || len == 0) return 0;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return 0;
    ic_u32 align_mask = c->cfg.sector_size - 1u;
    if ((byte_offset & align_mask) != 0u || (len & align_mask) != 0u) return 0;
    if (c->cow && ic_cow_overlaps_region(c->cow, byte_offset, len)) return 0;

    ic_u64 cur = byte_offset;
    ic_u32 rem = len;
    while (rem > 0) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;
        ic_u32 req_mask = make_sector_mask(off_in_blk >> IC_SECTOR_SHIFT, chunk >> IC_SECTOR_SHIFT);

        IC_BLOCK *blk = block_hash_find((IC_CACHE *)c, bidx);
        if (blk == NULL || (blk->valid_mask & req_mask) != req_mask) {
            return 0;
        }
        cur += chunk;
        rem -= chunk;
    }
    return 1;
}

/* No mutable metadata, allocations, I/O, or caller-buffer readback here.
 * The dispatcher pins an immutable epoch from probe through this copy. */
void ic_cache_copy_probed_hit(const IC_CACHE *c, ic_u64 byte_offset, void *buf, ic_u32 len) {
    ic_u8 *out = (ic_u8 *)buf;
    while (len > 0) {
        ic_u32 off = (ic_u32)(byte_offset & (IC_BLOCK_SIZE - 1u));
        ic_u32 n = IC_BLOCK_SIZE - off;
        if (n > len) n = len;
        const IC_BLOCK *blk = block_hash_find(c, byte_offset >> IC_BLOCK_SHIFT);
        memcpy(out, blk->data + off, n);
        out += n;
        byte_offset += n;
        len -= n;
    }
}

/* Shared hit accounting. Inline copies have already completed, so their
 * delayed worker call has no reason to keep a pointer to the IRP or MDL. */
static void account_and_copy_hit(IC_CACHE *c, ic_u64 byte_offset, ic_u8 *out, ic_u32 len) {
    ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
    while (len > 0) {
        ic_u64 bidx = byte_offset >> IC_BLOCK_SHIFT;
        ic_u32 off = (ic_u32)(byte_offset & (IC_BLOCK_SIZE - 1u));
        ic_u32 n = IC_BLOCK_SIZE - off;
        if (n > len) n = len;
        IC_BLOCK *blk = block_hash_find(c, bidx);
        boot_trace_record(c, bidx);
        arc_promote_hit(c, blk);
        if (out) {
            memcpy(out, blk->data + off, n);
            out += n;
        }
        cache_ml_on_read_hit(c, blk, io_blocks, n >> IC_SECTOR_SHIFT, 0);
        c->stats.read_hits++;
        byte_offset += n;
        len -= n;
    }
}

void ic_cache_note_probed_hit(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    account_and_copy_hit(c, byte_offset, NULL, len);
}

int ic_cache_try_read_hit(IC_CACHE *c, ic_u64 byte_offset, void *buf, ic_u32 len) {
    if (!buf || !ic_cache_is_full_hit(c, byte_offset, len)) return 0;
    account_and_copy_hit(c, byte_offset, (ic_u8 *)buf, len);
    return 1;
}

int ic_cache_predict_bypass_read_async(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    if (!c || !c->ml || len == 0u || !ic_ml_is_enabled(c->ml)) return 0;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return 0;

    ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
    if (io_blocks == 1u && !cache_has_warm_working_set(c)) {
        return 0;
    }
    ic_u64 total_blks = cache_total_blocks(c);
    ic_u32 fill_pct = cache_fill_pct(c);
    ic_u32 in_boot = cache_in_boot_window(c);

    ic_u64 cur = byte_offset;
    ic_u32 rem = len;
    while (rem > 0u) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;

        /* Any block already in L1 or B1/B2 ghost shadow must NOT bypass! */
        if (block_hash_find(c, bidx) != NULL || ghost_find(c, bidx) != NULL) {
            return 0;
        }
        ic_u32 dlog2 = (cur == byte_offset)
                       ? ic_ml_track_lba_delta_log2(c->ml, bidx, 0)
                       : 1u; /* Subsequent contiguous block in same multi-block read has delta=1 */
        ic_i32 feats[IC_ML_NUM_FEATURES];
        ic_ml_extract_features(c->ml, bidx, io_blocks, 0u, total_blks, dlog2, (~0ULL), in_boot, fill_pct, feats);
        if (ic_ml_decide_admission(c->ml, feats, 0, 1, NULL) != 0) {
            return 0;
        }
        cur += chunk;
        rem -= chunk;
    }
    return 1;
}

void ic_cache_record_async_read_bypass(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len, int ml_gate_bypass) {
    if (!c || len == 0u) return;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return;

    if (!ml_gate_bypass) {
        /* Hardcoded >= 256 KiB read-around pass-through: record summary trace + read_misses without touching ML gate stats */
        ic_u64 bidx = byte_offset >> IC_BLOCK_SHIFT;
        if (c->ml) {
            (void)ic_ml_next_op(c->ml);
            (void)ic_ml_track_lba_delta_log2(c->ml, bidx, 1);
            ic_u16 fl = (ic_u16)(IC_ML_EVT_READ | IC_ML_EVT_MISS | IC_ML_EVT_BYPASS);
            if (cache_in_boot_window(c)) fl |= IC_ML_EVT_BOOT_WINDOW;
            ic_ml_trace_push(
                c->ml, bidx, len >> IC_SECTOR_SHIFT, fl, (~0ULL),
                ic_ml_compute_zone_pct(bidx, cache_total_blocks(c)),
                cache_fill_pct(c)
            );
        }
        c->stats.read_misses += (len + IC_BLOCK_SIZE - 1u) >> IC_BLOCK_SHIFT;
        return;
    }

    ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
    ic_u64 cur = byte_offset;
    ic_u32 rem = len;
    while (rem > 0u) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;

        boot_trace_record(c, bidx);
        (void)cache_ml_eval_read_miss(c, bidx, io_blocks, chunk >> IC_SECTOR_SHIFT, NULL, NULL);
        c->stats.read_misses++;

        cur += chunk;
        rem -= chunk;
    }
}

void ic_cache_populate_clean(IC_CACHE *c, ic_u64 byte_offset, const void *buf, ic_u32 len) {
    if (!c || !buf || len == 0) return;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return;
    ic_u32 align_mask = c->cfg.sector_size - 1u;
    if ((byte_offset & align_mask) != 0u || (len & align_mask) != 0u) return;
    if (c->cow && ic_cow_overlaps_region(c->cow, byte_offset, len)) return;

    ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
    const ic_u8 *in = (const ic_u8 *)buf;
    ic_u64 cur = byte_offset;
    ic_u32 rem = len;
    while (rem > 0) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;
        ic_u32 start_sec = off_in_blk >> IC_SECTOR_SHIFT;
        ic_u32 sec_cnt = chunk >> IC_SECTOR_SHIFT;
        ic_u32 wmask = make_sector_mask(start_sec, sec_cnt);

        boot_trace_record(c, bidx);

        /* Defense-in-depth: skip any sector currently redirected in active CoW log */
        ic_u32 cow_mask = 0u;
        if (c->cow && ic_cow_has_active_range(c->cow, cur, chunk)) {
            for (ic_u32 s = start_sec; s < start_sec + sec_cnt; ++s) {
                ic_u64 sec_off = (bidx << IC_BLOCK_SHIFT) + ((ic_u64)s << IC_SECTOR_SHIFT);
                if (ic_cow_has_active_range(c->cow, sec_off, IC_SECTOR_SIZE)) {
                    cow_mask |= (1u << s);
                }
            }
        }

        ic_u32 eligible_mask = wmask & ~cow_mask;
        if (eligible_mask != 0u) {
            IC_BLOCK *blk = block_hash_find(c, bidx);
            int was_existing = (blk != NULL) ? 1 : 0;
            ic_u64 op_seq = ic_ml_total_ops(c->ml);
            ic_u32 dlog2 = 31u;
            if (blk == NULL) {
                if (cache_ml_eval_read_miss(c, bidx, io_blocks, sec_cnt, &op_seq, &dlog2)) {
                    if (acquire_block_ex(c, bidx, 1, &blk) != IC_OK || blk == NULL) {
                        blk = NULL;
                    } else {
                        blk->last_access_op = op_seq;
                        blk->last_io_blocks = (ic_u16)io_blocks;
                        blk->last_lba_delta_log2 = (ic_u8)dlog2;
                    }
                }
            } else {
                arc_promote_hit(c, blk);
                cache_ml_on_read_hit(c, blk, io_blocks, sec_cnt, 1);
            }
            if (blk != NULL) {
                /* NEVER overwrite dirty sectors or sectors present in CoW! */
                ic_u32 safe_mask = eligible_mask & ~blk->dirty_mask;
                if (safe_mask == wmask) {
                    memcpy(blk->data + off_in_blk, in, chunk);
                    blk->valid_mask |= wmask;
                } else if (safe_mask != 0u) {
                    for (ic_u32 s = start_sec; s < start_sec + sec_cnt; ++s) {
                        if ((safe_mask & (1u << s)) != 0u) {
                            ic_u32 rel = (s - start_sec) << IC_SECTOR_SHIFT;
                            memcpy(blk->data + ((ic_u64)s << IC_SECTOR_SHIFT), in + rel, IC_SECTOR_SIZE);
                            blk->valid_mask |= (1u << s);
                        }
                    }
                }
            }
            if (was_existing) {
                c->stats.read_partial_hits++;
            } else {
                c->stats.read_misses++;
            }
        } else {
            c->stats.read_misses++;
        }
        in += chunk;
        cur += chunk;
        rem -= chunk;
    }
}

int ic_cache_should_bypass_write_async(const IC_CACHE *c, ic_u64 byte_offset, ic_u32 len, ic_u32 write_flags) {
    if (!c || len == 0) return 0;
    if (ic_cow_invalidation_pending(c->cow)) return 0;
    int would_bypass = ((write_flags & (IC_WRITE_FLAG_PAGING_IO | IC_WRITE_FLAG_WRITE_THROUGH)) != 0u) ||
                       (c->cfg.defer_write_ms == 0u) ||
                       (len >= c->cfg.write_around_bytes);
    if (!would_bypass) return 0;
    return ic_cache_range_is_clean_disk(c, byte_offset, len);
}

void ic_cache_invalidate_clean_range(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    if (!c || len == 0 || byte_offset >= c->cfg.volume_bytes) return;
    ic_u64 raw_end = (byte_offset > (~0ULL) - (ic_u64)len) ? (~0ULL) : (byte_offset + (ic_u64)len);
    if (raw_end > c->cfg.volume_bytes) raw_end = c->cfg.volume_bytes;
    ic_u64 aligned_start = byte_offset & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    ic_u64 aligned_end = (raw_end > (~0ULL) - (ic_u64)(IC_SECTOR_SIZE - 1u))
                         ? c->cfg.volume_bytes
                         : ((raw_end + (IC_SECTOR_SIZE - 1u)) & ~((ic_u64)IC_SECTOR_SIZE - 1u));
    if (aligned_end > c->cfg.volume_bytes) aligned_end = c->cfg.volume_bytes;
    if (aligned_start >= aligned_end) return;

    ic_u64 cur = aligned_start;
    ic_u64 rem = aligned_end - aligned_start;
    while (rem > 0) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if ((ic_u64)chunk > rem) chunk = (ic_u32)rem;
        ic_u32 wmask = make_sector_mask(off_in_blk >> IC_SECTOR_SHIFT, chunk >> IC_SECTOR_SHIFT);

        IC_BLOCK *blk = block_hash_find(c, bidx);
        if (blk != NULL && (blk->dirty_mask & wmask) == 0u) {
            blk->valid_mask &= ~wmask;
        }
        cur += chunk;
        rem -= chunk;
    }
}

IC_RESULT ic_cache_read(IC_CACHE *c, ic_u64 byte_offset, void *buf, ic_u32 len) {
    if (!c || !buf) return IC_ERR_INVALID_ARG;
    if (len == 0) return IC_OK;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return IC_ERR_OUT_OF_RANGE;

    /* Unaligned I/O or I/O overlapping the CoW log region itself -> flush overlapping dirty L1/CoW first, then read! */
    ic_u32 align_mask = c->cfg.sector_size - 1u;
    if ((byte_offset & align_mask) != 0u || (len & align_mask) != 0u ||
        (c->cow && ic_cow_overlaps_region(c->cow, byte_offset, len))) {
        IC_RESULT fr = flush_range_for_direct_read(c, byte_offset, len);
        if (fr != IC_OK) return fr;
        return c->ops.read_bytes(c->ops.ctx, byte_offset, buf, len);
    }

    /* Fast Large Sequential Read-Around (>= 256 KiB, clean disk):
     * Issue ONE contiguous lower DMA read instead of splitting into 16..64 serial 16 KiB IRPs
     * (prevents 10x sequential cold-read collapse & keeps large scans from thrashing ARC L1!). */
    if (len >= IC_READ_AROUND_THRESHOLD && ic_cache_range_is_clean_disk(c, byte_offset, len)) {
        IC_RESULT rr = c->ops.read_bytes(c->ops.ctx, byte_offset, buf, len);
        if (rr != IC_OK) return rr;
        ic_cache_record_async_read_bypass(c, byte_offset, len, 0);
        return IC_OK;
    }

    ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
    ic_u8 *out = (ic_u8 *)buf;
    ic_u64 cur = byte_offset;
    ic_u32 rem = len;

    while (rem > 0) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;

        ic_u32 start_sec = off_in_blk >> IC_SECTOR_SHIFT;
        ic_u32 sec_cnt = chunk >> IC_SECTOR_SHIFT;
        ic_u32 req_mask = make_sector_mask(start_sec, sec_cnt);

        boot_trace_record(c, bidx);

        IC_BLOCK *blk = block_hash_find(c, bidx);
        if (blk != NULL) {
            arc_promote_hit(c, blk);
            ic_u32 missing_mask = req_mask & ~blk->valid_mask;
            if (missing_mask == 0) {
                /* 100% L1 RAM hit! */
                memcpy(out, blk->data + off_in_blk, chunk);
                cache_ml_on_read_hit(c, blk, io_blocks, sec_cnt, 0);
                c->stats.read_hits++;
            } else {
                /* Partial hit: fill ONLY missing sectors from L2 CoW + HDD, preserving existing valid/dirty bytes! */
                ic_u32 cow_filled = 0;
                if (c->cow) {
                    IC_RESULT cr = ic_cow_read_block(c->cow, bidx, missing_mask, blk->data, &cow_filled);
                    if (cr != IC_OK) return cr;
                    blk->valid_mask |= cow_filled;
                    missing_mask &= ~cow_filled;
                }
                if (missing_mask != 0) {
                    IC_RESULT rr = read_sectors_from_disk(c, bidx, missing_mask, blk->data);
                    if (rr != IC_OK) return rr;
                    blk->valid_mask |= missing_mask;
                }
                memcpy(out, blk->data + off_in_blk, chunk);
                cache_ml_on_read_hit(c, blk, io_blocks, sec_cnt, 1);
                c->stats.read_partial_hits++;
            }
        } else {
            /* Coalesce consecutive full-block cold L1 misses (32 KiB .. 256 KiB) into ONE single DMA read! */
            if (off_in_blk == 0u && rem >= (2u * IC_BLOCK_SIZE)) {
                ic_u32 run = 1u;
                while (run < IC_MAX_ELEVATOR_RUN_BLOCKS &&
                       ((ic_u64)(run + 1u) * IC_BLOCK_SIZE) <= (ic_u64)rem &&
                       ((bidx + (ic_u64)run + 1ULL) << IC_BLOCK_SHIFT) <= c->cfg.volume_bytes &&
                       block_hash_find(c, bidx + run) == NULL) {
                    run++;
                }
                ic_u32 run_bytes = run * IC_BLOCK_SIZE;
                if (run >= 2u && (!c->cow || !ic_cow_has_active_range(c->cow, cur, run_bytes))) {
                    /* DMA strictly into private c->flush_buf (clean_only=1 never touches flush_buf!)
                     * so `out` is strictly write-only and NEVER read back into L1 RAM! */
                    IC_RESULT rr = c->ops.read_bytes(c->ops.ctx, cur, c->flush_buf, run_bytes);
                    if (rr != IC_OK) return rr;
                    memcpy(out, c->flush_buf, run_bytes);
                    for (ic_u32 k = 0; k < run; ++k) {
                        boot_trace_record(c, bidx + k);
                        ic_u64 op_seq = 0ULL;
                        ic_u32 dlog2 = 31u;
                        if (cache_ml_eval_read_miss(c, bidx + k, io_blocks, IC_SECTORS_PER_BLOCK, &op_seq, &dlog2)) {
                            IC_BLOCK *nb = NULL;
                            if (acquire_block_ex(c, bidx + k, 1, &nb) == IC_OK && nb != NULL) {
                                memcpy(nb->data, c->flush_buf + ((ic_u64)k * IC_BLOCK_SIZE), IC_BLOCK_SIZE);
                                nb->valid_mask = IC_FULL_BLOCK_MASK;
                                nb->last_access_op = op_seq;
                                nb->last_io_blocks = (ic_u16)io_blocks;
                                nb->last_lba_delta_log2 = (ic_u8)dlog2;
                            }
                        }
                        c->stats.read_misses++;
                    }
                    out += run_bytes;
                    cur += run_bytes;
                    rem -= run_bytes;
                    continue;
                }
            }

            /* Single-block L1 Miss: check ML admission gate before allocating an L1 block! */
            ic_u32 valid_secs_in_vol = IC_SECTORS_PER_BLOCK;
            ic_u64 blk_base = bidx << IC_BLOCK_SHIFT;
            if (blk_base + IC_BLOCK_SIZE > c->cfg.volume_bytes) {
                valid_secs_in_vol = (ic_u32)((c->cfg.volume_bytes - blk_base) >> IC_SECTOR_SHIFT);
            }
            ic_u32 fetch_mask = make_sector_mask(0, valid_secs_in_vol);

            ic_u64 op_seq = 0ULL;
            ic_u32 dlog2 = 31u;
            int ml_admit = cache_ml_eval_read_miss(c, bidx, io_blocks, sec_cnt, &op_seq, &dlog2);

            IC_BLOCK *nb = NULL;
            IC_RESULT ar = ml_admit ? acquire_block_ex(c, bidx, 1, &nb) : IC_ERR_NO_MEMORY;
            if (ar != IC_OK || nb == NULL) {
                /* ML bypass OR low-memory / all-dirty graceful bypass: read requested slice directly (CoW + disk) */
                ic_u8 *tmp = c->io_scratch_buf;
                ic_u32 cow_filled = 0;
                if (c->cow) {
                    IC_RESULT cr = ic_cow_read_block(c->cow, bidx, req_mask, tmp, &cow_filled);
                    if (cr != IC_OK) return cr;
                }
                ic_u32 disk_mask = req_mask & ~cow_filled;
                if (disk_mask != 0) {
                    IC_RESULT rr = read_sectors_from_disk(c, bidx, disk_mask, tmp);
                    if (rr != IC_OK) return rr;
                }
                memcpy(out, tmp + off_in_blk, chunk);
                c->stats.read_misses++;
            } else {
                /* Read base 16 KiB from disk first, then overlay any L2 CoW sectors on top */
                ic_u32 cow_filled = 0;
                if (c->cow) {
                    IC_RESULT cr = ic_cow_read_block(c->cow, bidx, fetch_mask, nb->data, &cow_filled);
                    if (cr != IC_OK) {
                        discard_cached_block(c, nb);
                        return cr;
                    }
                }
                ic_u32 disk_mask = fetch_mask & ~cow_filled;
                if (disk_mask != 0) {
                    IC_RESULT rr = read_sectors_from_disk(c, bidx, disk_mask, nb->data);
                    if (rr != IC_OK) {
                        discard_cached_block(c, nb);
                        return rr;
                    }
                }
                nb->valid_mask = fetch_mask;
                nb->last_access_op = op_seq;
                nb->last_io_blocks = (ic_u16)io_blocks;
                nb->last_lba_delta_log2 = (ic_u8)dlog2;
                memcpy(out, nb->data + off_in_blk, chunk);
                if (cow_filled == req_mask) c->stats.read_hits++;
                else c->stats.read_misses++;
            }
        }

        out += chunk;
        cur += chunk;
        rem -= chunk;
    }

    return IC_OK;
}

/* ==================== Core Block Write ==================== */

/* A successful direct transfer supersedes any overlapping L1 bytes. */
static void invalidate_range_after_direct_write(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len) {
    ic_u64 aligned_start = byte_offset & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    ic_u64 aligned_end = (byte_offset + (ic_u64)len + (IC_SECTOR_SIZE - 1u)) & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    if (aligned_end > c->cfg.volume_bytes) aligned_end = c->cfg.volume_bytes;
    if (aligned_start >= aligned_end) return;

    ic_u64 first_blk = aligned_start >> IC_BLOCK_SHIFT;
    ic_u64 last_blk  = (aligned_end - 1ULL) >> IC_BLOCK_SHIFT;

    for (ic_u64 bidx = first_blk; bidx <= last_blk; ++bidx) {
        IC_BLOCK *blk = block_hash_find(c, bidx);
        if (!blk) continue;

        ic_u64 blk_start = bidx << IC_BLOCK_SHIFT;
        ic_u64 ov_start = (aligned_start > blk_start) ? aligned_start : blk_start;
        ic_u64 ov_end = (aligned_end < (blk_start + IC_BLOCK_SIZE))
                        ? aligned_end : (blk_start + IC_BLOCK_SIZE);
        ic_u32 sec0 = (ic_u32)((ov_start - blk_start) >> IC_SECTOR_SHIFT);
        ic_u32 secN = (ic_u32)((ov_end - ov_start) >> IC_SECTOR_SHIFT);
        ic_u32 ov_mask = make_sector_mask(sec0, secN);

        blk->dirty_mask &= ~ov_mask;
        blk->valid_mask &= ~ov_mask;
        if (blk->dirty_mask == 0) {
            dirty_list_remove(c, blk);
        }
    }
}

static IC_RESULT finish_direct_write(IC_CACHE *c, ic_u64 off, ic_u32 len, ic_u32 flags) {
    /* A CoW invalidation orders home data before the journal barrier. For an
     * explicit write-through without an overlap, issue the barrier ourselves
     * because a reconstructed synchronous IRP lacks SL_WRITE_THROUGH. */
    int force = (flags & IC_WRITE_FLAG_WRITE_THROUGH) != 0u;
    if (c->cow) {
        if (force && ic_cow_has_active_range(c->cow, off, len)) force = 0;
        IC_RESULT ir = ic_cow_invalidate_range(c->cow, off, len);
        if (ir != IC_OK) return ir;
    }
    return (force && c->ops.flush_disk) ? c->ops.flush_disk(c->ops.ctx) : IC_OK;
}

IC_RESULT ic_cache_write(IC_CACHE *c, ic_u64 byte_offset, const void *buf, ic_u32 len, ic_u32 write_flags) {
    if (!c || !buf) return IC_ERR_INVALID_ARG;
    if (len == 0) return IC_OK;
    if (!range_within_volume(c->cfg.volume_bytes, byte_offset, len)) return IC_ERR_OUT_OF_RANGE;
    if (ic_cow_invalidation_pending(c->cow)) {
        IC_RESULT pending = ic_cow_invalidate_end_batch(c->cow);
        if (pending != IC_OK) return pending;
    }

    /* 1. Unaligned write OR write overlapping CoW region -> flush partial-sector dirty neighbors, write disk, then invalidate! */
    ic_u32 align_mask = c->cfg.sector_size - 1u;
    if ((byte_offset & align_mask) != 0u || (len & align_mask) != 0u ||
        (c->cow && ic_cow_overlaps_region(c->cow, byte_offset, len))) {
        IC_RESULT fr = flush_range_for_direct_read(c, byte_offset, len);
        if (fr != IC_OK) return fr;
        IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, byte_offset, buf, len);
        if (wr != IC_OK) return wr;
        invalidate_range_after_direct_write(c, byte_offset, len);
        return finish_direct_write(c, byte_offset, len, write_flags);
    }

    /* 2. Paging I/O Zero-Alloc Path: persist to disk FIRST so I/O failures NEVER corrupt L1 RAM or lose dirty data! */
    if ((write_flags & IC_WRITE_FLAG_PAGING_IO) != 0) {
        IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, byte_offset, buf, len);
        if (wr != IC_OK) return wr;

        const ic_u8 *in = (const ic_u8 *)buf;
        ic_u64 cur = byte_offset;
        ic_u32 rem = len;
        while (rem > 0) {
            ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
            ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
            ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
            if (chunk > rem) chunk = rem;
            ic_u32 start_sec = off_in_blk >> IC_SECTOR_SHIFT;
            ic_u32 sec_cnt = chunk >> IC_SECTOR_SHIFT;
            ic_u32 wmask = make_sector_mask(start_sec, sec_cnt);

            IC_BLOCK *blk = block_hash_find(c, bidx);
            if (blk != NULL) {
                /* Update cached copy in-place with ZERO allocation after durable disk write */
                memcpy(blk->data + off_in_blk, in, chunk);
                blk->valid_mask |= wmask;
                blk->dirty_mask &= ~wmask;
                if (blk->dirty_mask == 0) dirty_list_remove(c, blk);
            }
            in += chunk;
            cur += chunk;
            rem -= chunk;
        }
        c->stats.paging_bypass_writes++;
        return finish_direct_write(c, byte_offset, len, write_flags);
    }

    /* 3. Large Sequential Write-Around: write disk FIRST, then invalidate L1 & tombstone CoW! */
    if (len >= c->cfg.write_around_bytes) {
        IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, byte_offset, buf, len);
        if (wr != IC_OK) return wr;
        invalidate_range_after_direct_write(c, byte_offset, len);
        if (c->ml) {
            ic_u64 bidx = byte_offset >> IC_BLOCK_SHIFT;
            (void)ic_ml_next_op(c->ml);
            (void)ic_ml_track_lba_delta_log2(c->ml, bidx, 1);
            ic_u16 fl = (ic_u16)(IC_ML_EVT_WRITE | IC_ML_EVT_BYPASS);
            if (cache_in_boot_window(c)) fl |= IC_ML_EVT_BOOT_WINDOW;
            ic_ml_trace_push(
                c->ml, bidx, len >> IC_SECTOR_SHIFT, fl, (~0ULL),
                ic_ml_compute_zone_pct(bidx, cache_total_blocks(c)),
                cache_fill_pct(c)
            );
        }
        c->stats.write_around_bypass++;
        return finish_direct_write(c, byte_offset, len, write_flags);
    }

    /* 4. Explicit Write-Through mode (defer_write_ms == 0 or WRITE_THROUGH flag) */
    if (c->cfg.defer_write_ms == 0 || (write_flags & IC_WRITE_FLAG_WRITE_THROUGH) != 0) {
        IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, byte_offset, buf, len);
        if (wr != IC_OK) return wr;
        /* Keep existing L1 blocks coherent in-place */
        ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
        const ic_u8 *in = (const ic_u8 *)buf;
        ic_u64 cur = byte_offset;
        ic_u32 rem = len;
        while (rem > 0) {
            ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
            ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
            ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
            if (chunk > rem) chunk = rem;
            ic_u32 sec_cnt = chunk >> IC_SECTOR_SHIFT;
            ic_u32 wmask = make_sector_mask(off_in_blk >> IC_SECTOR_SHIFT, sec_cnt);

            IC_BLOCK *blk = block_hash_find(c, bidx);
            if (blk) {
                memcpy(blk->data + off_in_blk, in, chunk);
                blk->valid_mask |= wmask;
                blk->dirty_mask &= ~wmask;
                if (blk->dirty_mask == 0) dirty_list_remove(c, blk);
                arc_promote_hit(c, blk);
                cache_ml_on_write_access(c, blk, bidx, io_blocks, sec_cnt, 1);
            } else {
                cache_ml_on_write_access(c, NULL, bidx, io_blocks, sec_cnt, 0);
            }
            in += chunk;
            cur += chunk;
            rem -= chunk;
        }
        return finish_direct_write(c, byte_offset, len, write_flags);
    }

    /* 5. Fast Defer-Write + Zero-RMW Sector Bitmap Absorption + Coalescing! */
    ic_u32 io_blocks = ic_ml_clamp_io_blocks(len);
    const ic_u8 *in = (const ic_u8 *)buf;
    ic_u64 cur = byte_offset;
    ic_u32 rem = len;
    ic_u64 now = cache_now_ms(c);

    while (rem > 0) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 off_in_blk = (ic_u32)(cur & (IC_BLOCK_SIZE - 1u));
        ic_u32 chunk = IC_BLOCK_SIZE - off_in_blk;
        if (chunk > rem) chunk = rem;
        ic_u32 sec_cnt = chunk >> IC_SECTOR_SHIFT;
        ic_u32 wmask = make_sector_mask(off_in_blk >> IC_SECTOR_SHIFT, sec_cnt);

        IC_BLOCK *blk = block_hash_find(c, bidx);
        int was_hit = (blk != NULL) ? 1 : 0;
        if (blk == NULL) {
            IC_RESULT ar = acquire_block(c, bidx, &blk);
            if (ar != IC_OK || blk == NULL) {
                /* Graceful low-memory fallback: write remaining slice directly to disk, then invalidate L1 & CoW */
                IC_RESULT wr = c->ops.write_bytes(c->ops.ctx, cur, in, rem);
                if (wr != IC_OK) return wr;
                invalidate_range_after_direct_write(c, cur, rem);
                return finish_direct_write(c, cur, rem, write_flags);
            }
        } else {
            arc_promote_hit(c, blk);
        }

        if ((blk->dirty_mask & wmask) != 0) {
            c->stats.write_coalesced++;
        }
        memcpy(blk->data + off_in_blk, in, chunk);
        blk->valid_mask |= wmask;
        blk->dirty_mask |= wmask;
        dirty_list_add(c, blk, now);
        cache_ml_on_write_access(c, blk, bidx, io_blocks, sec_cnt, was_hit);
        c->stats.write_absorbed++;

        in += chunk;
        cur += chunk;
        rem -= chunk;
    }

    return maybe_enforce_dirty_watermark(c);
}

/* ==================== Flush, Background Tick, Elastic RAM & Prefetch ==================== */

IC_RESULT ic_cache_flush(IC_CACHE *c, int strict_barrier, int destage_cow) {
    if (!c) return IC_ERR_INVALID_ARG;
    if (ic_cow_invalidation_pending(c->cow)) {
        IC_RESULT pending = ic_cow_invalidate_end_batch(c->cow);
        if (pending != IC_OK) return pending;
    }

    if (!strict_barrier && !destage_cow && c->cow != NULL && !c->cfg.honor_app_flush && c->cfg.defer_write_ms > 0) {
        /*
         * Outer-Track Sequential CoW Fast Flush:
         *   - Commit any dirty L1 burst sequentially into the CoW ring (ic_cow_append_batch
         *     already issues write-ahead flush_disk() BEFORE clearing dirty_mask!).
         *   - When dirty_count == 0, STILL unconditionally issue ops.flush_disk() so any
         *     prior background home writes, paging-IO, or write-around writes hit platter!
         */
        if (c->dirty_count > 0) {
            return elevator_flush_dirty(c, 0, 0, 1, 0, 1);
        }
        if (c->ops.flush_disk) {
            return c->ops.flush_disk(c->ops.ctx);
        }
        return IC_OK;
    }

    /*
     * Mandatory strict barrier (Shutdown / Hibernate / Dismount / LockVolume / CLI flush /
     * HonorAppFlush=1 / RAM-only mode where c->cow == NULL):
     * 1. Flush ALL dirty L1 blocks to home LBAs + hardware flush barrier BEFORE clearing dirty_mask!
     * 2. If destage_cow != 0 and L2 CoW log is attached, destage all remaining CoW entries & checkpoint.
     */
    IC_RESULT r = elevator_flush_dirty(c, 1, 0, 0, 0, 1);
    if (r != IC_OK) return r;

    if (destage_cow && c->cow != NULL) {
        r = ic_cow_destage(c->cow, 1, 0);
        if (r != IC_OK) return r;
    }

    return IC_OK;
}

IC_RESULT ic_cache_background_tick(IC_CACHE *c, ic_u32 max_blocks_to_flush) {
    if (!c) return IC_ERR_INVALID_ARG;
    if (max_blocks_to_flush == 0) max_blocks_to_flush = 128u;

    /* 1. Flush aged dirty blocks (or spill to CoW if attached and dirty count is high) */
    if (c->dirty_count > 0) {
        int aged_only = 1;
        ic_u32 high = (c->cfg.target_blocks * c->cfg.dirty_high_pct) / 100u;
        if (c->dirty_count >= high) aged_only = 0;

        /* When idle and flushing aged blocks, write straight to home LBAs in elevator order! */
        IC_RESULT r = elevator_flush_dirty(c, 0, aged_only, 0, max_blocks_to_flush, 0);
        if (r != IC_OK) return r;
    }

    /* 2. During disk idle, lazily destage committed CoW log entries back to home LBAs in elevator order */
    if (c->cow != NULL && (!c->ops.has_foreground_waiters || !c->ops.has_foreground_waiters(c->ops.ctx))) {
        IC_RESULT dr = ic_cow_destage(c->cow, 0, 64u);
        if (dr != IC_OK) return dr;
    }

    return IC_OK;
}

IC_RESULT ic_cache_set_target_blocks(IC_CACHE *c, ic_u32 new_target_blocks) {
    if (!c) return IC_ERR_INVALID_ARG;
    if (new_target_blocks < c->cfg.min_blocks) new_target_blocks = c->cfg.min_blocks;
    if (new_target_blocks > c->cfg.max_blocks) new_target_blocks = c->cfg.max_blocks;
    c->cfg.target_blocks = new_target_blocks;
    if (c->arc_p > new_target_blocks) c->arc_p = new_target_blocks / 2u;
    ic_ml_set_cache_capacity(c->ml, new_target_blocks);

    /* Evict & free excess blocks immediately back to Windows NonPagedPool! */
    while ((c->t1.count + c->t2.count) > c->cfg.target_blocks) {
        IC_RESULT er = evict_one_block(c, 0, NULL);
        if (er != IC_OK) return er;
    }
    return IC_OK;
}

static void discard_cached_block(IC_CACHE *c, IC_BLOCK *blk) {
    if ((blk->reserved & IC_BLK_FLAG_HOTPACK_SEALED) != 0u) {
        c->hotpack_sealed_evicted = 1u;
    }
    if (blk->in_dirty_list) {
        dirty_list_remove(c, blk);
    }
    if (blk->list_id == IC_LIST_T1) {
        blist_remove(&c->t1, blk);
    } else if (blk->list_id == IC_LIST_T2) {
        blist_remove(&c->t2, blk);
    }
    block_hash_remove(c, blk);
    ic_free(blk->data, IC_POOL_TAG_DATA);
    ic_free(blk, IC_POOL_TAG_META);
}

static void prune_list_for_shrink(IC_CACHE *c, IC_BLOCK_LIST *lst, ic_u64 new_volume_bytes) {
    IC_BLOCK *blk = lst->head;
    while (blk != NULL) {
        IC_BLOCK *next = blk->lru_next;
        ic_u64 blk_start = blk->block_idx << IC_BLOCK_SHIFT;
        if (blk_start >= new_volume_bytes) {
            discard_cached_block(c, blk);
        } else if (blk_start + IC_BLOCK_SIZE > new_volume_bytes) {
            ic_u32 keep_secs = (ic_u32)((new_volume_bytes - blk_start) >> IC_SECTOR_SHIFT);
            ic_u32 keep_mask = make_sector_mask(0, keep_secs);
            blk->dirty_mask &= keep_mask;
            blk->valid_mask &= keep_mask;
            if (keep_secs < IC_SECTORS_PER_BLOCK) {
                ic_u32 zero_off = keep_secs << IC_SECTOR_SHIFT;
                memset(blk->data + zero_off, 0, IC_BLOCK_SIZE - zero_off);
            }
            if (blk->dirty_mask == 0 && blk->in_dirty_list) {
                dirty_list_remove(c, blk);
            }
            if (blk->valid_mask == 0) {
                discard_cached_block(c, blk);
            }
        }
        blk = next;
    }
}

static void prune_ghosts_for_shrink(IC_CACHE *c, IC_GHOST_LIST *lst, ic_u64 new_volume_bytes) {
    IC_GHOST *g = lst->head;
    while (g != NULL) {
        IC_GHOST *next = g->lru_next;
        if ((g->block_idx << IC_BLOCK_SHIFT) >= new_volume_bytes) {
            ghost_remove(c, g);
        }
        g = next;
    }
}

IC_RESULT ic_cache_set_limits(IC_CACHE *c, ic_u32 max_blocks, ic_u32 target_blocks, ic_u32 min_blocks) {
    if (!c || max_blocks == 0) return IC_ERR_INVALID_ARG;
    if (min_blocks == 0) min_blocks = 1u;
    if (min_blocks > max_blocks) min_blocks = max_blocks;
    if (target_blocks < min_blocks) target_blocks = min_blocks;
    if (target_blocks > max_blocks) target_blocks = max_blocks;

    c->cfg.max_blocks = max_blocks;
    c->cfg.min_blocks = min_blocks;
    IC_RESULT r = ic_cache_set_target_blocks(c, target_blocks);

    ic_u32 gcap = c->cfg.target_blocks;
    if (gcap < 16u) gcap = 16u;
    if (gcap > 32768u) gcap = 32768u;
    while (c->b1.count > gcap && c->b1.tail != NULL) ghost_remove(c, c->b1.tail);
    while (c->b2.count > gcap && c->b2.tail != NULL) ghost_remove(c, c->b2.tail);
    return r;
}

/* Clean-only live attach and explicit initialization cannot replay writes
 * outside the journal. Preserve the existing working set, including boot
 * prefetch, while dropping every L1 line that touches the container. */
IC_RESULT ic_cache_prepare_cow_attach(IC_CACHE *c, const IC_COW_EXTENT *extent) {
    if (!c || c->cow || !extent || !extent->start_byte_offset || !extent->length_bytes ||
        ((extent->start_byte_offset | extent->length_bytes) & 4095u) ||
        extent->start_byte_offset >= c->cfg.volume_bytes ||
        extent->length_bytes > c->cfg.volume_bytes - extent->start_byte_offset)
        return IC_ERR_INVALID_ARG;
    if (c->dirty_count) {
        IC_RESULT result = ic_cache_flush(c, 1, 1);
        if (result != IC_OK) return result;
    }
    const ic_u64 first = extent->start_byte_offset >> IC_BLOCK_SHIFT;
    const ic_u64 last = (extent->start_byte_offset + extent->length_bytes - 1u) >> IC_BLOCK_SHIFT;
    for (unsigned i = 0; i < 2; ++i) {
        IC_BLOCK *b = i ? c->t2.head : c->t1.head;
        while (b) {
            IC_BLOCK *next = b->lru_next;
            if (b->block_idx >= first && b->block_idx <= last) discard_cached_block(c, b);
            b = next;
        }
    }
    return IC_OK;
}

IC_RESULT ic_cache_invalidate_clean(IC_CACHE *c) {
    if (!c) return IC_ERR_INVALID_ARG;
    ic_cache_cancel_hot_hints(c);
    if (c->dirty_count > 0 || c->cow != NULL) {
        IC_RESULT fr = ic_cache_flush(c, 1, 1);
        if (fr != IC_OK) return fr;
    }
    while (c->t1.head != NULL) {
        discard_cached_block(c, c->t1.head);
    }
    while (c->t2.head != NULL) {
        discard_cached_block(c, c->t2.head);
    }
    while (c->b1.tail != NULL) {
        ghost_remove(c, c->b1.tail);
    }
    while (c->b2.tail != NULL) {
        ghost_remove(c, c->b2.tail);
    }
    c->arc_p = c->cfg.target_blocks / 2u;
    ic_ml_reset_runtime(c->ml);
    return IC_OK;
}

IC_RESULT ic_cache_resize_volume(IC_CACHE *c, ic_u64 new_volume_bytes) {
    if (!c || new_volume_bytes < (ic_u64)c->cfg.sector_size) return IC_ERR_INVALID_ARG;
    if (new_volume_bytes == c->cfg.volume_bytes) return IC_OK;
    ic_cache_cancel_hot_hints(c);

    if (new_volume_bytes > c->cfg.volume_bytes) {
        /* Online volume extend: existing valid/dirty sector bitmasks remain valid */
        c->cfg.volume_bytes = new_volume_bytes;
        if (c->cow != NULL) {
            ic_cow_set_volume_bytes(c->cow, new_volume_bytes);
        }
        return IC_OK;
    }

    /* Online volume shrink (P0-E.3 / T-C15):
     *   1. Flush ALL dirty L1 blocks & destage CoW BEFORE shrinking so dirty tail blocks are persisted
     *      instead of silently discarded! (If lower volume already shrank and rejects OOB tail writes,
     *      we still prune tail blocks and flush all surviving kept blocks < new_volume_bytes.)
     *   2. Evict cached L1 blocks, ghosts, boot_trace & CoW entries >= new_volume_bytes so any future
     *      extend reads fresh disk contents rather than stale pre-shrink RAM shadows. */
    IC_RESULT pre_r = ic_cache_flush(c, 1, 1);

    prune_list_for_shrink(c, &c->t1, new_volume_bytes);
    prune_list_for_shrink(c, &c->t2, new_volume_bytes);
    prune_ghosts_for_shrink(c, &c->b1, new_volume_bytes);
    prune_ghosts_for_shrink(c, &c->b2, new_volume_bytes);
    if (c->cow != NULL) {
        ic_cow_discard_above(c->cow, new_volume_bytes);
    }

    c->cfg.volume_bytes = new_volume_bytes;

    if (c->boot_trace != NULL && c->boot_trace_count > 0) {
        ic_u32 dst = 0;
        for (ic_u32 i = 0; i < c->boot_trace_count; ++i) {
            if (c->boot_trace[i] <= (new_volume_bytes >> IC_BLOCK_SHIFT) &&
                range_within_volume(new_volume_bytes, c->boot_trace[i] << IC_BLOCK_SHIFT, IC_BLOCK_SIZE)) {
                c->boot_trace[dst++] = c->boot_trace[i];
            }
        }
        c->boot_trace_count = dst;
    }

    if (pre_r != IC_OK) {
        return ic_cache_flush(c, 1, 1);
    }
    return IC_OK;
}

IC_RESULT ic_cache_on_low_memory(IC_CACHE *c) {
    if (!c) return IC_ERR_INVALID_ARG;
    ic_cache_cancel_hot_hints(c);
    /* Cut current target in half immediately down to min_blocks floor! */
    ic_u32 shrunk = c->cfg.target_blocks / 2u;
    if (shrunk < c->cfg.min_blocks) shrunk = c->cfg.min_blocks;
    return ic_cache_set_target_blocks(c, shrunk);
}

IC_RESULT ic_cache_on_memory_recovered(IC_CACHE *c) {
    if (!c) return IC_ERR_INVALID_ARG;
    /* Gently re-expand target by +25% toward max_blocks */
    ic_u32 step = c->cfg.max_blocks / 4u;
    if (step < 64u) step = 64u;
    ic_u32 grown = c->cfg.target_blocks + step;
    if (grown > c->cfg.max_blocks) grown = c->cfg.max_blocks;
    return ic_cache_set_target_blocks(c, grown);
}

void ic_cache_update_defer_ms(IC_CACHE *c, ic_u32 defer_write_ms, ic_u32 honor_app_flush) {
    if (!c) return;
    c->cfg.defer_write_ms = defer_write_ms;
    c->cfg.honor_app_flush = honor_app_flush ? 1u : 0u;
    if (defer_write_ms == 0 && c->dirty_count > 0) {
        (void)ic_cache_flush(c, 1, 0);
    }
}

ic_u32 ic_cache_copy_boot_trace(const IC_CACHE *c, ic_u64 *out_blocks, ic_u32 max_entries) {
    if (!c || !c->boot_trace || !out_blocks || max_entries == 0) return 0;
    ic_u32 n = (c->boot_trace_count < max_entries) ? c->boot_trace_count : max_entries;
    memcpy(out_blocks, c->boot_trace, sizeof(ic_u64) * n);
    return n;
}

static void heapsort_u64(ic_u64 *arr, ic_u32 n) {
    if (n < 2) return;
    for (ic_u32 start = n / 2; start > 0; --start) {
        ic_u32 root = start - 1;
        while (root * 2 + 1 < n) {
            ic_u32 child = root * 2 + 1;
            if (child + 1 < n && arr[child] < arr[child + 1]) child++;
            if (arr[root] < arr[child]) {
                ic_u64 t = arr[root]; arr[root] = arr[child]; arr[child] = t;
                root = child;
            } else break;
        }
    }
    for (ic_u32 end = n - 1; end > 0; --end) {
        ic_u64 t = arr[0]; arr[0] = arr[end]; arr[end] = t;
        ic_u32 root = 0;
        while (root * 2 + 1 < end) {
            ic_u32 child = root * 2 + 1;
            if (child + 1 < end && arr[child] < arr[child + 1]) child++;
            if (arr[root] < arr[child]) {
                ic_u64 t2 = arr[root]; arr[root] = arr[child]; arr[child] = t2;
                root = child;
            } else break;
        }
    }
}

/*
 * Boot Sequential Pre-Warmer:
 * Sorts saved boot LBA block indices ascending and merges adjacent blocks up to 256 KiB
 * into single sequential reads — turning thousands of cold-boot random HDD seeks into ~2 seconds of sequential throughput!
 */
IC_RESULT ic_cache_prefetch_blocks(IC_CACHE *c, const ic_u64 *block_indices, ic_u32 count) {
    if (!c || !block_indices || count == 0) return IC_OK;
    if (count > IC_MAX_PREFETCH_BLOCKS) count = IC_MAX_PREFETCH_BLOCKS;

    ic_u64 *sorted = (ic_u64 *)ic_alloc_uninit(sizeof(ic_u64) * count, IC_POOL_TAG_META);
    if (!sorted) return IC_ERR_NO_MEMORY;
    memcpy(sorted, block_indices, sizeof(ic_u64) * count);
    heapsort_u64(sorted, count);

    /* Deduplicate sorted block indices (overflow-safe against volume_bytes!) */
    ic_u32 uniq = 0;
    ic_u64 max_full_blks = c->cfg.volume_bytes >> IC_BLOCK_SHIFT;
    for (ic_u32 i = 0; i < count; ++i) {
        if (uniq == 0 || sorted[i] != sorted[uniq - 1u]) {
            if (sorted[i] < max_full_blks) {
                sorted[uniq++] = sorted[i];
            }
        }
    }

    ic_u32 i = 0;
    while (i < uniq) {
        if (c->ops.has_foreground_waiters && c->ops.has_foreground_waiters(c->ops.ctx)) {
            break; /* Never stall interactive user I/O */
        }
        /* Skip blocks already in RAM */
        if (block_hash_find(c, sorted[i]) != NULL) {
            i++;
            continue;
        }
        /* For huge boot pre-warms (>256 blocks), stop at 75% fill; for targeted Markov batches (<=256), allow full warm cache! */
        if (uniq > 256u && (c->t1.count + c->t2.count) >= (c->cfg.target_blocks * 3u) / 4u) {
            break;
        }

        ic_u32 run = 1;
        while (i + run < uniq && run < IC_MAX_ELEVATOR_RUN_BLOCKS &&
               sorted[i + run] == sorted[i] + run &&
               block_hash_find(c, sorted[i + run]) == NULL) {
            run++;
        }

        ic_u64 start_off = sorted[i] << IC_BLOCK_SHIFT;
        ic_u32 total_len = run * IC_BLOCK_SIZE;
        if (c->cow && ic_cow_overlaps_region(c->cow, start_off, total_len)) {
            i += run;
            continue;
        }

        IC_RESULT rr = c->ops.read_bytes(c->ops.ctx, start_off, c->flush_buf, total_len);
        if (rr != IC_OK) {
            i += run;
            continue;
        }
        for (ic_u32 r = 0; r < run; ++r) {
            ic_u64 bidx = sorted[i + r];
            IC_BLOCK *nb = NULL;
            if (acquire_block_ex(c, bidx, 1, &nb) == IC_OK && nb != NULL) {
                memcpy(nb->data, c->flush_buf + ((ic_u64)r * IC_BLOCK_SIZE), IC_BLOCK_SIZE);
                if (c->cow) {
                    ic_u32 cow_mask = 0;
                    IC_RESULT cr = ic_cow_read_block(c->cow, bidx, IC_FULL_BLOCK_MASK, nb->data, &cow_mask);
                    if (cr != IC_OK) {
                        discard_cached_block(c, nb);
                        continue;
                    }
                }
                nb->valid_mask = IC_FULL_BLOCK_MASK;
                nb->reserved |= IC_BLK_FLAG_PREFETCHED;
                nb->last_access_op = ic_ml_total_ops(c->ml);
                nb->last_io_blocks = 1u;
                nb->last_lba_delta_log2 = 8u;
                if (c->ml) {
                    ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), bidx);
                    ic_ml_record_prefetch_issued(c->ml);
                }
            }
        }
        i += run;
    }

    ic_free(sorted, IC_POOL_TAG_META);
    return IC_OK;
}

void ic_cache_hotpack_seal_begin(IC_CACHE *c) {
    if (!c) return;
    c->hotpack_sealed_evicted = 0u;
    for (IC_BLOCK *b = c->t2.head; b != NULL; b = b->lru_next) {
        b->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_HOTPACK_SEALED);
    }
    for (IC_BLOCK *b = c->t1.head; b != NULL; b = b->lru_next) {
        b->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_HOTPACK_SEALED);
    }
}

int ic_cache_block_may_be_in_hotpack(const IC_CACHE *c, ic_u64 block_idx) {
    if (!c) return 1;
    if (c->hotpack_sealed_evicted != 0u) return 1;
    IC_BLOCK *b = block_hash_find(c, block_idx);
    if (b != NULL && (b->reserved & IC_BLK_FLAG_HOTPACK_SEALED) != 0u) {
        return 1;
    }
    return 0;
}

static ic_u32 cache_visit_hot_blocks(const IC_CACHE *c, ic_u32 max_blocks,
                                     IC_HOT_BLOCK_VISITOR visitor, void *ctx, int seal) {
    if (!c || !visitor || max_blocks == 0) return 0;
    ic_u32 count = 0, trace_scanned = 0;
    int stop = 0;

    /* Pass 0: Boot-time hotset blocks (both full 16 KiB and partial 4 KiB NTFS/registry blocks!) */
    if (c->boot_trace != NULL && c->boot_trace_count > 0) {
        for (ic_u32 i = 0; i < c->boot_trace_count && count < max_blocks && !stop; ++i) {
            trace_scanned = i + 1u;
            IC_BLOCK *b = block_hash_find(c, c->boot_trace[i]);
            if (b != NULL && b->valid_mask != 0u && b->dirty_mask == 0u &&
                (b->reserved & IC_BLK_FLAG_HP_VISITED) == 0u) {
                b->reserved |= IC_BLK_FLAG_HP_VISITED;
                int vret = visitor(ctx, b->block_idx, b->valid_mask, b->data);
                if (vret == 0) {
                    stop = 1;
                    break;
                }
                if (vret > 0) {
                    if (seal) b->reserved |= IC_BLK_FLAG_HOTPACK_SEALED;
                    count++;
                }
            }
        }
    }

    /* Pass 1: Frequent working set T2 (MRU -> LRU) — hottest OS/NTFS/App blocks next! */
    IC_BLOCK *b = c->t2.head;
    while (b != NULL && count < max_blocks && !stop) {
        if (b->valid_mask != 0u && b->dirty_mask == 0u &&
            (b->reserved & IC_BLK_FLAG_HP_VISITED) == 0u) {
            int vret = visitor(ctx, b->block_idx, b->valid_mask, b->data);
            if (vret == 0) {
                stop = 1;
                break;
            }
            if (vret > 0) {
                if (seal) b->reserved |= IC_BLK_FLAG_HOTPACK_SEALED;
                count++;
            }
        }
        b = b->lru_next;
    }

    /* Pass 2: Recent working set T1 (MRU -> LRU) */
    b = c->t1.head;
    while (b != NULL && count < max_blocks && !stop) {
        if (b->valid_mask != 0u && b->dirty_mask == 0u &&
            (b->reserved & IC_BLK_FLAG_HP_VISITED) == 0u) {
            int vret = visitor(ctx, b->block_idx, b->valid_mask, b->data);
            if (vret == 0) {
                stop = 1;
                break;
            }
            if (vret > 0) {
                if (seal) b->reserved |= IC_BLK_FLAG_HOTPACK_SEALED;
                count++;
            }
        }
        b = b->lru_next;
    }

    /* T1 and T2 are disjoint. Only the boot trace can give duplicate visits,
     * so a short hint list need not scan the full cache to clear its marks. */
    for (ic_u32 i = 0; i < trace_scanned; ++i) {
        b = block_hash_find(c, c->boot_trace[i]);
        if (b != NULL) b->reserved &= (ic_u16)(0xFFFFu ^ IC_BLK_FLAG_HP_VISITED);
    }
    return count;
}

ic_u32 ic_cache_visit_hot_blocks(const IC_CACHE *c, ic_u32 max_blocks, IC_HOT_BLOCK_VISITOR visitor, void *ctx) {
    return cache_visit_hot_blocks(c, max_blocks, visitor, ctx, 1);
}

ic_u32 ic_cache_visit_hint_blocks(const IC_CACHE *c, ic_u32 max_blocks, IC_HOT_BLOCK_VISITOR visitor, void *ctx) {
    return cache_visit_hot_blocks(c, max_blocks, visitor, ctx, 0);
}

/* The saved order is hottest first. Append hints after resident T2
 * entries, or immediately before a colder hint already read as a neighbour.
 * Existing foreground entries always keep their normal ARC position. */
static void blist_insert_hint(IC_BLOCK_LIST *lst, IC_BLOCK *blk, IC_BLOCK *before) {
    blk->list_id = IC_LIST_T2;
    blk->reserved |= IC_BLK_FLAG_IDLE_HINT;
    blk->lru_prev = before ? before->lru_prev : lst->tail;
    blk->lru_next = before;
    if (blk->lru_prev) blk->lru_prev->lru_next = blk;
    else lst->head = blk;
    if (before) before->lru_prev = blk;
    else lst->tail = blk;
    ++lst->count;
}

static IC_RESULT preload_hot_block(IC_CACHE *c, ic_u64 block_idx, ic_u32 valid_mask,
                                    const ic_u8 *data_16k, int hint, IC_BLOCK *before) {
    if (!c || !data_16k || valid_mask == 0u) return IC_ERR_INVALID_ARG;
    if (block_idx >= (c->cfg.volume_bytes >> IC_BLOCK_SHIFT)) return IC_OK;

    /* Never overwrite a block that is already live in L1 RAM (could be newer/dirty!) */
    if (block_hash_find(c, block_idx) != NULL) return IC_OK;
    /* Stop once cache hits 90% of current target so free headroom remains for new I/O */
    if ((c->t1.count + c->t2.count) >= ((ic_u64)c->cfg.target_blocks * 90u) / 100u) return IC_OK;

    IC_BLOCK *blk = (IC_BLOCK *)ic_alloc_zero(sizeof(IC_BLOCK), IC_POOL_TAG_META);
    if (!blk) return IC_ERR_NO_MEMORY;
    blk->data = (ic_u8 *)ic_alloc_uninit(IC_BLOCK_SIZE, IC_POOL_TAG_DATA);
    if (!blk->data) {
        ic_free(blk, IC_POOL_TAG_META);
        return IC_ERR_NO_MEMORY;
    }

    blk->block_idx = block_idx;
    blk->valid_mask = valid_mask;
    blk->dirty_mask = 0;
    blk->last_access_op = ic_ml_total_ops(c->ml);
    blk->last_io_blocks = 1u;
    blk->last_lba_delta_log2 = 8u;
    blk->reserved = 0u;
    memcpy(blk->data, data_16k, IC_BLOCK_SIZE);

    /* Overlay any L2 CoW log sectors if present so HotPack never shadows newer CoW writes! */
    if (c->cow != NULL) {
        ic_u32 cow_mask = 0;
        IC_RESULT cr = ic_cow_read_block(c->cow, block_idx, IC_FULL_BLOCK_MASK, blk->data, &cow_mask);
        if (cr != IC_OK) {
            ic_free(blk->data, IC_POOL_TAG_DATA);
            ic_free(blk, IC_POOL_TAG_META);
            return cr;
        }
        blk->valid_mask |= cow_mask;
    }

    /* Preserve ARC L1 ∩ (B1 ∪ B2) = ∅ disjointness invariant */
    {
        IC_GHOST *g = ghost_find(c, block_idx);
        if (g != NULL) {
            ghost_remove(c, g);
        }
    }

    if (c->ml) {
        ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), block_idx);
        ic_ml_sketch_increment(ic_ml_get_sketch(c->ml), block_idx);
    }

    block_hash_insert(c, blk);
    if (hint) blist_insert_hint(&c->t2, blk, before);
    else blist_push_head(&c->t2, blk, IC_LIST_T2);
    return IC_OK;
}

IC_RESULT ic_cache_preload_hot_block_masked(IC_CACHE *c, ic_u64 block_idx, ic_u32 valid_mask, const ic_u8 *data_16k) {
    return preload_hot_block(c, block_idx, valid_mask, data_16k, 0, NULL);
}

IC_RESULT ic_cache_preload_hot_block(IC_CACHE *c, ic_u64 block_idx, const ic_u8 *data_16k) {
    return ic_cache_preload_hot_block_masked(c, block_idx, IC_FULL_BLOCK_MASK, data_16k);
}

/* The only state retained after validating the on-disk index is a list of
 * logical source blocks. No container file handle or physical extent is
 * needed between slices. The caller owns the cache exclusively and must
 * exclude overlapping lower writes, including asynchronous bypass I/O. */
#define IC_HINT_LOOKAHEAD     64u
#define IC_HINT_LIFETIME_MS   120000ULL
/* Bit 63 is outside the range of a validated 16 KiB block index. Keep
 * indices, never pointers to cache lines, across foreground I/O. */
#define IC_HINT_READ_AHEAD    (1ULL << 63)

void ic_cache_cancel_hot_hints(IC_CACHE *c) {
    if (!c) return;
    ic_free(c->hint_blocks, IC_POOL_TAG_META);
    c->hint_blocks = NULL;
    c->hint_count = 0;
    c->hint_next = 0;
}

int ic_cache_has_hot_hints(IC_CACHE *c) {
    if (!c || c->hint_next >= c->hint_count) return 0;
    if (cache_now_ms(c) - c->hint_created_ms < IC_HINT_LIFETIME_MS) return 1;
    ic_cache_cancel_hot_hints(c);
    return 0;
}

int ic_cache_can_preload_hint(const IC_CACHE *c, ic_u64 idx) {
    /* A partial L1 line is deliberately ineligible. Preloading never
     * replaces one, even if the sectors it contains are all clean. */
    return c && idx < (c->cfg.volume_bytes >> IC_BLOCK_SHIFT) &&
           !block_hash_find(c, idx) &&
           ic_cache_range_is_clean_disk(c, idx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE);
}

/* Keep the highest priority block in every submitted run. Combine only its
 * immediate neighbours from the next 64 candidates. A global LBA sort would
 * let low-priority, low-LBA data consume a short foreground budget first. */
static ic_u32 hint_run(const IC_CACHE *c, ic_u64 *start, ic_u32 headroom) {
    const ic_u64 priority = c->hint_blocks[c->hint_next];
    const ic_u32 remaining = c->hint_count - c->hint_next;
    const ic_u32 look = remaining < IC_HINT_LOOKAHEAD ? remaining : IC_HINT_LOOKAHEAD;
    const ic_u32 max_run = headroom < IC_MAX_ELEVATOR_RUN_BLOCKS ? headroom : IC_MAX_ELEVATOR_RUN_BLOCKS;
    ic_u32 lower = 0, upper = 0;
    for (ic_u32 i = 1; i < look; ++i) {
        ic_u64 idx = c->hint_blocks[c->hint_next + i];
        if (idx < priority && priority - idx < max_run) lower |= 1u << (ic_u32)(priority - idx);
        if (idx > priority && idx - priority < max_run) upper |= 1u << (ic_u32)(idx - priority);
    }
    ic_u32 run = 1;
    *start = priority;
    while (run < max_run && (lower & (1u << run)) &&
           ic_cache_can_preload_hint(c, priority - run)) {
        --*start;
        ++run;
    }
    for (ic_u32 delta = 1; run < max_run && (upper & (1u << delta)) &&
         ic_cache_can_preload_hint(c, priority + delta); ++delta) ++run;
    return run;
}

/* Coalescing can fetch hints 0 and 3 before 1 and 2. Only a previously
 * coalesced, still-resident, unpromoted hint from this plan may serve as
 * an insertion point. No earlier run can have reached past this window. */
static IC_BLOCK *next_colder_hint(IC_CACHE *c, const ic_u64 *indices, ic_u32 first, ic_u32 look) {
    for (ic_u32 i = first; i < look; ++i) {
        if (!(indices[i] & IC_HINT_READ_AHEAD)) continue;
        IC_BLOCK *b = block_hash_find(c, indices[i] & ~IC_HINT_READ_AHEAD);
        if (b && b->list_id == IC_LIST_T2 && (b->reserved & IC_BLK_FLAG_IDLE_HINT)) return b;
    }
    return NULL;
}

static IC_RESULT consume_hint_slice(IC_CACHE *c, const IC_DISK_OPS *ops,
                                    ic_u64 start_ms, ic_u64 slice_ms, ic_u32 max_requests) {
    const ic_u32 limit = (ic_u32)((ic_u64)c->cfg.target_blocks * 9u / 10u);
    IC_RESULT status = IC_OK;
    while (c->hint_next < c->hint_count) {
        ic_u32 live = c->t1.count + c->t2.count;
        if (live >= limit || cache_now_ms(c) - c->hint_created_ms >= IC_HINT_LIFETIME_MS) break;
        if (!max_requests || (ops->has_foreground_waiters && ops->has_foreground_waiters(ops->ctx)) ||
            (ops->now_ms && ops->now_ms(ops->ctx) - start_ms >= slice_ms)) return IC_OK;

        /* Recheck every line immediately before issue. Some may have become
         * resident, dirty, or redirected by CoW since the last idle slice. */
        if (!ic_cache_can_preload_hint(c, c->hint_blocks[c->hint_next])) {
            ++c->hint_next;
            continue;
        }
        ic_u64 start;
        ic_u32 run = hint_run(c, &start, limit - live);
        status = ops->read_bytes(ops->ctx, start << IC_BLOCK_SHIFT, c->flush_buf, run * IC_BLOCK_SIZE);
        if (status != IC_OK) break;
        --max_requests;
        /* Copy the physical read in saved rank order, even for descending
         * or interleaved LBAs. The highest priority line gets memory first. */
        ic_u32 remaining = c->hint_count - c->hint_next;
        ic_u32 look = remaining < IC_HINT_LOOKAHEAD ? remaining : IC_HINT_LOOKAHEAD;
        ic_u64 *indices = c->hint_blocks + c->hint_next;
        ic_u32 copied = 0;
        for (ic_u32 i = 0; i < look; ++i) {
            ic_u64 idx = indices[i];
            if (idx < start || idx >= start + run) continue;
            ic_u32 j = (ic_u32)(idx - start);
            if (copied & (1u << j)) continue; /* duplicate address */
            IC_BLOCK *before = next_colder_hint(c, indices, i + 1u, look);
            status = preload_hot_block(c, idx, IC_FULL_BLOCK_MASK,
                                       c->flush_buf + (ic_u64)j * IC_BLOCK_SIZE, 1, before);
            if (status != IC_OK) break;
            indices[i] |= IC_HINT_READ_AHEAD;
            copied |= 1u << j;
        }
        if (status != IC_OK) break;
        do { ++c->hint_next; } while (c->hint_next < c->hint_count &&
                                      (c->hint_blocks[c->hint_next] & IC_HINT_READ_AHEAD));
    }
    ic_cache_cancel_hot_hints(c);
    return status;
}

IC_RESULT ic_cache_start_hot_hints(IC_CACHE *c, const IC_DISK_OPS *ops, ic_u64 *indices,
                                   ic_u32 count, ic_u64 start_ms, ic_u64 slice_ms) {
    ic_cache_cancel_hot_hints(c);
    if (!c || !ops || !ops->read_bytes || !indices || count > IC_MAX_PREFETCH_BLOCKS) {
        ic_free(indices, IC_POOL_TAG_META);
        return IC_ERR_INVALID_ARG;
    }
    c->hint_blocks = indices;
    c->hint_count = count;
    c->hint_created_ms = cache_now_ms(c);
    return consume_hint_slice(c, ops, start_ms, slice_ms, 128u);
}

IC_RESULT ic_cache_continue_hot_hints(IC_CACHE *c, int (*should_yield)(void *ctx)) {
    if (!ic_cache_has_hot_hints(c)) return IC_OK;
    IC_DISK_OPS ops = c->ops;
    if (should_yield) ops.has_foreground_waiters = should_yield;
    return consume_hint_slice(c, &ops, cache_now_ms(c), 32u, 16u);
}

ic_u64 ic_cache_volume_bytes(const IC_CACHE *c) {
    return c ? c->cfg.volume_bytes : 0ULL;
}

void ic_cache_get_stats(const IC_CACHE *c, IC_STATS *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!c) return;
    *out_stats = c->stats;
    out_stats->live_blocks = c->t1.count + c->t2.count;
    out_stats->dirty_blocks = c->dirty_count;
    out_stats->target_blocks = c->cfg.target_blocks;
    out_stats->max_blocks = c->cfg.max_blocks;
    out_stats->min_blocks = c->cfg.min_blocks;
    out_stats->t1_blocks = c->t1.count;
    out_stats->t2_blocks = c->t2.count;
    out_stats->boot_trace_count = c->boot_trace_count;
    if (c->cow) {
        IC_COW_STATS cs;
        ic_cow_get_stats(c->cow, &cs);
        out_stats->cow_segments_written = cs.segments_written;
        out_stats->cow_blocks_logged = cs.blocks_logged;
        out_stats->cow_blocks_destaged = cs.blocks_destaged;
        out_stats->cow_read_hits = cs.read_hits;
    }
}

/* ==================== Control-Plane ML / Integer Data-Plane Public Wrappers ==================== */

void ic_cache_set_ml_enabled(IC_CACHE *c, int enabled) {
    if (!c || !c->ml) return;
    ic_ml_set_enabled(c->ml, enabled);
}

int ic_cache_get_ml_enabled(const IC_CACHE *c) {
    if (!c || !c->ml) return 0;
    return ic_ml_is_enabled(c->ml);
}

IC_RESULT ic_cache_set_ml_model(IC_CACHE *c, const IC_ML_MODEL_BLOB *blob) {
    if (!c || !c->ml || !blob) return IC_ERR_INVALID_ARG;
    return ic_ml_set_model(c->ml, blob);
}

void ic_cache_reset_ml_model(IC_CACHE *c) {
    if (!c || !c->ml) return;
    ic_ml_reset_default_model(c->ml);
}

ic_u32 ic_cache_read_ml_trace(
    IC_CACHE *c,
    IC_ML_TRACE_EVENT *out_events,
    ic_u32 max_entries,
    IC_ML_TRACE_RESPONSE *out_meta
) {
    if (out_meta) {
        memset(out_meta, 0, sizeof(*out_meta));
    }
    if (!c || !c->ml) return 0u;
    ic_u32 n = (out_events && max_entries > 0u)
               ? ic_ml_trace_drain(c->ml, out_events, max_entries)
               : 0u;
    if (out_meta) {
        IC_ML_STATS st;
        ic_ml_get_stats(c->ml, &st);
        out_meta->volume_id      = 0u;
        out_meta->count          = n;
        out_meta->dropped_total  = st.trace_dropped;
        out_meta->total_ops      = ic_ml_total_ops(c->ml);
        out_meta->timestamp_ms   = cache_now_ms(c);
        out_meta->fill_pct       = cache_fill_pct(c);
        out_meta->in_boot_window = cache_in_boot_window(c);
    }
    return n;
}

void ic_cache_get_ml_stats(const IC_CACHE *c, IC_ML_STATS *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!c || !c->ml) return;
    ic_ml_get_stats(c->ml, out_stats);
}
