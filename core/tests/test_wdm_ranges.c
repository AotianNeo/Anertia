/* sh core/tests/test_wdm_ranges.sh
 *
 * Exercise the actual driver interval tracking and wait loops. The small
 * pthread adapter models QueueLock, notification events and auto-reset events.
 * No sleeps are used for ordering. A watchdog turns deadlocks into failures.
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "../cache_core.h"

typedef uint64_t ULONGLONG;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uint8_t BOOLEAN;
typedef int KIRQL;
typedef struct {
    int signaled, auto_reset;
    unsigned waits;
} KEVENT;
#define TRUE 1
#define FALSE 0
#define MAXULONG UINT32_MAX
#define NT_ASSERT assert
#define CHECK(call) assert((call) == 0)
#define KeAcquireSpinLock(lock, irql) do { *(irql) = 0; CHECK(pthread_mutex_lock(lock)); } while (0)
#define KeReleaseSpinLock(lock, irql) do { (void)(irql); CHECK(pthread_mutex_unlock(lock)); } while (0)
#define InterlockedIncrement(p) ((void)atomic_fetch_add((p), 1))
#define InterlockedDecrement(p) ((void)atomic_fetch_sub((p), 1))
/* The range implementation uses InterlockedCompareExchange only for loads. */
#define InterlockedCompareExchange(p, a, b) ((void)sizeof(char[(a)==0 && (b)==0 ? 1 : -1]), atomic_load(p))

static pthread_mutex_t events = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change = PTHREAD_COND_INITIALIZER;

static void set_event(KEVENT *e, int value) {
    CHECK(pthread_mutex_lock(&events));
    e->signaled = value;
    if (value) CHECK(pthread_cond_broadcast(&change));
    CHECK(pthread_mutex_unlock(&events));
}
static void wait_event(KEVENT *e) {
    CHECK(pthread_mutex_lock(&events));
    ++e->waits;
    CHECK(pthread_cond_broadcast(&change));
    while (!e->signaled) CHECK(pthread_cond_wait(&change, &events));
    if (e->auto_reset) e->signaled = 0;
    CHECK(pthread_mutex_unlock(&events));
}
static void await_registration(KEVENT *e, unsigned count) {
    CHECK(pthread_mutex_lock(&events));
    while (e->waits < count) CHECK(pthread_cond_wait(&change, &events));
    CHECK(pthread_mutex_unlock(&events));
}
#define KeClearEvent(e) set_event(e, 0)
#define KeSetEvent(e, boost, wait) set_event(e, 1)
#define KeWaitForSingleObject(e, reason, mode, alert, timeout) wait_event(e)

#include "../../driver/async_slots.h"
typedef struct _IC_VOLUME_EXT {
    pthread_mutex_t QueueLock;
    ULONGLONG VolumeBytes;
    LONG CachingActive, Paused, StopWorker, Removing;
    _Atomic LONG InflightAsyncWrites, InflightAsyncReads;
    IC_ASYNC_IO_SLOT AsyncWriteSlots[IC_MAX_INFLIGHT_ASYNC_WRITES];
    IC_ASYNC_IO_SLOT AsyncReadSlots[IC_MAX_INFLIGHT_ASYNC_READS];
    IC_READAHEAD_SLOT RaSlots[IC_MAX_READAHEAD_SLOTS];
    KEVENT RangeProgressEvent, AsyncIoDrainEvent;
    BOOLEAN RangeWaiter;
    IC_IO_STATS IoStats;
} IC_VOLUME_EXT;
#include "../../driver/async_ranges.h"

static IC_VOLUME_EXT v = {
    .QueueLock = PTHREAD_MUTEX_INITIALIZER,
    .VolumeBytes = UINT64_C(1) << 43,
    .CachingActive = 1,
    .RangeProgressEvent = { .auto_reset = 1 },
    .AsyncIoDrainEvent = { .signaled = 1 }
};
#define PAGE 4096u

static void admission(void) {
    const ULONGLONG off = v.VolumeBytes - 2 * PAGE;
    assert(IcTryAcquireAsyncSlot(&v, 0, 0, FALSE) < 0);
    assert(IcTryAcquireAsyncSlot(&v, UINT64_MAX - 1, 4, TRUE) < 0);
    assert(IcTryAcquireAsyncSlot(&v, off, 2 * PAGE + 1, FALSE) < 0);
    LONG w = IcTryAcquireAsyncSlot(&v, off, PAGE, TRUE);
    assert(w >= 0 && v.AsyncWriteSlots[w].End == off + PAGE);
    assert(IcTryAcquireAsyncSlot(&v, off - 1, 2, TRUE) < 0);
    assert(IcTryAcquireAsyncSlot(&v, off + PAGE - 1, 2, FALSE) < 0);
    LONG r1 = IcTryAcquireAsyncSlot(&v, off + PAGE, PAGE, FALSE);
    LONG r2 = IcTryAcquireAsyncSlot(&v, off + PAGE, PAGE, FALSE);
    assert(r1 >= 0 && r2 >= 0 && r1 != r2);
    assert(IcTryAcquireAsyncSlot(&v, off + PAGE, PAGE, TRUE) < 0);
    IcReleaseAsyncSlot(&v, FALSE, r1);
    IcReleaseAsyncSlot(&v, FALSE, r2);
    IcReleaseAsyncSlot(&v, TRUE, w);
    LONG *gates[] = { &v.Removing, &v.StopWorker, &v.Paused, &v.CachingActive };
    for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]); ++i) {
        *gates[i] ^= 1;
        assert(IcTryAcquireAsyncSlot(&v, 0, PAGE, FALSE) < 0);
        assert(IcTryAcquireAsyncSlot(&v, 0, PAGE, TRUE) < 0);
        *gates[i] ^= 1;
    }
}

static void capacity(BOOLEAN write, ULONG count) {
    for (ULONG i = 0; i < count; ++i)
        assert(IcTryAcquireAsyncSlot(&v, i * PAGE, PAGE, write) == (LONG)i);
    assert(IcTryAcquireAsyncSlot(&v, count * PAGE, PAGE, write) < 0);
    assert(!v.AsyncIoDrainEvent.signaled);
    IcReleaseAsyncSlot(&v, write, 0);
    assert(IcTryAcquireAsyncSlot(&v, count * PAGE, PAGE, write) == 0);
    for (ULONG i = 0; i < count; ++i) IcReleaseAsyncSlot(&v, write, (LONG)i);
    assert(v.AsyncIoDrainEvent.signaled && !v.InflightAsyncReads && !v.InflightAsyncWrites);
}

enum operation { READ, WRITE, CACHE_FILL, FLUSH };
static void *worker(void *context) {
    enum operation op = *(enum operation *)context;
    if (op == FLUSH) IcDrainAsyncIo(&v);
    else if (op == CACHE_FILL) IcWaitForCacheRead(&v, 0, PAGE);
    else IcWaitForRange(&v, 0, PAGE, op == WRITE);
    return NULL;
}

static void blocking(enum operation op) {
    pthread_t t;
    KEVENT *event = op == FLUSH ? &v.AsyncIoDrainEvent : &v.RangeProgressEvent;
    unsigned first = event->waits + 1;
    LONG unrelated = IcTryAcquireAsyncSlot(&v, IC_BLOCK_SIZE * 2, PAGE, TRUE);
    LONG other = IcTryAcquireAsyncSlot(&v, IC_BLOCK_SIZE * 3, PAGE, FALSE);
    BOOLEAN write = op != WRITE;
    LONG conflict = IcTryAcquireAsyncSlot(&v, op == CACHE_FILL ? PAGE : 0u, PAGE, write);
    assert(unrelated >= 0 && other >= 0 && conflict >= 0);
    if (op == CACHE_FILL) IcWaitForRange(&v, 0, PAGE, FALSE); /* disjoint exact read */
    if (op == WRITE) {
        /* A write must wait for both the ordinary read and speculative read. */
        v.RaSlots[1].Active = TRUE;
        v.RaSlots[1].Length = PAGE;
        InterlockedIncrement(&v.InflightAsyncReads);
    }
    CHECK(pthread_create(&t, NULL, worker, &op));
    await_registration(event, first);
    IcReleaseAsyncSlot(&v, FALSE, other);
    if (op != FLUSH) await_registration(event, first + 1);
    IcReleaseAsyncSlot(&v, write, conflict);
    if (op == WRITE) {
        await_registration(event, first + 2);
        CHECK(pthread_mutex_lock(&v.QueueLock));
        v.RaSlots[1].Active = FALSE;
        InterlockedDecrement(&v.InflightAsyncReads);
        IcSignalAsyncCompletionLocked(&v);
        CHECK(pthread_mutex_unlock(&v.QueueLock));
    }
    if (op == FLUSH) {
        assert(!v.AsyncIoDrainEvent.signaled);
        IcReleaseAsyncSlot(&v, TRUE, unrelated);
    }
    CHECK(pthread_join(t, NULL));
    if (op != FLUSH) {
        /* This join must succeed with another write still in flight. */
        assert(v.InflightAsyncWrites == 1 && !v.AsyncIoDrainEvent.signaled);
        IcReleaseAsyncSlot(&v, TRUE, unrelated);
    }
    assert(v.AsyncIoDrainEvent.signaled && !v.RangeWaiter);
}

int main(void) {
    alarm(15);
    admission();
    capacity(FALSE, IC_MAX_INFLIGHT_ASYNC_READS);
    capacity(TRUE, IC_MAX_INFLIGHT_ASYNC_WRITES);
    blocking(READ);
    blocking(WRITE);
    blocking(CACHE_FILL);
    blocking(FLUSH);
    alarm(0);
    puts("WDM range tests passed (admission, capacity, RAW/WAR/WAW, read-ahead, cache fill, flush)");
    return 0;
}
