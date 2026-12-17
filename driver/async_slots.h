#ifndef ANERTIA_ASYNC_SLOTS_H
#define ANERTIA_ASYNC_SLOTS_H

#define IC_MAX_READAHEAD_SLOTS       2u
#define IC_MAX_INFLIGHT_ASYNC_WRITES 64u
#define IC_MAX_INFLIGHT_ASYNC_READS  64u

/* Slots are embedded in the device extension. The IRP's remove lock pins
 * the slot until its completion routine has finished using the extension. */
typedef struct _IC_ASYNC_IO_SLOT {
    ULONGLONG Offset;
    ULONGLONG End;
    struct _IC_VOLUME_EXT *Ext;
    LONG      Index;
    BOOLEAN   Active;
    BOOLEAN   IsWrite;
} IC_ASYNC_IO_SLOT;

struct _IC_POPULATE_ITEM;

typedef struct _IC_READAHEAD_SLOT {
    BOOLEAN                   Active;
    ULONGLONG                 Offset;
    ULONG                     Length;
    struct _IC_POPULATE_ITEM *ReadyItem; /* Completed RA staged until consumed by foreground read */
    KEVENT                    DoneEvent; /* NotificationEvent, initially signaled TRUE */
} IC_READAHEAD_SLOT;

#endif
