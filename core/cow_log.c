#include "cow_log.h"

#define IC_COW_HASH_BUCKETS  4096u
#define IC_COW_HASH_MASK     (IC_COW_HASH_BUCKETS - 1u)
#define IC_COW_STAGE_BUF_MAX (4u * 1024u * 1024u) /* 4 MiB max single sequential segment */

typedef struct _IC_COW_BLOCK_NODE {
    ic_u64 block_idx;
    ic_u32 present_mask;
    ic_u32 latest_seq;
    ic_u32 sector_log_lba[IC_SECTORS_PER_BLOCK]; /* Logical 512B sector offset inside CoW region */
    struct _IC_COW_BLOCK_NODE *hash_next;
} IC_COW_BLOCK_NODE;

struct _IC_COW_LOG {
    IC_DISK_OPS ops;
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

    ic_u8 *seg_buf;
    ic_u32 seg_buf_cap;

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

/* Map logical CoW byte range onto physical volume extents and read/write */
static IC_RESULT cow_logical_io(const IC_COW_LOG *log, int is_write, ic_u64 log_off, void *buf, ic_u32 len) {
    if (log_off + (ic_u64)len > log->total_bytes) {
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
    if (sb->ring_start_offset + sb->ring_size_bytes > sb->total_bytes) return 0;
    if (sb->tail_offset >= sb->ring_size_bytes || (sb->tail_offset & (IC_COW_PAGE_SIZE - 1u)) != 0) return 0;
    ic_u32 expect_crc = ic_crc32c(sb, (ic_u64)((const ic_u8 *)&sb->crc32c - (const ic_u8 *)sb));
    return expect_crc == sb->crc32c;
}

static IC_RESULT cow_write_superblock(IC_COW_LOG *log) {
    ic_u8 page[IC_COW_PAGE_SIZE];
    memset(page, 0, sizeof(page));
    IC_COW_SUPERBLOCK *sb = (IC_COW_SUPERBLOCK *)page;
    memcpy(sb->magic, IC_COW_SUPER_MAGIC, 8);
    sb->version = 1u;
    sb->flags = 0u;
    sb->generation = log->generation;
    sb->total_bytes = log->total_bytes;
    sb->ring_start_offset = log->ring_start;
    sb->ring_size_bytes = log->ring_size;
    sb->checkpoint_seq = log->checkpoint_seq;
    sb->tail_offset = log->tail_offset;
    sb->crc32c = ic_crc32c(sb, (ic_u64)((const ic_u8 *)&sb->crc32c - (const ic_u8 *)sb));

    log->active_super_slot ^= 1u;
    ic_u64 slot_off = (ic_u64)log->active_super_slot * IC_COW_PAGE_SIZE;
    IC_RESULT r = cow_logical_io(log, 1, slot_off, page, IC_COW_PAGE_SIZE);
    if (r != IC_OK) return r;
    if (log->ops.flush_disk) {
        r = log->ops.flush_disk(log->ops.ctx);
    }
    return r;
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

static void cow_index_entry(IC_COW_LOG *log, ic_u64 target_off, ic_u32 len, ic_u64 payload_log_off, ic_u64 seq) {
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
        if (node != NULL) {
            for (ic_u32 s = 0; s < secs_here; ++s) {
                node->present_mask |= (1u << (sec + s));
                node->sector_log_lba[sec + s] = (ic_u32)((cur_log + ((ic_u64)s << IC_SECTOR_SHIFT)) >> IC_SECTOR_SHIFT);
            }
            node->latest_seq = (ic_u32)seq;
        }
        ic_u32 step = secs_here << IC_SECTOR_SHIFT;
        cur_target += step;
        cur_log += step;
        rem -= step;
    }
}

static int cow_validate_seg_header(const IC_COW_SEG_HEADER *hdr, ic_u64 expected_gen, ic_u64 max_bytes) {
    if (memcmp(hdr->magic, IC_COW_SEG_MAGIC, 8) != 0) return 0;
    if (hdr->generation != expected_gen) return 0;
    if (hdr->entry_count == 0 || hdr->entry_count > IC_COW_MAX_SEG_ENTRIES) return 0;
    if (hdr->total_segment_bytes < IC_COW_PAGE_SIZE || hdr->total_segment_bytes > max_bytes) return 0;
    if ((hdr->total_segment_bytes & (IC_COW_PAGE_SIZE - 1u)) != 0) return 0;
    if (IC_COW_PAGE_SIZE + hdr->payload_bytes > hdr->total_segment_bytes) return 0;

    ic_u8 hdr_copy[IC_COW_PAGE_SIZE];
    memcpy(hdr_copy, hdr, IC_COW_PAGE_SIZE);
    ((IC_COW_SEG_HEADER *)hdr_copy)->header_crc32c = 0;
    if (ic_crc32c(hdr_copy, IC_COW_PAGE_SIZE) != hdr->header_crc32c) return 0;

    for (ic_u32 i = 0; i < hdr->entry_count; ++i) {
        const IC_COW_SEG_ENTRY *e = &hdr->entries[i];
        if (e->length_bytes == 0 || (e->length_bytes & (IC_SECTOR_SIZE - 1u)) != 0) return 0;
        if ((e->target_byte_offset & (IC_SECTOR_SIZE - 1u)) != 0) return 0;
        if ((ic_u64)e->payload_offset + (ic_u64)e->length_bytes > (ic_u64)hdr->payload_bytes) return 0;
    }
    return 1;
}

static int cow_validate_wrap_header(const IC_COW_SEG_HEADER *hdr, ic_u64 expected_gen) {
    if (memcmp(hdr->magic, IC_COW_WRAP_MAGIC, 8) != 0) return 0;
    if (hdr->generation != expected_gen) return 0;
    ic_u8 hdr_copy[IC_COW_PAGE_SIZE];
    memcpy(hdr_copy, hdr, IC_COW_PAGE_SIZE);
    ((IC_COW_SEG_HEADER *)hdr_copy)->header_crc32c = 0;
    return ic_crc32c(hdr_copy, IC_COW_PAGE_SIZE) == hdr->header_crc32c;
}

static IC_RESULT cow_recover_ring(IC_COW_LOG *log) {
    ic_u64 scan_off = log->tail_offset;
    ic_u64 expected_seq = log->checkpoint_seq + 1ULL;
    ic_u64 scanned_bytes = 0;
    ic_u8 hdr_page[IC_COW_PAGE_SIZE];

    while (scanned_bytes < log->ring_size) {
        IC_RESULT r = cow_logical_io(log, 0, log->ring_start + scan_off, hdr_page, IC_COW_PAGE_SIZE);
        if (r != IC_OK) return r;

        const IC_COW_SEG_HEADER *hdr = (const IC_COW_SEG_HEADER *)hdr_page;
        if (cow_validate_wrap_header(hdr, log->generation)) {
            ic_u64 skip = log->ring_size - scan_off;
            scanned_bytes += skip;
            scan_off = 0;
            continue;
        }
        ic_u64 rem_to_end = log->ring_size - scan_off;
        ic_u64 max_seg = (rem_to_end < IC_COW_STAGE_BUF_MAX) ? rem_to_end : IC_COW_STAGE_BUF_MAX;
        if (!cow_validate_seg_header(hdr, log->generation, max_seg)) {
            break; /* Reached uninitialized or torn segment tail -> stop cleanly */
        }
        if (hdr->seq != expected_seq) {
            break; /* Stale segment from previous wrap */
        }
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
        }

        /* Valid committed segment! Replay every entry directly to home LBAs in exact commit order */
        for (ic_u32 i = 0; i < hdr->entry_count; ++i) {
            const IC_COW_SEG_ENTRY *e = &hdr->entries[i];
            r = log->ops.write_bytes(log->ops.ctx, e->target_byte_offset,
                                     log->seg_buf + e->payload_offset, e->length_bytes);
            if (r != IC_OK) return r;
            log->stats.recovered_entries++;
        }
        log->stats.recovered_segments++;
        expected_seq++;
        scan_off += hdr->total_segment_bytes;
        scanned_bytes += hdr->total_segment_bytes;
        if (scan_off >= log->ring_size) scan_off = 0;
    }

    log->checkpoint_seq = expected_seq - 1ULL;
    log->next_seq = expected_seq;
    log->head_offset = scan_off;
    log->tail_offset = scan_off;

    if (log->stats.recovered_segments > 0) {
        if (log->ops.flush_disk) {
            IC_RESULT fr = log->ops.flush_disk(log->ops.ctx);
            if (fr != IC_OK) return fr;
        }
        return cow_write_superblock(log);
    }
    return IC_OK;
}

IC_COW_LOG *ic_cow_open(
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    int format_fresh,
    IC_RESULT *out_err
) {
    if (out_err) *out_err = IC_ERR_INVALID_ARG;
    if (!ops || !ops->read_bytes || !ops->write_bytes || !extents || extent_count == 0 || extent_count > IC_MAX_COW_EXTENTS) {
        return NULL;
    }

    ic_u64 total = 0;
    for (ic_u32 i = 0; i < extent_count; ++i) {
        if (extents[i].length_bytes == 0 || (extents[i].length_bytes & (IC_COW_PAGE_SIZE - 1u)) != 0 ||
            (extents[i].start_byte_offset & (IC_SECTOR_SIZE - 1u)) != 0) {
            return NULL;
        }
        total += extents[i].length_bytes;
    }
    if (total < IC_COW_MIN_BYTES) {
        return NULL;
    }

    IC_COW_LOG *log = (IC_COW_LOG *)ic_alloc_zero(sizeof(IC_COW_LOG), IC_POOL_TAG_COW);
    if (!log) {
        if (out_err) *out_err = IC_ERR_NO_MEMORY;
        return NULL;
    }
    log->ops = *ops;
    log->extent_count = extent_count;
    memcpy(log->extents, extents, sizeof(IC_COW_EXTENT) * extent_count);
    log->total_bytes = total;
    log->ring_start = IC_COW_RING_START;
    log->ring_size = (total - IC_COW_RING_START) & ~((ic_u64)IC_COW_PAGE_SIZE - 1u);
    log->seg_buf_cap = 512u * 1024u;
    log->seg_buf = (ic_u8 *)ic_alloc_uninit(log->seg_buf_cap, IC_POOL_TAG_COW);
    if (!log->seg_buf) {
        ic_free(log, IC_POOL_TAG_COW);
        if (out_err) *out_err = IC_ERR_NO_MEMORY;
        return NULL;
    }

    int recovered = 0;
    if (!format_fresh) {
        ic_u8 pageA[IC_COW_PAGE_SIZE];
        ic_u8 pageB[IC_COW_PAGE_SIZE];
        int okA = (cow_logical_io(log, 0, 0, pageA, IC_COW_PAGE_SIZE) == IC_OK) &&
                  cow_validate_superblock((const IC_COW_SUPERBLOCK *)pageA, total);
        int okB = (cow_logical_io(log, 0, IC_COW_PAGE_SIZE, pageB, IC_COW_PAGE_SIZE) == IC_OK) &&
                  cow_validate_superblock((const IC_COW_SUPERBLOCK *)pageB, total);
        if (okA || okB) {
            const IC_COW_SUPERBLOCK *sbA = (const IC_COW_SUPERBLOCK *)pageA;
            const IC_COW_SUPERBLOCK *sbB = (const IC_COW_SUPERBLOCK *)pageB;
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

            IC_RESULT rr = cow_recover_ring(log);
            if (rr != IC_OK) {
                ic_cow_close(log, 0);
                if (out_err) *out_err = rr;
                return NULL;
            }
            recovered = 1;
        }
    }

    if (!recovered) {
        /* Format fresh superblock with bumped generation so stale ring data is ignored */
        ic_u8 oldA[IC_COW_PAGE_SIZE];
        ic_u64 next_gen = 1ULL;
        if (cow_logical_io(log, 0, 0, oldA, IC_COW_PAGE_SIZE) == IC_OK &&
            cow_validate_superblock((const IC_COW_SUPERBLOCK *)oldA, total)) {
            next_gen = ((const IC_COW_SUPERBLOCK *)oldA)->generation + 1ULL;
        }
        log->generation = next_gen;
        log->checkpoint_seq = 0;
        log->next_seq = 1;
        log->head_offset = 0;
        log->tail_offset = 0;
        log->active_super_slot = 1; /* So first write lands on Slot A */
        IC_RESULT wr = cow_write_superblock(log);
        if (wr != IC_OK) {
            ic_cow_close(log, 0);
            if (out_err) *out_err = wr;
            return NULL;
        }
        /* Write both slots on format */
        wr = cow_write_superblock(log);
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
    }
    cow_clear_all_nodes(log);
    ic_free(log->seg_buf, IC_POOL_TAG_COW);
    ic_free(log, IC_POOL_TAG_COW);
}

int ic_cow_overlaps_region(const IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len) {
    if (!log || len == 0) return 0;
    ic_u64 end = byte_offset + (ic_u64)len;
    for (ic_u32 i = 0; i < log->extent_count; ++i) {
        ic_u64 es = log->extents[i].start_byte_offset;
        ic_u64 ee = es + log->extents[i].length_bytes;
        if (byte_offset < ee && end > es) {
            return 1;
        }
    }
    return 0;
}

static IC_RESULT cow_write_wrap_marker(IC_COW_LOG *log) {
    ic_u8 page[IC_COW_PAGE_SIZE];
    memset(page, 0, sizeof(page));
    IC_COW_SEG_HEADER *hdr = (IC_COW_SEG_HEADER *)page;
    memcpy(hdr->magic, IC_COW_WRAP_MAGIC, 8);
    hdr->generation = log->generation;
    hdr->header_crc32c = ic_crc32c(page, IC_COW_PAGE_SIZE);
    IC_RESULT r = cow_logical_io(log, 1, log->ring_start + log->head_offset, page, IC_COW_PAGE_SIZE);
    if (r != IC_OK) return r;
    log->head_offset = 0;
    return IC_OK;
}

IC_RESULT ic_cow_append_batch(IC_COW_LOG *log, const IC_COW_WRITE_SLICE *slices, ic_u32 slice_count) {
    if (!log || !slices || slice_count == 0) return IC_ERR_INVALID_ARG;

    ic_u32 idx = 0;
    while (idx < slice_count) {
        /* Pack as many slices as fit into one sequential CoW segment (<= 248 entries & <= 2 MiB) */
        ic_u32 count = 0;
        ic_u32 payload_bytes = 0;
        while (idx + count < slice_count && count < IC_COW_MAX_SEG_ENTRIES) {
            ic_u32 slen = slices[idx + count].length_bytes;
            if (slen == 0 || (slen & (IC_SECTOR_SIZE - 1u)) != 0 ||
                (slices[idx + count].target_byte_offset & (IC_SECTOR_SIZE - 1u)) != 0) {
                return IC_ERR_INVALID_ARG;
            }
            if (count > 0 && payload_bytes + slen > (2u * 1024u * 1024u)) {
                break;
            }
            payload_bytes += slen;
            count++;
        }

        ic_u32 total_seg_bytes = (ic_u32)cow_align_up_4k((ic_u64)IC_COW_PAGE_SIZE + (ic_u64)payload_bytes);
        if (total_seg_bytes + IC_COW_PAGE_SIZE >= log->ring_size) {
            return IC_ERR_FULL;
        }

        /* Ensure enough contiguous space before ring end; wrap or destage if needed */
        if (log->head_offset + total_seg_bytes > log->ring_size) {
            ic_u64 skip_tail = log->ring_size - log->head_offset;
            if (cow_ring_free(log) < skip_tail + total_seg_bytes) {
                IC_RESULT dr = ic_cow_destage(log, 1, 0);
                if (dr != IC_OK) return dr;
            }
            if (log->head_offset != 0 && log->head_offset + total_seg_bytes > log->ring_size) {
                IC_RESULT wr = cow_write_wrap_marker(log);
                if (wr != IC_OK) return wr;
            }
        }
        if (cow_ring_free(log) < total_seg_bytes) {
            IC_RESULT dr = ic_cow_destage(log, 1, 0);
            if (dr != IC_OK) return dr;
        }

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
            hdr->entries[i].target_byte_offset = s->target_byte_offset;
            hdr->entries[i].length_bytes = s->length_bytes;
            hdr->entries[i].payload_offset = cur_p;
            memcpy(log->seg_buf + IC_COW_PAGE_SIZE + cur_p, s->data, s->length_bytes);
            cur_p += s->length_bytes;
        }
        hdr->payload_crc32c = ic_crc32c(log->seg_buf + IC_COW_PAGE_SIZE, payload_bytes);
        hdr->header_crc32c = 0;
        hdr->header_crc32c = ic_crc32c(log->seg_buf, IC_COW_PAGE_SIZE);

        /* ONE single sequential write commits all scattered random slices! */
        ic_u64 seg_log_off = log->ring_start + log->head_offset;
        IC_RESULT wr = cow_logical_io(log, 1, seg_log_off, log->seg_buf, total_seg_bytes);
        if (wr != IC_OK) return wr;

        /* Update in-RAM CoW redirection map */
        for (ic_u32 i = 0; i < count; ++i) {
            const IC_COW_SEG_ENTRY *e = &hdr->entries[i];
            cow_index_entry(log, e->target_byte_offset, e->length_bytes,
                            seg_log_off + IC_COW_PAGE_SIZE + e->payload_offset, hdr->seq);
        }

        log->head_offset += total_seg_bytes;
        if (log->head_offset >= log->ring_size) log->head_offset = 0;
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

    ic_u32 hit_mask = node->present_mask & want_mask;
    if (hit_mask == 0) return IC_OK;

    /* Coalesce contiguous log sectors into minimal reads */
    ic_u32 s = 0;
    while (s < IC_SECTORS_PER_BLOCK) {
        if ((hit_mask & (1u << s)) == 0) {
            s++;
            continue;
        }
        ic_u32 run_start = s;
        ic_u32 base_lba = node->sector_log_lba[s];
        ic_u32 run_len = 1;
        while (s + run_len < IC_SECTORS_PER_BLOCK &&
               (hit_mask & (1u << (s + run_len))) != 0 &&
               node->sector_log_lba[s + run_len] == base_lba + run_len) {
            run_len++;
        }
        IC_RESULT r = cow_logical_io(log, 0, (ic_u64)base_lba << IC_SECTOR_SHIFT,
                                     block_buf + ((ic_u64)run_start << IC_SECTOR_SHIFT),
                                     run_len << IC_SECTOR_SHIFT);
        if (r != IC_OK) return r;
        s += run_len;
    }

    log->stats.read_hits++;
    if (out_filled_mask) *out_filled_mask = hit_mask;
    return IC_OK;
}

void ic_cow_invalidate_range(IC_COW_LOG *log, ic_u64 byte_offset, ic_u32 len) {
    if (!log || log->active_blocks == 0 || len == 0) return;

    ic_u64 cur = byte_offset & ~((ic_u64)IC_SECTOR_SIZE - 1u);
    ic_u64 end = (byte_offset + (ic_u64)len + (IC_SECTOR_SIZE - 1u)) & ~((ic_u64)IC_SECTOR_SIZE - 1u);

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
            if (node->present_mask == 0) {
                cow_remove_node(log, bidx);
            }
        }
        cur += (ic_u64)n << IC_SECTOR_SHIFT;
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

IC_RESULT ic_cow_destage(IC_COW_LOG *log, int destage_all, ic_u32 max_blocks) {
    if (!log) return IC_OK;
    if (log->active_blocks == 0 && log->head_offset == log->tail_offset) {
        return IC_OK;
    }

    ic_u32 total = log->active_blocks;
    if (total > 0) {
        IC_COW_BLOCK_NODE **list = (IC_COW_BLOCK_NODE **)ic_alloc_uninit(sizeof(IC_COW_BLOCK_NODE *) * total, IC_POOL_TAG_COW);
        if (!list) return IC_ERR_NO_MEMORY;

        ic_u32 k = 0;
        for (ic_u32 b = 0; b < IC_COW_HASH_BUCKETS; ++b) {
            IC_COW_BLOCK_NODE *n = log->buckets[b];
            while (n != NULL && k < total) {
                list[k++] = n;
                n = n->hash_next;
            }
        }
        /* Sort ascending by home LBA for true HDD elevator sweep! */
        cow_sort_nodes(list, k);

        ic_u8 blk_buf[IC_BLOCK_SIZE];
        ic_u32 limit = (destage_all || max_blocks == 0 || max_blocks > k) ? k : max_blocks;
        ic_u32 done = 0;

        for (ic_u32 i = 0; i < limit; ++i) {
            if (!destage_all && log->ops.has_foreground_waiters &&
                log->ops.has_foreground_waiters(log->ops.ctx)) {
                break; /* Yield immediately to foreground read requests! */
            }
            IC_COW_BLOCK_NODE *node = list[i];
            ic_u32 filled = 0;
            IC_RESULT rr = ic_cow_read_block(log, node->block_idx, node->present_mask, blk_buf, &filled);
            if (rr != IC_OK) {
                ic_free(list, IC_POOL_TAG_COW);
                return rr;
            }
            /* Note: read_block incremented read_hits; revert that internal destage count */
            if (log->stats.read_hits > 0) log->stats.read_hits--;

            /* Write contiguous valid sub-runs to home LBAs */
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
                ic_u64 home_off = (node->block_idx << IC_BLOCK_SHIFT) + ((ic_u64)run_s << IC_SECTOR_SHIFT);
                IC_RESULT wr = log->ops.write_bytes(log->ops.ctx, home_off,
                                                    blk_buf + ((ic_u64)run_s << IC_SECTOR_SHIFT),
                                                    run_n << IC_SECTOR_SHIFT);
                if (wr != IC_OK) {
                    ic_free(list, IC_POOL_TAG_COW);
                    return wr;
                }
                s += run_n;
            }
            log->stats.blocks_destaged++;
            cow_remove_node(log, node->block_idx);
            done++;
        }
        ic_free(list, IC_POOL_TAG_COW);

        if (done > 0 && log->ops.flush_disk) {
            IC_RESULT fr = log->ops.flush_disk(log->ops.ctx);
            if (fr != IC_OK) return fr;
        }
    }

    /* Once every redirected block has been safely flushed to home LBAs, advance checkpoint & free ring! */
    if (log->active_blocks == 0) {
        log->checkpoint_seq = log->next_seq - 1ULL;
        log->tail_offset = log->head_offset;
        return cow_write_superblock(log);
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
