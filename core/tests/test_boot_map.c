#include <stdio.h>
#include <assert.h>
#include "../boot_map.h"

#define VOL (64ULL << 30)
#define SERIAL 0x0123456789abcdefULL

static void checksum(ic_u8 *p) {
    ic_u32 sum = ic_crc32c(p, 88);
    for (ic_u32 i = 0; i < 4; ++i) p[88 + i] = (ic_u8)(sum >> (8 * i));
}

int main(void) {
    /* Same bytes as the Go encoder, deliberately non-monotonic LCN order. */
    static const char hex[] =
        "41485032030000000000000010000000efcdab8967452301"
        "0010004001000000000020000000000000000002000000000000500000000000"
        "0000004002000000000010000000000000000000000000000000000000000000"
        "9cf0c3f0";
    ic_u8 raw[IC_BOOT_MAP_BYTES + 1], *p = raw + 1;
    assert(sizeof(hex) == 2 * IC_BOOT_MAP_BYTES + 1);
    for (unsigned i = 0; i < IC_BOOT_MAP_BYTES; ++i) {
        unsigned v;
        assert(sscanf(hex + i * 2, "%2x", &v) == 1);
        p[i] = (ic_u8)v;
    }
    IC_COW_EXTENT out[IC_BOOT_HOTPACK_EXTENTS];
    assert(ic_decode_boot_map(p, 92, VOL, SERIAL, NULL, out) == 3);
    assert(out[0].start_byte_offset == (5ULL << 30) + 4096 && out[1].start_byte_offset == (32ULL << 20));
    assert(out[2].start_byte_offset == (9ULL << 30) && out[2].length_bytes == (1ULL << 20));
    assert(!ic_decode_boot_map(p, 91, VOL, SERIAL, NULL, out));
    assert(!ic_decode_boot_map(p, 92, VOL - 4096, SERIAL, NULL, out));
    assert(!ic_decode_boot_map(p, 92, VOL, SERIAL + 1, NULL, out));
    assert(!ic_decode_boot_map(p, 92, VOL, SERIAL, out + 1, out));
    for (unsigned i = 0; i < IC_BOOT_MAP_BYTES; ++i) {
        p[i] ^= 1;
        assert(!ic_decode_boot_map(p, 92, VOL, SERIAL, NULL, out));
        p[i] ^= 1;
    }
    /* Even a valid checksum cannot authorize an invalid layout. */
    const unsigned fields[] = {4, 24, 32, 56, 63, 72};
    const ic_u8 masks[] = {6, 1, 1, 1, 128, 1};
    for (unsigned i = 0; i < sizeof(masks); ++i) {
        p[fields[i]] ^= masks[i];
        checksum(p);
        assert(!ic_decode_boot_map(p, 92, VOL, SERIAL, NULL, out));
        p[fields[i]] ^= masks[i];
    }
    memcpy(p + 40, p + 24, 8);
    checksum(p);
    assert(!ic_decode_boot_map(p, 92, VOL, SERIAL, NULL, out));
    assert(out[1].start_byte_offset == (32ULL << 20));
    puts("Boot map: Go/C fixture, VCN order, identity, CRC, bounds and overlaps OK");
    return 0;
}
