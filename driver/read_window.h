#ifndef ANERTIA_READ_WINDOW_H
#define ANERTIA_READ_WINDOW_H

#include "../core/cache_platform.h"

/* The current interval plus seven previous intervals, at most 16 seconds.
 * Counts demand bytes, including misses satisfied by speculative read-ahead.
 * The volume worker is the only writer. No timestamps or allocation per block. */
#define IC_SCAN_BUCKETS 8u
#define IC_SCAN_TICK_MS 2000u
typedef struct _IC_READ_WINDOW {
    ic_u64 Bytes[IC_SCAN_BUCKETS];
    ic_u64 Hits[IC_SCAN_BUCKETS];
    ic_u64 Total;
    ic_u64 HitBytes;
    ic_u64 Tick;
    ic_u64 Capacity;
    int Active;
} IC_READ_WINDOW;

static __inline int IcReadWindowPush(IC_READ_WINDOW *w, ic_u64 nowMs, ic_u64 bytes,
                                      ic_u64 hits, ic_u64 capacity) {
    ic_u64 tick = nowMs / IC_SCAN_TICK_MS;
    if (tick < w->Tick || tick - w->Tick >= IC_SCAN_BUCKETS || w->Capacity != capacity) {
        memset(w, 0, sizeof(*w));
        w->Tick = tick;
        w->Capacity = capacity;
    }
    while (w->Tick < tick) {
        ic_u32 prev = (ic_u32)(++w->Tick % IC_SCAN_BUCKETS);
        w->Total -= w->Bytes[prev];
        w->HitBytes -= w->Hits[prev];
        w->Bytes[prev] = 0;
        w->Hits[prev] = 0;
    }
    ic_u32 index = (ic_u32)(tick % IC_SCAN_BUCKETS);
    w->Bytes[index] += bytes;
    w->Hits[index] += hits;
    w->Total += bytes;
    w->HitBytes += hits;
    /* Enter below 2% L1 hits, leave at 5% to avoid flapping.
     * A capacity drop never reclassifies traffic from an earlier budget. */
    w->Active = capacity != 0 && w->Total > capacity &&
                w->HitBytes * (w->Active ? 20ULL : 50ULL) < w->Total;
    return w->Active;
}

#endif
