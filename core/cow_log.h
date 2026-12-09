#ifndef ANERTIA_COW_LOG_H
#define ANERTIA_COW_LOG_H

#include "cache_platform.h"
#include "cache_core.h"

#define IC_COW_SUPER_MAGIC       "ANERCOW1"
#define IC_COW_SEG_MAGIC         "ANERSEG1"
#define IC_COW_WRAP_MAGIC        "ANERWRP1"
#define IC_COW_PAGE_SIZE         4096u
#define IC_COW_RING_START        8192u /* Slot A @ 0, Slot B @ 4096 */
#define IC_COW_MIN_BYTES         (1024u * 1024u) /* Minimum 1 MiB CoW region */
#define IC_COW_MAX_SEG_ENTRIES   248u  /* Fits cleanly inside 4096-byte segment header */

#pragma pack(push, 1)

typedef struct _IC_COW_SUPERBLOCK {
    ic_u8  magic[8];
    ic_u32 version;
    ic_u32 flags;
    ic_u64 generation;
    ic_u64 total_bytes;
    ic_u64 ring_start_offset;
    ic_u64 ring_size_bytes;
    ic_u64 checkpoint_seq;
    ic_u64 tail_offset;       /* Relative to ring_start_offset */
    ic_u32 crc32c;            /* CRC32C over bytes [0..offsetof(crc32c)) */
    ic_u32 reserved;
} IC_COW_SUPERBLOCK;

typedef struct _IC_COW_SEG_ENTRY {
    ic_u64 target_byte_offset; /* Home byte offset on target volume (512B aligned) */
    ic_u32 length_bytes;       /* Byte length (multiple of 512, <= IC_BLOCK_SIZE) */
    ic_u32 payload_offset;     /* Byte offset within segment payload (after 4096B header) */
} IC_COW_SEG_ENTRY;

typedef struct _IC_COW_SEG_HEADER {
    ic_u8  magic[8];
    ic_u32 entry_count;
    ic_u32 total_segment_bytes; /* 4096 + aligned payload bytes */
    ic_u64 generation;
    ic_u64 seq;
    ic_u32 payload_bytes;
    ic_u32 payload_crc32c;
    ic_u32 header_crc32c;       /* CRC32C over 4096B header with header_crc32c = 0 */
    ic_u32 reserved;
    IC_COW_SEG_ENTRY entries[IC_COW_MAX_SEG_ENTRIES];
} IC_COW_SEG_HEADER;

#pragma pack(pop)

/* Input descriptor for committing a batch of dirty slices in one sequential CoW write */
typedef struct _IC_COW_WRITE_SLICE {
    ic_u64 target_byte_offset;
    ic_u32 length_bytes;
    const ic_u8 *data;
} IC_COW_WRITE_SLICE;

typedef struct _IC_COW_STATS {
    ic_u64 segments_written;
    ic_u64 blocks_logged;
    ic_u64 blocks_destaged;
    ic_u64 read_hits;
    ic_u64 recovered_segments;
    ic_u64 recovered_entries;
    ic_u64 ring_size_bytes;
    ic_u64 ring_used_bytes;
    ic_u32 active_redirect_blocks;
} IC_COW_STATS;

typedef struct _IC_COW_LOG IC_COW_LOG;

/*
 * Open or format a Sequential CoW Write-Log backed by 1..IC_MAX_COW_EXTENTS physical extents
 * on the target volume (e.g. from FSCTL_GET_RETRIEVAL_POINTERS or a dedicated outer-track region).
 * When format_fresh == 0 and a valid superblock exists, automatically runs crash recovery
 * replaying any committed segments to their home LBAs before returning!
 */
IC_COW_LOG *ic_cow_open(
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    int format_fresh,
    IC_RESULT *out_err
);

void ic_cow_close(IC_COW_LOG *log, int destage_before_close);

/* Returns 1 if byte range [offset, offset+len) overlaps the physical CoW log region itself */
int ic_cow_overlaps_region(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len);

/* Commit a batch of scattered slices in a SINGLE contiguous sequential write into the CoW ring */
IC_RESULT ic_cow_append_batch(IC_COW_LOG *log, const IC_COW_WRITE_SLICE *slices, ic_u32 slice_count);

/*
 * Check if any 512B sectors of block_idx are redirected in the CoW log.
 * Reads matching sectors into block_buf (16 KiB) and writes their bitmask to *out_filled_mask.
 */
IC_RESULT ic_cow_read_block(IC_COW_LOG *log, ic_u64 block_idx, ic_u32 want_mask, ic_u8 *block_buf, ic_u32 *out_filled_mask);

/* Invalidate redirected sectors when a direct write-around overwrites home LBAs */
void ic_cow_invalidate_range(IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len);

/*
 * Destage redirected blocks back to their home LBAs in ascending LBA elevator order.
 * If destage_all != 0, destages everything and updates the superblock checkpoint.
 */
IC_RESULT ic_cow_destage(IC_COW_LOG *log, int destage_all, ic_u32 max_blocks);

void ic_cow_get_stats(const IC_COW_LOG *log, IC_COW_STATS *out_stats);

/* Returns count of active redirected blocks or entries replayed during crash-recovery open */
ic_u32 ic_cow_pending_blocks(const IC_COW_LOG *log);

#endif /* ANERTIA_COW_LOG_H */
