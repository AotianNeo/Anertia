#ifndef ANERTIA_PLATFORM_H
#define ANERTIA_PLATFORM_H

#include "../shared/anertia_ioctl.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#include <string.h>

#define IC_POOL_TAG_META  'MEnA'
#define IC_POOL_TAG_DATA  'DEnA'
#define IC_POOL_TAG_COW   'tEnA'

/* Use ExAllocatePoolWithTag(NonPagedPoolNx) for full Windows 10 1809..22H2 + Windows 11 21H2..25H2 compatibility
 * (ExAllocatePool2 is only exported starting in Windows 10 2004 / Build 19041). */
#pragma warning(push)
#pragma warning(disable: 4996)

static __inline void *ic_alloc_zero(ic_u64 bytes, ic_u32 tag) {
    void *p = ExAllocatePoolWithTag(NonPagedPoolNx, (SIZE_T)bytes, tag);
    if (p != NULL) {
        RtlZeroMemory(p, (SIZE_T)bytes);
    }
    return p;
}

static __inline void *ic_alloc_uninit(ic_u64 bytes, ic_u32 tag) {
    return ExAllocatePoolWithTag(NonPagedPoolNx, (SIZE_T)bytes, tag);
}

#pragma warning(pop)

static __inline void ic_free(void *ptr, ic_u32 tag) {
    if (ptr != NULL) {
        ExFreePoolWithTag(ptr, tag);
    }
}

static __inline ic_u64 ic_now_ms(void) {
    return (ic_u64)KeQueryUnbiasedInterruptTime() / 10000ULL;
}

#else /* Userspace host build (macOS / Linux / Windows unit tests & fuzzing) */

#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#define IC_POOL_TAG_META  0x4D456E41u
#define IC_POOL_TAG_DATA  0x44456E41u
#define IC_POOL_TAG_COW   0x74456E41u

static inline void *ic_alloc_zero(ic_u64 bytes, ic_u32 tag) {
    (void)tag;
    if (bytes == 0) return NULL;
    return calloc(1, (size_t)bytes);
}

static inline void *ic_alloc_uninit(ic_u64 bytes, ic_u32 tag) {
    (void)tag;
    if (bytes == 0) return NULL;
    return malloc((size_t)bytes);
}

static inline void ic_free(void *ptr, ic_u32 tag) {
    (void)tag;
    free(ptr);
}

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#endif /* _KERNEL_MODE */

/* Portable IEEE/Castagnoli CRC32C (software lookup-free nibble/bit loop, zero global mutable state) */
static __inline ic_u32 ic_crc32c_update(ic_u32 crc, const void *data, ic_u64 len) {
    const ic_u8 *p = (const ic_u8 *)data;
    ic_u32 c = ~crc;
    for (ic_u64 i = 0; i < len; ++i) {
        c ^= (ic_u32)p[i];
        for (int b = 0; b < 8; ++b) {
            ic_u32 mask = (ic_u32)(-(ic_i32)(c & 1u));
            c = (c >> 1) ^ (0x82F63B78u & mask);
        }
    }
    return ~c;
}

static __inline ic_u32 ic_crc32c(const void *data, ic_u64 len) {
    return ic_crc32c_update(0u, data, len);
}

/* Status codes returned by portable cache & CoW core (mapped to NTSTATUS in driver) */
typedef enum _IC_RESULT {
    IC_OK = 0,
    IC_ERR_INVALID_ARG = -1,
    IC_ERR_NO_MEMORY = -2,
    IC_ERR_IO = -3,
    IC_ERR_CORRUPT = -4,
    IC_ERR_FULL = -5,
    IC_ERR_OUT_OF_RANGE = -6
} IC_RESULT;

/* Abstract lower-layer synchronous disk I/O callbacks (always called at PASSIVE_LEVEL in driver) */
typedef struct _IC_DISK_OPS {
    void *ctx;
    IC_RESULT (*read_bytes)(void *ctx, ic_u64 byte_offset, void *buf, ic_u32 len);
    IC_RESULT (*write_bytes)(void *ctx, ic_u64 byte_offset, const void *buf, ic_u32 len);
    IC_RESULT (*flush_disk)(void *ctx);
    int       (*has_foreground_waiters)(void *ctx); /* Optional: returns 1 if foreground reads are queued */
    ic_u64    (*now_ms)(void *ctx);                 /* Monotonic clock in ms */
} IC_DISK_OPS;

#endif /* ANERTIA_PLATFORM_H */
