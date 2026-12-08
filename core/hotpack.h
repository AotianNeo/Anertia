#ifndef ANERTIA_HOTPACK_H
#define ANERTIA_HOTPACK_H

#include "cache_platform.h"
#include "cache_core.h"

#define IC_HOTPACK_MAGIC       "ANERHOT1"
#define IC_HOTPACK_PAGE_SIZE   4096u
#define IC_HOTPACK_MAX_ANCHORS 4u
#define IC_HOTPACK_ANCHOR_LEN  4096u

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
    ic_u32 index_crc32c;   /* CRC32C over ic_u64 block_indices[entry_count] */
    ic_u32 payload_crc32c; /* CRC32C over packed entry_count * 16 KiB payload bytes */
    ic_u32 header_crc32c;  /* CRC32C over 4096B header with header_crc32c = 0 */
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
 * On cold boot / volume mount:
 * Validates ANERHOT1 header, verifies live volume offline-modification anchor fingerprint,
 * verifies index & payload CRC32C, and streams ALL hot blocks sequentially at ~200 MB/s
 * directly into L1 RAM T2 (frequent working set)!
 * If volume was modified offline (e.g. WinPE / dual-boot Linux), rejects cleanly with 0 stale reads.
 */
IC_RESULT ic_hotpack_load(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    IC_HOTPACK_RESULT *out_res
);

#endif /* ANERTIA_HOTPACK_H */
