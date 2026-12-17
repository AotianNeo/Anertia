/* Exercise production command admission and rollback with pthread-backed
 * notification events. The worker is deliberately held until the desired
 * interleaving has occurred. No sleep or timing-dependent assertions. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define CHECK(x) assert((x) == 0)
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY (-1)
#define STATUS_DELETE_PENDING (-2)
#define IC_CMD_GET_IO_STATS 1
#define IC_CMD_PAUSE_VOLUME 2
#define IC_CMD_SET_POLICY 3

typedef int NTSTATUS;
typedef int KIRQL;
typedef struct _LIST_ENTRY {
    struct _LIST_ENTRY *Flink, *Blink;
} LIST_ENTRY, *PLIST_ENTRY;
#define CONTAINING_RECORD(p, type, field) ((type *)((char *)(p) - offsetof(type, field)))
#define IsListEmpty(head) ((head)->Flink == (head))
#define KeAcquireSpinLock(m, i) do { *(i) = 0; CHECK(pthread_mutex_lock(m)); } while (0)
#define KeReleaseSpinLock(m, i) do { (void)(i); CHECK(pthread_mutex_unlock(m)); } while (0)
#define InterlockedExchange(addr, value) ((void)(*(addr) = (value)))
#define KeSetEvent(event, boost, wait) signal_event(event)
static void InsertTailList(PLIST_ENTRY head, PLIST_ENTRY e) {
    e->Flink = head;
    e->Blink = head->Blink;
    head->Blink->Flink = e;
    head->Blink = e;
}
static PLIST_ENTRY RemoveHeadList(PLIST_ENTRY head) {
    PLIST_ENTRY e = head->Flink;
    head->Flink = e->Flink;
    head->Flink->Blink = head;
    return e;
}

typedef unsigned KEVENT;
static pthread_mutex_t event_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static void signal_event(KEVENT *e) {
    CHECK(pthread_mutex_lock(&event_lock));
    ++*e;
    CHECK(pthread_cond_broadcast(&changed));
    CHECK(pthread_mutex_unlock(&event_lock));
}
static void await_event(KEVENT *e) {
    CHECK(pthread_mutex_lock(&event_lock));
    while (!*e) CHECK(pthread_cond_wait(&changed, &event_lock));
    CHECK(pthread_mutex_unlock(&event_lock));
}

typedef struct {
    LIST_ENTRY ListEntry;
    int Type;
    uint64_t OrderedBefore;
    KEVENT DoneEvent;
    NTSTATUS Status;
} IC_WORKER_CMD;

typedef struct {
    pthread_mutex_t QueueLock;
    int ActivationPublished, CachingActive, StopWorker, Removing, StoppingCache;
    int Paused, PausedQueueOnly;
    uint64_t OrderedIssued;
    void *WorkerThreadObj;
    LIST_ENTRY CmdQueue;
    KEVENT WorkEvent, ActivationReady;
} IC_VOLUME_EXT;
#include "../../driver/activation.h"

static IC_VOLUME_EXT ext = { .QueueLock = PTHREAD_MUTEX_INITIALIZER };
static KEVENT attempted;
static void reset(void) {
    ext.WorkerThreadObj = &ext;
    ext.ActivationPublished = ext.CachingActive = 0;
    ext.StopWorker = ext.Removing = ext.StoppingCache = 0;
    ext.Paused = ext.PausedQueueOnly = 0;
    ext.OrderedIssued = 7;
    ext.CmdQueue.Blink = ext.CmdQueue.Flink = &ext.CmdQueue;
    ext.WorkEvent = ext.ActivationReady = attempted = 0;
}

/* Mirror IcSubmitWorkerCommandSync's stack ownership contract. */
static void *submit(void *result) {
    IC_WORKER_CMD cmd = { .Type = IC_CMD_GET_IO_STATS };
    CHECK(pthread_mutex_lock(&ext.QueueLock));
    NTSTATUS st = IcQueueCommandLocked(&ext, &cmd);
    CHECK(pthread_mutex_unlock(&ext.QueueLock));
    signal_event(&attempted);
    if (st == STATUS_SUCCESS) {
        await_event(&cmd.DoneEvent);
        assert(cmd.DoneEvent == 1 && cmd.OrderedBefore == 7);
        st = cmd.Status;
    }
    *(NTSTATUS *)result = st;
    return NULL;
}

static void unpublished(void) {
    reset();
    pthread_t requester;
    NTSTATUS result = STATUS_SUCCESS;
    CHECK(pthread_create(&requester, NULL, submit, &result));
    await_event(&attempted);
    CHECK(pthread_mutex_lock(&ext.QueueLock));
    assert(IsListEmpty(&ext.CmdQueue) && !ext.WorkEvent);
    ext.Removing = 1;
    IcSignalWorkerStopLocked(&ext);
    CHECK(pthread_mutex_unlock(&ext.QueueLock));
    assert(!ext.ActivationPublished && ext.ActivationReady);
    IcFailAbortedCommands(&ext);
    CHECK(pthread_join(requester, NULL));
    assert(result == STATUS_DEVICE_NOT_READY);
}

static void defensive_abort(void) {
    reset();
    IC_WORKER_CMD existing[3] = {0};
    /* Simulate a partial initialization that left legacy waiters queued. */
    for (unsigned i = 0; i < 3; ++i) InsertTailList(&ext.CmdQueue, &existing[i].ListEntry);
    IcFailAbortedCommands(&ext);
    IcFailAbortedCommands(&ext);
    assert(IsListEmpty(&ext.CmdQueue));
    for (unsigned i = 0; i < 3; ++i)
        assert(existing[i].DoneEvent == 1 && existing[i].Status == STATUS_DEVICE_NOT_READY);
}

static void published_stop(void) {
    reset();
    ext.ActivationPublished = ext.CachingActive = ext.Paused = 1;
    pthread_t requester;
    NTSTATUS result = STATUS_DEVICE_NOT_READY;
    CHECK(pthread_create(&requester, NULL, submit, &result));
    await_event(&attempted);
    CHECK(pthread_mutex_lock(&ext.QueueLock));
    assert(ext.PausedQueueOnly && ext.WorkEvent && !IsListEmpty(&ext.CmdQueue));
    IC_WORKER_CMD policy = { .Type = IC_CMD_SET_POLICY };
    IC_WORKER_CMD pause = { .Type = IC_CMD_PAUSE_VOLUME };
    ext.Removing = 1;
    assert(IcQueueCommandLocked(&ext, &policy) == STATUS_DELETE_PENDING);
    ext.StoppingCache = 1;
    assert(IcQueueCommandLocked(&ext, &pause) == STATUS_SUCCESS);
    ext.CachingActive = 0;
    assert(IcQueueCommandLocked(&ext, &policy) == STATUS_DEVICE_NOT_READY);
    IcSignalWorkerStopLocked(&ext);
    assert(ext.ActivationPublished && ext.ActivationReady && ext.StopWorker);
    assert(IcQueueCommandLocked(&ext, &pause) == STATUS_DEVICE_NOT_READY);
    PLIST_ENTRY head = RemoveHeadList(&ext.CmdQueue);
    IC_WORKER_CMD *first = CONTAINING_RECORD(head, IC_WORKER_CMD, ListEntry);
    assert(first->Type == IC_CMD_GET_IO_STATS && first->OrderedBefore == pause.OrderedBefore);
    assert(RemoveHeadList(&ext.CmdQueue) == &pause.ListEntry && IsListEmpty(&ext.CmdQueue));
    CHECK(pthread_mutex_unlock(&ext.QueueLock));
    first->Status = STATUS_SUCCESS;
    signal_event(&first->DoneEvent);
    CHECK(pthread_join(requester, NULL));
    assert(result == STATUS_SUCCESS);
}

int main(void) {
    alarm(15);
    unpublished();
    defensive_abort();
    published_stop();
    alarm(0);
    puts("Activation tests passed (pre-publish rejection, aborted waiters, stop fence)");
    return 0;
}
