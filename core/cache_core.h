#ifndef ANERTIA_CORE_H
#define ANERTIA_CORE_H

#include "cache_platform.h"
#include "ml_cache.h"

/*
 * Block geometry:
 *   16 KiB cache block = 32 x 512-byte sectors.
 *   Each block tracks a 32-bit valid_mask and 32-bit dirty_mask at 512-byte granularity!
 *   This completely eliminates Read-Modify-Write (RMW) disk reads on random 4 KiB writes
 *   (NTFS metadata, $LogFile, SQLite WAL, registry hives, Defender logs).
 */
#define IC_SECTOR_SIZE             512u
#define IC_SECTOR_SHIFT            9u
#define IC_SECTORS_PER_BLOCK       32u
#define IC_BLOCK_SIZE              (IC_SECTORS_PER_BLOCK * IC_SECTOR_SIZE) /* 16384 bytes */
#define IC_BLOCK_SHIFT             14u
#define IC_FULL_BLOCK_MASK         0xFFFFFFFFu

/* Maximum contiguous elevator flush run size (256 KiB = 16 blocks) */
#define IC_MAX_ELEVATOR_RUN_BLOCKS 16u
#define IC_MAX_ELEVATOR_RUN_BYTES  (IC_MAX_ELEVATOR_RUN_BLOCKS * IC_BLOCK_SIZE)

/* Sequential write-around threshold: single writes >= 1 MiB bypass cache to prevent eviction storms */
#define IC_WRITE_AROUND_THRESHOLD  (1024u * 1024u)

/* Write flags */
#define IC_WRITE_FLAG_NONE         0u
#define IC_WRITE_FLAG_PAGING_IO    (1u << 0) /* Zero-alloc paging safety: never allocate new RAM blocks */
#define IC_WRITE_FLAG_WRITE_THROUGH (1u << 1) /* Bypass defer-write and persist immediately */

/* Forward declaration for optional L2 Sequential CoW Write-Log */
struct _IC_COW_LOG;

typedef struct _IC_CONFIG {
    ic_u64 volume_bytes;
    ic_u32 max_blocks;          /* Maximum elastic capacity in 16 KiB blocks */
    ic_u32 target_blocks;       /* Current active elastic target in 16 KiB blocks */
    ic_u32 min_blocks;          /* Floor under low memory pressure */
    ic_u32 defer_write_ms;      /* Dirty block max age before elevator flush (0 = write-through) */
    ic_u32 dirty_high_pct;      /* High dirty watermark % of target_blocks (default 65%) */
    ic_u32 dirty_low_pct;       /* Low dirty watermark % target during sweep (default 35%) */
    ic_u32 boot_trace_window_ms;/* Record boot hotset reads during first N ms (default 60000) */
    ic_u32 honor_app_flush;     /* 0 = coalesce micro-flushes; 1 = strict sync on every flush */
    ic_u32 write_around_bytes;  /* Bypass threshold for large sequential writes */
    ic_u32 sector_size;         /* Physical/logical sector size: 0 or 512 (512e), or 4096 (4Kn) */
} IC_CONFIG;

typedef struct _IC_STATS {
    ic_u64 read_hits;
    ic_u64 read_misses;
    ic_u64 read_partial_hits;
    ic_u64 write_absorbed;
    ic_u64 write_coalesced;
    ic_u64 write_around_bypass;
    ic_u64 paging_bypass_writes;
    ic_u64 elevator_flushes;
    ic_u64 elevator_blocks_flushed;
    ic_u64 cow_segments_written;
    ic_u64 cow_blocks_logged;
    ic_u64 cow_blocks_destaged;
    ic_u64 cow_read_hits;
    ic_u32 live_blocks;
    ic_u32 dirty_blocks;
    ic_u32 target_blocks;
    ic_u32 max_blocks;
    ic_u32 min_blocks;
    ic_u32 t1_blocks;
    ic_u32 t2_blocks;
    ic_u32 boot_trace_count;
} IC_STATS;

/* Auto-sizing RAM profile helper (works identically in kernel & userspace!) */
typedef struct _IC_RAM_BUDGET {
    ic_u32 max_blocks;
    ic_u32 target_blocks;
    ic_u32 min_blocks;
} IC_RAM_BUDGET;

IC_RAM_BUDGET ic_compute_auto_ram_budget(ic_u64 total_physical_ram_bytes, ic_u32 active_hdd_count);

typedef struct _IC_CACHE IC_CACHE;

/* Lifecycle */
IC_CACHE *ic_cache_create(const IC_CONFIG *cfg, const IC_DISK_OPS *ops);
void      ic_cache_destroy(IC_CACHE *c);

/* Attach / detach optional L2 Sequential CoW Write-Log */
void      ic_cache_set_cow_log(IC_CACHE *c, struct _IC_COW_LOG *cow);
struct _IC_COW_LOG *ic_cache_get_cow_log(IC_CACHE *c);

/* Core block I/O (must be 512-byte aligned offset & length; unaligned passes directly through) */
IC_RESULT ic_cache_read(IC_CACHE *c, ic_u64 byte_offset, void *buf, ic_u32 len);
IC_RESULT ic_cache_write(IC_CACHE *c, ic_u64 byte_offset, const void *buf, ic_u32 len, ic_u32 write_flags);

/* Async NCQ (QD=32) fast-path helpers (worker-thread only; zero internal locks!) */
int       ic_cache_is_full_hit(const IC_CACHE *c, ic_u64 byte_offset, ic_u32 len);
int       ic_cache_try_read_hit(IC_CACHE *c, ic_u64 byte_offset, void *buf, ic_u32 len);
/* Read-side copy requires a successful full-hit probe in the same immutable
 * epoch. Replay metadata on the sole writer before any mutation/eviction. */
void      ic_cache_copy_probed_hit(const IC_CACHE *c, ic_u64 byte_offset, void *buf, ic_u32 len);
void      ic_cache_note_probed_hit(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len);
int       ic_cache_range_is_clean_disk(const IC_CACHE *c, ic_u64 byte_offset, ic_u32 len);
void      ic_cache_populate_clean(IC_CACHE *c, ic_u64 byte_offset, const void *buf, ic_u32 len);
int       ic_cache_predict_bypass_read_async(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len);
void      ic_cache_record_async_read_bypass(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len, int ml_gate_bypass);
int       ic_cache_should_bypass_write_async(const IC_CACHE *c, ic_u64 byte_offset, ic_u32 len, ic_u32 write_flags);
void      ic_cache_invalidate_clean_range(IC_CACHE *c, ic_u64 byte_offset, ic_u32 len);

/*
 * Flush control:
 *   strict_barrier = 0: application IRP_MJ_FLUSH_BUFFERS (honored if honor_app_flush=1 or write-through,
 *                       otherwise commits urgent burst to CoW log if attached or coalesces cleanly)
 *   strict_barrier = 1: mandatory barrier (shutdown, sleep/hibernate, dismount, lock volume, CLI flush)
 *                       flushes ALL dirty L1 blocks in LBA-sorted elevator order (+ optionally destages CoW log)
 *                       and invokes ops.flush_disk().
 */
IC_RESULT ic_cache_flush(IC_CACHE *c, int strict_barrier, int destage_cow);

/* Periodic background tick: flushes aged dirty blocks or high-watermark dirty blocks in elevator order,
 * and destages CoW log during idle. Yields immediately if foreground reads arrive. */
IC_RESULT ic_cache_background_tick(IC_CACHE *c, ic_u32 max_blocks_to_flush);

/* Elastic RAM control (called by LowMemoryCondition watcher, multi-volume rebalancer, or policy IOCTL) */
IC_RESULT ic_cache_set_target_blocks(IC_CACHE *c, ic_u32 new_target_blocks);
IC_RESULT ic_cache_set_limits(IC_CACHE *c, ic_u32 max_blocks, ic_u32 target_blocks, ic_u32 min_blocks);
IC_RESULT ic_cache_on_low_memory(IC_CACHE *c);
IC_RESULT ic_cache_on_memory_recovered(IC_CACHE *c);
void      ic_cache_update_defer_ms(IC_CACHE *c, ic_u32 defer_write_ms, ic_u32 honor_app_flush);

/* Runtime online volume extend/shrink & dismount/format cache invalidation */
IC_RESULT ic_cache_resize_volume(IC_CACHE *c, ic_u64 new_volume_bytes);
IC_RESULT ic_cache_invalidate_clean(IC_CACHE *c);
IC_RESULT ic_cache_prepare_cow_attach(IC_CACHE *c, const IC_COW_EXTENT *extent);

/* Boot hotset trace & sequential pre-warming */
ic_u32    ic_cache_copy_boot_trace(const IC_CACHE *c, ic_u64 *out_blocks, ic_u32 max_entries);
IC_RESULT ic_cache_prefetch_blocks(IC_CACHE *c, const ic_u64 *block_indices, ic_u32 count);

/* Persistent HotPack helpers (export hottest clean boot-trace/T2/T1 blocks with exact valid_mask & fast T2 cold-boot preload).
 * Visitor return value: >0 = accepted (counted & marked sealed), 0 = stop, <0 = skipped (continue without counting). */
typedef int (*IC_HOT_BLOCK_VISITOR)(void *ctx, ic_u64 block_idx, ic_u32 valid_mask, const ic_u8 *data_16k);
ic_u32    ic_cache_visit_hot_blocks(const IC_CACHE *c, ic_u32 max_blocks, IC_HOT_BLOCK_VISITOR visitor, void *ctx);
/* Same priority order without modifying the legacy snapshot seal. */
ic_u32    ic_cache_visit_hint_blocks(const IC_CACHE *c, ic_u32 max_blocks, IC_HOT_BLOCK_VISITOR visitor, void *ctx);
void      ic_cache_hotpack_seal_begin(IC_CACHE *c);
int       ic_cache_block_may_be_in_hotpack(const IC_CACHE *c, ic_u64 block_idx);
IC_RESULT ic_cache_preload_hot_block_masked(IC_CACHE *c, ic_u64 block_idx, ic_u32 valid_mask, const ic_u8 *data_16k);
IC_RESULT ic_cache_preload_hot_block(IC_CACHE *c, ic_u64 block_idx, const ic_u8 *data_16k);
ic_u64    ic_cache_volume_bytes(const IC_CACHE *c);

/* Worker-exclusive prefetch. start takes ownership of an IC_POOL_TAG_META
 * allocation even on failure. Issue only after asynchronous writes drain.
 * The initial slice uses the supplied disk operations, later slices use
 * the cache's own callbacks on the same volume. */
int       ic_cache_can_preload_hint(const IC_CACHE *c, ic_u64 idx);
IC_RESULT ic_cache_start_hot_hints(IC_CACHE *c, const IC_DISK_OPS *ops, ic_u64 *indices,
                                   ic_u32 count, ic_u64 start_ms, ic_u64 slice_ms);
IC_RESULT ic_cache_continue_hot_hints(IC_CACHE *c, int (*should_yield)(void *ctx));
int       ic_cache_has_hot_hints(IC_CACHE *c); /* Retire expired plans even on a busy volume. */
void      ic_cache_cancel_hot_hints(IC_CACHE *c);

/* Telemetry snapshot */
void      ic_cache_get_stats(const IC_CACHE *c, IC_STATS *out_stats);

/* Control-Plane ML / Integer Data-Plane API (worker-thread only; zero internal locks!) */
void      ic_cache_set_ml_enabled(IC_CACHE *c, int enabled);
int       ic_cache_get_ml_enabled(const IC_CACHE *c);
IC_RESULT ic_cache_set_ml_model(IC_CACHE *c, const IC_ML_MODEL_BLOB *blob);
void      ic_cache_reset_ml_model(IC_CACHE *c);
ic_u32    ic_cache_read_ml_trace(IC_CACHE *c, IC_ML_TRACE_EVENT *out_events, ic_u32 max_entries,
                                 IC_ML_TRACE_RESPONSE *out_meta);
void      ic_cache_get_ml_stats(const IC_CACHE *c, IC_ML_STATS *out_stats);

#endif /* ANERTIA_CORE_H */
