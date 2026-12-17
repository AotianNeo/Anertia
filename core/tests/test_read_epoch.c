/* Host model of the dispatch/worker synchronization protocol. No disk I/O. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include "../cache_core.h"
#include "../read_epoch.h"

enum { THREADS = 8, ROUNDS = 256, OFFSET = IC_BLOCK_SIZE - 4096, LENGTH = 8192 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static IC_READ_EPOCH epoch;
static IC_CACHE *cache;
static unsigned generation;

static IC_RESULT read_zero(void *ctx, ic_u64 off, void *buf, ic_u32 size) {
    (void)ctx; (void)off;
    memset(buf, 0, size);
    return IC_OK;
}

static IC_RESULT write_ok(void *ctx, ic_u64 off, const void *buf, ic_u32 size) {
    (void)ctx; (void)off; (void)buf; (void)size;
    return IC_OK;
}

static void *reader(void *ctx) {
    (void)ctx;
    ic_u8 bytes[LENGTH];
    for (unsigned round = 1; round <= ROUNDS; ++round) {
        pthread_mutex_lock(&lock);
        while (generation < round) pthread_cond_wait(&changed, &lock);
        assert(ic_epoch_try_enter(&epoch, LENGTH));
        pthread_cond_broadcast(&changed);
        /* Keep all readers admitted through the writer's close. */
        while (epoch.open) pthread_cond_wait(&changed, &lock);
        pthread_mutex_unlock(&lock);

        assert(ic_cache_is_full_hit(cache, OFFSET, LENGTH));
        assert(!ic_cache_range_is_clean_disk(cache, OFFSET, LENGTH));
        assert(ic_cache_range_is_clean_disk(cache, 4 * IC_BLOCK_SIZE, 256 * 1024));
        ic_cache_copy_probed_hit(cache, OFFSET, bytes, LENGTH);
        for (unsigned i = 0; i < LENGTH; ++i) assert(bytes[i] == (ic_u8)round);

        pthread_mutex_lock(&lock);
        if (ic_epoch_leave(&epoch, OFFSET, LENGTH, 0)) pthread_cond_broadcast(&changed);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

static void test_capacity(void) {
    IC_READ_EPOCH e = {0};
    assert(!ic_epoch_try_enter(&e, 512));
    e.open = 1;
    assert(!ic_epoch_try_enter(&e, 0));
    assert(!ic_epoch_try_enter(&e, IC_INLINE_READ_LIMIT + 1u));
    for (unsigned i = 0; i < IC_READ_NOTE_CAPACITY; ++i) assert(ic_epoch_try_enter(&e, 4096));
    assert(!ic_epoch_try_enter(&e, 4096));
    assert(!ic_epoch_leave(&e, 0, 0, 0)); /* Miss, queued to worker. */
    assert(ic_epoch_try_enter(&e, 256 * 1024));
    assert(!ic_epoch_leave(&e, 0, 256 * 1024, 1));
    assert(!ic_epoch_try_enter(&e, 4096));
    assert(ic_epoch_close(&e));
    while (e.readers) {
        int wake = ic_epoch_leave(&e, 0, 4096, 0);
        assert(wake == (e.readers == 0));
    }
    assert(e.used == IC_READ_NOTE_CAPACITY && e.notes[0].bypass == 1);
    assert(!ic_epoch_close(&e));
}

int main(void) {
    test_capacity();
    IC_CONFIG cfg = {0};
    cfg.max_blocks = 64;
    cfg.volume_bytes = 64 * IC_BLOCK_SIZE;
    cfg.defer_write_ms = 30000;
    IC_DISK_OPS ops = {0};
    ops.read_bytes = read_zero;
    ops.write_bytes = write_ok;
    cache = ic_cache_create(&cfg, &ops);
    assert(cache);
    assert(!ic_cache_is_full_hit(cache, OFFSET, LENGTH));
    pthread_t threads[THREADS];
    for (unsigned i = 0; i < THREADS; ++i) assert(!pthread_create(&threads[i], NULL, reader, NULL));
    for (unsigned round = 1; round <= ROUNDS; ++round) {
        ic_u8 pattern[LENGTH];
        memset(pattern, (int)round, sizeof(pattern));
        assert(ic_cache_write(cache, OFFSET, pattern, LENGTH, 0) == IC_OK);
        assert(!ic_cache_is_full_hit(cache, OFFSET - 512u, LENGTH + 512u));
        pthread_mutex_lock(&lock);
        epoch.open = 1;
        generation = round;
        pthread_cond_broadcast(&changed);
        while (epoch.readers != THREADS) pthread_cond_wait(&changed, &lock);
        assert(ic_epoch_close(&epoch) && !ic_epoch_try_enter(&epoch, 512));
        pthread_cond_broadcast(&changed);
        while (epoch.readers) pthread_cond_wait(&changed, &lock);
        pthread_mutex_unlock(&lock);
        assert(epoch.used == THREADS);
        for (unsigned i = 0; i < epoch.used; ++i)
            ic_cache_note_probed_hit(cache, epoch.notes[i].offset, epoch.notes[i].length);
        epoch.used = 0;
    }
    for (unsigned i = 0; i < THREADS; ++i) assert(!pthread_join(threads[i], NULL));
    IC_STATS stats;
    ic_cache_get_stats(cache, &stats);
    assert(stats.read_hits == 2 * THREADS * ROUNDS);
    ic_cache_destroy(cache);
    printf("Read epoch: %d readers x %d generations, exact data and accounting OK\n", THREADS, ROUNDS);
    return 0;
}
