#include "hotpack.h"
#include "cow_log.h"

#define IC_HOTPACK_CHUNK_BLOCKS 16u /* 256 KiB sequential streaming chunks */
#define IC_HOTPACK_CHUNK_BYTES  (IC_HOTPACK_CHUNK_BLOCKS * IC_BLOCK_SIZE)

#pragma pack(push, 1)
typedef struct _IC_HOTPACK_INDEX_ENTRY {
    ic_u64 block_idx;
    ic_u32 block_crc32c;
    ic_u32 reserved;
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

static int hp_count_visitor(void *raw_ctx, ic_u64 block_idx, const ic_u8 *data_16k) {
    (void)data_16k;
    HP_COUNT_CTX *ctx = (HP_COUNT_CTX *)raw_ctx;
    if (ctx->count >= ctx->max_entries) return 0;
    if (hp_extents_overlap_block(ctx->extents, ctx->extent_count, block_idx)) return 1;
    if (ctx->cow && ic_cow_overlaps_region(ctx->cow, block_idx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE)) return 1;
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

static int hp_stream_visitor(void *raw_ctx, ic_u64 block_idx, const ic_u8 *data_16k) {
    HP_STREAM_CTX *ctx = (HP_STREAM_CTX *)raw_ctx;
    if (ctx->count >= ctx->exact_entries) return 0;
    if (hp_extents_overlap_block(ctx->extents, ctx->extent_count, block_idx)) return 1;
    if (ctx->cow && ic_cow_overlaps_region(ctx->cow, block_idx << IC_BLOCK_SHIFT, IC_BLOCK_SIZE)) return 1;

    /* Single-pass per-block CRC32C: fold block_crc32c into payload_crc without re-scanning 256 KiB! */
    ic_u32 bcrc = ic_crc32c(data_16k, IC_BLOCK_SIZE);
    ctx->entries[ctx->count].block_idx = block_idx;
    ctx->entries[ctx->count].block_crc32c = bcrc;
    ctx->entries[ctx->count].reserved = 0;
    ctx->payload_crc = ic_crc32c_update(ctx->payload_crc, &bcrc, sizeof(bcrc));
    ctx->count++;

    memcpy(ctx->chunk_buf + ((ic_u64)ctx->chunk_fill * IC_BLOCK_SIZE), data_16k, IC_BLOCK_SIZE);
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

    (void)ic_cache_visit_hot_blocks(c, exact_entries, hp_stream_visitor, &sctx);
    if (sctx.err == IC_OK) {
        (void)hp_flush_write_chunk(&sctx);
    }

    if (sctx.err != IC_OK) {
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        ic_free(hdr_page, IC_POOL_TAG_META);
        return sctx.err;
    }

    /* 4. Write index table sequentially at offset 4096 */
    IC_RESULT wr = hp_logical_io(ops, extents, extent_count, total_region, 1,
                                 IC_HOTPACK_PAGE_SIZE, entries, (ic_u32)index_bytes);
    if (wr != IC_OK) {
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

    if (out_res && wr == IC_OK) {
        out_res->blocks_processed = sctx.count;
    }

    ic_free(entries, IC_POOL_TAG_META);
    ic_free(chunk_buf, IC_POOL_TAG_DATA);
    ic_free(hdr_page, IC_POOL_TAG_META);
    return wr;
}

IC_RESULT ic_hotpack_load(
    IC_CACHE *c,
    const IC_DISK_OPS *ops,
    const IC_COW_EXTENT *extents,
    ic_u32 extent_count,
    IC_HOTPACK_RESULT *out_res
) {
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!c || !ops || !ops->read_bytes) {
        return IC_ERR_INVALID_ARG;
    }

    ic_u64 vol_bytes = ic_cache_volume_bytes(c);
    ic_u64 total_region = 0;
    if (!hp_validate_extents(vol_bytes, extents, extent_count, &total_region)) {
        return IC_ERR_INVALID_ARG;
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
    if (memcmp(hdr.magic, IC_HOTPACK_MAGIC, 8) != 0 || hdr.version != 1u ||
        hdr.block_size != IC_BLOCK_SIZE || hdr.entry_count == 0 || hdr.entry_count > 65536u ||
        hdr.volume_bytes != vol_bytes) {
        ic_free(hdr_page, IC_POOL_TAG_META);
        if (out_res) out_res->rejected_corrupt = 1;
        return IC_ERR_CORRUPT;
    }

    ic_u32 saved_hcrc = hdr.header_crc32c;
    ((IC_HOTPACK_HEADER *)hdr_page)->header_crc32c = 0;
    ic_u32 calc_hcrc = ic_crc32c(hdr_page, IC_HOTPACK_PAGE_SIZE);
    ic_free(hdr_page, IC_POOL_TAG_META);
    if (calc_hcrc != saved_hcrc) {
        if (out_res) out_res->rejected_corrupt = 1;
        return IC_ERR_CORRUPT;
    }

    ic_u64 index_bytes = hp_align_up_4k((ic_u64)hdr.entry_count * sizeof(IC_HOTPACK_INDEX_ENTRY));
    ic_u64 payload_base = IC_HOTPACK_PAGE_SIZE + index_bytes;
    ic_u64 payload_bytes = (ic_u64)hdr.entry_count * IC_BLOCK_SIZE;
    if (payload_base > total_region || payload_bytes > total_region - payload_base) {
        if (out_res) out_res->rejected_corrupt = 1;
        return IC_ERR_CORRUPT;
    }

    /* 2. CRITICAL SAFETY GUARD: Verify live volume anchor fingerprint against offline modifications! */
    ic_u32 live_anchor_crc = 0;
    IC_RESULT ar = hp_compute_anchor_crc(ops, hdr.volume_bytes, hdr.anchor_offsets, hdr.anchor_count, &live_anchor_crc);
    if (ar != IC_OK) return ar;
    if (live_anchor_crc != hdr.anchor_crc32c) {
        if (out_res) out_res->rejected_offline_modified = 1;
        return IC_ERR_CORRUPT;
    }

    /* 3. Read & verify index array */
    IC_HOTPACK_INDEX_ENTRY *entries = (IC_HOTPACK_INDEX_ENTRY *)ic_alloc_uninit(index_bytes, IC_POOL_TAG_META);
    ic_u8 *chunk_buf = (ic_u8 *)ic_alloc_uninit(IC_HOTPACK_CHUNK_BYTES, IC_POOL_TAG_DATA);
    if (!entries || !chunk_buf) {
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        return IC_ERR_NO_MEMORY;
    }

    rr = hp_logical_io(ops, extents, extent_count, total_region, 0, IC_HOTPACK_PAGE_SIZE, entries, (ic_u32)index_bytes);
    if (rr != IC_OK) {
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        return rr;
    }
    if (ic_crc32c(entries, (ic_u64)hdr.entry_count * sizeof(IC_HOTPACK_INDEX_ENTRY)) != hdr.index_crc32c) {
        if (out_res) out_res->rejected_corrupt = 1;
        ic_free(entries, IC_POOL_TAG_META);
        ic_free(chunk_buf, IC_POOL_TAG_DATA);
        return IC_ERR_CORRUPT;
    }

    /* 4. Single-pass 200 MB/s sequential read with per-block CRC32C verification BEFORE entering RAM! */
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
            ic_free(entries, IC_POOL_TAG_META);
            ic_free(chunk_buf, IC_POOL_TAG_DATA);
            return rr;
        }

        for (ic_u32 b = 0; b < batch; ++b) {
            const ic_u8 *blk_ptr = chunk_buf + ((ic_u64)b * IC_BLOCK_SIZE);
            if (ic_crc32c(blk_ptr, IC_BLOCK_SIZE) != entries[idx + b].block_crc32c) {
                corrupt_blocks++;
                continue; /* Never allow a single bit-rotted byte into L1 RAM! */
            }
            if (ic_cache_preload_hot_block(c, entries[idx + b].block_idx, blk_ptr) == IC_OK) {
                loaded++;
            }
        }
        idx += batch;
    }

    ic_free(entries, IC_POOL_TAG_META);
    ic_free(chunk_buf, IC_POOL_TAG_DATA);

    if (out_res) {
        out_res->blocks_processed = loaded;
        out_res->rejected_corrupt = corrupt_blocks;
    }
    return (corrupt_blocks > 0 && loaded == 0) ? IC_ERR_CORRUPT : IC_OK;
}
