#ifndef ANERTIA_RAM_POOL_H
#define ANERTIA_RAM_POOL_H

#include "cache_core.h"

/* Block units throughout. This is a logical pool: ARC lines remain local to
 * their volume workers and only their allocation limits move between volumes.
 * No driver locks, floating point, allocations, or calls into the cache here. */
#define IC_POOL_BLOCKS_PER_MB (1048576u / IC_BLOCK_SIZE)
#define IC_POOL_MAX_MB (0x00ffffffu / IC_POOL_BLOCKS_PER_MB)

typedef struct _IC_POOL_HISTORY {
    ic_u64 misses, hits, writes;
    ic_u32 heat;
} IC_POOL_HISTORY;

typedef struct _IC_POOL_ROW {
    ic_u32 limit;          /* optional per-volume ceiling, zero = inherit */
    ic_u32 floor;          /* best-effort per-volume minimum */
    ic_u32 heat;
    ic_u32 paused;
    ic_u32 current;
    ic_u32 live;
    ic_u32 dirty;
    ic_u32 old_max, old_min;
    IC_RAM_BUDGET next;
} IC_POOL_ROW;

static __inline ic_u32 ic_pool_min(ic_u32 a, ic_u32 b) {
    return a < b ? a : b;
}

/* One automatic profile per machine. Manual values are global MiB,
 * independent of the number of volumes. Small pools keep room for loans. */
static __inline IC_RAM_BUDGET ic_pool_profile(IC_RAM_BUDGET b, ic_u32 max_mb, ic_u32 min_mb) {
    /* Clamp before converting MiB to cache blocks. Zero alone means auto. */
    max_mb = ic_pool_min(max_mb, IC_POOL_MAX_MB);
    min_mb = ic_pool_min(min_mb, IC_POOL_MAX_MB);
    if (max_mb) {
        b.max_blocks = max_mb * IC_POOL_BLOCKS_PER_MB;
        b.target_blocks = b.max_blocks;
        b.min_blocks = ic_pool_min(b.min_blocks, b.target_blocks / 4u);
    }
    if (min_mb) b.min_blocks = min_mb * IC_POOL_BLOCKS_PER_MB;
    b.min_blocks = ic_pool_min(b.min_blocks, b.target_blocks);
    return b;
}

static __inline ic_u32 ic_pool_delta(ic_u64 cur, ic_u64 prev) {
    ic_u64 delta = cur >= prev ? cur - prev : cur;
    return delta > 65535u ? 65535u : (ic_u32)delta;
}

/* Weight miss volume by miss ratio. Hits and absorbed writes retain a smaller
 * claim, so a newly warm working set doesn't immediately lose its allocation.
 * The live/target gate suppresses bypass-only streams, which also count misses.
 * Caller advances the history only on a fixed sampling interval. */
static __inline ic_u32 ic_pool_sample(IC_POOL_HISTORY *h, const IC_STATS *s, ic_u32 paused) {
    ic_u32 misses = ic_pool_delta(s->read_misses, h->misses);
    ic_u32 hits = ic_pool_delta(s->read_hits, h->hits);
    ic_u32 writes = ic_pool_delta(s->write_absorbed, h->writes);
    h->misses = s->read_misses;
    h->hits = s->read_hits;
    h->writes = s->write_absorbed;
    if (paused) {
        h->heat = 0u;
        return 0u;
    }
    ic_u32 reads = misses + hits;
    ic_u32 score = misses + (reads ? (ic_u32)(3ULL * misses * misses / reads) : 0u);
    score += hits / 16u + writes / 4u;
    if ((ic_u64)s->live_blocks * 2u < s->target_blocks) {
        score = ic_pool_min(score, s->live_blocks / 8u);
    }
    h->heat = (h->heat + score) / 2u;
    return h->heat;
}

/* Weighted water filling. Capped rows drop out and their unspent share is
 * redistributed. Rounding carries forward, so even tiny pools conserve blocks.
 * One block per row is reserved because the ARC API treats zero as 'auto'. */
static __inline void ic_pool_plan(IC_POOL_ROW *rows, ic_u32 n, IC_RAM_BUDGET pool,
                                  int pressure, int smooth) {
    if (!rows || !n || n > IC_MAX_VOLUMES || pool.target_blocks < n ||
        pool.max_blocks < pool.target_blocks) return;
    ic_u32 active = 0u;
    for (ic_u32 i = 0; i < n; ++i) if (!rows[i].paused) ++active;
    ic_u32 base = active ? pool.min_blocks / active : 1u;
    if (!base) base = 1u;
    ic_u64 floors = 0u;
    for (ic_u32 i = 0; i < n; ++i) {
        IC_POOL_ROW *r = &rows[i];
        ic_u32 cap = r->limit ? ic_pool_min(pool.max_blocks, r->limit) : pool.max_blocks;
        r->next.max_blocks = cap;
        r->next.min_blocks = r->paused ? 1u : ic_pool_min(r->floor ? r->floor : base, cap);
        floors += r->next.min_blocks;
    }
    ic_u32 left = pool.target_blocks;
    for (ic_u32 i = 0; i < n; ++i) {
        IC_RAM_BUDGET *b = &rows[i].next;
        if (floors > pool.target_blocks) {
            b->min_blocks = 1u + (ic_u32)((ic_u64)(b->min_blocks - 1u) *
                (pool.target_blocks - n) / (floors - n));
        }
        if (pressure && rows[i].current)
            b->min_blocks = ic_pool_min(b->min_blocks, rows[i].current);
        b->target_blocks = b->min_blocks;
        left -= b->target_blocks;
    }
    if (pressure) return;

    for (ic_u32 pass = 0; left && pass < n; ++pass) {
        ic_u64 sum = 0u;
        for (ic_u32 i = 0; i < n; ++i) {
            IC_POOL_ROW *r = &rows[i];
            if (!r->paused && r->next.target_blocks < r->next.max_blocks) sum += 16ULL + r->heat;
        }
        if (!sum) break;
        ic_u64 carry = 0u;
        ic_u32 available = left;
        for (ic_u32 i = 0; i < n; ++i) {
            IC_POOL_ROW *r = &rows[i];
            ic_u32 room = r->next.max_blocks - r->next.target_blocks;
            if (r->paused || !room) continue;
            carry += (16ULL + r->heat) * available;
            ic_u32 give = ic_pool_min(room, (ic_u32)(carry / sum));
            carry %= sum;
            r->next.target_blocks += give;
            left -= give;
        }
    }
    if (!smooth) return;

    /* A single global dead band avoids applying just the growth side of a
     * transfer. Interpolate conservatively within the pool budget. */
    ic_u64 used = 0u, assigned = 0u;
    ic_u32 largest = 0u;
    ic_u32 divisor = 2u;
    int reclaiming = 0;
    const ic_u32 quantum = 64u * IC_POOL_BLOCKS_PER_MB;
    for (ic_u32 i = 0; i < n; ++i) {
        IC_POOL_ROW *r = &rows[i];
        if (r->current < r->next.min_blocks || r->current > r->next.max_blocks ||
            (r->paused && r->current != 1u)) return;
        used += r->current;
        assigned += r->next.target_blocks;
        ic_u32 goal = r->next.target_blocks;
        ic_u32 diff = goal > r->current ? goal - r->current : r->current - goal;
        if (diff > largest) largest = diff;
        /* On routine polls, move idle capacity quickly but reclaim at most
         * 64 MiB of resident lines from each donor per step. Do not force a
         * dirty destage just to lend RAM. Pressure and explicit limits bypass
         * this throttle. A common divisor keeps transfers balanced. */
        if (goal < r->current && goal < r->live) {
            reclaiming = 1;
            ic_u32 available = r->current - ic_pool_min(r->current, r->dirty);
            ic_u32 unused = r->current - ic_pool_min(r->current, r->live);
            ic_u32 step = ic_pool_min(available, unused + quantum);
            if (!step) {
                divisor = 0u;
            } else if (divisor != 0u) {
                ic_u32 needed = (diff - 1u) / step + 1u;
                if (needed > divisor) divisor = needed;
            }
        }
    }
    if (used > pool.target_blocks) return;
    for (ic_u32 i = 0; i < n; ++i) {
        IC_POOL_ROW *r = &rows[i];
        if (!divisor) {
            r->next.target_blocks = r->current;
        } else if (largest <= pool.target_blocks / 64u && (used + n >= assigned || !reclaiming)) {
            /* Freeze small transfers, but finish filling a recovery deficit. */
            if (used + n >= assigned) r->next.target_blocks = r->current;
        } else {
            r->next.target_blocks = (ic_u32)(((ic_u64)r->current * (divisor - 1u) +
                                               r->next.target_blocks) / divisor);
        }
    }
}
#endif
