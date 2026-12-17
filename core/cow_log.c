#include "cow_log.h"

#define IC_COW_HASH_BUCKETS  4096u
#define IC_COW_HASH_MASK     (IC_COW_HASH_BUCKETS - 1u)
#define IC_COW_STAGE_BUF_MAX (4u * 1024u * 1024u) /* 4 MiB max single sequential segment */
#define IC_COW_SEG_RING_CAP  1024u                /* Sliding tail tracker ring capacity */

typedef struct _IC_COW_SEG_TRACK {
    ic_u64 seq;
    ic_u64 end_offset; /* head_offset immediately after this segment */
} IC_COW_SEG_TRACK;

typedef struct _IC_COW_BLOCK_NODE {
    ic_u64 block_idx;
    ic_u32 present_mask;
    /* Home copies are durable. Keep their replay guard until the corresponding
     * log sequence has been retired by a durable checkpoint. */
    ic_u32 home_mask;
    ic_u64 latest_seq;
    ic_u64 sector_log_lba[IC_SECTORS_PER_BLOCK]; /* 64-bit logical 512B sector offset inside CoW region */
    ic_u64 sector_seq[IC_SECTORS_PER_BLOCK];     /* Commit sequence number of each live sector */
    struct _IC_COW_BLOCK_NODE *hash_next;
} IC_COW_BLOCK_NODE;

struct _IC_COW_LOG {
    IC_DISK_OPS ops;
    ic_u64 volume_bytes;
    IC_COW_EXTENT extents[IC_MAX_COW_EXTENTS];
    ic_u32 extent_count;
    ic_u64 total_bytes;
    ic_u64 ring_start;
    ic_u64 ring_size;

    ic_u64 generation;
    ic_u64 next_seq;
    ic_u64 checkpoint_seq;
    ic_u64 head_offset; /* Next write offset relative to ring_start */
    ic_u64 tail_offset; /* Oldest uncheckpointed offset relative to ring_start */
    ic_u32 active_super_slot; /* 0 or 1 */

    IC_COW_BLOCK_NODE *buckets[IC_COW_HASH_BUCKETS];
    ic_u32 active_blocks;

    /* Heap-allocated scratch buffers (zero large stack frames -> kernel-stack safe!) */
    ic_u8 *seg_buf;
    ic_u32 seg_buf_cap;
    ic_u8 *io_scratch_buf; /* IC_BLOCK_SIZE (16 KiB) */
    ic_u8 *meta_page_buf;  /* IC_COW_PAGE_SIZE (4 KiB): superblock / wrap / recovery header */
    ic_u8 *meta_page_buf2; /* IC_COW_PAGE_SIZE (4 KiB): Slot B / tombstone header staging */

    /* Sliding-tail segment ring (reclaims oldest destaged segments even while active_blocks > 0) */
    IC_COW_SEG_TRACK *seg_ring;
    ic_u32 seg_ring_head;
    ic_u32 seg_ring_count;
    ic_u32 seg_ring_cap;

    /* Coalesced tombstone batch state (decouples RAM clearing from disk commits so >248 runs never resurrect stale CoW nodes!) */
    int               tomb_batch_active;
    IC_COW_SEG_ENTRY *tomb_staged;
    ic_u32            tomb_staged_count;
    ic_u32            tomb_staged_cap;
    int               tomb_force_checkpoint;
    int               uncertain_append;

    IC_COW_STATS stats;
};

static ic_u32 cow_hash_block(ic_u64 b) {
    b ^= b >> 33;
    b *= 0xff51afd7ed558ccdULL;
    b ^= b >> 33;
    return (ic_u32)(b & IC_COW_HASH_MASK);
}

static ic_u64 cow_align_up_4k(ic_u64 v) {
    return (v + (IC_COW_PAGE_SIZE - 1u)) & ~((ic_u64)IC_COW_PAGE_SIZE - 1u);
}

static ic_u64 cow_ring_used(const IC_COW_LOG *log) {
    if (log->head_offset >= log->tail_offset) {
        return log->head_offset - log->tail_offset;
    }
    return (log->ring_size - log->tail_offset) + log->head_offset;
}

static ic_u64 cow_ring_free(const IC_COW_LOG *log) {
    /* Reserve 1 page so head == tail unambiguously means empty */
    ic_u64 used = cow_ring_used(log);
    if (used + IC_COW_PAGE_SIZE >= log->ring_size) return 0;
    return log->ring_size - used - IC_COW_PAGE_SIZE;
}

static void cow_seg_ring_push(IC_COW_LOG *log, ic_u64 seq, ic_u64 end_offset) {
    if (!log->seg_ring || log->seg_ring_cap == 0) return;
    if (log->seg_ring_count < log->seg_ring_cap) {
        ic_u32 slot = (log->seg_ring_head + log->seg_ring_count) % log->seg_ring_cap;
        log->seg_ring[slot].seq = seq;
        log->seg_ring[slot].end_offset = end_offset;
        log->seg_ring_count++;
    }
}

static void cow_seg_ring_reset(IC_COW_LOG *log) {
    log->seg_ring_head = 0;
    log->seg_ring_count = 0;
}

/* Compute CRC32C of a 4 KiB segment/wrap header page with header_crc32c treated as 0 (zero stack buffer!) */
static ic_u32 cow_seg_header_crc32c(const void *page_4k) {
    const ic_u8 *p = (const ic_u8 *)page_4k;
    const IC_COW_SEG_HEADER *h = (const IC_COW_SEG_HEADER *)page_4k;
    ic_u64 crc_off = (ic_u64)((const ic_u8 *)&h->header_crc32c - p);
    ic_u32 zero = 0u;
    ic_u32 crc = ic_crc32c_update(0u, p, crc_off);
    crc = ic_crc32c_update(crc, &zero, sizeof(zero));
    crc = ic_crc32c_update(crc, p + crc_off + sizeof(zero),
                           (ic_u64)IC_COW_PAGE_SIZE - (crc_off + sizeof(zero)));
    return crc;
}

/* Map logical CoW byte range onto physical volume extents and read/write (overflow-safe) */
static IC_RESULT cow_logical_io(const IC_COW_LOG *log, int is_write, ic_u64 log_off, void *buf, ic_u32 len) {
    if (log_off > log->total_bytes || (ic_u64)len > log->total_bytes - log_off) {
        return IC_ERR_OUT_OF_RANGE;
    }
    ic_u8 *ptr = (ic_u8 *)buf;
    ic_u64 cur_log = 0;
    ic_u64 rem = len;
    ic_u64 target = log_off;

    for (ic_u32 i = 0; i < log->extent_count && rem > 0; ++i) {
        ic_u64 ext_len = log->extents[i].length_bytes;
        if (target >= cur_log + ext_len) {
            cur_log += ext_len;
            continue;
        }
        ic_u64 off_in_ext = target - cur_log;
        ic_u64 avail = ext_len - off_in_ext;
        ic_u32 chunk = (rem < avail) ? (ic_u32)rem : (ic_u32)avail;
        ic_u64 phys = log->extents[i].start_byte_offset + off_in_ext;
        IC_RESULT r = is_write
            ? log->ops.write_bytes(log->ops.ctx, phys, ptr, chunk)
            : log->ops.read_bytes(log->ops.ctx, phys, ptr, chunk);
        if (r != IC_OK) return r;
        ptr += chunk;
        target += chunk;
        rem -= chunk;
        cur_log += ext_len;
    }
    return (rem == 0) ? IC_OK : IC_ERR_OUT_OF_RANGE;
}

static int cow_validate_superblock(const IC_COW_SUPERBLOCK *sb, ic_u64 expected_total) {
    if (memcmp(sb->magic, IC_COW_SUPER_MAGIC, 8) != 0) return 0;
    if (sb->version != 1u) return 0;
    if (sb->ring_start_offset != IC_COW_RING_START) return 0;
    if (sb->total_bytes > expected_total || sb->total_bytes < IC_COW_MIN_BYTES) return 0;
    if (sb->ring_size_bytes == 0 || (sb->ring_size_bytes & (IC_COW_PAGE_SIZE - 1u)) != 0) return 0;
    if (sb->ring_start_offset > sb->total_bytes ||
        sb->ring_size_bytes > sb->total_bytes - sb->ring_start_offset) return 0;
    if (sb->tail_offset >= sb->ring_size_bytes || (sb->tail_offset & (IC_COW_PAGE_SIZE - 1u)) != 0) return 0;
    ic_u32 expect_crc = ic_crc32c(sb, (ic_u64)((const ic_u8 *)&sb->crc32c - (const ic_u8 *)sb));
    return expect_crc == sb->crc32c;
}

static IC_RESULT cow_write_superblock(IC_COW_LOG *log, ic_u64 checkpoint_seq, ic_u64 tail_offset) {
    ic_u8 *page = log->meta_page_buf;
    memset(page, 0, IC_COW_PAGE_SIZE);
    IC_COW_SUPERBLOCK *sb = (IC_COW_SUPERBLOCK *)page;
    memcpy(sb->magic, IC_COW_SUPER_MAGIC, 8);
    sb->version = 1u;
    sb->flags = 0u;
    sb->generation = log->generation;
    sb->total_bytes = log->total_bytes;
    sb->ring_start_offset = log->ring_start;
    sb->ring_size_bytes = log->ring_size;
    sb->checkpoint_seq = checkpoint_seq;
    sb->tail_offset = tail_offset;
    sb->crc32c = ic_crc32c(sb, (ic_u64)((const ic_u8 *)&sb->crc32c - (const ic_u8 *)sb));

    ic_u32 next_slot = log->active_super_slot ^ 1u;
    ic_u64 slot_off = (ic_u64)next_slot * IC_COW_PAGE_SIZE;
    IC_RESULT r = cow_logical_io(log, 1, slot_off, page, IC_COW_PAGE_SIZE);
    if (r != IC_OK) return r;
    if (log->ops.flush_disk) {
        r = log->ops.flush_disk(log->ops.ctx);
        if (r != IC_OK) return r;
    }
    /* Until this point the previous checkpoint and all of its replay guards
     * must remain in force, including when a metadata flush fails. */
    log->active_super_slot = next_slot;
    log->checkpoint_seq = checkpoint_seq;
    log->tail_offset = tail_offset;
    return IC_OK;
}

static IC_COW_BLOCK_NODE *cow_find_node(const IC_COW_LOG *log, ic_u64 block_idx) {
    IC_COW_BLOCK_NODE *n = log->buckets[cow_hash_block(block_idx)];
    while (n != NULL) {
        if (n->block_idx == block_idx) return n;
        n = n->hash_next;
    }
    return NULL;
}

static IC_COW_BLOCK_NODE *cow_get_or_create_node(IC_COW_LOG *log, ic_u64 block_idx) {
    ic_u32 h = cow_hash_block(block_idx);
    IC_COW_BLOCK_NODE *n = log->buckets[h];
    while (n != NULL) {
        if (n->block_idx == block_idx) return n;
        n = n->hash_next;
    }
    n = (IC_COW_BLOCK_NODE *)ic_alloc_zero(sizeof(IC_COW_BLOCK_NODE), IC_POOL_TAG_COW);
    if (!n) return NULL;
    n->block_idx = block_idx;
    n->hash_next = log->buckets[h];
    log->buckets[h] = n;
    log->active_blocks++;
    return n;
}

static void cow_remove_node(IC_COW_LOG *log, ic_u64 block_idx) {
    ic_u32 h = cow_hash_block(block_idx);
    IC_COW_BLOCK_NODE **pp = &log->buckets[h];
    while (*pp != NULL) {
        if ((*pp)->block_idx == block_idx) {
            IC_COW_BLOCK_NODE *del = *pp;
            *pp = del->hash_next;
            ic_free(del, IC_POOL_TAG_COW);
            log->active_blocks--;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void cow_clear_all_nodes(IC_COW_LOG *log) {
    for (ic_u32 i = 0; i < IC_COW_HASH_BUCKETS; ++i) {
        IC_COW_BLOCK_NODE *n = log->buckets[i];
        while (n != NULL) {
            IC_COW_BLOCK_NODE *next = n->hash_next;
            ic_free(n, IC_POOL_TAG_COW);
            n = next;
        }
        log->buckets[i] = NULL;
    }
    log->active_blocks = 0;
}

/* A batch can span several nodes. Reserve them before publishing its header
 * so an allocation failure cannot leave a durable but unindexed record. */
static void cow_discard_reservations(IC_COW_LOG *log) {
    for (ic_u32 b = 0; b < IC_COW_HASH_BUCKETS; ++b) {
        IC_COW_BLOCK_NODE **pp = &log->buckets[b];
        while (*pp) {
            IC_COW_BLOCK_NODE *n = *pp;
            if (n->present_mask == 0u) {
                *pp = n->hash_next;
                ic_free(n, IC_POOL_TAG_COW);
                --log->active_blocks;
            } else {
                pp = &n->hash_next;
            }
        }
    }
}

static IC_RESULT cow_index_entry(IC_COW_LOG *log, ic_u64 target_off, ic_u32 len, ic_u64 payload_log_off, ic_u64 seq) {
    ic_u64 cur_target = target_off;
    ic_u64 cur_log = payload_log_off;
    ic_u32 rem = len;
    while (rem > 0) {
        ic_u64 bidx = cur_target >> IC_BLOCK_SHIFT;
        ic_u32 sec = (ic_u32)((cur_target & (IC_BLOCK_SIZE - 1u)) >> IC_SECTOR_SHIFT);
        ic_u32 secs_here = IC_SECTORS_PER_BLOCK - sec;
        ic_u32 secs_rem = rem >> IC_SECTOR_SHIFT;
        if (secs_here > secs_rem) secs_here = secs_rem;

        IC_COW_BLOCK_NODE *node = cow_get_or_create_node(log, bidx);
        if (!node) return IC_ERR_NO_MEMORY;
        for (ic_u32 s = 0; s < secs_here; ++s) {
            node->present_mask |= (1u << (sec + s));
            node->home_mask &= ~(1u << (sec + s));
            node->sector_log_lba[sec + s] = (cur_log + ((ic_u64)s << IC_SECTOR_SHIFT)) >> IC_SECTOR_SHIFT;
            node->sector_seq[sec + s] = seq;
        }
        node->latest_seq = seq;

        ic_u32 step = secs_here << IC_SECTOR_SHIFT;
        cur_target += step;
        cur_log += step;
        rem -= step;
    }
    return IC_OK;
}

/* Clear redirected sectors from RAM map only (used during crash recovery tombstone replay) */
static void cow_clear_ram_range(IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len) {
    if (!log || log->active_blocks == 0 || len == 0) return;

    ic_u64 cur = byte_offset & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    ic_u64 raw_end = (byte_offset > (~0ULL) - (ic_u64)len) ? (~0ULL) : (byte_offset + (ic_u64)len);
    ic_u64 end = (raw_end > (~0ULL) - (ic_u64)(IC_SECTOR_SIZE - 1u))
                 ? (~0ULL & ~((ic_u64)IC_SECTOR_SIZE - 1u))
                 : ((raw_end + (IC_SECTOR_SIZE - 1u)) & ~((ic_u64)IC_SECTOR_SIZE - 1u));
    if (end > log->volume_bytes) {
        end = log->volume_bytes & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    }

    while (cur < end) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 sec = (ic_u32)((cur & (IC_BLOCK_SIZE - 1u)) >> IC_SECTOR_SHIFT);
        ic_u32 secs_left_in_blk = IC_SECTORS_PER_BLOCK - sec;
        ic_u64 rem_secs = (end - cur) >> IC_SECTOR_SHIFT;
        ic_u32 n = (rem_secs < secs_left_in_blk) ? (ic_u32)rem_secs : secs_left_in_blk;

        IC_COW_BLOCK_NODE *node = cow_find_node(log, bidx);
        if (node) {
            ic_u32 clear_mask = (n == 32u) ? IC_FULL_BLOCK_MASK : (((1u << n) - 1u) << sec);
            node->present_mask &= ~clear_mask;
            node->home_mask &= ~clear_mask;
            if (node->present_mask == 0) {
                cow_remove_node(log, bidx);
            }
        }
        cur += (ic_u64)n << IC_SECTOR_SHIFT;
    }
}

static int cow_validate_seg_header(const IC_COW_LOG *log, const IC_COW_SEG_HEADER *hdr, ic_u64 expected_gen, ic_u64 max_bytes) {
    if (memcmp(hdr->magic, IC_COW_SEG_MAGIC, 8) != 0) return 0;
    if (hdr->generation != expected_gen) return 0;
    if (hdr->entry_count == 0 || hdr->entry_count > IC_COW_MAX_SEG_ENTRIES) return 0;
    if (hdr->total_segment_bytes < IC_COW_PAGE_SIZE || (ic_u64)hdr->total_segment_bytes > max_bytes) return 0;
    if ((hdr->total_segment_bytes & (IC_COW_PAGE_SIZE - 1u)) != 0) return 0;
    if (hdr->payload_bytes > hdr->total_segment_bytes - IC_COW_PAGE_SIZE) return 0;
    if (cow_seg_header_crc32c(hdr) != hdr->header_crc32c) return 0;

    ic_u64 prev_payload_end = 0;
    for (ic_u32 i = 0; i < hdr->entry_count; ++i) {
        const IC_COW_SEG_ENTRY *e = &hdr->entries[i];
        if (e->length_bytes == 0 || (e->length_bytes & (IC_SECTOR_SIZE - 1u)) != 0) return 0;
        if ((e->target_byte_offset & (IC_SECTOR_SIZE - 1u)) != 0) return 0;
        /* Overflow-safe volume boundary & CoW self-overwrite rejection */
        if (e->target_byte_offset > log->volume_bytes ||
            (ic_u64)e->length_bytes > log->volume_bytes - e->target_byte_offset) return 0;
        if (ic_cow_overlaps_region(log, e->target_byte_offset, e->length_bytes)) return 0;

        if ((e->payload_offset & IC_COW_ENTRY_FLAG_INVALIDATE) != 0u) {
            /* 0-payload Tombstone invalidation entry */
            if (e->payload_offset != IC_COW_ENTRY_FLAG_INVALIDATE) return 0;
        } else {
            /* Data entry: monotonic non-overlapping payload slices */
            if ((ic_u64)e->payload_offset < prev_payload_end) return 0;
            if ((ic_u64)e->payload_offset > (ic_u64)hdr->payload_bytes ||
                (ic_u64)e->length_bytes > (ic_u64)hdr->payload_bytes - (ic_u64)e->payload_offset) return 0;
            prev_payload_end = (ic_u64)e->payload_offset + (ic_u64)e->length_bytes;
        }
    }
    return 1;
}

static int cow_validate_wrap_header(const IC_COW_SEG_HEADER *hdr, ic_u64 expected_gen) {
    if (memcmp(hdr->magic, IC_COW_WRAP_MAGIC, 8) != 0) return 0;
    if (hdr->generation != expected_gen) return 0;
    return cow_seg_header_crc32c(hdr) == hdr->header_crc32c;
}

/*
 * Two-Pass Crash Recovery with WAW Tombstone Final-Winner Semantics:
 *   Pass 1: Scan committed segments from tail_offset in exact sequence order, validating both
 *           header CRC32C and payload CRC32C. Apply data writes & tombstones into RAM index.
 *           Any later tombstone erases earlier data so superseded CoW writes NEVER time-travel!
 *   Pass 2: Replay ONLY the surviving final-winner blocks in LBA-sorted elevator order via
 *           ic_cow_destage(log, 1, 0), flush disk, and advance the superblock checkpoint.
 */
static IC_RESULT cow_recover_ring(IC_COW_LOG *log, int require_clean) {
    ic_u64 scan_off = log->tail_offset;
    ic_u64 expected_seq = log->checkpoint_seq + 1ULL;
    ic_u64 scanned_bytes = 0;

    while (scanned_bytes < log->ring_size) {
        IC_RESULT r = cow_logical_io(log, 0, log->ring_start + scan_off, log->meta_page_buf, IC_COW_PAGE_SIZE);
        if (r != IC_OK) return r;

        const IC_COW_SEG_HEADER *hdr = (const IC_COW_SEG_HEADER *)log->meta_page_buf;
        if (cow_validate_wrap_header(hdr, log->generation)) {
            ic_u64 skip = log->ring_size - scan_off;
            scanned_bytes += skip;
            scan_off = 0;
            continue;
        }
        ic_u64 rem_to_end = log->ring_size - scan_off;
        ic_u64 max_seg = (rem_to_end < IC_COW_STAGE_BUF_MAX) ? rem_to_end : IC_COW_STAGE_BUF_MAX;
        if (!cow_validate_seg_header(log, hdr, log->generation, max_seg)) {
            /* A shrink can put a pending target past the new end. A moved
             * journal can now overlap it. Neither makes a CRC-valid record
             * from this generation disappear. Refuse a live clean-only
             * probe without attempting a replay against the new layout. */
            if (require_clean && hdr->generation == log->generation &&
                hdr->seq == expected_seq && memcmp(hdr->magic, IC_COW_SEG_MAGIC, 8) == 0 &&
                cow_seg_header_crc32c(hdr) == hdr->header_crc32c) return IC_ERR_CORRUPT;
            break; /* Reached uninitialized or torn segment tail -> stop cleanly */
        }
        if (hdr->seq != expected_seq) {
            break; /* Stale segment from previous wrap */
        }
        /* A mounted volume may already contain newer writes. Recovery must
         * run before mount, never as a side effect of a live attachment. */
        if (require_clean) return IC_ERR_CORRUPT;
        if (hdr->payload_bytes > 0) {
            if (hdr->total_segment_bytes > log->seg_buf_cap) {
                ic_u8 *nb = (ic_u8 *)ic_alloc_uninit(hdr->total_segment_bytes, IC_POOL_TAG_COW);
                if (!nb) return IC_ERR_NO_MEMORY;
                ic_free(log->seg_buf, IC_POOL_TAG_COW);
                log->seg_buf = nb;
                log->seg_buf_cap = hdr->total_segment_bytes;
            }
            r = cow_logical_io(log, 0, log->ring_start + scan_off + IC_COW_PAGE_SIZE,
                               log->seg_buf, hdr->payload_bytes);
            if (r != IC_OK) return r;
            if (ic_crc32c(log->seg_buf, hdr->payload_bytes) != hdr->payload_crc32c) {
                break; /* Torn payload write -> stop before this segment */
            }
        } else if (hdr->payload_crc32c != 0u) {
            break; /* Corrupt metadata-only tombstone header */
        }

        /* Valid committed segment: apply entries in commit order to build final-winner map */
        ic_u64 payload_base_log_off = log->ring_start + scan_off + IC_COW_PAGE_SIZE;
        for (ic_u32 i = 0; i < hdr->entry_count; ++i) {
            const IC_COW_SEG_ENTRY *e = &hdr->entries[i];
            if (e->payload_offset == IC_COW_ENTRY_FLAG_INVALIDATE) {
                cow_clear_ram_range(log, e->target_byte_offset, e->length_bytes);
            } else {
                r = cow_index_entry(log, e->target_byte_offset, e->length_bytes,
                                    payload_base_log_off + (ic_u64)e->payload_offset, hdr->seq);
                if (r != IC_OK) return r;
            }
        }
        log->stats.recovered_segments++;
        expected_seq++;
        scan_off += hdr->total_segment_bytes;
        scanned_bytes += hdr->total_segment_bytes;
        if (scan_off >= log->ring_size) scan_off = 0;
    }

    log->next_seq = expected_seq;
    log->head_offset = scan_off;

    if (log->stats.recovered_segments > 0) {
        ic_u32 surviving_blocks = log->active_blocks;
        IC_RESULT dr = ic_cow_destage(log, 1, 0);
        if (dr != IC_OK) return dr;
        log->stats.recovered_entries += surviving_blocks;
        return IC_OK;
    }

    log->checkpoint_seq = expected_seq - 1ULL;
    log->tail_offset = scan_off;
    cow_seg_ring_reset(log);
    return IC_OK;
}

static int cow_validate_extents(ic_u64 volume_bytes, const IC_COW_EXTENT *extents, ic_u32 extent_count, ic_u64 *out_total) {
    if (volume_bytes < IC_COW_MIN_BYTES) return 0;
    if (!extents || extent_count == 0 || extent_count > IC_MAX_COW_EXTENTS) return 0;

    ic_u64 total = 0;
    for (ic_u32 i = 0; i < extent_count; ++i) {
        ic_u64 s = extents[i].start_byte_offset;
        ic_u64 l = extents[i].length_bytes;
        if (l == 0) return 0;
        if ((s & (IC_COW_PAGE_SIZE - 1u)) != 0 || (l & (IC_COW_PAGE_SIZE - 1u)) != 0) return 0;
        if (s > volume_bytes || l > volume_bytes - s) return 0;
        if (total > (~0ULL) - l) return 0;
        total += l;
    }
    if (total < IC_COW_MIN_BYTES) return 0;

    /* Reject overlapping extents */
    for (ic_u32 i = 0; i < extent_count; ++i) {
        ic_u64 s1 = extents[i].start_byte_offset;
        ic_u64 e1 = s1 + extents[i].length_bytes;
        for (ic_u32 j = i + 1u; j < extent_count; ++j) {
            ic_u64 s2 = extents[j].start_byte_offset;
            ic_u64 e2 = s2 + extents[j].length_bytes;
            if (s1 < e2 && e1 > s2) return 0;
        }
    }

    if (out_total) *out_total = total;
    return 1;
}

/* The live driver never forwards a blind FORMAT_FRESH request. Only a
 * one-shot marker on a new, private file can authorize initial formatting.
 * A random generation distinguishes this journal from previous generations. */
static IC_RESULT cow_validate_stage(IC_COW_LOG *log, ic_u64 *generation) {
    ic_u64 expected_bytes;
    const ic_u8 *page = log->meta_page_buf;
    if (memcmp(page, IC_COW_STAGE_MAGIC, 8) != 0) return IC_ERR_CORRUPT;
    memcpy(generation, page + 8, sizeof(*generation));
    memcpy(&expected_bytes, page + 16, sizeof(expected_bytes));
    if (*generation == 0 || *generation == ~0ULL || expected_bytes != log->total_bytes)
        return IC_ERR_CORRUPT;
    for (ic_u32 i = 24u; i < IC_COW_PAGE_SIZE; ++i)
        if (page[i]) return IC_ERR_CORRUPT;
    for (ic_u32 i = 0; i < IC_COW_PAGE_SIZE; ++i)
        if (log->meta_page_buf2[i]) return IC_ERR_CORRUPT;
    IC_RESULT r = cow_logical_io(log, 0, IC_COW_RING_START, log->io_scratch_buf, IC_COW_PAGE_SIZE);
    if (r != IC_OK) return r;
    for (ic_u32 i = 0; i < IC_COW_PAGE_SIZE; ++i)
        if (log->io_scratch_buf[i]) return IC_ERR_CORRUPT;
    return IC_OK;
}

IC_COW_LOG *ic_cow_open(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    IC_COW_OPEN_MODE open_mode,
    IC_RESULT *out_err
) {
    if (out_err) *out_err = IC_ERR_INVALID_ARG;
    if (!ops || !ops->read_bytes || !ops->write_bytes) {
        return NULL;
    }
    if (open_mode != IC_COW_OPEN_RECOVER_ONLY && open_mode != IC_COW_OPEN_FORMAT_FRESH &&
        open_mode != IC_COW_OPEN_RECOVER_OR_FORMAT && open_mode != IC_COW_OPEN_ATTACH_CLEAN &&
        open_mode != IC_COW_OPEN_PREPARE_STAGED) return NULL;
    if (open_mode == IC_COW_OPEN_PREPARE_STAGED && (extent_count != 1u || !ops->flush_disk)) return NULL;

    ic_u64 total = 0;
    if (!cow_validate_extents(volume_bytes, extents, extent_count, &total)) {
        return NULL;
    }

    IC_COW_LOG *log = (IC_COW_LOG *)ic_alloc_zero(sizeof(IC_COW_LOG), IC_POOL_TAG_COW);
    if (!log) {
        if (out_err) *out_err = IC_ERR_NO_MEMORY;
        return NULL;
    }
    log->ops = *ops;
    log->volume_bytes = volume_bytes;
    log->extent_count = extent_count;
    memcpy(log->extents, extents, sizeof(IC_COW_EXTENT) * extent_count);
    log->total_bytes = total;
    log->ring_start = IC_COW_RING_START;
    log->ring_size = (total - IC_COW_RING_START) & ~((ic_u64)IC_COW_PAGE_SIZE - 1u);
    log->seg_buf_cap = 512u * 1024u;
    log->seg_buf = (ic_u8 *)ic_alloc_uninit(log->seg_buf_cap, IC_POOL_TAG_COW);
    log->io_scratch_buf = (ic_u8 *)ic_alloc_uninit(IC_BLOCK_SIZE, IC_POOL_TAG_COW);
    log->meta_page_buf = (ic_u8 *)ic_alloc_zero(IC_COW_PAGE_SIZE, IC_POOL_TAG_COW);
    log->meta_page_buf2 = (ic_u8 *)ic_alloc_zero(IC_COW_PAGE_SIZE, IC_POOL_TAG_COW);
    log->seg_ring_cap = IC_COW_SEG_RING_CAP;
    log->seg_ring = (IC_COW_SEG_TRACK *)ic_alloc_zero(sizeof(IC_COW_SEG_TRACK) * log->seg_ring_cap, IC_POOL_TAG_COW);
    log->tomb_staged_cap = IC_COW_MAX_SEG_ENTRIES;
    log->tomb_staged = (IC_COW_SEG_ENTRY *)ic_alloc_zero(sizeof(IC_COW_SEG_ENTRY) * log->tomb_staged_cap, IC_POOL_TAG_COW);
    if (!log->seg_buf || !log->io_scratch_buf || !log->meta_page_buf || !log->meta_page_buf2 ||
        !log->seg_ring || !log->tomb_staged) {
        ic_cow_close(log, 0);
        if (out_err) *out_err = IC_ERR_NO_MEMORY;
        return NULL;
    }

    /* Do both reads exactly once. I/O failure is not an empty journal, and
     * the unreadable copy might contain the newer of the two checkpoints. */
    IC_RESULT read_a = cow_logical_io(log, 0, 0, log->meta_page_buf, IC_COW_PAGE_SIZE);
    IC_RESULT read_b = cow_logical_io(log, 0, IC_COW_PAGE_SIZE, log->meta_page_buf2, IC_COW_PAGE_SIZE);
    if (read_a != IC_OK || read_b != IC_OK) {
        ic_cow_close(log, 0);
        if (out_err) *out_err = (read_a != IC_OK) ? read_a : read_b;
        return NULL;
    }
    int okA = cow_validate_superblock((const IC_COW_SUPERBLOCK *)log->meta_page_buf, total);
    int okB = cow_validate_superblock((const IC_COW_SUPERBLOCK *)log->meta_page_buf2, total);
    int recovered = 0;
    ic_u64 staged_generation = 0;
    if (open_mode == IC_COW_OPEN_PREPARE_STAGED) {
        IC_RESULT verified = cow_validate_stage(log, &staged_generation);
        if (verified != IC_OK) {
            ic_cow_close(log, 0);
            if (out_err) *out_err = verified;
            return NULL;
        }
    } else if (open_mode != IC_COW_OPEN_FORMAT_FRESH) {
        if (okA || okB) {
            const IC_COW_SUPERBLOCK *sbA = (const IC_COW_SUPERBLOCK *)log->meta_page_buf;
            const IC_COW_SUPERBLOCK *sbB = (const IC_COW_SUPERBLOCK *)log->meta_page_buf2;
            const IC_COW_SUPERBLOCK *best = sbA;
            log->active_super_slot = 0;
            if (okB && (!okA || sbB->generation > sbA->generation ||
                        (sbB->generation == sbA->generation && sbB->checkpoint_seq >= sbA->checkpoint_seq))) {
                best = sbB;
                log->active_super_slot = 1;
            }
            log->generation = best->generation;
            log->total_bytes = best->total_bytes;
            log->ring_size = best->ring_size_bytes;
            log->checkpoint_seq = best->checkpoint_seq;
            log->tail_offset = best->tail_offset;
            log->head_offset = best->tail_offset;
            log->next_seq = best->checkpoint_seq + 1ULL;

            IC_RESULT rr = cow_recover_ring(log, open_mode == IC_COW_OPEN_ATTACH_CLEAN);
            if (rr != IC_OK) {
                ic_cow_close(log, 0);
                if (out_err) *out_err = rr;
                return NULL;
            }
            recovered = 1;
        } else if (open_mode != IC_COW_OPEN_RECOVER_OR_FORMAT) {
            /* Phase-0 safety guarantee: NEVER format or write a single byte if unformatted/corrupt! */
            ic_cow_close(log, 0);
            if (out_err) *out_err = IC_ERR_CORRUPT;
            return NULL;
        }
    }

    if (!recovered) {
        /* Format fresh superblock with strictly bumped generation across BOTH slots */
        ic_u64 next_gen = staged_generation ? staged_generation : 1ULL;
        if (okA) {
            ic_u64 ga = ((const IC_COW_SUPERBLOCK *)log->meta_page_buf)->generation + 1ULL;
            if (ga > next_gen) next_gen = ga;
        }
        if (okB) {
            ic_u64 gb = ((const IC_COW_SUPERBLOCK *)log->meta_page_buf2)->generation + 1ULL;
            if (gb > next_gen) next_gen = gb;
        }
        log->generation = next_gen;
        log->checkpoint_seq = 0;
        log->next_seq = 1;
        log->head_offset = 0;
        log->tail_offset = 0;
        cow_seg_ring_reset(log);
        log->active_super_slot = 1; /* First write lands on Slot A */
        IC_RESULT wr = cow_write_superblock(log, 0, 0);
        if (wr != IC_OK) {
            ic_cow_close(log, 0);
            if (out_err) *out_err = wr;
            return NULL;
        }
        /* Write Slot B on format as well */
        wr = cow_write_superblock(log, 0, 0);
        if (wr != IC_OK) {
            ic_cow_close(log, 0);
            if (out_err) *out_err = wr;
            return NULL;
        }
    }

    if (out_err) *out_err = IC_OK;
    return log;
}

void ic_cow_close(IC_COW_LOG *log, int destage_before_close) {
    if (!log) return;
    if (destage_before_close) {
        (void)ic_cow_destage(log, 1, 0);
    } else {
        log->tomb_batch_active = 0;
        log->tomb_staged_count = 0u;
        log->tomb_force_checkpoint = 0;
    }
    cow_clear_all_nodes(log);
    ic_free(log->seg_buf, IC_POOL_TAG_COW);
    ic_free(log->io_scratch_buf, IC_POOL_TAG_COW);
    ic_free(log->meta_page_buf, IC_POOL_TAG_COW);
    ic_free(log->meta_page_buf2, IC_POOL_TAG_COW);
    ic_free(log->seg_ring, IC_POOL_TAG_COW);
    ic_free(log->tomb_staged, IC_POOL_TAG_COW);
    ic_free(log, IC_POOL_TAG_COW);
}

int ic_cow_overlaps_range64(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u64 len) {
    if (!log || len == 0ULL) return 0;
    ic_u64 end = (byte_offset > (~0ULL) - len) ? (~0ULL) : (byte_offset + len);
    for (ic_u32 i = 0; i < log->extent_count; ++i) {
        ic_u64 es = log->extents[i].start_byte_offset;
        ic_u64 ee = es + log->extents[i].length_bytes;
        if (byte_offset < ee && end > es) {
            return 1;
        }
    }
    return 0;
}

int ic_cow_overlaps_region(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len) {
    return ic_cow_overlaps_range64(log, byte_offset, (ic_u64)len);
}

int ic_cow_has_active_range(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len) {
    if (!log || log->active_blocks == 0 || len == 0) return 0;

    ic_u64 cur = byte_offset & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    ic_u64 raw_end = (byte_offset > (~0ULL) - (ic_u64)len) ? (~0ULL) : (byte_offset + (ic_u64)len);
    ic_u64 end = (raw_end > (~0ULL) - (ic_u64)(IC_SECTOR_SIZE - 1u))
                 ? (~0ULL & ~((ic_u64)IC_SECTOR_SIZE - 1u))
                 : ((raw_end + (IC_SECTOR_SIZE - 1u)) & ~((ic_u64)IC_SECTOR_SIZE - 1u));
    if (end > log->volume_bytes) {
        end = log->volume_bytes & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    }

    while (cur < end) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 sec = (ic_u32)((cur & (IC_BLOCK_SIZE - 1u)) >> IC_SECTOR_SHIFT);
        ic_u32 secs_left_in_blk = IC_SECTORS_PER_BLOCK - sec;
        ic_u64 rem_secs = (end - cur) >> IC_SECTOR_SHIFT;
        ic_u32 n = (rem_secs < secs_left_in_blk) ? (ic_u32)rem_secs : secs_left_in_blk;

        const IC_COW_BLOCK_NODE *node = cow_find_node(log, bidx);
        if (node) {
            ic_u32 mask = (n == 32u) ? IC_FULL_BLOCK_MASK : (((1u << n) - 1u) << sec);
            if ((node->present_mask & mask) != 0u) return 1;
        }
        cur += (ic_u64)n << IC_SECTOR_SHIFT;
    }
    return 0;
}

static IC_RESULT cow_write_wrap_marker(IC_COW_LOG *log) {
    ic_u8 *page = log->meta_page_buf;
    memset(page, 0, IC_COW_PAGE_SIZE);
    IC_COW_SEG_HEADER *hdr = (IC_COW_SEG_HEADER *)page;
    memcpy(hdr->magic, IC_COW_WRAP_MAGIC, 8);
    hdr->generation = log->generation;
    hdr->header_crc32c = cow_seg_header_crc32c(page);
    IC_RESULT r = cow_logical_io(log, 1, log->ring_start + log->head_offset, page, IC_COW_PAGE_SIZE);
    if (r != IC_OK) return r;
    log->head_offset = 0;
    return IC_OK;
}

/* Ensure space for `total_seg_bytes` at `head_offset` (wrapping or destaging if needed).
 * Sets `*out_checkpointed_all = 1` if an internal full destage + checkpoint cleared the entire active ring. */
static IC_RESULT cow_ensure_ring_space(IC_COW_LOG *log, ic_u32 total_seg_bytes, int *out_checkpointed_all) {
    if (out_checkpointed_all) *out_checkpointed_all = 0;
    if ((ic_u64)total_seg_bytes + IC_COW_PAGE_SIZE >= log->ring_size) {
        return IC_ERR_FULL;
    }

    if (log->head_offset + (ic_u64)total_seg_bytes > log->ring_size) {
        ic_u64 skip_tail = log->ring_size - log->head_offset;
        if (cow_ring_free(log) < skip_tail + (ic_u64)total_seg_bytes) {
            IC_RESULT dr = ic_cow_destage(log, 1, 0);
            if (dr != IC_OK) return dr;
            if (out_checkpointed_all && log->active_blocks == 0 && log->head_offset == log->tail_offset) {
                *out_checkpointed_all = 1;
            }
        }
        if (log->head_offset != 0 && log->head_offset + (ic_u64)total_seg_bytes > log->ring_size) {
            IC_RESULT wr = cow_write_wrap_marker(log);
            if (wr != IC_OK) return wr;
        }
    }
    if (cow_ring_free(log) < (ic_u64)total_seg_bytes) {
        IC_RESULT dr = ic_cow_destage(log, 1, 0);
        if (dr != IC_OK) return dr;
        if (out_checkpointed_all && log->active_blocks == 0 && log->head_offset == log->tail_offset) {
            *out_checkpointed_all = 1;
        }
    }
    return IC_OK;
}

IC_RESULT ic_cow_append_batch(IC_COW_LOG *log, const IC_COW_WRITE_SLICE *slices, ic_u32 slice_count) {
    if (!log || !slices || slice_count == 0) return IC_ERR_INVALID_ARG;
    if (ic_cow_invalidation_pending(log)) {
        IC_RESULT pending = ic_cow_invalidate_end_batch(log);
        if (pending != IC_OK) return pending;
    }

    ic_u32 idx = 0;
    while (idx < slice_count) {
        /* Pack as many slices as fit into one sequential CoW segment (<= 248 entries & <= 2 MiB) */
        ic_u32 count = 0;
        ic_u32 payload_bytes = 0;
        while (idx + count < slice_count && count < IC_COW_MAX_SEG_ENTRIES) {
            ic_u32 slen = slices[idx + count].length_bytes;
            ic_u64 toff = slices[idx + count].target_byte_offset;
            if (!slices[idx + count].data || slen == 0 || slen > 2u * 1024u * 1024u ||
                (slen & (IC_SECTOR_SIZE - 1u)) != 0 ||
                (toff & (IC_SECTOR_SIZE - 1u)) != 0 ||
                toff > log->volume_bytes || (ic_u64)slen > log->volume_bytes - toff ||
                ic_cow_overlaps_region(log, toff, slen)) {
                return IC_ERR_INVALID_ARG;
            }
            if (count > 0 && payload_bytes + slen > (2u * 1024u * 1024u)) {
                break;
            }
            payload_bytes += slen;
            count++;
        }

        ic_u32 total_seg_bytes = (ic_u32)cow_align_up_4k((ic_u64)IC_COW_PAGE_SIZE + (ic_u64)payload_bytes);
        IC_RESULT sr = cow_ensure_ring_space(log, total_seg_bytes, NULL);
        if (sr != IC_OK) return sr;

        if (total_seg_bytes > log->seg_buf_cap) {
            ic_u8 *nb = (ic_u8 *)ic_alloc_uninit(total_seg_bytes, IC_POOL_TAG_COW);
            if (!nb) return IC_ERR_NO_MEMORY;
            ic_free(log->seg_buf, IC_POOL_TAG_COW);
            log->seg_buf = nb;
            log->seg_buf_cap = total_seg_bytes;
        }

        memset(log->seg_buf, 0, IC_COW_PAGE_SIZE);
        /* Zero tail alignment padding after payload */
        if (total_seg_bytes > IC_COW_PAGE_SIZE + payload_bytes) {
            memset(log->seg_buf + IC_COW_PAGE_SIZE + payload_bytes, 0,
                   total_seg_bytes - (IC_COW_PAGE_SIZE + payload_bytes));
        }

        IC_COW_SEG_HEADER *hdr = (IC_COW_SEG_HEADER *)log->seg_buf;
        memcpy(hdr->magic, IC_COW_SEG_MAGIC, 8);
        hdr->entry_count = count;
        hdr->total_segment_bytes = total_seg_bytes;
        hdr->generation = log->generation;
        hdr->seq = log->next_seq;
        hdr->payload_bytes = payload_bytes;

        ic_u32 cur_p = 0;
        for (ic_u32 i = 0; i < count; ++i) {
            const IC_COW_WRITE_SLICE *s = &slices[idx + i];
            ic_u64 last = (s->target_byte_offset + s->length_bytes - 1u) >> IC_BLOCK_SHIFT;
            for (ic_u64 b = s->target_byte_offset >> IC_BLOCK_SHIFT; b <= last; ++b) {
                if (!cow_get_or_create_node(log, b)) {
                    cow_discard_reservations(log);
                    return IC_ERR_NO_MEMORY;
                }
            }
            hdr->entries[i].target_byte_offset = s->target_byte_offset;
            hdr->entries[i].length_bytes = s->length_bytes;
            hdr->entries[i].payload_offset = cur_p;
            memcpy(log->seg_buf + IC_COW_PAGE_SIZE + cur_p, s->data, s->length_bytes);
            cur_p += s->length_bytes;
        }
        hdr->payload_crc32c = ic_crc32c(log->seg_buf + IC_COW_PAGE_SIZE, payload_bytes);
        hdr->header_crc32c = 0;
        hdr->header_crc32c = cow_seg_header_crc32c(log->seg_buf);

        /* ONE single sequential write + hardware flush barrier commits all scattered random slices! */
        ic_u64 seg_log_off = log->ring_start + log->head_offset;
        IC_RESULT wr = cow_logical_io(log, 1, seg_log_off, log->seg_buf, total_seg_bytes);
        if (wr == IC_OK && log->ops.flush_disk) wr = log->ops.flush_disk(log->ops.ctx);
        if (wr != IC_OK) {
            log->uncertain_append = 1;
            cow_discard_reservations(log);
            return wr;
        }

        /* Update in-RAM CoW redirection map */
        for (ic_u32 i = 0; i < count; ++i) {
            const IC_COW_SEG_ENTRY *e = &hdr->entries[i];
            IC_RESULT ir = cow_index_entry(log, e->target_byte_offset, e->length_bytes,
                                           seg_log_off + IC_COW_PAGE_SIZE + (ic_u64)e->payload_offset, hdr->seq);
            if (ir != IC_OK) return ir;
        }

        log->head_offset += total_seg_bytes;
        if (log->head_offset >= log->ring_size) log->head_offset = 0;
        cow_seg_ring_push(log, hdr->seq, log->head_offset);
        log->next_seq++;
        log->stats.segments_written++;
        log->stats.blocks_logged += count;

        idx += count;
    }

    return IC_OK;
}

IC_RESULT ic_cow_read_block(IC_COW_LOG *log, ic_u64 block_idx, ic_u32 want_mask, ic_u8 *block_buf, ic_u32 *out_filled_mask) {
    if (out_filled_mask) *out_filled_mask = 0;
    if (!log || want_mask == 0 || !block_buf) return IC_OK;

    IC_COW_BLOCK_NODE *node = cow_find_node(log, block_idx);
    if (!node) return IC_OK;

    ic_u32 hit_mask = node->present_mask & ~node->home_mask & want_mask;
    if (hit_mask == 0) return IC_OK;

    /* Coalesce contiguous log sectors into minimal reads (64-bit LBA safe > 2 TiB!) */
    ic_u32 s = 0;
    while (s < IC_SECTORS_PER_BLOCK) {
        if ((hit_mask & (1u << s)) == 0) {
            s++;
            continue;
        }
        ic_u32 run_start = s;
        ic_u64 base_lba = node->sector_log_lba[s];
        ic_u32 run_len = 1;
        while (s + run_len < IC_SECTORS_PER_BLOCK &&
               (hit_mask & (1u << (s + run_len))) != 0 &&
               node->sector_log_lba[s + run_len] == base_lba + (ic_u64)run_len) {
            run_len++;
        }
        IC_RESULT r = cow_logical_io(log, 0, base_lba << IC_SECTOR_SHIFT,
                                     block_buf + ((ic_u64)run_start << IC_SECTOR_SHIFT),
                                     run_len << IC_SECTOR_SHIFT);
        if (r != IC_OK) return r;
        s += run_len;
    }

    log->stats.read_hits++;
    if (out_filled_mask) *out_filled_mask = hit_mask;
    return IC_OK;
}

/* Stage a coalesced tombstone run purely in RAM (ZERO disk I/O / ZERO destage mid-batch!) */
static void cow_stage_tombstone_run(IC_COW_LOG *log, ic_u64 off, ic_u32 len) {
    if (len == 0u || log->tomb_force_checkpoint) return;

    if (log->tomb_staged_count > 0u) {
        IC_COW_SEG_ENTRY *prev = &log->tomb_staged[log->tomb_staged_count - 1u];
        if (prev->target_byte_offset + (ic_u64)prev->length_bytes == off &&
            prev->length_bytes <= (0x40000000u - len)) {
            prev->length_bytes += len;
            return;
        }
    }

    if (log->tomb_staged_count >= log->tomb_staged_cap) {
        ic_u32 new_cap = (log->tomb_staged_cap > 0u) ? (log->tomb_staged_cap * 2u) : IC_COW_MAX_SEG_ENTRIES;
        if (new_cap < log->tomb_staged_cap || new_cap > (1u << 20)) {
            log->tomb_force_checkpoint = 1;
            return;
        }
        IC_COW_SEG_ENTRY *nb = (IC_COW_SEG_ENTRY *)ic_alloc_uninit(
            (ic_u64)new_cap * (ic_u64)sizeof(IC_COW_SEG_ENTRY), IC_POOL_TAG_COW);
        if (!nb) {
            /* Extreme OOM fallback: finish clearing ALL RAM nodes first, then destage/checkpoint at flush! */
            log->tomb_force_checkpoint = 1;
            return;
        }
        if (log->tomb_staged != NULL && log->tomb_staged_count > 0u) {
            memcpy(nb, log->tomb_staged, (size_t)log->tomb_staged_count * sizeof(IC_COW_SEG_ENTRY));
        }
        ic_free(log->tomb_staged, IC_POOL_TAG_COW);
        log->tomb_staged = nb;
        log->tomb_staged_cap = new_cap;
    }

    IC_COW_SEG_ENTRY *dst = &log->tomb_staged[log->tomb_staged_count++];
    dst->target_byte_offset = off;
    dst->length_bytes = len;
    dst->payload_offset = IC_COW_ENTRY_FLAG_INVALIDATE;
}

/* Commit one <=248-entry 4 KiB tombstone header (stored in log->meta_page_buf2) sequentially to the CoW ring */
static IC_RESULT cow_commit_staged_tombstone(IC_COW_LOG *log, ic_u32 entry_count, int *out_checkpointed_all) {
    if (out_checkpointed_all) *out_checkpointed_all = 0;
    if (entry_count == 0u) return IC_OK;

    int checkpointed_all = 0;
    IC_RESULT sr = cow_ensure_ring_space(log, IC_COW_PAGE_SIZE, &checkpointed_all);
    if (sr != IC_OK) return sr;
    if (checkpointed_all) {
        /* Full destage + superblock checkpoint already retired all older segments from the ring! */
        if (out_checkpointed_all) *out_checkpointed_all = 1;
        return IC_OK;
    }

    IC_COW_SEG_HEADER *hdr = (IC_COW_SEG_HEADER *)log->meta_page_buf2;
    memcpy(hdr->magic, IC_COW_SEG_MAGIC, 8);
    hdr->entry_count = entry_count;
    hdr->total_segment_bytes = IC_COW_PAGE_SIZE;
    hdr->generation = log->generation;
    hdr->seq = log->next_seq;
    hdr->payload_bytes = 0u;
    hdr->payload_crc32c = 0u;
    hdr->reserved = 0u;
    hdr->header_crc32c = 0u;
    hdr->header_crc32c = cow_seg_header_crc32c(log->meta_page_buf2);

    ic_u64 seg_log_off = log->ring_start + log->head_offset;
    IC_RESULT wr = cow_logical_io(log, 1, seg_log_off, log->meta_page_buf2, IC_COW_PAGE_SIZE);
    if (wr != IC_OK) return wr;
    if (log->ops.flush_disk) {
        IC_RESULT fr = log->ops.flush_disk(log->ops.ctx);
        if (fr != IC_OK) return fr;
    }

    log->head_offset += IC_COW_PAGE_SIZE;
    if (log->head_offset >= log->ring_size) log->head_offset = 0;
    cow_seg_ring_push(log, hdr->seq, log->head_offset);
    log->next_seq++;
    log->stats.segments_written++;
    return IC_OK;
}

/* Flush ALL staged tombstones in <=248-entry chunks AFTER all invalidated CoW RAM nodes have been cleared! */
static IC_RESULT cow_flush_staged_tombstones(IC_COW_LOG *log, int home_durable) {
    if (log->uncertain_append) {
        /* A failed transfer or barrier can still leave a complete record at
         * the unpublished head. Retire it before accepting later overwrites. */
        memset(log->meta_page_buf, 0, IC_COW_PAGE_SIZE);
        IC_RESULT r = cow_logical_io(log, 1, log->ring_start + log->head_offset,
                                     log->meta_page_buf, IC_COW_PAGE_SIZE);
        if (r == IC_OK && log->ops.flush_disk) r = log->ops.flush_disk(log->ops.ctx);
        if (r != IC_OK) return r;
        log->uncertain_append = 0;
    }
    ic_u32 total = log->tomb_staged_count;
    int force = log->tomb_force_checkpoint;
    log->tomb_staged_count = 0u;
    log->tomb_force_checkpoint = 0;
    log->tomb_batch_active = 0;

    if (!force && total == 0u) return IC_OK;
    /* The old journal must remain recoverable until the replacement home
     * bytes are durable. On failure retain a retry obligation instead of
     * silently forgetting invalidations that have left the RAM index. */
    if (!home_durable && log->ops.flush_disk) {
        IC_RESULT fr = log->ops.flush_disk(log->ops.ctx);
        if (fr != IC_OK) {
            log->tomb_force_checkpoint = 1;
            return fr;
        }
    }
    if (force) {
        /* All invalidated sectors are already absent from the RAM map.
         * Reclaim the old journal with one complete, durable checkpoint. */
        IC_RESULT dr = ic_cow_destage(log, 1, 0);
        if (dr != IC_OK) log->tomb_force_checkpoint = 1;
        return dr;
    }

    ic_u32 idx = 0u;
    while (idx < total) {
        ic_u32 batch = total - idx;
        if (batch > IC_COW_MAX_SEG_ENTRIES) batch = IC_COW_MAX_SEG_ENTRIES;

        memset(log->meta_page_buf2, 0, IC_COW_PAGE_SIZE);
        IC_COW_SEG_HEADER *tomb = (IC_COW_SEG_HEADER *)log->meta_page_buf2;
        memcpy(tomb->entries, log->tomb_staged + idx, (size_t)batch * sizeof(IC_COW_SEG_ENTRY));

        int checkpointed_all = 0;
        IC_RESULT r = cow_commit_staged_tombstone(log, batch, &checkpointed_all);
        if (r != IC_OK) {
            log->tomb_force_checkpoint = 1;
            return r;
        }
        if (checkpointed_all) break;
        idx += batch;
    }

    /* Release oversized temporary staging growth after huge write-around bursts */
    if (log->tomb_staged_cap > 4096u) {
        IC_COW_SEG_ENTRY *slim = (IC_COW_SEG_ENTRY *)ic_alloc_zero(
            (ic_u64)IC_COW_MAX_SEG_ENTRIES * (ic_u64)sizeof(IC_COW_SEG_ENTRY), IC_POOL_TAG_COW);
        if (slim != NULL) {
            ic_free(log->tomb_staged, IC_POOL_TAG_COW);
            log->tomb_staged = slim;
            log->tomb_staged_cap = IC_COW_MAX_SEG_ENTRIES;
        }
    }
    return IC_OK;
}

int ic_cow_invalidation_pending(const IC_COW_LOG *log) {
    return log && (log->tomb_batch_active || log->tomb_staged_count != 0u ||
                   log->tomb_force_checkpoint || log->uncertain_append);
}

void ic_cow_invalidate_begin_batch(IC_COW_LOG *log) {
    if (!log) return;
    if (!log->tomb_batch_active) {
        log->tomb_batch_active = 1;
    }
}

IC_RESULT ic_cow_invalidate_end_batch(IC_COW_LOG *log) {
    return log ? cow_flush_staged_tombstones(log, 0) : IC_OK;
}

IC_RESULT ic_cow_invalidate_end_batch_durable(IC_COW_LOG *log) {
    return log ? cow_flush_staged_tombstones(log, 1) : IC_OK;
}

/*
 * P0-B.1 / K-03 WAW Tombstone Invalidation:
 *   1. Clears ALL intersecting CoW sectors from RAM across the entire range/batch FIRST so no
 *      ring-full fallback ic_cow_destage() can EVER resurrect stale CoW nodes over newer home writes!
 *   2. Collects coalesced byte ranges into log->tomb_staged (growable RAM staging array) and
 *      commits <=248-entry 4 KiB 0-payload Tombstone segment(s) + flush_disk() AFTER RAM clearing completes.
 */
IC_RESULT ic_cow_invalidate_range(IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len) {
    if (!log || len == 0) return IC_OK;
    if (log->active_blocks == 0) {
        return log->tomb_batch_active ? IC_OK : ic_cow_invalidate_end_batch(log);
    }

    ic_u64 cur = byte_offset & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    ic_u64 raw_end = (byte_offset > (~0ULL) - (ic_u64)len) ? (~0ULL) : (byte_offset + (ic_u64)len);
    ic_u64 end = (raw_end > (~0ULL) - (ic_u64)(IC_SECTOR_SIZE - 1u))
                 ? (~0ULL & ~((ic_u64)IC_SECTOR_SIZE - 1u))
                 : ((raw_end + (IC_SECTOR_SIZE - 1u)) & ~((ic_u64)IC_SECTOR_SIZE - 1u));
    if (end > log->volume_bytes) {
        end = log->volume_bytes & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    }
    if (cur >= end) return IC_OK;

    ic_u64 run_start = 0;
    ic_u32 run_len = 0;

    while (cur < end) {
        ic_u64 bidx = cur >> IC_BLOCK_SHIFT;
        ic_u32 sec = (ic_u32)((cur & (IC_BLOCK_SIZE - 1u)) >> IC_SECTOR_SHIFT);
        ic_u32 secs_left_in_blk = IC_SECTORS_PER_BLOCK - sec;
        ic_u64 rem_secs = (end - cur) >> IC_SECTOR_SHIFT;
        ic_u32 n = (rem_secs < secs_left_in_blk) ? (ic_u32)rem_secs : secs_left_in_blk;

        IC_COW_BLOCK_NODE *node = cow_find_node(log, bidx);
        if (node) {
            ic_u32 clear_mask = (n == 32u) ? IC_FULL_BLOCK_MASK : (((1u << n) - 1u) << sec);
            ic_u32 hit = node->present_mask & clear_mask;
            if (hit != 0u) {
                /* Clear RAM index FIRST before any possible ring flush/destage! */
                node->present_mask &= ~clear_mask;
                node->home_mask &= ~clear_mask;
                if (node->present_mask == 0u) {
                    cow_remove_node(log, bidx);
                }

                /* Stage coalesced tombstone sub-runs purely in RAM (never writes disk mid-loop!) */
                ic_u32 s = sec;
                ic_u32 s_end = sec + n;
                while (s < s_end) {
                    if ((hit & (1u << s)) == 0u) { s++; continue; }
                    ic_u32 rs = s;
                    ic_u32 rn = 1u;
                    while (s + rn < s_end && (hit & (1u << (s + rn))) != 0u) rn++;
                    ic_u64 off = (bidx << IC_BLOCK_SHIFT) + ((ic_u64)rs << IC_SECTOR_SHIFT);
                    ic_u32 bytes = rn << IC_SECTOR_SHIFT;

                    if (run_len > 0u && run_start + (ic_u64)run_len == off &&
                        run_len <= (0x40000000u - bytes)) {
                        run_len += bytes;
                    } else {
                        if (run_len > 0u) {
                            cow_stage_tombstone_run(log, run_start, run_len);
                        }
                        run_start = off;
                        run_len = bytes;
                    }
                    s += rn;
                }
            }
        }
        cur += (ic_u64)n << IC_SECTOR_SHIFT;
    }

    if (run_len > 0u) {
        cow_stage_tombstone_run(log, run_start, run_len);
    }

    return log->tomb_batch_active ? IC_OK : ic_cow_invalidate_end_batch(log);
}

void ic_cow_set_volume_bytes(IC_COW_LOG *log, ic_u64 new_volume_bytes) {
    if (!log || new_volume_bytes < IC_COW_MIN_BYTES) return;
    log->volume_bytes = new_volume_bytes;
}

void ic_cow_discard_above(IC_COW_LOG *log, ic_u64 new_volume_bytes) {
    if (!log) return;
    for (ic_u32 b = 0; b < IC_COW_HASH_BUCKETS; ++b) {
        IC_COW_BLOCK_NODE **pp = &log->buckets[b];
        while (*pp != NULL) {
            IC_COW_BLOCK_NODE *node = *pp;
            ic_u64 blk_start = node->block_idx << IC_BLOCK_SHIFT;
            if (blk_start >= new_volume_bytes) {
                *pp = node->hash_next;
                ic_free(node, IC_POOL_TAG_COW);
                log->active_blocks--;
                continue;
            }
            if (blk_start + IC_BLOCK_SIZE > new_volume_bytes) {
                ic_u32 keep_secs = (ic_u32)((new_volume_bytes - blk_start) >> IC_SECTOR_SHIFT);
                ic_u32 keep_mask = (keep_secs >= 32u) ? IC_FULL_BLOCK_MASK
                                 : ((keep_secs == 0u) ? 0u : ((1u << keep_secs) - 1u));
                node->present_mask &= keep_mask;
                node->home_mask &= keep_mask;
                if (node->present_mask == 0u) {
                    *pp = node->hash_next;
                    ic_free(node, IC_POOL_TAG_COW);
                    log->active_blocks--;
                    continue;
                }
            }
            pp = &(*pp)->hash_next;
        }
    }
    if (new_volume_bytes >= IC_COW_MIN_BYTES) {
        log->volume_bytes = new_volume_bytes;
    }
}

/* Simple in-place heapsort by block_idx (zero recursion, O(N log N), kernel-stack safe!) */
static void cow_sort_nodes(IC_COW_BLOCK_NODE **arr, ic_u32 n) {
    if (n < 2) return;
    for (ic_u32 start = n / 2; start > 0; --start) {
        ic_u32 root = start - 1;
        while (root * 2 + 1 < n) {
            ic_u32 child = root * 2 + 1;
            if (child + 1 < n && arr[child]->block_idx < arr[child + 1]->block_idx) child++;
            if (arr[root]->block_idx < arr[child]->block_idx) {
                IC_COW_BLOCK_NODE *tmp = arr[root];
                arr[root] = arr[child];
                arr[child] = tmp;
                root = child;
            } else break;
        }
    }
    for (ic_u32 end = n - 1; end > 0; --end) {
        IC_COW_BLOCK_NODE *tmp = arr[0];
        arr[0] = arr[end];
        arr[end] = tmp;
        ic_u32 root = 0;
        while (root * 2 + 1 < end) {
            ic_u32 child = root * 2 + 1;
            if (child + 1 < end && arr[child]->block_idx < arr[child + 1]->block_idx) child++;
            if (arr[root]->block_idx < arr[child]->block_idx) {
                IC_COW_BLOCK_NODE *t2 = arr[root];
                arr[root] = arr[child];
                arr[child] = t2;
                root = child;
            } else break;
        }
    }
}

/* Compute minimum live sector sequence number across remaining redirected blocks */
static ic_u64 cow_find_min_live_seq(const IC_COW_LOG *log) {
    ic_u64 min_seq = ~0ULL;
    for (ic_u32 b = 0; b < IC_COW_HASH_BUCKETS; ++b) {
        const IC_COW_BLOCK_NODE *n = log->buckets[b];
        while (n != NULL) {
            ic_u32 pm = n->present_mask & ~n->home_mask;
            if (!pm) {
                n = n->hash_next;
                continue;
            }
            for (ic_u32 s = 0; s < IC_SECTORS_PER_BLOCK; ++s) {
                if ((pm & (1u << s)) != 0u && n->sector_seq[s] < min_seq) {
                    min_seq = n->sector_seq[s];
                }
            }
            n = n->hash_next;
        }
    }
    return min_seq;
}

/* Return lowest CoW log LBA among present sectors of node (for sequential batch CoW read ordering) */
static ic_u64 cow_node_first_log_lba(const IC_COW_BLOCK_NODE *node) {
    ic_u64 best = ~0ULL;
    ic_u32 pm = node->present_mask & ~node->home_mask;
    for (ic_u32 s = 0; s < IC_SECTORS_PER_BLOCK; ++s) {
        if ((pm & (1u << s)) != 0u && node->sector_log_lba[s] < best) {
            best = node->sector_log_lba[s];
        }
    }
    return best;
}

#define IC_COW_DESTAGE_FULL_BATCH 64u /* 1 MiB batched CoW read -> coalesced elevator write */
#define IC_COW_DESTAGE_BG_BATCH   16u /* 256 KiB background batch (low foreground yield latency) */

IC_RESULT ic_cow_destage(IC_COW_LOG *log, int destage_all, ic_u32 max_blocks) {
    if (!log) return IC_OK;
    if (ic_cow_invalidation_pending(log)) {
        IC_RESULT pending = ic_cow_invalidate_end_batch(log);
        if (pending != IC_OK) return pending;
    }
    if (log->active_blocks == 0 && log->head_offset == log->tail_offset) {
        return IC_OK;
    }

    ic_u32 done = 0;
    ic_u32 total = log->active_blocks;
    if (total > 0) {
        IC_COW_BLOCK_NODE **list = (IC_COW_BLOCK_NODE **)ic_alloc_uninit(sizeof(IC_COW_BLOCK_NODE *) * total, IC_POOL_TAG_COW);
        if (!list) return IC_ERR_NO_MEMORY;

        ic_u32 k = 0;
        for (ic_u32 b = 0; b < IC_COW_HASH_BUCKETS; ++b) {
            IC_COW_BLOCK_NODE *n = log->buckets[b];
            while (n != NULL && k < total) {
                if (n->present_mask != n->home_mask) list[k++] = n;
                n = n->hash_next;
            }
        }
        /* Sort ascending by home LBA for true HDD elevator sweep! */
        cow_sort_nodes(list, k);

        ic_u32 limit = (destage_all || max_blocks == 0 || max_blocks > k) ? k : max_blocks;

        /*
         * Allocate a batched staging buffer (up to 64 blocks = 1 MiB for full destage,
         * 16 blocks = 256 KiB for background idle tick) to completely eliminate
         * 1-block-at-a-time actuator ping-pong between the CoW ring and home LBAs!
         */
        ic_u32 want_batch = destage_all ? IC_COW_DESTAGE_FULL_BATCH : IC_COW_DESTAGE_BG_BATCH;
        if (want_batch > limit) want_batch = limit;
        if (want_batch < 1u) want_batch = 1u;

        ic_u8  *batch_buf = NULL;
        ic_u32  batch_cap = 1u;
        int     own_batch_buf = 0;
        if (want_batch > 1u) {
            batch_buf = (ic_u8 *)ic_alloc_uninit((ic_u64)want_batch * IC_BLOCK_SIZE, IC_POOL_TAG_COW);
            if (batch_buf) {
                batch_cap = want_batch;
                own_batch_buf = 1;
            } else if (want_batch > IC_COW_DESTAGE_BG_BATCH) {
                batch_buf = (ic_u8 *)ic_alloc_uninit((ic_u64)IC_COW_DESTAGE_BG_BATCH * IC_BLOCK_SIZE, IC_POOL_TAG_COW);
                if (batch_buf) {
                    batch_cap = IC_COW_DESTAGE_BG_BATCH;
                    own_batch_buf = 1;
                }
            }
        }
        if (!batch_buf) {
            batch_buf = log->io_scratch_buf;
            batch_cap = 1u;
            own_batch_buf = 0;
        }

        /* Small fixed stack metadata (64 * 4 * 2 = 512 bytes total -> well under 1 KiB frame cap!) */
        ic_u32 batch_filled[IC_COW_DESTAGE_FULL_BATCH];
        ic_u32 read_order[IC_COW_DESTAGE_FULL_BATCH];

        IC_RESULT io_err = IC_OK;
        ic_u32 base = 0;
        while (base < limit && io_err == IC_OK) {
            if (!destage_all && log->ops.has_foreground_waiters &&
                log->ops.has_foreground_waiters(log->ops.ctx)) {
                break; /* Yield immediately between batches to foreground read requests! */
            }
            ic_u32 n_batch = limit - base;
            if (n_batch > batch_cap) n_batch = batch_cap;

            /* Phase A: Sort this batch by CoW log LBA and stream-read sequentially from CoW into RAM */
            for (ic_u32 j = 0; j < n_batch; ++j) {
                read_order[j] = j;
            }
            for (ic_u32 a = 1; a < n_batch; ++a) {
                ic_u32 key_idx = read_order[a];
                ic_u64 key_lba = cow_node_first_log_lba(list[base + key_idx]);
                ic_u32 pos = a;
                while (pos > 0 && cow_node_first_log_lba(list[base + read_order[pos - 1u]]) > key_lba) {
                    read_order[pos] = read_order[pos - 1u];
                    pos--;
                }
                read_order[pos] = key_idx;
            }
            for (ic_u32 r = 0; r < n_batch; ++r) {
                ic_u32 slot = read_order[r];
                IC_COW_BLOCK_NODE *node = list[base + slot];
                ic_u32 filled = 0;
                ic_u8 *dst = batch_buf + ((ic_u64)slot * IC_BLOCK_SIZE);
                IC_RESULT rr = ic_cow_read_block(log, node->block_idx, node->present_mask, dst, &filled);
                if (rr != IC_OK) {
                    io_err = rr;
                    break;
                }
                /* Revert internal destage read_hits increment */
                if (log->stats.read_hits > 0) log->stats.read_hits--;
                batch_filled[slot] = filled;
            }
            if (io_err != IC_OK) break;

            /* Phase B: Sweep home LBAs in ascending elevator order, coalescing contiguous full blocks! */
            ic_u32 j = 0;
            while (j < n_batch) {
                IC_COW_BLOCK_NODE *node = list[base + j];
                ic_u64 home_off = node->block_idx << IC_BLOCK_SHIFT;

                if (batch_filled[j] == IC_FULL_BLOCK_MASK &&
                    home_off < log->volume_bytes &&
                    log->volume_bytes - home_off >= IC_BLOCK_SIZE) {
                    ic_u32 run = 1u;
                    while (j + run < n_batch &&
                           batch_filled[j + run] == IC_FULL_BLOCK_MASK &&
                           list[base + j + run]->block_idx == node->block_idx + (ic_u64)run) {
                        ic_u64 next_end_need = (ic_u64)(run + 1u) * IC_BLOCK_SIZE;
                        if (next_end_need > log->volume_bytes - home_off) break;
                        run++;
                    }
                    IC_RESULT wr = log->ops.write_bytes(
                        log->ops.ctx,
                        home_off,
                        batch_buf + ((ic_u64)j * IC_BLOCK_SIZE),
                        run * IC_BLOCK_SIZE);
                    if (wr != IC_OK) {
                        io_err = wr;
                        break;
                    }
                    done += run;
                    j += run;
                    continue;
                }

                /* Partial-sector or volume-edge block: write contiguous valid sub-runs */
                ic_u8 *blk_buf = batch_buf + ((ic_u64)j * IC_BLOCK_SIZE);
                ic_u32 filled = batch_filled[j];
                ic_u32 s = 0;
                while (s < IC_SECTORS_PER_BLOCK) {
                    if ((filled & (1u << s)) == 0) {
                        s++;
                        continue;
                    }
                    ic_u32 run_s = s;
                    ic_u32 run_n = 1;
                    while (s + run_n < IC_SECTORS_PER_BLOCK && (filled & (1u << (s + run_n))) != 0) {
                        run_n++;
                    }
                    ic_u64 sub_off = home_off + ((ic_u64)run_s << IC_SECTOR_SHIFT);
                    ic_u32 run_bytes = run_n << IC_SECTOR_SHIFT;
                    if (sub_off < log->volume_bytes) {
                        if ((ic_u64)run_bytes > log->volume_bytes - sub_off) {
                            run_bytes = (ic_u32)(log->volume_bytes - sub_off);
                        }
                        IC_RESULT wr = log->ops.write_bytes(
                            log->ops.ctx,
                            sub_off,
                            blk_buf + ((ic_u64)run_s << IC_SECTOR_SHIFT),
                            run_bytes);
                        if (wr != IC_OK) {
                            io_err = wr;
                            break;
                        }
                    }
                    s += run_n;
                }
                if (io_err != IC_OK) break;
                done++;
                j++;
            }
            base += n_batch;
        }

        if (own_batch_buf) {
            ic_free(batch_buf, IC_POOL_TAG_COW);
        }
        if (io_err != IC_OK) {
            ic_free(list, IC_POOL_TAG_COW);
            return io_err;
        }

        if (done > 0 && log->ops.flush_disk) {
            IC_RESULT fr = log->ops.flush_disk(log->ops.ctx);
            if (fr != IC_OK) {
                /* Preserve all CoW redirect nodes when disk flush barrier fails! */
                ic_free(list, IC_POOL_TAG_COW);
                return fr;
            }
        }

        /* These sectors can now be read from home, but must still block
         * write bypass until the checkpoint excludes their old log records.
         * A later write to a guarded sector will emit a tombstone. */
        for (ic_u32 i = 0; i < done; ++i) {
            log->stats.blocks_destaged++;
            list[i]->home_mask = list[i]->present_mask;
        }
        ic_free(list, IC_POOL_TAG_COW);
    }

    ic_u64 min_live_seq = cow_find_min_live_seq(log);
    ic_u64 new_ckpt = log->checkpoint_seq;
    ic_u64 new_tail = log->tail_offset;
    ic_u32 retire = 0;
    if (min_live_seq == ~0ULL) {
        new_ckpt = log->next_seq - 1ULL;
        new_tail = log->head_offset;
        retire = log->seg_ring_count;
    } else {
        /* Scan without consuming tracker entries. They are needed to retry
         * a failed checkpoint, even if no new blocks are destaged. */
        while (retire < log->seg_ring_count) {
            ic_u32 slot = (log->seg_ring_head + retire) % log->seg_ring_cap;
            if (log->seg_ring[slot].seq >= min_live_seq) break;
            new_ckpt = log->seg_ring[slot].seq;
            new_tail = log->seg_ring[slot].end_offset;
            ++retire;
        }
        if (retire == 0u) return IC_OK;
    }

    IC_RESULT cr = cow_write_superblock(log, new_ckpt, new_tail);
    if (cr != IC_OK) return cr;
    log->seg_ring_head = (log->seg_ring_head + retire) % log->seg_ring_cap;
    log->seg_ring_count -= retire;
    if (min_live_seq == ~0ULL) {
        cow_clear_all_nodes(log);
        return IC_OK;
    }
    /* Mixed-sequence blocks can have both retired home sectors and newer
     * redirected sectors. Release only the guards covered by this checkpoint. */
    for (ic_u32 b = 0; b < IC_COW_HASH_BUCKETS; ++b) {
        IC_COW_BLOCK_NODE **pp = &log->buckets[b];
        while (*pp) {
            IC_COW_BLOCK_NODE *node = *pp;
            if (node->home_mask) {
                for (ic_u32 s = 0; s < IC_SECTORS_PER_BLOCK; ++s) {
                    ic_u32 bit = 1u << s;
                    if ((node->home_mask & bit) && node->sector_seq[s] <= new_ckpt) {
                        node->home_mask &= ~bit;
                        node->present_mask &= ~bit;
                    }
                }
                if (!node->present_mask) {
                    *pp = node->hash_next;
                    ic_free(node, IC_POOL_TAG_COW);
                    log->active_blocks--;
                    continue;
                }
            }
            pp = &node->hash_next;
        }
    }
    return IC_OK;
}

void ic_cow_get_stats(const IC_COW_LOG *log, IC_COW_STATS *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!log) return;
    *out_stats = log->stats;
    out_stats->ring_size_bytes = log->ring_size;
    out_stats->ring_used_bytes = cow_ring_used(log);
    out_stats->active_redirect_blocks = log->active_blocks;
}

ic_u32 ic_cow_pending_blocks(const IC_COW_LOG *log) {
    if (!log) return 0u;
    if (log->active_blocks > 0u) return log->active_blocks;
    if (log->stats.recovered_entries > 0ULL) {
        return (log->stats.recovered_entries > 0xFFFFFFFFULL)
               ? 0xFFFFFFFFu : (ic_u32)log->stats.recovered_entries;
    }
    return 0u;
}
