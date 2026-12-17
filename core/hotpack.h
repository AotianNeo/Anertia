#ifndef ANERTIA_HOTPACK_H
#define ANERTIA_HOTPACK_H

#include "cache_platform.h"
#include "cache_core.h"

#define IC_HOTPACK_MAGIC        "ANERHOT1"
#define IC_HOTPACK_HINT_MAGIC   "ANERHNT1"
#define IC_HOTPACK_MAX_HINTS    IC_MAX_PREFETCH_BLOCKS
#define IC_HOTPACK_PAGE_SIZE    4096u
#define IC_HOTPACK_MAX_ANCHORS  4u
#define IC_HOTPACK_ANCHOR_LEN   4096u
#define IC_HOTPACK_MAX_EXCLUDED 496u /* 88B header + 496*8B = 4056B <= 4096B header page (zero layout shift!) */

/* IC_HOTPACK_HEADER.flags */
#define IC_HOTPACK_FLAG_NONE        0u
#define IC_HOTPACK_FLAG_FINALIZED   (1u << 0) /* Finalized at clean shutdown with exact post-seal exclusion list */

/* Load behavior flags for ic_hotpack_load_ex */
#define IC_HOTPACK_LOAD_CONSUME     (1u << 0) /* Zero 4 KiB header on disk + flush immediately on load/reject (single-use!) */
#define IC_HOTPACK_LOAD_REQUIRE_FIN (1u << 1) /* Require IC_HOTPACK_FLAG_FINALIZED (Phase-0 Boot-Start safety guard!) */
#define IC_HOTPACK_LOAD_LBA_HINTS   (1u << 2) /* Read current data only. Requires REQUIRE_FIN, incompatible with CONSUME. */

#pragma pack(push, 1)

typedef struct _IC_HOTPACK_HEADER {
    ic_u8  magic[8];
    ic_u32 version;
    ic_u32 block_size;
    ic_u64 volume_bytes;
    ic_u32 entry_count;
    ic_u32 anchor_count;
    ic_u64 anchor_offsets[IC_HOTPACK_MAX_ANCHORS];
    ic_u32 anchor_crc32c;  /* Offline-modification guard over live volume anchor sectors */
    ic_u32 index_crc32c;   /* CRC32C of entry_count legacy entries or entry_count ic_u64 hint block indices */
    ic_u32 payload_crc32c; /* CRC32C over packed entry_count * 16 KiB payload bytes */
    ic_u32 header_crc32c;  /* CRC32C over entire 4096B header page (incl. excluded_blocks) with header_crc32c = 0 */
    ic_u32 flags;          /* IC_HOTPACK_FLAG_* */
    ic_u32 excluded_count; /* 0..IC_HOTPACK_MAX_EXCLUDED blocks modified post-seal (stored at byte offset 88) */
} IC_HOTPACK_HEADER;

#pragma pack(pop)

typedef struct _IC_HOTPACK_RESULT {
    ic_u32 blocks_processed;
    ic_u32 rejected_offline_modified;
    ic_u32 rejected_corrupt;
} IC_HOTPACK_RESULT;

/*
 * Save hottest clean T2/T1 blocks from L1 RAM sequentially into a contiguous outer-track
 * HotPack region (1..IC_MAX_COW_EXTENTS physical extents on volume) with offline-modification guard!
 * Caller must flush dirty L1 blocks beforehand (ic_hotpack_save flushes automatically to guarantee coherence).
 */
IC_RESULT ic_hotpack_save(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    const ic_u64 *anchor_offsets,
    ic_u32 anchor_count,
    IC_HOTPACK_RESULT *out_res
);

/*
 * Write a finalized header and a page-aligned array of up to 65,536 block
 * indices in priority order. The header and index have separate CRC32Cs.
 * No payload or anchors are stored. The anchor arguments are ignored for
 * call compatibility. Read with LBA_HINTS | REQUIRE_FIN only.
 */
IC_RESULT ic_hotpack_save_hints(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    const ic_u64 *anchor_offsets,
    ic_u32 anchor_count,
    IC_HOTPACK_RESULT *out_res
);

/*
 * Atomically invalidate a sealed HotPack header on disk (zeros Page 0 + flush_disk) ONLY if
 * Page 0 currently carries either supported HotPack magic.
 */
IC_RESULT ic_hotpack_invalidate(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count
);

/*
 * Clear IC_HOTPACK_FLAG_FINALIZED on disk (updates header_crc32c + flush_disk) ONLY if Page 0
 * currently holds a valid finalized header. Used if a late write arrives after an earlier
 * shutdown finalize pass so no power-loss window can leave a stale finalized header on disk.
 */
IC_RESULT ic_hotpack_unfinalize(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count
);

/*
 * Finalize a previously sealed HotPack at clean system shutdown (after strict L1+CoW flush):
 * stores up to IC_HOTPACK_MAX_EXCLUDED post-seal modified block indices inside Page 0, refreshes
 * live anchor_crc32c, sets IC_HOTPACK_FLAG_FINALIZED, seals header_crc32c, and flushes to platter.
 * If excluded_count > IC_HOTPACK_MAX_EXCLUDED, safely invalidates the header on disk instead!
 */
IC_RESULT ic_hotpack_finalize(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    const ic_u64 *excluded_blocks,
    ic_u32 excluded_count
);

/*
 * Extended HotPack loader supporting single-use Consume-on-Load (IC_HOTPACK_LOAD_CONSUME),
 * Phase-0 Finalization enforcement (IC_HOTPACK_LOAD_REQUIRE_FIN), and post-seal block exclusion.
 * IC_HOTPACK_LOAD_LBA_HINTS uses only the finalized header and index as hints.
 * It never loads saved payload bytes, flushes data, or consumes the header.
 * The first pass checks foreground pressure and elapsed time between runs.
 * blocks_processed counts newly resident L1 blocks in that first pass.
 * The cache owns the remaining validated source LBAs for idle continuation.
 */
IC_RESULT ic_hotpack_load_ex(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    ic_u32 load_flags,
    IC_HOTPACK_RESULT *out_res
);

/*
 * Backward-compatible loader (equivalent to ic_hotpack_load_ex(..., 0u, out_res)).
 */
IC_RESULT ic_hotpack_load(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    IC_HOTPACK_RESULT *out_res
);

#endif /* ANERTIA_HOTPACK_H */
