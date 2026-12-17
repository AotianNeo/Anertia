#include "../ram_pool.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define MB(x) ((x) * IC_POOL_BLOCKS_PER_MB)
static const IC_RAM_BUDGET pool = { MB(1024u), MB(768u), MB(128u) };

static ic_u32 check(IC_POOL_ROW *r, ic_u32 n, IC_RAM_BUDGET budget) {
    ic_u64 sum = 0;
    for (ic_u32 i = 0; i < n; ++i) {
        const IC_RAM_BUDGET *b = &r[i].next;
        assert(b->min_blocks && b->min_blocks <= b->target_blocks);
        assert(b->target_blocks <= b->max_blocks && b->max_blocks <= budget.max_blocks);
        assert(!r[i].limit || b->max_blocks <= r[i].limit);
        assert(!r[i].paused || b->target_blocks == 1u);
        r[i].current = b->target_blocks;
        sum += b->target_blocks;
    }
    assert(sum <= budget.target_blocks);
    return (ic_u32)sum;
}

static void borrowing(void) {
    IC_POOL_ROW r[3] = {0};
    IC_POOL_HISTORY h[3] = {0};
    IC_STATS stats[3] = {0};
    ic_pool_plan(r, 3u, pool, 0, 0);
    assert(check(r, 3u, pool) == pool.target_blocks);
    assert(r[0].current == MB(256u));
    for (ic_u32 tick = 0; tick < 20u; ++tick) {
        ic_u32 hot = tick < 8u ? 0u : 1u;
        stats[hot].read_misses += 3000u;
        stats[hot].read_hits += 1000u;
        for (ic_u32 i = 0; i < 3u; ++i) {
            stats[i].target_blocks = r[i].current;
            /* A previously hot partition retains its old lines until reclaimed. */
            stats[i].live_blocks = i == hot ? r[i].current : ic_pool_min(r[i].current, r[i].live);
            r[i].live = stats[i].live_blocks;
            r[i].heat = ic_pool_sample(&h[i], &stats[i], r[i].paused);
        }
        ic_pool_plan(r, 3u, pool, 0, 1);
        check(r, 3u, pool);
        if (tick == 0) assert(r[0].current > MB(256u) && r[0].current < MB(500u));
        if (tick == 7u || tick == 19u) {
            assert(r[hot].current > MB(640u));
            printf("tick %u  C/D/E MiB %u/%u/%u\n", tick + 1u,
                r[0].current / MB(1u), r[1].current / MB(1u), r[2].current / MB(1u));
        }
    }
    r[1].limit = MB(96u);
    ic_pool_plan(r, 3u, pool, 0, 0);
    assert(check(r, 3u, pool) == pool.target_blocks);
    assert(r[1].current == MB(96u));
    r[0].paused = 1u;
    ic_pool_plan(r, 3u, pool, 0, 0);
    assert(check(r, 3u, pool) == pool.target_blocks);
    assert(r[2].current >= MB(671u));
    ic_pool_plan(r, 3u, pool, 1, 1);
    assert(check(r, 3u, pool) <= pool.min_blocks + 1u);
    ic_pool_plan(r, 3u, pool, 0, 1);
    ic_u32 total = check(r, 3u, pool);
    assert(total > pool.min_blocks && total < pool.target_blocks);
    r[0].paused = r[1].paused = r[2].paused = 1u;
    ic_pool_plan(r, 3u, pool, 0, 0);
    assert(check(r, 3u, pool) == 3u);
}

static void signals(void) {
    IC_STATS s = {0};
    IC_POOL_HISTORY h = {0};
    s.live_blocks = s.target_blocks = 1024u;
    s.read_misses = 1024u;
    ic_u32 missHot = ic_pool_sample(&h, &s, 0);
    s.read_hits = 1024u;
    memset(&h, 0, sizeof(h));
    assert(ic_pool_sample(&h, &s, 0) < missHot);
    memset(&h, 0, sizeof(h));
    s.live_blocks = 0u;
    assert(ic_pool_sample(&h, &s, 0) == 0u);
    s.read_misses = ~(ic_u64)0;
    s.live_blocks = s.target_blocks;
    assert(ic_pool_sample(&h, &s, 0) > 0u);
    assert(ic_pool_sample(&h, &s, 1) == 0u);
    s.read_misses = 1u;
    assert(ic_pool_sample(&h, &s, 0) < 10u);

    IC_POOL_ROW r[2] = {0};
    r[0].current = MB(384u) - 1u;
    r[1].current = MB(384u) + 1u;
    ic_pool_plan(r, 2u, pool, 0, 1);
    assert(check(r, 2u, pool) == pool.target_blocks);
    assert(r[0].current == MB(384u) - 1u);
}

static void reclaim(void) {
    IC_POOL_ROW r[2] = {0};
    r[0].current = r[0].live = MB(680u);
    r[1].current = MB(88u);
    r[1].heat = 20000u;
    ic_pool_plan(r, 2u, pool, 0, 1);
    check(r, 2u, pool);
    assert(r[0].current >= MB(616u) && r[0].current < MB(680u));
    r[0].dirty = r[0].live = r[0].current;
    ic_pool_plan(r, 2u, pool, 0, 1);
    check(r, 2u, pool);
    assert(r[0].current == r[0].dirty);
    ic_pool_plan(r, 2u, pool, 1, 1);
    assert(check(r, 2u, pool) == pool.min_blocks);
}

static void profiles(void) {
    IC_RAM_BUDGET b = ic_pool_profile(pool, 64u, 0u);
    assert(b.max_blocks == MB(64u) && b.target_blocks == MB(64u));
    assert(b.min_blocks == MB(16u));
    IC_POOL_ROW r[IC_MAX_VOLUMES] = {0};
    ic_pool_plan(r, IC_MAX_VOLUMES, b, 0, 0);
    assert(check(r, IC_MAX_VOLUMES, b) == MB(64u));
    b = ic_pool_profile(pool, 32u, 40u);
    assert(b.min_blocks == MB(32u));
    b = ic_pool_profile(pool, IC_POOL_MAX_MB, 128u);
    assert(b.max_blocks == MB(IC_POOL_MAX_MB) && b.min_blocks == MB(128u));
    b = ic_pool_profile(pool, ~0u, IC_POOL_MAX_MB + 1u);
    assert(b.max_blocks == MB(IC_POOL_MAX_MB) && b.min_blocks == b.max_blocks);
    b = ic_pool_profile(pool, 32u, ~0u);
    assert(b.min_blocks == MB(32u) && b.target_blocks == b.min_blocks);
    b = ic_pool_profile(pool, 0u, 0u);
    assert(b.max_blocks == pool.max_blocks && b.target_blocks == pool.target_blocks);
}

static ic_u32 rnd(void) {
    static ic_u32 seed = 1771u;
    seed = seed * 1664525u + 1013904223u;
    return seed;
}

static void adversarial_limits(void) {
    IC_POOL_ROW rows[IC_MAX_VOLUMES] = {0};
    for (ic_u32 i = 0; i < 20000u; ++i) {
        ic_u32 n = 1u + rnd() % IC_MAX_VOLUMES;
        ic_u32 target = (i % 5u == 0u) ? MB(1u) : 64u + (rnd() % 0x00ffff00u);
        IC_RAM_BUDGET b = {target, target, 1u + rnd() % target};
        for (ic_u32 j = 0; j < n; ++j) {
            rows[j].limit = rnd() % 3u ? 0u : 1u + rnd() % target;
            rows[j].floor = rnd() % 3u ? 0u : rnd() % 0x00ffffffu;
            rows[j].paused = rnd() % 7u == 0u;
            rows[j].heat = rnd();
        }
        ic_pool_plan(rows, n, b, i % 11u == 0u, i % 2u == 0u);
        check(rows, n, b);
    }
}

int main(void) {
    borrowing();
    signals();
    reclaim();
    profiles();
    adversarial_limits();
    puts("RAM pool scheduling tests passed");
    return 0;
}
