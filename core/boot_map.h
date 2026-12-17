#ifndef ANERTIA_BOOT_MAP_H
#define ANERTIA_BOOT_MAP_H

#include "cache_platform.h"

#define IC_BOOT_MAP_BYTES 92u
#define IC_BOOT_HOTPACK_EXTENTS 4u
#define IC_BOOT_MAP_MIN_BYTES (8ULL << 20)

/* BootHotPackMap is a little-endian blob. Keep VCN order even when LCNs
 * decrease. Do not cast a possibly unaligned registry buffer to a struct. */
static __inline ic_u32 ic_map_get32(const ic_u8 *p) {
    return (ic_u32)p[0] | ((ic_u32)p[1] << 8) | ((ic_u32)p[2] << 16) | ((ic_u32)p[3] << 24);
}

static __inline ic_u64 ic_map_get64(const ic_u8 *p) {
    return (ic_u64)ic_map_get32(p) | ((ic_u64)ic_map_get32(p + 4) << 32);
}

static __inline int ic_boot_ranges_valid(const IC_COW_EXTENT *e, ic_u32 n,
                                         ic_u64 bytes, const IC_COW_EXTENT *cow) {
    ic_u64 total = 0;
    if (!e || !n || n > IC_BOOT_HOTPACK_EXTENTS) return 0;
    for (ic_u32 i = 0; i < n; ++i) {
        ic_u64 start = e[i].start_byte_offset, len = e[i].length_bytes;
        if (!start || !len || ((start | len) & 4095ULL) || start >= bytes || len > bytes - start)
            return 0;
        if (cow && start < cow->start_byte_offset + cow->length_bytes &&
            cow->start_byte_offset < start + len) return 0;
        for (ic_u32 j = 0; j < i; ++j) {
            if (start < e[j].start_byte_offset + e[j].length_bytes &&
                e[j].start_byte_offset < start + len) return 0;
        }
        total += len; /* Disjoint, within the volume. */
    }
    return total >= IC_BOOT_MAP_MIN_BYTES;
}

/* Returns a validated count, or zero. Output stays untouched on failure. */
static __inline ic_u32 ic_decode_boot_map(const ic_u8 *p, ic_u32 size, ic_u64 bytes,
                                         ic_u64 serial, const IC_COW_EXTENT *cow,
                                         IC_COW_EXTENT *out) {
    IC_COW_EXTENT tmp[IC_BOOT_HOTPACK_EXTENTS];
    if (!p || !out || size != IC_BOOT_MAP_BYTES || !serial || memcmp(p, "AHP2", 4) ||
        ic_map_get64(p + 8) != bytes || ic_map_get64(p + 16) != serial ||
        ic_map_get32(p + 88) != ic_crc32c(p, 88)) return 0;
    ic_u32 count = ic_map_get32(p + 4);
    for (ic_u32 i = 0; i < IC_BOOT_HOTPACK_EXTENTS; ++i) {
        tmp[i].start_byte_offset = ic_map_get64(p + 24 + 16 * i);
        tmp[i].length_bytes = ic_map_get64(p + 32 + 16 * i);
        if (i >= count && (tmp[i].start_byte_offset || tmp[i].length_bytes)) return 0;
    }
    if (!ic_boot_ranges_valid(tmp, count, bytes, cow)) return 0;
    memcpy(out, tmp, count * sizeof(*tmp));
    return count;
}
#endif
