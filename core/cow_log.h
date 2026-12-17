#ifndef ANERTIA_COW_LOG_H
#define ANERTIA_COW_LOG_H

#include "cache_platform.h"
#include "cache_core.h"

/* One-shot staging page: magic, LE64 generation, LE64 length, then zeroes.
 * The service writes this only on a newly created temporary file. */
#define IC_COW_STAGE_MAGIC       "ANESTG01"
#define IC_COW_SUPER_MAGIC       "ANERCOW1"
#define IC_COW_SEG_MAGIC         "ANERSEG1"
#define IC_COW_WRAP_MAGIC        "ANERWRP1"
#define IC_COW_PAGE_SIZE         4096u
#define IC_COW_RING_START        8192u /* Slot A @ 0, Slot B @ 4096 */
#define IC_COW_MIN_BYTES         (1024u * 1024u) /* Minimum 1 MiB CoW region */
#define IC_COW_MAX_SEG_ENTRIES   248u  /* Fits cleanly inside 4096-byte segment header */

/* Bit 31 of IC_COW_SEG_ENTRY.payload_offset marks a 0-payload Tombstone invalidation entry (prevents WAW time-travel!) */
#define IC_COW_ENTRY_FLAG_INVALIDATE 0x80000000u

/* Open mode: Phase-0 boot replay MUST use IC_COW_OPEN_RECOVER_ONLY (zero disk writes if unformatted!) */
typedef enum _IC_COW_OPEN_MODE {
    IC_COW_OPEN_RECOVER_ONLY      = 0,
    IC_COW_OPEN_FORMAT_FRESH      = 1,
    IC_COW_OPEN_RECOVER_OR_FORMAT = 2,
    IC_COW_OPEN_ATTACH_CLEAN      = 3,
    IC_COW_OPEN_PREPARE_STAGED    = 4
} IC_COW_OPEN_MODE;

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
 * on the target volume (validated against volume_bytes, non-overlapping, overflow-safe, 4K-aligned).
 *   - IC_COW_OPEN_RECOVER_ONLY: replays valid committed segments using final-winner tombstone semantics;
 *     returns NULL + IC_ERR_CORRUPT with ZERO disk writes if no valid superblock exists!
 *   - IC_COW_OPEN_FORMAT_FRESH: formats a fresh superblock with bumped generation.
 *   - IC_COW_OPEN_RECOVER_OR_FORMAT: legacy offline recovery/format after two successful reads.
 *   - IC_COW_OPEN_ATTACH_CLEAN: live attach, reject any uncheckpointed segment without replay.
 *   - IC_COW_OPEN_PREPARE_STAGED: format a marked staging file before publication.
 * A failed read of either superblock is an error in every mode.
 */
IC_COW_LOG *ic_cow_open(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    IC_COW_OPEN_MODE open_mode,
    IC_RESULT *out_err
);

void ic_cow_close(IC_COW_LOG *log, int destage_before_close);

/* Returns 1 if byte range [offset, offset+len) overlaps the physical CoW log region itself */
int ic_cow_overlaps_region(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len);
int ic_cow_overlaps_range64(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u64 len);

/* Includes already destaged sectors still protected against replay until checkpoint. */
int ic_cow_has_active_range(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len);

/* Commit a batch of scattered slices in a SINGLE contiguous sequential write into the CoW ring */
IC_RESULT ic_cow_append_batch(IC_COW_LOG *log, const IC_COW_WRITE_SLICE *slices, ic_u32 slice_count);

/*
 * Check if any 512B sectors of block_idx are redirected in the CoW log.
 * Reads matching sectors into block_buf (16 KiB) and writes their bitmask to *out_filled_mask.
 */
IC_RESULT ic_cow_read_block(IC_COW_LOG *log, ic_u64 block_idx, ic_u32 want_mask, ic_u8 *block_buf, ic_u32 *out_filled_mask);

/* Invalidate redirected sectors when a direct write-around overwrites home LBAs (commits WAW Tombstone!) */
IC_RESULT ic_cow_invalidate_range(IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len);
void ic_cow_invalidate_begin_batch(IC_COW_LOG *log);
IC_RESULT ic_cow_invalidate_end_batch(IC_COW_LOG *log);
/* For callers that have already flushed the home writes in this batch. */
IC_RESULT ic_cow_invalidate_end_batch_durable(IC_COW_LOG *log);
int ic_cow_invalidation_pending(const IC_COW_LOG *log);

/* Update tracked volume size on online extend/shrink & discard RAM-redirected sectors >= new_volume_bytes before shrink flush */
void ic_cow_set_volume_bytes(IC_COW_LOG *log, ic_u64 new_volume_bytes);
void ic_cow_discard_above(IC_COW_LOG *log, ic_u64 new_volume_bytes);

/*
 * Destage redirected blocks back to their home LBAs in ascending LBA elevator order.
 * If destage_all != 0, destages everything and updates the superblock checkpoint.
 */
IC_RESULT ic_cow_destage(IC_COW_LOG *log, int destage_all, ic_u32 max_blocks);

void ic_cow_get_stats(const IC_COW_LOG *log, IC_COW_STATS *out_stats);

/* Returns count of active redirected blocks or entries replayed during crash-recovery open */
ic_u32 ic_cow_pending_blocks(const IC_COW_LOG *log);

#endif /* ANERTIA_COW_LOG_H */
