#include "hotpack.h"
#include "cow_log.h"

#define IC_HOTPACK_CHUNK_BLOCKS 16u /* 256 KiB sequential streaming chunks */
#define IC_HOTPACK_CHUNK_BYTES  (IC_HOTPACK_CHUNK_BLOCKS * IC_BLOCK_SIZE)

#pragma pack(push, 1)
typedef struct _IC_HOTPACK_INDEX_ENTRY {
    ic_u64 block_idx;
    ic_u32 block_crc32c;
    ic_u32 valid_mask; /* 0 from older containers means IC_FULL_BLOCK_MASK (backward-compatible) */
} IC_HOTPACK_INDEX_ENTRY;
#pragma pack(pop)

static ic_u64 hp_align_up_4k(ic_u64 v) {
    return (v + (IC_HOTPACK_PAGE_SIZE - 1u)) & ~((ic_u64)IC_HOTPACK_PAGE_SIZE - 1u);
}

static int hp_validate_extents(
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    ic_u64 *out_total
) {
    if (volume_bytes < (128ULL * 1024ULL)) return 0;
    if (!extents || extent_count == 0 || extent_count > IC_MAX_COW_EXTENTS) return 0;

    ic_u64 total = 0;
    for (ic_u32 i = 0; i < extent_count; ++i) {
        ic_u64 s = extents[i].start_byte_offset;
        ic_u64 l = extents[i].length_bytes;
        if (l == 0) return 0;
        if ((s & (IC_HOTPACK_PAGE_SIZE - 1u)) != 0 || (l & (IC_HOTPACK_PAGE_SIZE - 1u)) != 0) return 0;
        if (s > volume_bytes || l > volume_bytes - s) return 0;
        if (total > (~0ULL) - l) return 0;
        total += l;
    }
    if (total < (128ULL * 1024ULL)) return 0;

    /* Reject pairwise overlapping extents */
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

static int hp_extents_overlap_cow(const IC_COW_LOG *cow, const IC_COW_EXTENT *extents, ic_u32 extent_count) {
    if (!cow || !extents) return 0;
    for (ic_u32 i = 0u; i < extent_count; ++i) {
        if (ic_cow_overlaps_range64(cow, extents[i].start_byte_offset, extents[i].length_bytes)) {
            return 1;
        }
    }
    return 0;
}

static int hp_prefix_is_clean(const IC_CACHE *c, const IC_COW_EXTENT *extents, ic_u32 extent_count, ic_u64 bytes) {
    if (!c || !extents) return 1;
    for (ic_u32 i = 0u; i < extent_count && bytes; ++i) {
        ic_u64 cur = extents[i].start_byte_offset;
        ic_u64 rem = extents[i].length_bytes;
        if (rem > bytes) rem = bytes;
        bytes -= rem;
        while (rem > 0ULL) {
            ic_u32 chunk = (rem > (1024ULL * 1024ULL * 1024ULL))
                           ? (1024u * 1024u * 1024u) : (ic_u32)rem;
            if (!ic_cache_range_is_clean_disk(c, cur, chunk)) {
                return 0;
            }
            cur += chunk;
            rem -= chunk;
        }
    }
    return bytes == 0;
}

static void hp_invalidate_cache_prefix(IC_CACHE *c, const IC_COW_EXTENT *extents, ic_u32 extent_count, ic_u64 bytes) {
    if (!c || !extents) return;
    for (ic_u32 i = 0u; i < extent_count && bytes; ++i) {
        ic_u64 cur = extents[i].start_byte_offset;
        ic_u64 rem = extents[i].length_bytes;
        if (rem > bytes) rem = bytes;
        bytes -= rem;
        while (rem > 0ULL) {
            ic_u32 chunk = (rem > (1024ULL * 1024ULL * 1024ULL))
                           ? (1024u * 1024u * 1024u) : (ic_u32)rem;
            ic_cache_invalidate_clean_range(c, cur, chunk);
            cur += chunk;
            rem -= chunk;
        }
    }
}

static int hp_extents_overlap_block(const IC_COW_EXTENT *extents, ic_u32 extent_count, ic_u64 block_idx) {
    ic_u64 bs = block_idx << IC_BLOCK_SHIFT;
    ic_u64 be = bs + IC_BLOCK_SIZE;
    for (ic_u32 i = 0; i < extent_count; ++i) {
        ic_u64 es = extents[i].start_byte_offset;
        ic_u64 ee = es + extents[i].length_bytes;
        if (bs < ee && be > es) return 1;
    }
    return 0;
}

static IC_RESULT hp_logical_io(
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    ic_u64 total_bytes,
    int is_write,
    ic_u64 log_off,
    void *buf,
    ic_u32 len
) {
    if (log_off > total_bytes || (ic_u64)len > total_bytes - log_off) return IC_ERR_OUT_OF_RANGE;
    ic_u8 *ptr = (ic_u8 *)buf;
    ic_u64 cur = 0;
    ic_u64 rem = len;
    ic_u64 target = log_off;

    for (ic_u32 i = 0; i < extent_count && rem > 0; ++i) {
        ic_u64 ext_len = extents[i].length_bytes;
        if (target >= cur + ext_len) {
            cur += ext_len;
            continue;
        }
        ic_u64 off_in = target - cur;
        ic_u64 avail = ext_len - off_in;
        ic_u32 chunk = (rem < avail) ? (ic_u32)rem : (ic_u32)avail;
        ic_u64 phys = extents[i].start_byte_offset + off_in;
        IC_RESULT r = is_write
            ? ops->write_bytes(ops->ctx, phys, ptr, chunk)
            : ops->read_bytes(ops->ctx, phys, ptr, chunk);
        if (r != IC_OK) return r;
        ptr += chunk;
        target += chunk;
        rem -= chunk;
        cur += ext_len;
    }
    return (rem == 0) ? IC_OK : IC_ERR_OUT_OF_RANGE;
}

static IC_RESULT hp_compute_anchor_crc(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const ic_u64 *anchor_offsets,
    ic_u32 anchor_count,
    ic_u32 *out_crc
) {
    ic_u8 *page = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_ANCHOR_LEN, IC_POOL_TAG_META);
    if (!page) return IC_ERR_NO_MEMORY;

    ic_u32 crc = 0;
    if (anchor_count == 0) {
        ic_u32 rlen = (volume_bytes < IC_HOTPACK_ANCHOR_LEN) ? (ic_u32)volume_bytes : IC_HOTPACK_ANCHOR_LEN;
        IC_RESULT r = ops->read_bytes(ops->ctx, 0, page, rlen);
        if (r == IC_OK) {
            *out_crc = ic_crc32c(page, rlen);
        }
        ic_free(page, IC_POOL_TAG_META);
        return r;
    }
    for (ic_u32 i = 0; i < anchor_count && i < IC_HOTPACK_MAX_ANCHORS; ++i) {
        ic_u64 off = anchor_offsets[i];
        if (off >= volume_bytes) continue;
        ic_u32 rlen = IC_HOTPACK_ANCHOR_LEN;
        if ((ic_u64)rlen > volume_bytes - off) rlen = (ic_u32)(volume_bytes - off);
        IC_RESULT r = ops->read_bytes(ops->ctx, off, page, rlen);
        if (r != IC_OK) {
            ic_free(page, IC_POOL_TAG_META);
            return r;
        }
        crc = ic_crc32c_update(crc, page, rlen);
    }
    ic_free(page, IC_POOL_TAG_META);
    *out_crc = crc;
    return IC_OK;
}

typedef struct _HP_COUNT_CTX {
    const IC_COW_EXTENT *extents;
    ic_u32 extent_count;
    const IC_COW_LOG *cow;
    ic_u32 max_entries;
    ic_u32 count;
} HP_COUNT_CTX;

static int hp_count_visitor(void *raw_ctx, ic_u64 block_idx, ic_u32 valid_mask, const ic_u8 *data_16k) {
    (void)data_16k;
    if (valid_mask == 0u) return -1;
    HP_COUNT_CTX *ctx = (HP_COUNT_CTX *)raw_ctx;
    if (ctx->count >= ctx->max_entries) return 0;
    if (hp_extents_overlap_block(ctx->extents, ctx->extent_count, block_idx)) return -1;
    if (ctx->cow && ic_cow_overlaps_region(ctx->cow, block_idx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE)) return -1;
    ctx->count++;
    return 1;
}

typedef struct _HP_STREAM_CTX {
    const IC_COW_EXTENT *extents;
    ic_u32 extent_count;
    const IC_COW_LOG *cow;
    const IC_DISK_OPS *ops;
    ic_u64 total_region_bytes;
    ic_u64 payload_base_off;

    IC_HOTPACK_INDEX_ENTRY *entries;
    ic_u32  exact_entries;
    ic_u32  count;

    ic_u8  *chunk_buf;
    ic_u32  chunk_fill;
    ic_u64  written_payload_bytes;
    ic_u32  payload_crc;
    IC_RESULT err;
} HP_STREAM_CTX;

static int hp_flush_write_chunk(HP_STREAM_CTX *ctx) {
    if (ctx->chunk_fill == 0) return 1;
    ic_u32 bytes = ctx->chunk_fill * IC_BLOCK_SIZE;
    IC_RESULT r = hp_logical_io(ctx->ops, ctx->extents, ctx->extent_count,
                                ctx->total_region_bytes, 1,
                                ctx->payload_base_off + ctx->written_payload_bytes,
                                ctx->chunk_buf, bytes);
    if (r != IC_OK) {
        ctx->err = r;
        return 0;
    }
    ctx->written_payload_bytes += bytes;
    ctx->chunk_fill = 0;
    return 1;
}

static int hp_stream_visitor(void *raw_ctx, ic_u64 block_idx, ic_u32 valid_mask, const ic_u8 *data_16k) {
    if (valid_mask == 0u) return -1;
    HP_STREAM_CTX *ctx = (HP_STREAM_CTX *)raw_ctx;
    if (ctx->count >= ctx->exact_entries) return 0;
    if (hp_extents_overlap_block(ctx->extents, ctx->extent_count, block_idx)) return -1;
    if (ctx->cow && ic_cow_overlaps_region(ctx->cow, block_idx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE)) return -1;

    ic_u8 *dst = ctx->chunk_buf + ((ic_u64)ctx->chunk_fill * IC_BLOCK_SIZE);
    if (valid_mask == IC_FULL_BLOCK_MASK) {
        memcpy(dst, data_16k, IC_BLOCK_SIZE);
    } else {
        /* Copy only valid 512B sectors and zero invalid gaps (deterministic CRC32C, zero pool leak!) */
        for (ic_u32 s = 0; s < IC_SECTORS_PER_BLOCK; ++s) {
            ic_u32 off = s << IC_SECTOR_SHIFT;
            if ((valid_mask & (1u << s)) != 0u) {
                memcpy(dst + off, data_16k + off, IC_SECTOR_SIZE);
            } else {
                memset(dst + off, 0, IC_SECTOR_SIZE);
            }
        }
    }

    /* Single-pass per-block CRC32C over sanitized 16 KiB slot */
    ic_u32 bcrc = ic_crc32c(dst, IC_BLOCK_SIZE);
    ctx->entries[ctx->count].block_idx = block_idx;
    ctx->entries[ctx->count].block_crc32c = bcrc;
    ctx->entries[ctx->count].valid_mask = valid_mask;
    ctx->payload_crc = ic_crc32c_update(ctx->payload_crc, &bcrc, sizeof(bcrc));
    ctx->count++;

    ctx->chunk_fill++;
    if (ctx->chunk_fill >= IC_HOTPACK_CHUNK_BLOCKS) {
        return hp_flush_write_chunk(ctx);
    }
    return 1;
}

IC_RESULT ic_hotpack_save(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    const ic_u64 *anchor_offsets,
    ic_u32 anchor_count,
    IC_HOTPACK_RESULT *out_res
) {
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!c || !ops || !ops->read_bytes || !ops->write_bytes) {
        return IC_ERR_INVALID_ARG;
    }

    ic_u64 vol_bytes = ic_cache_volume_bytes(c);
    ic_u64 total_region = 0;
    if (!hp_validate_extents(vol_bytes, extents, extent_count, &total_region)) {
        return IC_ERR_INVALID_ARG;
    }
    if (hp_extents_overlap_cow(ic_cache_get_cow_log(c), extents, extent_count)) {
        return IC_ERR_INVALID_ARG;
    }

    /* 1. Flush all dirty L1 & L2 CoW writes so disk & RAM are 100% coherent before sealing */
    IC_RESULT fr = ic_cache_flush(c, 1, 1);
    if (fr != IC_OK) return fr;

    ic_u64 avail = total_region - IC_HOTPACK_PAGE_SIZE;
    ic_u32 max_entries = (ic_u32)(avail / (IC_BLOCK_SIZE + sizeof(IC_HOTPACK_INDEX_ENTRY)));
    if (max_entries > 65536u) max_entries = 65536u;
    while (max_entries > 0) {
        ic_u64 need = IC_HOTPACK_PAGE_SIZE
                    + hp_align_up_4k((ic_u64)max_entries * sizeof(IC_HOTPACK_INDEX_ENTRY))
                    + (ic_u64)max_entries * IC_BLOCK_SIZE;
        if (need <= total_region) break;
        max_entries--;
    }
    if (max_entries == 0) return IC_ERR_FULL;

    /* 2. Fast RAM-only count pass so index & payload pack tightly with zero wasted gap */
    HP_COUNT_CTX cctx;
    cctx.extents = extents;
    cctx.extent_count = extent_count;
    cctx.cow = ic_cache_get_cow_log(c);
    cctx.max_entries = max_entries;
    cctx.count = 0;
    (void)ic_cache_visit_hot_blocks(c, max_entries, hp_count_visitor, &cctx);
    if (cctx.count == 0) return IC_OK;

    ic_u32 exact_entries = cctx.count;
    ic_u64 index_bytes = hp_align_up_4k((ic_u64)exact_entries * sizeof(IC_HOTPACK_INDEX_ENTRY));
    ic_u64 payload_base = IC_HOTPACK_PAGE_SIZE + index_bytes;

    IC_HOTPACK_INDEX_ENTRY *entries = (IC_HOTPACK_INDEX_ENTRY *)ic_alloc_zero(index_bytes, IC_POOL_TAG_META);
    ic_u8 *chunk_buf = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_CHUNK_BYTES, IC_POOL_TAG_DATA);
    ic_u8 *hdr_page = (ic_u8 *)ic_alloc_zero(IC_HOTPACK_PAGE_SIZE, IC_POOL_TAG_META);
    if (!entries || !chunk_buf || !hdr_page) {
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        ic_free(hdr_page, IC_POOL_TAG_META);
        return IC_ERR_NO_MEMORY;
    }

    /* 3. Stream payloads sequentially in 256 KiB outer-track chunks (single-pass per-block CRC32C) */
    HP_STREAM_CTX sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.extents = extents;
    sctx.extent_count = extent_count;
    sctx.cow = ic_cache_get_cow_log(c);
    sctx.ops = ops;
    sctx.total_region_bytes = total_region;
    sctx.payload_base_off = payload_base;
    sctx.entries = entries;
    sctx.exact_entries = exact_entries;
    sctx.chunk_buf = chunk_buf;
    sctx.err = IC_OK;

    ic_cache_hotpack_seal_begin(c);
    (void)ic_cache_visit_hot_blocks(c, exact_entries, hp_stream_visitor, &sctx);
    if (sctx.err == IC_OK) {
        (void)hp_flush_write_chunk(&sctx);
    }

    if (sctx.err != IC_OK) {
        hp_invalidate_cache_prefix(c, extents, extent_count, total_region);
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        ic_free(hdr_page, IC_POOL_TAG_META);
        return sctx.err;
    }

    /* 4. Write index table sequentially at offset 4096 */
    IC_RESULT wr = hp_logical_io(ops, extents, extent_count, total_region, 1,
                                 IC_HOTPACK_PAGE_SIZE, entries, (ic_u32)index_bytes);
    if (wr != IC_OK) {
        hp_invalidate_cache_prefix(c, extents, extent_count, total_region);
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        ic_free(hdr_page, IC_POOL_TAG_META);
        return wr;
    }

    /* 5. Compute live volume offline-modification anchor fingerprint AFTER flush */
    ic_u32 eff_anchors = (anchor_offsets && anchor_count > 0)
                         ? ((anchor_count > IC_HOTPACK_MAX_ANCHORS) ? IC_HOTPACK_MAX_ANCHORS : anchor_count)
                         : 0u;
    ic_u32 anchor_crc = 0;
    IC_RESULT ar = hp_compute_anchor_crc(ops, vol_bytes, anchor_offsets, eff_anchors, &anchor_crc);
    if (ar != IC_OK) {
        hp_invalidate_cache_prefix(c, extents, extent_count, total_region);
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        ic_free(hdr_page, IC_POOL_TAG_META);
        return ar;
    }

    /* 6. Seal header LAST (atomic validity commit!) */
    IC_HOTPACK_HEADER *hdr = (IC_HOTPACK_HEADER *)hdr_page;
    memcpy(hdr->magic, IC_HOTPACK_MAGIC, 8);
    hdr->version = 1u;
    hdr->block_size = IC_BLOCK_SIZE;
    hdr->volume_bytes = vol_bytes;
    hdr->entry_count = sctx.count;
    hdr->anchor_count = eff_anchors;
    for (ic_u32 i = 0; i < eff_anchors; ++i) {
        hdr->anchor_offsets[i] = anchor_offsets[i];
    }
    hdr->anchor_crc32c = anchor_crc;
    hdr->index_crc32c = ic_crc32c(entries, (ic_u64)sctx.count * sizeof(IC_HOTPACK_INDEX_ENTRY));
    hdr->payload_crc32c = sctx.payload_crc;
    hdr->header_crc32c = 0;
    hdr->header_crc32c = ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE);

    wr = hp_logical_io(ops, extents, extent_count, total_region, 1, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (wr == IC_OK && ops->flush_disk) {
        wr = ops->flush_disk(ops->ctx);
    }
    hp_invalidate_cache_prefix(c, extents, extent_count, total_region);

    if (out_res && wr == IC_OK) {
        out_res->blocks_processed = sctx.count;
    }

    ic_free(entries, IC_POOL_TAG_META);
    ic_free(chunk_buf, IC_POOL_TAG_DATA);
    ic_free(hdr_page, IC_POOL_TAG_META);
    return wr;
}

static void hp_sort_u64(ic_u64 *arr, ic_u32 n) {
    if (n < 2u) return;
    for (ic_u32 start = n / 2u; start > 0u; --start) {
        ic_u32 root = start - 1u;
        while (root * 2u + 1u < n) {
            ic_u32 child = root * 2u + 1u;
            if (child + 1u < n && arr[child] < arr[child + 1u]) child++;
            if (arr[root] < arr[child]) {
                ic_u64 t = arr[root]; arr[root] = arr[child]; arr[child] = t;
                root = child;
            } else break;
        }
    }
    for (ic_u32 end = n - 1u; end > 0u; --end) {
        ic_u64 t = arr[0]; arr[0] = arr[end]; arr[end] = t;
        ic_u32 root = 0u;
        while (root * 2u + 1u < end) {
            ic_u32 child = root * 2u + 1u;
            if (child + 1u < end && arr[child] < arr[child + 1u]) child++;
            if (arr[root] < arr[child]) {
                ic_u64 t2 = arr[root]; arr[root] = arr[child]; arr[child] = t2;
                root = child;
            } else break;
        }
    }
}

static int hp_bsearch_u64(const ic_u64 *sorted, ic_u32 n, ic_u64 key) {
    ic_u32 lo = 0u;
    ic_u32 hi = n;
    while (lo < hi) {
        ic_u32 mid = lo + ((hi - lo) >> 1);
        if (sorted[mid] == key) return 1;
        if (sorted[mid] < key) lo = mid + 1u;
        else hi = mid;
    }
    return 0;
}

static IC_RESULT hp_invalidate_header_page(
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    ic_u64 total_region
) {
    if (!ops || !ops->write_bytes) return IC_ERR_INVALID_ARG;
    ic_u8 *zero_page = (ic_u8 *)ic_alloc_zero(IC_HOTPACK_PAGE_SIZE, IC_POOL_TAG_META);
    if (!zero_page) return IC_ERR_NO_MEMORY;
    IC_RESULT wr = hp_logical_io(ops, extents, extent_count, total_region, 1, 0, zero_page, IC_HOTPACK_PAGE_SIZE);
    ic_free(zero_page, IC_POOL_TAG_META);
    if (wr == IC_OK && ops->flush_disk) {
        wr = ops->flush_disk(ops->ctx);
    }
    return wr;
}

IC_RESULT ic_hotpack_invalidate(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count
) {
    if (!ops || !ops->read_bytes || !ops->write_bytes) return IC_ERR_INVALID_ARG;
    ic_u64 total_region = 0;
    if (!hp_validate_extents(volume_bytes, extents, extent_count, &total_region)) {
        return IC_ERR_INVALID_ARG;
    }

    /* Only clear a header owned by one of the two HotPack formats. */
    ic_u8 *hdr_page = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_PAGE_SIZE, IC_POOL_TAG_META);
    if (!hdr_page) return IC_ERR_NO_MEMORY;
    IC_RESULT rr = hp_logical_io(ops, extents, extent_count, total_region, 0, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (rr != IC_OK) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return rr;
    }
    int has_magic = memcmp(hdr_page, IC_HOTPACK_MAGIC, 8) == 0 ||
                    memcmp(hdr_page, IC_HOTPACK_HINT_MAGIC, 8) == 0;
    ic_free(hdr_page, IC_POOL_TAG_META);
    if (!has_magic) {
        return IC_OK;
    }
    return hp_invalidate_header_page(ops, extents, extent_count, total_region);
}

IC_RESULT ic_hotpack_unfinalize(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count
) {
    if (!ops || !ops->read_bytes || !ops->write_bytes) return IC_ERR_INVALID_ARG;
    ic_u64 total_region = 0;
    if (!hp_validate_extents(volume_bytes, extents, extent_count, &total_region)) {
        return IC_ERR_INVALID_ARG;
    }

    ic_u8 *hdr_page = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_PAGE_SIZE, IC_POOL_TAG_META);
    if (!hdr_page) return IC_ERR_NO_MEMORY;

    IC_RESULT rr = hp_logical_io(ops, extents, extent_count, total_region, 0, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (rr != IC_OK) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return rr;
    }

    IC_HOTPACK_HEADER hdr;
    memcpy(&hdr, hdr_page, sizeof(hdr));
    if (memcmp(hdr.magic, IC_HOTPACK_MAGIC, 8) != 0 || hdr.version != 1u ||
        hdr.block_size != IC_BLOCK_SIZE || hdr.entry_count == 0 || hdr.entry_count > 65536u ||
        hdr.volume_bytes != volume_bytes || hdr.anchor_count > IC_HOTPACK_MAX_ANCHORS) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return IC_ERR_CORRUPT;
    }

    ic_u32 saved_hcrc = hdr.header_crc32c;
    ((IC_HOTPACK_HEADER *)hdr_page)->header_crc32c = 0u;
    if (ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE) != saved_hcrc) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return IC_ERR_CORRUPT;
    }

    if ((hdr.flags & IC_HOTPACK_FLAG_FINALIZED) == 0u) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return IC_OK;
    }

    IC_HOTPACK_HEADER *whdr = (IC_HOTPACK_HEADER *)hdr_page;
    whdr->flags &= ~IC_HOTPACK_FLAG_FINALIZED;
    whdr->header_crc32c = 0u;
    whdr->header_crc32c = ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE);

    IC_RESULT wr = hp_logical_io(ops, extents, extent_count, total_region, 1, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    ic_free(hdr_page, IC_POOL_TAG_META);
    if (wr == IC_OK && ops->flush_disk) {
        wr = ops->flush_disk(ops->ctx);
    }
    return wr;
}

IC_RESULT ic_hotpack_finalize(
    const IC_DISK_OPS *ops,
    ic_u64 volume_bytes,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    const ic_u64 *excluded_blocks,
    ic_u32 excluded_count
) {
    if (!ops || !ops->read_bytes || !ops->write_bytes) return IC_ERR_INVALID_ARG;
    ic_u64 total_region = 0;
    if (!hp_validate_extents(volume_bytes, extents, extent_count, &total_region)) {
        return IC_ERR_INVALID_ARG;
    }

    if (excluded_count > IC_HOTPACK_MAX_EXCLUDED) {
        (void)ic_hotpack_invalidate(ops, volume_bytes, extents, extent_count);
        return IC_ERR_FULL;
    }
    if (excluded_count > 0u && !excluded_blocks) {
        return IC_ERR_INVALID_ARG;
    }

    ic_u8 *hdr_page = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_PAGE_SIZE, IC_POOL_TAG_META);
    if (!hdr_page) return IC_ERR_NO_MEMORY;

    IC_RESULT rr = hp_logical_io(ops, extents, extent_count, total_region, 0, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (rr != IC_OK) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return rr;
    }

    IC_HOTPACK_HEADER hdr;
    memcpy(&hdr, hdr_page, sizeof(hdr));
    if (memcmp(hdr.magic, IC_HOTPACK_MAGIC, 8) != 0 || hdr.version != 1u ||
        hdr.block_size != IC_BLOCK_SIZE || hdr.entry_count == 0 || hdr.entry_count > 65536u ||
        hdr.volume_bytes != volume_bytes || hdr.anchor_count > IC_HOTPACK_MAX_ANCHORS) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return IC_ERR_CORRUPT;
    }

    ic_u32 saved_hcrc = hdr.header_crc32c;
    ((IC_HOTPACK_HEADER *)hdr_page)->header_crc32c = 0;
    ic_u32 calc_hcrc = ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (calc_hcrc != saved_hcrc) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return IC_ERR_CORRUPT;
    }

    /* Recompute live volume anchor CRC AFTER final shutdown flush so late clean-unmount anchor changes match */
    ic_u32 new_anchor_crc = 0;
    IC_RESULT ar = hp_compute_anchor_crc(ops, hdr.volume_bytes, hdr.anchor_offsets, hdr.anchor_count, &new_anchor_crc);
    if (ar != IC_OK) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return ar;
    }

    /* Write sorted, deduplicated exclusion list right inside Page 0 (offset sizeof(IC_HOTPACK_HEADER)) */
    memset(hdr_page + sizeof(IC_HOTPACK_HEADER), 0, IC_HOTPACK_PAGE_SIZE - sizeof(IC_HOTPACK_HEADER));
    ic_u32 uniq_excl = 0u;
    if (excluded_count > 0u) {
        ic_u64 *tmp = (ic_u64 *)ic_alloc_uninit((ic_u64)excluded_count * sizeof(ic_u64), IC_POOL_TAG_META);
        if (!tmp) {
            ic_free(hdr_page, IC_POOL_TAG_META);
            return IC_ERR_NO_MEMORY;
        }
        memcpy(tmp, excluded_blocks, (size_t)excluded_count * sizeof(ic_u64));
        hp_sort_u64(tmp, excluded_count);
        for (ic_u32 i = 0u; i < excluded_count; ++i) {
            if (uniq_excl == 0u || tmp[i] != tmp[uniq_excl - 1u]) {
                tmp[uniq_excl++] = tmp[i];
            }
        }
        memcpy(hdr_page + sizeof(IC_HOTPACK_HEADER), tmp, (size_t)uniq_excl * sizeof(ic_u64));
        ic_free(tmp, IC_POOL_TAG_META);
    }

    IC_HOTPACK_HEADER *whdr = (IC_HOTPACK_HEADER *)hdr_page;
    whdr->anchor_crc32c  = new_anchor_crc;
    whdr->flags         |= IC_HOTPACK_FLAG_FINALIZED;
    whdr->excluded_count = uniq_excl;
    whdr->header_crc32c  = 0u;
    whdr->header_crc32c  = ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE);

    IC_RESULT wr = hp_logical_io(ops, extents, extent_count, total_region, 1, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    ic_free(hdr_page, IC_POOL_TAG_META);
    if (wr == IC_OK && ops->flush_disk) {
        wr = ops->flush_disk(ops->ctx);
    }
    return wr;
}

static IC_RESULT hp_consume_header_page(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    ic_u64 total_region
) {
    IC_RESULT wr = hp_invalidate_header_page(ops, extents, extent_count, total_region);
    if (c && extents && extent_count > 0u) {
        ic_cache_invalidate_clean_range(c, extents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
        IC_COW_LOG *cow = ic_cache_get_cow_log(c);
        if (cow != NULL) {
            IC_RESULT ir = ic_cow_invalidate_range(cow, extents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
            if (wr == IC_OK) wr = ir;
        }
    }
    return wr;
}

typedef struct _HP_HINT_CTX {
    const IC_CACHE *cache;
    const IC_COW_EXTENT *extents;
    ic_u32 extent_count;
    ic_u64 *indices;
    ic_u32 count;
} HP_HINT_CTX;

static int hp_hint_visitor(void *raw, ic_u64 block_idx, ic_u32 valid_mask, const ic_u8 *data) {
    HP_HINT_CTX *ctx = (HP_HINT_CTX *)raw;
    (void)data;
    if (!valid_mask || block_idx >= (ic_cache_volume_bytes(ctx->cache) >> IC_BLOCK_SHIFT) ||
        hp_extents_overlap_block(ctx->extents, ctx->extent_count, block_idx) ||
        !ic_cache_range_is_clean_disk(ctx->cache, block_idx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE)) return -1;
    ctx->indices[ctx->count++] = block_idx;
    return 1;
}

IC_RESULT ic_hotpack_save_hints(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    const ic_u64 *anchor_offsets,
    ic_u32 anchor_count,
    IC_HOTPACK_RESULT *out_res
) {
    (void)anchor_offsets;
    (void)anchor_count;
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!c || !ops || !ops->write_bytes) return IC_ERR_INVALID_ARG;

    ic_u64 vol_bytes = ic_cache_volume_bytes(c);
    ic_u64 total_region = 0;
    IC_COW_LOG *cow = ic_cache_get_cow_log(c);
    if (!hp_validate_extents(vol_bytes, extents, extent_count, &total_region) ||
        hp_extents_overlap_cow(cow, extents, extent_count)) return IC_ERR_INVALID_ARG;

    /* Direct writes must not race a prior dirty/redirected container page.
     * Ordinary data can stay dirty. The visitor simply skips those blocks. */
    IC_STATS st;
    ic_cache_get_stats(c, &st);
    if (!st.live_blocks) return IC_OK;
    ic_u64 available = (total_region - IC_HOTPACK_PAGE_SIZE) / sizeof(ic_u64);
    ic_u32 cap = st.live_blocks < IC_HOTPACK_MAX_HINTS ? st.live_blocks : IC_HOTPACK_MAX_HINTS;
    if (available < cap) cap = (ic_u32)available;
    ic_u64 capacity = IC_HOTPACK_PAGE_SIZE + hp_align_up_4k((ic_u64)cap * sizeof(ic_u64));
    if (!cap || capacity > total_region) return IC_ERR_FULL;
    if (ic_cow_invalidation_pending(cow) || !hp_prefix_is_clean(c, extents, extent_count, capacity)) {
        IC_RESULT fr = ic_cache_flush(c, 1, 1);
        if (fr != IC_OK) return fr;
        if (!hp_prefix_is_clean(c, extents, extent_count, capacity)) return IC_ERR_IO;
    }

    ic_u8 *pages = (ic_u8 *)ic_alloc_zero(capacity, IC_POOL_TAG_META);
    if (!pages) return IC_ERR_NO_MEMORY;
    IC_HOTPACK_HEADER *hdr = (IC_HOTPACK_HEADER *)pages;
    ic_u64 *indices = (ic_u64 *)(pages + IC_HOTPACK_PAGE_SIZE);
    HP_HINT_CTX ctx = {c, extents, extent_count, indices, 0};
    (void)ic_cache_visit_hint_blocks(c, cap, hp_hint_visitor, &ctx);
    if (ctx.count == 0) {
        ic_free(pages, IC_POOL_TAG_META);
        return IC_OK;
    }

    ic_u64 index_bytes = (ic_u64)ctx.count * sizeof(*indices);
    ic_u32 aligned = (ic_u32)hp_align_up_4k(index_bytes);
    memcpy(hdr->magic, IC_HOTPACK_HINT_MAGIC, 8);
    hdr->version = 1u;
    hdr->block_size = IC_BLOCK_SIZE;
    hdr->volume_bytes = vol_bytes;
    hdr->entry_count = ctx.count;
    hdr->index_crc32c = ic_crc32c(indices, index_bytes);
    hdr->flags = IC_HOTPACK_FLAG_FINALIZED;
    hdr->header_crc32c = ic_crc32c(pages, IC_HOTPACK_PAGE_SIZE);

    /* Publish the header last. A torn update can lose the hint list, but
     * both CRCs must validate before the reader will prefetch any block. */
    IC_RESULT result = IC_OK;
    for (ic_u32 off = 0; off < aligned; ) {
        ic_u32 chunk = aligned - off;
        if (chunk > IC_HOTPACK_CHUNK_BYTES) chunk = IC_HOTPACK_CHUNK_BYTES;
        result = hp_logical_io(ops, extents, extent_count, total_region, 1,
                               IC_HOTPACK_PAGE_SIZE + off, pages + IC_HOTPACK_PAGE_SIZE + off, chunk);
        if (result != IC_OK) break;
        off += chunk;
    }
    if (result == IC_OK) {
        result = hp_logical_io(ops, extents, extent_count, total_region, 1, 0, pages, IC_HOTPACK_PAGE_SIZE);
    }
    if (result == IC_OK && ops->flush_disk) result = ops->flush_disk(ops->ctx);
    hp_invalidate_cache_prefix(c, extents, extent_count, IC_HOTPACK_PAGE_SIZE + aligned);
    if (out_res && result == IC_OK) out_res->blocks_processed = ctx.count;
    ic_free(pages, IC_POOL_TAG_META);
    return result;
}

/* First-slice latency budget, checked between requests. A validated list
 * can continue at idle. Never retain a pointer to the container mapping. */
#define HP_HINT_BUDGET_MS   250ULL

static int hp_hint_yield(const IC_DISK_OPS *ops, ic_u64 start_ms) {
    if (ops->has_foreground_waiters && ops->has_foreground_waiters(ops->ctx)) return 1;
    return ops->now_ms && ops->now_ms(ops->ctx) - start_ms >= HP_HINT_BUDGET_MS;
}

static IC_RESULT hp_load_lba_hints(
    IC_CACHE *c, const IC_DISK_OPS *ops, const IC_COW_EXTENT *extents, ic_u32 extent_count,
    ic_u64 total_region, const IC_HOTPACK_HEADER *hdr, const ic_u64 *excl,
    ic_u32 entry_size, ic_u64 start_ms, IC_HOTPACK_RESULT *out_res
) {
    ic_u64 index_bytes = (ic_u64)hdr->entry_count * entry_size;
    if (hp_hint_yield(ops, start_ms) ||
        !hp_prefix_is_clean(c, extents, extent_count, IC_HOTPACK_PAGE_SIZE + hp_align_up_4k(index_bytes))) {
        return IC_OK;
    }
    IC_STATS stats;
    ic_cache_get_stats(c, &stats);
    ic_u32 before = stats.live_blocks;
    ic_u32 limit = (ic_u32)(((ic_u64)stats.target_blocks * 90u) / 100u);
    if (before >= limit) return IC_OK;

    ic_u32 cap = limit - before;
    if (cap > IC_HOTPACK_MAX_HINTS) cap = IC_HOTPACK_MAX_HINTS;
    if (cap > hdr->entry_count) cap = hdr->entry_count;
    ic_u64 *hints = (ic_u64 *)ic_alloc_uninit((ic_u64)cap * sizeof(ic_u64), IC_POOL_TAG_META);
    ic_u64 staging = index_bytes < IC_HOTPACK_CHUNK_BYTES ? hp_align_up_4k(index_bytes) : IC_HOTPACK_CHUNK_BYTES;
    ic_u8 *buf = (ic_u8 *)ic_alloc_uninit(staging, IC_POOL_TAG_DATA);
    IC_RESULT result = IC_OK;
    ic_u32 count = 0, crc = 0;
    if (!hints || !buf) {
        result = IC_ERR_NO_MEMORY;
        goto done;
    }

    /* Verify the entire index before changing L1. Ignore historical payload
     * CRCs and anchor fingerprints: every admitted byte comes from a current
     * home read. Never issue these reads for dirty L1 or redirected ranges. */
    for (ic_u64 off = 0; off < index_bytes; ) {
        if (hp_hint_yield(ops, start_ms)) goto done;
        ic_u64 rem = index_bytes - off;
        ic_u32 len = rem > IC_HOTPACK_CHUNK_BYTES ? IC_HOTPACK_CHUNK_BYTES : (ic_u32)rem;
        result = hp_logical_io(ops, extents, extent_count, total_region, 0,
                               IC_HOTPACK_PAGE_SIZE + off, buf, (ic_u32)hp_align_up_4k(len));
        if (result != IC_OK) goto done;
        crc = ic_crc32c_update(crc, buf, len);
        /* Both formats place the 64-bit block index first in each entry. */
        for (ic_u32 i = 0; i < len; i += entry_size) {
            ic_u64 idx;
            memcpy(&idx, buf + i, sizeof(idx));
            if (idx > ((hdr->volume_bytes - 1ULL) >> IC_BLOCK_SHIFT)) {
                result = IC_ERR_CORRUPT;
                goto done;
            }
            if (idx == (hdr->volume_bytes >> IC_BLOCK_SHIFT)) continue; /* short final block */
            if (hp_extents_overlap_block(extents, extent_count, idx)) {
                result = IC_ERR_CORRUPT;
                goto done;
            }
            if (count >= cap || (excl && hp_bsearch_u64(excl, hdr->excluded_count, idx))) continue;
            if (!ic_cache_can_preload_hint(c, idx)) continue;
            hints[count++] = idx;
        }
        off += len;
    }
    if (crc != hdr->index_crc32c) {
        result = IC_ERR_CORRUPT;
        goto done;
    }
    /* Release the index scratch buffer before allocating any L1 blocks. */
    ic_free(buf, IC_POOL_TAG_DATA);
    buf = NULL;
    result = ic_cache_start_hot_hints(c, ops, hints, count, start_ms, HP_HINT_BUDGET_MS);
    hints = NULL; /* The cache owns the plan, including any idle continuation. */
done:
    if (out_res) {
        ic_cache_get_stats(c, &stats);
        out_res->blocks_processed = stats.live_blocks - before;
        out_res->rejected_corrupt = (result == IC_ERR_CORRUPT) ? 1u : 0u;
    }
    ic_free(hints, IC_POOL_TAG_META);
    ic_free(buf, IC_POOL_TAG_DATA);
    return result;
}

IC_RESULT ic_hotpack_load_ex(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    ic_u32 load_flags,
    IC_HOTPACK_RESULT *out_res
) {
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!c || !ops || !ops->read_bytes) {
        return IC_ERR_INVALID_ARG;
    }
    int hints_only = (load_flags & IC_HOTPACK_LOAD_LBA_HINTS) != 0u;
    if (hints_only && ((load_flags & IC_HOTPACK_LOAD_REQUIRE_FIN) == 0u ||
                       (load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u)) return IC_ERR_INVALID_ARG;
    ic_u64 start_ms = (hints_only && ops->now_ms) ? ops->now_ms(ops->ctx) : 0;

    ic_u64 vol_bytes = ic_cache_volume_bytes(c);
    ic_u64 total_region = 0;
    if (!hp_validate_extents(vol_bytes, extents, extent_count, &total_region)) {
        return IC_ERR_INVALID_ARG;
    }
    if (hp_extents_overlap_cow(ic_cache_get_cow_log(c), extents, extent_count)) {
        return IC_ERR_INVALID_ARG;
    }
    /* Ensure direct ops->read_bytes / consume on extents observes latest L1/CoW writes and cannot be resurrected! */
    if (hints_only) {
        if (hp_hint_yield(ops, start_ms) ||
            !hp_prefix_is_clean(c, extents, extent_count, IC_HOTPACK_PAGE_SIZE)) return IC_OK;
    } else if (!hp_prefix_is_clean(c, extents, extent_count, total_region)) {
        IC_RESULT fr = ic_cache_flush(c, 1, 1);
        if (fr != IC_OK) return fr;
    }

    /* 1. Read & verify 4 KiB header (heap-allocated to keep kernel stack lean) */
    ic_u8 *hdr_page = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_PAGE_SIZE, IC_POOL_TAG_META);
    if (!hdr_page) return IC_ERR_NO_MEMORY;

    IC_RESULT rr = hp_logical_io(ops, extents, extent_count, total_region, 0, 0, hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (rr != IC_OK) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        return rr;
    }

    IC_HOTPACK_HEADER hdr;
    memcpy(&hdr, hdr_page, sizeof(hdr));
    int has_magic = memcmp(hdr.magic, IC_HOTPACK_MAGIC, 8) == 0;
    int compact = memcmp(hdr.magic, IC_HOTPACK_HINT_MAGIC, 8) == 0;
    if ((!has_magic && !compact) ||
        (compact && (!hints_only || hdr.entry_count > IC_HOTPACK_MAX_HINTS ||
                     hdr.anchor_count || hdr.excluded_count || hdr.payload_crc32c ||
                     hdr.flags != IC_HOTPACK_FLAG_FINALIZED)) ||
        hdr.version != 1u ||
        hdr.block_size != IC_BLOCK_SIZE || hdr.entry_count == 0 || hdr.entry_count > 65536u ||
        hdr.volume_bytes != vol_bytes || hdr.anchor_count > IC_HOTPACK_MAX_ANCHORS ||
        hdr.excluded_count > IC_HOTPACK_MAX_EXCLUDED) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        if (has_magic && (load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
            (void)hp_consume_header_page(c, ops, extents, extent_count, total_region);
        }
        if (out_res) out_res->rejected_corrupt = 1;
        return IC_ERR_CORRUPT;
    }

    ic_u32 saved_hcrc = hdr.header_crc32c;
    ((IC_HOTPACK_HEADER *)hdr_page)->header_crc32c = 0;
    ic_u32 calc_hcrc = ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE);
    if (calc_hcrc != saved_hcrc) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        if ((load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
            (void)hp_consume_header_page(c, ops, extents, extent_count, total_region);
        }
        if (out_res) out_res->rejected_corrupt = 1;
        return IC_ERR_CORRUPT;
    }

    /* Copy post-seal excluded block list out of Page 0 before freeing hdr_page */
    ic_u64 *excl = NULL;
    ic_u32 excl_count = hdr.excluded_count;
    if (excl_count > 0u) {
        excl = (ic_u64 *)ic_alloc_uninit((ic_u64)excl_count * sizeof(ic_u64), IC_POOL_TAG_META);
        if (!excl) {
            ic_free(hdr_page, IC_POOL_TAG_META);
            return IC_ERR_NO_MEMORY;
        }
        memcpy(excl, hdr_page + sizeof(IC_HOTPACK_HEADER), (size_t)excl_count * sizeof(ic_u64));
        hp_sort_u64(excl, excl_count);
    }
    ic_free(hdr_page, IC_POOL_TAG_META);

    /* Phase-0 Finalization Gate: reject any unfinalized mid-session / Stop-Service / crash HotPack! */
    if ((load_flags & IC_HOTPACK_LOAD_REQUIRE_FIN) != 0u &&
        (hdr.flags & IC_HOTPACK_FLAG_FINALIZED) == 0u) {
        ic_free(excl, IC_POOL_TAG_META);
        if ((load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
            (void)hp_consume_header_page(c, ops, extents, extent_count, total_region);
        }
        if (out_res) out_res->rejected_offline_modified = 1;
        return IC_ERR_CORRUPT;
    }

    ic_u32 entry_size = compact ? (ic_u32)sizeof(ic_u64) : (ic_u32)sizeof(IC_HOTPACK_INDEX_ENTRY);
    ic_u64 index_bytes = hp_align_up_4k((ic_u64)hdr.entry_count * entry_size);
    ic_u64 payload_base = IC_HOTPACK_PAGE_SIZE + index_bytes;
    ic_u64 payload_bytes = compact ? 0 : (ic_u64)hdr.entry_count * IC_BLOCK_SIZE;
    /* Upgrades can map only a prefix of a fragmented legacy container.
     * Hint loads require the complete index, never the discarded payload.
     * Snapshot loads still require the entire mapped payload. */
    if (payload_base > total_region || (!hints_only && payload_bytes > total_region - payload_base)) {
        ic_free(excl, IC_POOL_TAG_META);
        if ((load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
            (void)hp_consume_header_page(c, ops, extents, extent_count, total_region);
        }
        if (out_res) out_res->rejected_corrupt = 1;
        return IC_ERR_CORRUPT;
    }

    if (hints_only) {
        IC_RESULT r = hp_load_lba_hints(c, ops, extents, extent_count, total_region,
                                        &hdr, excl, entry_size, start_ms, out_res);
        ic_free(excl, IC_POOL_TAG_META);
        return r;
    }

    /* Legacy snapshot loading also verifies the volume anchor fingerprint. */
    ic_u32 live_anchor_crc = 0;
    IC_RESULT ar = hp_compute_anchor_crc(ops, hdr.volume_bytes, hdr.anchor_offsets, hdr.anchor_count, &live_anchor_crc);
    if (ar != IC_OK) {
        ic_free(excl, IC_POOL_TAG_META);
        return ar;
    }
    if (live_anchor_crc != hdr.anchor_crc32c) {
        ic_free(excl, IC_POOL_TAG_META);
        if ((load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
            (void)hp_consume_header_page(c, ops, extents, extent_count, total_region);
        }
        if (out_res) out_res->rejected_offline_modified = 1;
        return IC_ERR_CORRUPT;
    }

    /* 3. Read & verify index array */
    IC_HOTPACK_INDEX_ENTRY *entries = (IC_HOTPACK_INDEX_ENTRY *)ic_alloc_uninit(index_bytes, IC_POOL_TAG_META);
    ic_u8 *chunk_buf = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_CHUNK_BYTES, IC_POOL_TAG_DATA);
    if (!entries || !chunk_buf) {
        ic_free(excl, IC_POOL_TAG_META);
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        return IC_ERR_NO_MEMORY;
    }

    rr = hp_logical_io(ops, extents, extent_count, total_region, 0, IC_HOTPACK_PAGE_SIZE, entries, (ic_u32)index_bytes);
    if (rr != IC_OK) {
        ic_free(excl, IC_POOL_TAG_META);
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        return rr;
    }
    if (ic_crc32c(entries, (ic_u64)hdr.entry_count * sizeof(IC_HOTPACK_INDEX_ENTRY)) != hdr.index_crc32c) {
        if ((load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
            (void)hp_consume_header_page(c, ops, extents, extent_count, total_region);
        }
        if (out_res) out_res->rejected_corrupt = 1;
        ic_free(excl, IC_POOL_TAG_META);
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        return IC_ERR_CORRUPT;
    }

    /* 3b. Single-Use Consume-on-Load (FAIL-CLOSED BEFORE loading any block into L1 RAM!):
     *     Durably zero Page 0 + flush_disk NOW so this HotPack can NEVER be replayed twice
     *     across any crash, power loss, Stop-Service, or live upgrade. If the disk refuses
     *     consumption (e.g. read-only media / I/O fault), abort BEFORE populating L1 RAM! */
    if ((load_flags & IC_HOTPACK_LOAD_CONSUME) != 0u) {
        IC_RESULT cr = hp_consume_header_page(c, ops, extents, extent_count, total_region);
        if (cr != IC_OK) {
            ic_free(excl, IC_POOL_TAG_META);
            ic_free(entries, IC_POOL_TAG_META);
            ic_free(chunk_buf, IC_POOL_TAG_DATA);
            return cr;
        }
    }

    /* 4. Single-pass 200 MB/s sequential read with per-block CRC32C & post-seal exclusion check! */
    ic_u32 loaded = 0;
    ic_u32 corrupt_blocks = 0;
    ic_u32 idx = 0;
    while (idx < hdr.entry_count) {
        ic_u32 batch = hdr.entry_count - idx;
        if (batch > IC_HOTPACK_CHUNK_BLOCKS) batch = IC_HOTPACK_CHUNK_BLOCKS;
        ic_u32 bytes = batch * IC_BLOCK_SIZE;
        ic_u64 off = payload_base + ((ic_u64)idx * IC_BLOCK_SIZE);

        rr = hp_logical_io(ops, extents, extent_count, total_region, 0, off, chunk_buf, bytes);
        if (rr != IC_OK) {
            ic_free(excl, IC_POOL_TAG_META);
            ic_free(entries, IC_POOL_TAG_META);
            ic_free(chunk_buf, IC_POOL_TAG_DATA);
            return rr;
        }

        for (ic_u32 b = 0; b < batch; ++b) {
            if (excl != NULL && hp_bsearch_u64(excl, excl_count, entries[idx + b].block_idx)) {
                continue; /* Modified after HotPackSave: skip so NTFS reads exact latest disk bytes! */
            }
            const ic_u8 *blk_ptr = chunk_buf + ((ic_u64)b * IC_BLOCK_SIZE);
            if (ic_crc32c(blk_ptr, IC_BLOCK_SIZE) != entries[idx + b].block_crc32c) {
                corrupt_blocks++;
                continue; /* Never allow a single bit-rotted byte into L1 RAM! */
            }
            ic_u32 vm = entries[idx + b].valid_mask;
            if (vm == 0u) vm = IC_FULL_BLOCK_MASK; /* backward compat with pre-v1.1.1 HotPacks */
            if (ic_cache_preload_hot_block_masked(c, entries[idx + b].block_idx, vm, blk_ptr) == IC_OK) {
                loaded++;
            }
        }
        idx += batch;
    }

    ic_free(excl, IC_POOL_TAG_META);
    ic_free(entries, IC_POOL_TAG_META);
    ic_free(chunk_buf, IC_POOL_TAG_DATA);

    if (out_res) {
        out_res->blocks_processed = loaded;
        out_res->rejected_corrupt = corrupt_blocks;
    }
    return (corrupt_blocks > 0 && loaded == 0) ? IC_ERR_CORRUPT : IC_OK;
}

IC_RESULT ic_hotpack_load(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    IC_HOTPACK_RESULT *out_res
) {
    return ic_hotpack_load_ex(c, ops, extents, extent_count, 0u, out_res);
}
