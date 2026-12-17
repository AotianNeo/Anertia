#ifndef ANERTIA_READ_EPOCH_H
#define ANERTIA_READ_EPOCH_H
#include "../shared/anertia_ioctl.h"

/* The caller serializes these short state transitions with QueueLock.
 * An entire epoch sees the same block tables. Only the worker mutates
 * the cache. Reserve space for every admitted reader, even a slow miss. */
#define IC_READ_NOTE_CAPACITY 128u
#define IC_INLINE_READ_LIMIT (16u * 1024u * 1024u)
typedef struct _IC_READ_NOTE {
    ic_u64 offset;
    ic_u32 length;
    ic_u32 bypass;
} IC_READ_NOTE;

typedef struct _IC_READ_EPOCH {
    ic_u32 open;
    ic_u32 readers;
    ic_u32 used;
    IC_READ_NOTE notes[IC_READ_NOTE_CAPACITY];
} IC_READ_EPOCH;

static __inline int ic_epoch_try_enter(IC_READ_EPOCH *e, ic_u32 length) {
    if (!e->open || !length || length > IC_INLINE_READ_LIMIT ||
        e->used + e->readers >= IC_READ_NOTE_CAPACITY) return 0;
    ++e->readers;
    return 1;
}

static __inline int ic_epoch_close(IC_READ_EPOCH *e) {
    e->open = 0;
    return e->readers != 0;
}

/* Returns true when the worker that closed admission can proceed. */
static __inline int ic_epoch_leave(IC_READ_EPOCH *e, ic_u64 offset, ic_u32 length, int bypass) {
    if (length != 0u) {
        IC_READ_NOTE *note = &e->notes[e->used++];
        note->offset = offset;
        note->length = length;
        note->bypass = bypass ? 1u : 0u;
    }
    --e->readers;
    return (!e->open && e->readers == 0u);
}
#endif
