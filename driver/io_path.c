#include "anertia_drv.h"

/* ==================== Lower-Driver Synchronous I/O Helpers (PASSIVE_LEVEL) ==================== */

typedef struct _IC_LOWER_IO_CTX {
    KEVENT Event;
} IC_LOWER_IO_CTX;

static NTSTATUS IcLowerIoCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_LOWER_IO_CTX *ctx = (IC_LOWER_IO_CTX *)Context;
    if (Irp->UserIosb != NULL) {
        *Irp->UserIosb = Irp->IoStatus;
    }
    KeSetEvent(&ctx->Event, IO_DISK_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static IC_RESULT IcLowerDoTransfer(IC_VOLUME_EXT *Ext, UCHAR MajorFunction, ic_u64 byte_offset, void *buf, ic_u32 len) {
    if (!Ext || !Ext->LowerDeviceObject) return IC_ERR_IO;
    if (len == 0) return IC_OK;

    /* Allocate MDL describing our NonPagedPoolNx kernel buffer cleanly */
    PMDL mdl = IoAllocateMdl(buf, len, FALSE, FALSE, NULL);
    if (mdl == NULL) return IC_ERR_NO_MEMORY;
    MmBuildMdlForNonPagedPool(mdl);

    PIRP irp = IoAllocateIrp(Ext->LowerDeviceObject->StackSize, FALSE);
    if (irp == NULL) {
        IoFreeMdl(mdl);
        return IC_ERR_NO_MEMORY;
    }

    IC_LOWER_IO_CTX ctx;
    KeInitializeEvent(&ctx.Event, NotificationEvent, FALSE);
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));

    irp->MdlAddress = mdl;
    irp->UserIosb = &iosb;
    irp->Flags = IRP_NOCACHE;
    irp->Tail.Overlay.Thread = PsGetCurrentThread();

    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = MajorFunction;
    if (MajorFunction == IRP_MJ_READ) {
        sp->Parameters.Read.Length = len;
        sp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)byte_offset;
    } else {
        sp->Parameters.Write.Length = len;
        sp->Parameters.Write.ByteOffset.QuadPart = (LONGLONG)byte_offset;
    }

    IoSetCompletionRoutine(irp, IcLowerIoCompletion, &ctx, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(Ext->LowerDeviceObject, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ctx.Event, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }

    IoFreeMdl(mdl);
    IoFreeIrp(irp);
    return NT_SUCCESS(st) ? IC_OK : IC_ERR_IO;
}

IC_RESULT IcLowerDiskRead(void *ctx, ic_u64 byte_offset, void *buf, ic_u32 len) {
    return IcLowerDoTransfer((IC_VOLUME_EXT *)ctx, IRP_MJ_READ, byte_offset, buf, len);
}

IC_RESULT IcLowerDiskWrite(void *ctx, ic_u64 byte_offset, const void *buf, ic_u32 len) {
    return IcLowerDoTransfer((IC_VOLUME_EXT *)ctx, IRP_MJ_WRITE, byte_offset, (void *)buf, len);
}

IC_RESULT IcLowerDiskFlush(void *ctx) {
    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)ctx;
    if (!Ext || !Ext->LowerDeviceObject) return IC_ERR_IO;

    PIRP irp = IoAllocateIrp(Ext->LowerDeviceObject->StackSize, FALSE);
    if (irp == NULL) return IC_ERR_NO_MEMORY;

    IC_LOWER_IO_CTX ctxSync;
    KeInitializeEvent(&ctxSync.Event, NotificationEvent, FALSE);
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));
    irp->UserIosb = &iosb;
    irp->Tail.Overlay.Thread = PsGetCurrentThread();

    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = IRP_MJ_FLUSH_BUFFERS;

    IoSetCompletionRoutine(irp, IcLowerIoCompletion, &ctxSync, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(Ext->LowerDeviceObject, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ctxSync.Event, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    IoFreeIrp(irp);

    /* Strict hardware flush semantics: ONLY NT_SUCCESS(st) counts as durable! */
    if (NT_SUCCESS(st)) {
        return IC_OK;
    }
    if (st == STATUS_INVALID_DEVICE_REQUEST || st == STATUS_NOT_SUPPORTED) {
        if (!Ext->LowerFlushUnsupported) {
            Ext->LowerFlushUnsupported = TRUE;
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "Anertia: lower flush unsupported on vol %lu (0x%08X) -> forcing 0ms Write-Through\n",
                       Ext->VolumeId, st);
        }
    }
    return IC_ERR_IO;
}

int IcHasForegroundWaiters(void *ctx) {
    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)ctx;
    if (Ext == NULL) return 0;
    if (InterlockedCompareExchange(&Ext->PendingReads, 0, 0) > 0 ||
        InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) > 0) {
        return 1;
    }
    /* Cross-partition actuator preemption: yield immediately if ANY sibling partition
     * on the same physical spindle (DiskNumber) has a foreground read waiting! */
    if (Ext->SpindleSlot >= 0 &&
        InterlockedCompareExchange(&g_Ic.DiskPendingReads[Ext->SpindleSlot], 0, 0) > 0) {
        return 1;
    }
    return 0;
}

ic_u64 IcKernelNowMs(void *ctx) {
    UNREFERENCED_PARAMETER(ctx);
    return ic_now_ms();
}

static NTSTATUS IcResultToNtStatus(IC_RESULT r) {
    switch (r) {
        case IC_OK:               return STATUS_SUCCESS;
        case IC_ERR_NO_MEMORY:    return STATUS_INSUFFICIENT_RESOURCES;
        case IC_ERR_INVALID_ARG:  return STATUS_INVALID_PARAMETER;
        case IC_ERR_OUT_OF_RANGE: return STATUS_INVALID_PARAMETER;
        case IC_ERR_CORRUPT:      return STATUS_DATA_ERROR;
        case IC_ERR_FULL:         return STATUS_DISK_FULL;
        default:                  return STATUS_IO_DEVICE_ERROR;
    }
}

/* ==================== IRP Dispatch Entry (Any IRQL <= DISPATCH_LEVEL!) ==================== */

NTSTATUS IcDispatchReadWriteFlush(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    IC_DEV_COMMON *common = (IC_DEV_COMMON *)DeviceObject->DeviceExtension;
    if (common == NULL || common->IsControlDevice) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS rlStatus = IoAcquireRemoveLock(&Ext->RemoveLock, Irp);
    if (!NT_SUCCESS(rlStatus)) {
        Irp->IoStatus.Status = rlStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return rlStatus;
    }

    /* Fast zero-overhead pass-through for SSDs, NVMe, small partitions, paused or removing volumes */
    if (InterlockedCompareExchange(&Ext->CachingActive, 0, 0) == 0 ||
        InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->Removing, 0, 0) != 0) {
        return IcPassThroughIrpReleaseRemoveLock(Ext, Irp);
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->CachingActive, 0, 0) == 0 ||
        InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->Removing, 0, 0) != 0) {
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        return IcPassThroughIrpReleaseRemoveLock(Ext, Irp);
    }

    IoMarkIrpPending(Irp);
    if (sp->MajorFunction == IRP_MJ_READ) {
        InsertTailList(&Ext->ReadQueue, &Irp->Tail.Overlay.ListEntry);
        InterlockedIncrement(&Ext->PendingReads);
        if (Ext->SpindleSlot >= 0) {
            InterlockedIncrement(&g_Ic.DiskPendingReads[Ext->SpindleSlot]);
        }
    } else if (sp->MajorFunction == IRP_MJ_WRITE &&
               (Irp->Flags & (IRP_PAGING_IO | IRP_SYNCHRONOUS_PAGING_IO)) != 0) {
        /* Prioritize paging writes at head of ReadQueue to prevent Memory Manager starvation/deadlocks! */
        InsertHeadList(&Ext->ReadQueue, &Irp->Tail.Overlay.ListEntry);
    } else {
        InsertTailList(&Ext->WriteQueue, &Irp->Tail.Overlay.ListEntry);
    }
    /* Signal inside QueueLock (legal at DISPATCH_LEVEL with Wait=FALSE) so Ext cannot be torn down before signal! */
    KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

    return STATUS_PENDING;
}

/* ==================== Chained-MDL & Zero-Readback Safety Helpers ==================== */

static BOOLEAN IcIrpHasSingleContiguousMdl(PIRP Irp, ULONG Len) {
    if (Irp->MdlAddress == NULL) {
        return (Irp->AssociatedIrp.SystemBuffer != NULL) ? TRUE : FALSE;
    }
    PMDL m = Irp->MdlAddress;
    if (m->Next != NULL) {
        return FALSE;
    }
    return (MmGetMdlByteCount(m) >= Len) ? TRUE : FALSE;
}

static BOOLEAN IcCopyToIrpBufferAt(PIRP Irp, ULONG IrpOffset, const void *Src, ULONG Len, ULONG Priority) {
    if (Len == 0u) return TRUE;
    if (Irp->MdlAddress == NULL) {
        if (Irp->AssociatedIrp.SystemBuffer == NULL) return FALSE;
        RtlCopyMemory((UCHAR *)Irp->AssociatedIrp.SystemBuffer + IrpOffset, Src, Len);
        return TRUE;
    }
    const UCHAR *s = (const UCHAR *)Src;
    ULONG skip = IrpOffset;
    ULONG rem = Len;
    for (PMDL m = Irp->MdlAddress; m != NULL && rem > 0u; m = m->Next) {
        ULONG mLen = MmGetMdlByteCount(m);
        if (mLen == 0u) continue;
        if (skip >= mLen) {
            skip -= mLen;
            continue;
        }
        ULONG avail = mLen - skip;
        ULONG chunk = (rem < avail) ? rem : avail;
        PVOID dst = MmGetSystemAddressForMdlSafe(m, Priority | MdlMappingNoExecute);
        if (dst == NULL) return FALSE;
        RtlCopyMemory((UCHAR *)dst + skip, s, chunk);
        s += chunk;
        rem -= chunk;
        skip = 0u;
    }
    return (rem == 0u) ? TRUE : FALSE;
}

static BOOLEAN IcCopyToIrpBuffer(PIRP Irp, const void *Src, ULONG Len, ULONG Priority) {
    return IcCopyToIrpBufferAt(Irp, 0u, Src, Len, Priority);
}

static BOOLEAN IcCopyFromIrpBufferAt(PIRP Irp, ULONG IrpOffset, void *Dst, ULONG Len, ULONG Priority) {
    if (Len == 0u) return TRUE;
    if (Irp->MdlAddress == NULL) {
        if (Irp->AssociatedIrp.SystemBuffer == NULL) return FALSE;
        RtlCopyMemory(Dst, (const UCHAR *)Irp->AssociatedIrp.SystemBuffer + IrpOffset, Len);
        return TRUE;
    }
    UCHAR *d = (UCHAR *)Dst;
    ULONG skip = IrpOffset;
    ULONG rem = Len;
    for (PMDL m = Irp->MdlAddress; m != NULL && rem > 0u; m = m->Next) {
        ULONG mLen = MmGetMdlByteCount(m);
        if (mLen == 0u) continue;
        if (skip >= mLen) {
            skip -= mLen;
            continue;
        }
        ULONG avail = mLen - skip;
        ULONG chunk = (rem < avail) ? rem : avail;
        PVOID src = MmGetSystemAddressForMdlSafe(m, Priority | MdlMappingNoExecute);
        if (src == NULL) return FALSE;
        RtlCopyMemory(d, (const UCHAR *)src + skip, chunk);
        d += chunk;
        rem -= chunk;
        skip = 0u;
    }
    return (rem == 0u) ? TRUE : FALSE;
}

static BOOLEAN IcCopyFromIrpBuffer(PIRP Irp, void *Dst, ULONG Len, ULONG Priority) {
    return IcCopyFromIrpBufferAt(Irp, 0u, Dst, Len, Priority);
}

/* Zero-allocation synchronous pass-through of ORIGINAL IRP (emergency OOM / huge bypass fallback) */
static NTSTATUS IcForwardSyncPassThroughCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_DISK_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS IcForwardSyncPassThrough(IC_VOLUME_EXT *Ext, PIRP Irp, ULONG_PTR *OutInfo) {
    KEVENT evt;
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, IcForwardSyncPassThroughCompletion, &evt, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(Ext->LowerDeviceObject, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    *OutInfo = Irp->IoStatus.Information;
    return st;
}

/* ==================== Async NCQ (QD=32) Pass-Through & Private-Bounce Populate ==================== */

typedef struct _IC_ASYNC_IO_CTX {
    IC_VOLUME_EXT *Ext;
    LONG           WriteSlot; /* -1 for async read; 0..(IC_MAX_INFLIGHT_ASYNC_WRITES-1) for async write */
    BOOLEAN        IsWrite;
} IC_ASYNC_IO_CTX;

typedef struct _IC_POPULATE_ITEM {
    LIST_ENTRY ListEntry;
    ULONGLONG  Offset;
    ULONG      Length;
    ULONG      Capacity;
    LONG64     WriteGen;
    UCHAR      Data[1]; /* Fixed IC_POPULATE_MAX_BYTES payload */
} IC_POPULATE_ITEM;

typedef struct _IC_BOUNCE_READ_CTX {
    IC_VOLUME_EXT    *Ext;
    PIRP              OrigIrp;
    PMDL              ChildMdl;
    IC_POPULATE_ITEM *Item;     /* Private NonPagedPoolNx DMA buffer: 100% immune to MmDummyPage & TOCTOU! */
    ULONGLONG         Offset;
    ULONG             Length;
    LONG64            WriteGen;
} IC_BOUNCE_READ_CTX;

typedef struct _IC_READAHEAD_CTX {
    IC_VOLUME_EXT    *Ext;
    PMDL              ChildMdl;
    IC_POPULATE_ITEM *Item;
    ULONG             Slot;
    ULONG             Length;
    LONG64            WriteGen;
} IC_READAHEAD_CTX;

static void IcResetSeqTracker(IC_VOLUME_EXT *Ext) {
    if (!Ext) return;
    Ext->SeqNextOff = 0ULL;
    Ext->SeqLastLen = 0u;
    Ext->SeqStreak  = 0u;
    IcDiscardReadyReadAhead(Ext);
}

static IC_POPULATE_ITEM *IcAllocPopulateItem(IC_VOLUME_EXT *Ext, ULONG Len) {
    if (!Ext || Len == 0u || Len > IC_POPULATE_MAX_BYTES) {
        return NULL;
    }

    IC_POPULATE_ITEM *item = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (!IsListEmpty(&Ext->FreePopulateList)) {
        PLIST_ENTRY e = RemoveHeadList(&Ext->FreePopulateList);
        item = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
        InterlockedDecrement(&Ext->FreePopulateCount);
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

    if (item != NULL) {
        return item;
    }

    SIZE_T allocBytes = (SIZE_T)FIELD_OFFSET(IC_POPULATE_ITEM, Data) + (SIZE_T)IC_POPULATE_MAX_BYTES;
    item = (IC_POPULATE_ITEM *)ic_alloc_uninit(allocBytes, IC_DRV_POOL_TAG);
    if (item != NULL) {
        item->Capacity = IC_POPULATE_MAX_BYTES;
    }
    return item;
}

static void IcFreePopulateItem(IC_VOLUME_EXT *Ext, IC_POPULATE_ITEM *Item) {
    if (Item == NULL) return;

    BOOLEAN recycled = FALSE;
    if (Ext != NULL && Item->Capacity >= IC_POPULATE_MAX_BYTES) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
            InterlockedCompareExchange(&Ext->Removing, 0, 0) == 0 &&
            Ext->FreePopulateCount < IC_MAX_FREE_POPULATE_ITEMS) {
            InsertHeadList(&Ext->FreePopulateList, &Item->ListEntry);
            InterlockedIncrement(&Ext->FreePopulateCount);
            recycled = TRUE;
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }

    if (!recycled) {
        ic_free(Item, IC_DRV_POOL_TAG);
    }
}

void IcDiscardReadyReadAhead(IC_VOLUME_EXT *Ext) {
    if (!Ext) return;
    IC_POPULATE_ITEM *discard[IC_MAX_READAHEAD_SLOTS];
    ULONG count = 0u;

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    for (ULONG s = 0u; s < IC_MAX_READAHEAD_SLOTS; ++s) {
        if (Ext->RaSlots[s].ReadyItem != NULL) {
            discard[count++] = Ext->RaSlots[s].ReadyItem;
            Ext->RaSlots[s].ReadyItem = NULL;
        }
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

    for (ULONG i = 0u; i < count; ++i) {
        IcFreePopulateItem(Ext, discard[i]);
    }
}

void IcFreePopulatePool(IC_VOLUME_EXT *Ext) {
    if (!Ext) return;
    for (;;) {
        IC_POPULATE_ITEM *item = NULL;
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (!IsListEmpty(&Ext->FreePopulateList)) {
            PLIST_ENTRY e = RemoveHeadList(&Ext->FreePopulateList);
            item = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
            InterlockedDecrement(&Ext->FreePopulateCount);
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        if (item == NULL) break;
        ic_free(item, IC_DRV_POOL_TAG);
    }
}

static void IcDrainAsyncIo(IC_VOLUME_EXT *Ext) {
    while (InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) != 0 ||
           InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) != 0) {
        KeWaitForSingleObject(&Ext->AsyncIoDrainEvent, Executive, KernelMode, FALSE, NULL);
    }
}

static void IcApplyAndRecyclePopulateItem(IC_VOLUME_EXT *Ext, IC_POPULATE_ITEM *Item, BOOLEAN ApplyToCache) {
    if (Item == NULL) return;
    if (ApplyToCache && Ext->Cache != NULL &&
        Item->WriteGen == InterlockedCompareExchange64(&Ext->WriteGen, 0, 0)) {
        ic_cache_populate_clean(Ext->Cache, Item->Offset, Item->Data, Item->Length);
    }
    IcFreePopulateItem(Ext, Item);
}

static BOOLEAN IcDrainOnePopulateItem(IC_VOLUME_EXT *Ext, BOOLEAN ApplyToCache) {
    IC_POPULATE_ITEM *item = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (!IsListEmpty(&Ext->PopulateQueue)) {
        PLIST_ENTRY e = RemoveHeadList(&Ext->PopulateQueue);
        item = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
        InterlockedDecrement(&Ext->PopulateQueued);
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    if (item == NULL) return FALSE;

    IcApplyAndRecyclePopulateItem(Ext, item, ApplyToCache);
    return TRUE;
}

static void IcDrainPopulateQueue(IC_VOLUME_EXT *Ext, BOOLEAN ApplyToCache) {
    while (IcDrainOnePopulateItem(Ext, ApplyToCache)) {
    }
}

/* Selectively pop & apply ONLY PopulateQueue items overlapping [Off, Off + Len) so
 * unrelated queued populates NEVER stall incoming sequential foreground reads! */
static void IcApplyOverlappingPopulates(IC_VOLUME_EXT *Ext, ULONGLONG Off, ULONG Len) {
    if (!Ext || Len == 0u || InterlockedCompareExchange(&Ext->PopulateQueued, 0, 0) <= 0) {
        return;
    }

    ULONGLONG end = (Off > (~0ULL) - (ULONGLONG)Len) ? (~0ULL) : (Off + (ULONGLONG)Len);
    LIST_ENTRY matched;
    InitializeListHead(&matched);

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    for (PLIST_ENTRY e = Ext->PopulateQueue.Flink; e != &Ext->PopulateQueue; ) {
        PLIST_ENTRY next = e->Flink;
        IC_POPULATE_ITEM *item = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
        ULONGLONG itemEnd = (item->Offset > (~0ULL) - (ULONGLONG)item->Length)
                            ? (~0ULL) : (item->Offset + (ULONGLONG)item->Length);
        if (Off < itemEnd && item->Offset < end) {
            RemoveEntryList(e);
            InterlockedDecrement(&Ext->PopulateQueued);
            InsertTailList(&matched, e);
        }
        e = next;
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

    while (!IsListEmpty(&matched)) {
        PLIST_ENTRY e = RemoveHeadList(&matched);
        IC_POPULATE_ITEM *item = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
        IcApplyAndRecyclePopulateItem(Ext, item, TRUE);
    }
}

/*
 * Acquire a non-overlapping active slot for an async bypass write [Offset, Offset + Length).
 * If ANY in-flight async write overlaps this byte range (WAW reordering hazard!) or all 64 slots
 * are occupied, drains in-flight async I/Os first before claiming a slot.
 */
static LONG IcAcquireAsyncWriteSlot(IC_VOLUME_EXT *Ext, ULONGLONG Offset, ULONG Length) {
    ULONGLONG end = (Offset > (~0ULL) - (ULONGLONG)Length) ? (~0ULL) : (Offset + (ULONGLONG)Length);
    for (;;) {
        LONG freeIdx = -1;
        BOOLEAN overlap = FALSE;
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        for (ULONG i = 0u; i < IC_MAX_INFLIGHT_ASYNC_WRITES; ++i) {
            if (Ext->AsyncWriteSlots[i].Active) {
                if (Ext->AsyncWriteSlots[i].Offset < end && Offset < Ext->AsyncWriteSlots[i].End) {
                    overlap = TRUE;
                    break;
                }
            } else if (freeIdx < 0) {
                freeIdx = (LONG)i;
            }
        }
        if (!overlap && freeIdx >= 0) {
            Ext->AsyncWriteSlots[freeIdx].Offset = Offset;
            Ext->AsyncWriteSlots[freeIdx].End    = end;
            Ext->AsyncWriteSlots[freeIdx].Active = TRUE;
            InterlockedIncrement(&Ext->InflightAsyncWrites);
            KeClearEvent(&Ext->AsyncIoDrainEvent);
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
            return freeIdx;
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        IcDrainAsyncIo(Ext);
    }
}

/*
 * Pure Async NCQ Pass-Through Completion:
 * NEVER touches Irp->MdlAddress (ZERO read-back, ZERO PTE mapping, ZERO MmDummyPage / TOCTOU risk!).
 */
static NTSTATUS IcAsyncIoCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_ASYNC_IO_CTX *ctx = (IC_ASYNC_IO_CTX *)Context;
    IC_VOLUME_EXT *Ext = ctx->Ext;

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (ctx->IsWrite) {
            if (ctx->WriteSlot >= 0 && ctx->WriteSlot < (LONG)IC_MAX_INFLIGHT_ASYNC_WRITES) {
                Ext->AsyncWriteSlots[ctx->WriteSlot].Active = FALSE;
            }
            InterlockedDecrement(&Ext->InflightAsyncWrites);
        } else {
            InterlockedDecrement(&Ext->InflightAsyncReads);
        }
        if (Ext->InflightAsyncReads == 0 && Ext->InflightAsyncWrites == 0) {
            KeSetEvent(&Ext->AsyncIoDrainEvent, IO_DISK_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }

    ic_free(ctx, IC_DRV_POOL_TAG);

    /* Driver Verifier I/O Verification rule: propagate PendingReturned before releasing RemoveLock */
    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

static BOOLEAN IcForwardAsyncPassThrough(
    IC_VOLUME_EXT *Ext,
    PIRP Irp,
    ULONGLONG Offset,
    ULONG Length,
    BOOLEAN IsWrite
) {
    IC_ASYNC_IO_CTX *ctx = (IC_ASYNC_IO_CTX *)ic_alloc_uninit(sizeof(IC_ASYNC_IO_CTX), IC_DRV_POOL_TAG);
    if (ctx == NULL) {
        return FALSE;
    }

    LONG writeSlot = -1;
    if (IsWrite) {
        writeSlot = IcAcquireAsyncWriteSlot(Ext, Offset, Length);
    } else {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        InterlockedIncrement(&Ext->InflightAsyncReads);
        KeClearEvent(&Ext->AsyncIoDrainEvent);
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }

    ctx->Ext       = Ext;
    ctx->WriteSlot = writeSlot;
    ctx->IsWrite   = IsWrite;

    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, IcAsyncIoCompletion, ctx, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Ext->LowerDeviceObject, Irp);
    return TRUE;
}

/*
 * Async Private-Bounce Read Completion for ALL clean cold misses <= 128 KiB (paging & non-paging!):
 *   - Lower DMA landed strictly in our private NonPagedPoolNx `item->Data` (ZERO MmDummyPage / TOCTOU!).
 *   - One-way copy `item->Data` -> `origIrp` (writing to MmDummyPage slots is harmless).
 *   - Tears down ChildMdl + ChildIrp + ctx BEFORE handing off or freeing `item` (Driver Verifier Special Pool safe!).
 *   - Enqueues `item` directly onto PopulateQueue (zero extra alloc/copy) if WriteGen is unchanged.
 */
static NTSTATUS IcAsyncBounceCompletion(PDEVICE_OBJECT DeviceObject, PIRP ChildIrp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_BOUNCE_READ_CTX *ctx = (IC_BOUNCE_READ_CTX *)Context;
    IC_VOLUME_EXT *Ext      = ctx->Ext;
    PIRP origIrp            = ctx->OrigIrp;
    PMDL childMdl           = ctx->ChildMdl;
    IC_POPULATE_ITEM *item  = ctx->Item;
    ULONG expectedLen       = ctx->Length;
    LONG64 snapGen          = ctx->WriteGen;

    NTSTATUS finalStatus = ChildIrp->IoStatus.Status;
    ULONG_PTR finalInfo  = ChildIrp->IoStatus.Information;
    BOOLEAN shouldPopulate = FALSE;

    if (NT_SUCCESS(finalStatus) && finalInfo > 0u) {
        ULONG copyLen = (finalInfo <= (ULONG_PTR)expectedLen) ? (ULONG)finalInfo : expectedLen;
        if (!IcCopyToIrpBuffer(origIrp, item->Data, copyLen, LowPagePriority) &&
            !IcCopyToIrpBuffer(origIrp, item->Data, copyLen, NormalPagePriority)) {
            finalStatus = STATUS_INSUFFICIENT_RESOURCES;
            finalInfo   = 0;
        } else if (finalInfo == (ULONG_PTR)expectedLen &&
                   InterlockedCompareExchange64(&Ext->WriteGen, 0, 0) == snapGen &&
                   InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
                   InterlockedCompareExchange(&Ext->PopulateQueued, 0, 0) < IC_MAX_POPULATE_QUEUED) {
            shouldPopulate = TRUE;
        }
    }

    /* Tear down child MDL, child IRP, and ctx BEFORE handing off or freeing `item`! */
    IoFreeMdl(childMdl);
    ChildIrp->MdlAddress = NULL;
    IoFreeIrp(ChildIrp);
    ic_free(ctx, IC_DRV_POOL_TAG);

    /* Hand off clean `item` to worker PopulateQueue (zero extra copy!) or free it */
    BOOLEAN queued = FALSE;
    if (shouldPopulate) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
            InterlockedCompareExchange(&Ext->PopulateQueued, 0, 0) < IC_MAX_POPULATE_QUEUED &&
            InterlockedCompareExchange64(&Ext->WriteGen, 0, 0) == snapGen) {
            InsertTailList(&Ext->PopulateQueue, &item->ListEntry);
            InterlockedIncrement(&Ext->PopulateQueued);
            KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
            queued = TRUE;
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }
    if (!queued) {
        IcFreePopulateItem(Ext, item);
    }

    /* Complete original IRP back to Memory Manager / caller */
    origIrp->IoStatus.Status      = finalStatus;
    origIrp->IoStatus.Information = finalInfo;
    IoCompleteRequest(origIrp, IO_DISK_INCREMENT);

    /* Decrement InflightAsyncReads & signal drain barrier when all async NCQ I/Os finish */
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        InterlockedDecrement(&Ext->InflightAsyncReads);
        if (Ext->InflightAsyncReads == 0 && Ext->InflightAsyncWrites == 0) {
            KeSetEvent(&Ext->AsyncIoDrainEvent, IO_DISK_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }

    IoReleaseRemoveLock(&Ext->RemoveLock, origIrp);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static BOOLEAN IcForwardAsyncBounceRead(
    IC_VOLUME_EXT *Ext,
    PIRP OrigIrp,
    ULONGLONG Offset,
    ULONG Length,
    LONG64 WriteGen
) {
    if (Length == 0u || Length > IC_POPULATE_MAX_BYTES ||
        !IcIrpHasSingleContiguousMdl(OrigIrp, Length) ||
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->PopulateQueued, 0, 0) >= IC_MAX_POPULATE_QUEUED) {
        return FALSE;
    }

    IC_BOUNCE_READ_CTX *ctx = (IC_BOUNCE_READ_CTX *)ic_alloc_uninit(sizeof(IC_BOUNCE_READ_CTX), IC_DRV_POOL_TAG);
    if (ctx == NULL) return FALSE;

    IC_POPULATE_ITEM *item = IcAllocPopulateItem(Ext, Length);
    if (item == NULL) {
        ic_free(ctx, IC_DRV_POOL_TAG);
        return FALSE;
    }

    PMDL childMdl = IoAllocateMdl(item->Data, Length, FALSE, FALSE, NULL);
    if (childMdl == NULL) {
        IcFreePopulateItem(Ext, item);
        ic_free(ctx, IC_DRV_POOL_TAG);
        return FALSE;
    }
    MmBuildMdlForNonPagedPool(childMdl);

    PIRP childIrp = IoAllocateIrp(Ext->LowerDeviceObject->StackSize, FALSE);
    if (childIrp == NULL) {
        IoFreeMdl(childMdl);
        IcFreePopulateItem(Ext, item);
        ic_free(ctx, IC_DRV_POOL_TAG);
        return FALSE;
    }

    item->Offset   = Offset;
    item->Length   = Length;
    item->WriteGen = WriteGen;

    ctx->Ext      = Ext;
    ctx->OrigIrp  = OrigIrp;
    ctx->ChildMdl = childMdl;
    ctx->Item     = item;
    ctx->Offset   = Offset;
    ctx->Length   = Length;
    ctx->WriteGen = WriteGen;

    childIrp->MdlAddress          = childMdl;
    childIrp->Flags               = IRP_NOCACHE;
    childIrp->Tail.Overlay.Thread = PsGetCurrentThread();

    PIO_STACK_LOCATION origSp = IoGetCurrentIrpStackLocation(OrigIrp);
    PIO_STACK_LOCATION nextSp = IoGetNextIrpStackLocation(childIrp);
    nextSp->MajorFunction                       = IRP_MJ_READ;
    nextSp->Flags                               = origSp->Flags & SL_OVERRIDE_VERIFY_VOLUME;
    nextSp->Parameters.Read.Length              = Length;
    nextSp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)Offset;

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    InterlockedIncrement(&Ext->InflightAsyncReads);
    KeClearEvent(&Ext->AsyncIoDrainEvent);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

    IoSetCompletionRoutine(childIrp, IcAsyncBounceCompletion, ctx, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Ext->LowerDeviceObject, childIrp);
    return TRUE;
}

/* ==================== 2-Slot Back-to-Back Async Sequential Read-Ahead (32..128 KiB) ==================== */

static NTSTATUS IcAsyncReadAheadCompletion(PDEVICE_OBJECT DeviceObject, PIRP ChildIrp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_READAHEAD_CTX *ctx  = (IC_READAHEAD_CTX *)Context;
    IC_VOLUME_EXT *Ext     = ctx->Ext;
    PMDL childMdl          = ctx->ChildMdl;
    IC_POPULATE_ITEM *item = ctx->Item;
    ULONG slot             = ctx->Slot;
    ULONG expectedLen      = ctx->Length;
    LONG64 snapGen         = ctx->WriteGen;

    NTSTATUS finalStatus = ChildIrp->IoStatus.Status;
    ULONG_PTR finalInfo  = ChildIrp->IoStatus.Information;

    /* Tear down child MDL and ctx BEFORE handing off or freeing `item` (Driver Verifier Special Pool safe!).
     * Keep ChildIrp allocated until after IoReleaseRemoveLock so its RemoveLock tag cannot be reused early. */
    IoFreeMdl(childMdl);
    ChildIrp->MdlAddress = NULL;
    ic_free(ctx, IC_DRV_POOL_TAG);

    BOOLEAN staged = FALSE;
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (slot < IC_MAX_READAHEAD_SLOTS) {
            if (NT_SUCCESS(finalStatus) &&
                finalInfo == (ULONG_PTR)expectedLen &&
                InterlockedCompareExchange64(&Ext->WriteGen, 0, 0) == snapGen &&
                InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
                InterlockedCompareExchange(&Ext->Removing, 0, 0) == 0 &&
                InterlockedCompareExchange(&Ext->Paused, 0, 0) == 0 &&
                Ext->RaSlots[slot].ReadyItem == NULL) {
                Ext->RaSlots[slot].ReadyItem = item;
                staged = TRUE;
            }
            Ext->RaSlots[slot].Active = FALSE;
            KeSetEvent(&Ext->RaSlots[slot].DoneEvent, IO_DISK_INCREMENT, FALSE);
        }
        InterlockedDecrement(&Ext->InflightAsyncReads);
        if (Ext->InflightAsyncReads == 0 && Ext->InflightAsyncWrites == 0) {
            KeSetEvent(&Ext->AsyncIoDrainEvent, IO_DISK_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }

    if (!staged) {
        IcFreePopulateItem(Ext, item);
    }

    IoReleaseRemoveLock(&Ext->RemoveLock, ChildIrp);
    IoFreeIrp(ChildIrp);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static void IcWaitOverlappingReadAhead(IC_VOLUME_EXT *Ext, ULONGLONG Off, ULONG Len) {
    if (!Ext || Len == 0u || InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) <= 0) {
        return;
    }

    ULONGLONG end = (Off > (~0ULL) - (ULONGLONG)Len) ? (~0ULL) : (Off + (ULONGLONG)Len);
    for (ULONG s = 0u; s < IC_MAX_READAHEAD_SLOTS; ++s) {
        BOOLEAN waitSlot = FALSE;
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (Ext->RaSlots[s].Active) {
            ULONGLONG raEnd = (Ext->RaSlots[s].Offset > (~0ULL) - (ULONGLONG)Ext->RaSlots[s].Length)
                              ? (~0ULL) : (Ext->RaSlots[s].Offset + (ULONGLONG)Ext->RaSlots[s].Length);
            if (Off < raEnd && Ext->RaSlots[s].Offset < end) {
                waitSlot = TRUE;
            }
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        if (waitSlot) {
            KeWaitForSingleObject(&Ext->RaSlots[s].DoneEvent, Executive, KernelMode, FALSE, NULL);
        }
    }
}

static void IcMaybeTriggerSeqReadAhead(IC_VOLUME_EXT *Ext, ULONGLONG Off, ULONG Len, ULONGLONG VolBytes) {
    if (!Ext || !Ext->Cache || !Ext->LowerDeviceObject) return;
    if (Ext->SeqStreak < 2u || Len < (32u * 1024u) || Len > IC_POPULATE_MAX_BYTES) return;
    if (InterlockedCompareExchange(&Ext->PendingReads, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->PopulateQueued, 0, 0) >= (IC_MAX_POPULATE_QUEUED / 2L)) {
        return;
    }

    LONG64 snapGen = InterlockedCompareExchange64(&Ext->WriteGen, 0, 0);
    ULONGLONG winStart = (Off <= (~0ULL) - (ULONGLONG)Len) ? (Off + (ULONGLONG)Len) : (~0ULL);
    ULONGLONG winDelta = (ULONGLONG)(IC_MAX_READAHEAD_SLOTS + 1u) * (ULONGLONG)Len;
    ULONGLONG winEnd   = (Off <= (~0ULL) - winDelta) ? (Off + winDelta) : (~0ULL);

    for (ULONG step = 1u; step <= IC_MAX_READAHEAD_SLOTS; ++step) {
        if (InterlockedCompareExchange(&Ext->PendingReads, 0, 0) != 0) break;

        ULONGLONG delta = (ULONGLONG)step * (ULONGLONG)Len;
        if (Off > (~0ULL) - delta) break;
        ULONGLONG raOff = Off + delta;
        if (raOff > VolBytes || (ULONGLONG)Len > VolBytes - raOff) break;

        /* Skip if already resident in L1, dirty/CoW-active, or ML-bypassed one-shot scan */
        if (ic_cache_is_full_hit(Ext->Cache, raOff, Len)) continue;
        if (!ic_cache_range_is_clean_disk(Ext->Cache, raOff, Len)) continue;
        if (ic_cache_predict_bypass_read_async(Ext->Cache, raOff, Len)) continue;

        /* Pre-check under QueueLock whether [raOff, raOff+Len) is already in-flight, staged in
         * ReadyItem, or queued in PopulateQueue; also reclaim any stale/out-of-window ReadyItems. */
        ULONGLONG raEnd = raOff + (ULONGLONG)Len;
        LONG freeSlot = -1;
        BOOLEAN alreadyCovered = FALSE;
        IC_POPULATE_ITEM *staleToFree[IC_MAX_READAHEAD_SLOTS];
        ULONG staleCount = 0u;
        {
            KIRQL oldIrql;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            for (ULONG k = 0u; k < IC_MAX_READAHEAD_SLOTS; ++k) {
                if (Ext->RaSlots[k].Active) {
                    ULONGLONG sEnd = (Ext->RaSlots[k].Offset > (~0ULL) - (ULONGLONG)Ext->RaSlots[k].Length)
                                     ? (~0ULL) : (Ext->RaSlots[k].Offset + (ULONGLONG)Ext->RaSlots[k].Length);
                    if (raOff < sEnd && Ext->RaSlots[k].Offset < raEnd) {
                        alreadyCovered = TRUE;
                    }
                } else if (Ext->RaSlots[k].ReadyItem != NULL) {
                    IC_POPULATE_ITEM *ri = Ext->RaSlots[k].ReadyItem;
                    ULONGLONG riEnd = (ri->Offset > (~0ULL) - (ULONGLONG)ri->Length)
                                      ? (~0ULL) : (ri->Offset + (ULONGLONG)ri->Length);
                    if (ri->WriteGen != snapGen || !(ri->Offset < winEnd && winStart < riEnd)) {
                        staleToFree[staleCount++] = ri;
                        Ext->RaSlots[k].ReadyItem = NULL;
                        if (freeSlot < 0) {
                            freeSlot = (LONG)k;
                        }
                    } else if (raOff < riEnd && ri->Offset < raEnd) {
                        alreadyCovered = TRUE;
                    }
                } else if (freeSlot < 0) {
                    freeSlot = (LONG)k;
                }
            }
            if (!alreadyCovered && freeSlot >= 0) {
                for (PLIST_ENTRY e = Ext->PopulateQueue.Flink; e != &Ext->PopulateQueue; e = e->Flink) {
                    IC_POPULATE_ITEM *p = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
                    if (p->WriteGen == snapGen) {
                        ULONGLONG pEnd = (p->Offset > (~0ULL) - (ULONGLONG)p->Length)
                                         ? (~0ULL) : (p->Offset + (ULONGLONG)p->Length);
                        if (p->Offset <= raOff && pEnd >= raEnd) {
                            alreadyCovered = TRUE;
                            break;
                        }
                    }
                }
            }
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        }
        for (ULONG s = 0u; s < staleCount; ++s) {
            IcFreePopulateItem(Ext, staleToFree[s]);
        }
        if (alreadyCovered) continue;
        if (freeSlot < 0) break;

        IC_READAHEAD_CTX *ctx = (IC_READAHEAD_CTX *)ic_alloc_uninit(sizeof(IC_READAHEAD_CTX), IC_DRV_POOL_TAG);
        if (ctx == NULL) break;

        IC_POPULATE_ITEM *item = IcAllocPopulateItem(Ext, Len);
        if (item == NULL) {
            ic_free(ctx, IC_DRV_POOL_TAG);
            break;
        }

        PMDL childMdl = IoAllocateMdl(item->Data, Len, FALSE, FALSE, NULL);
        if (childMdl == NULL) {
            IcFreePopulateItem(Ext, item);
            ic_free(ctx, IC_DRV_POOL_TAG);
            break;
        }
        MmBuildMdlForNonPagedPool(childMdl);

        PIRP childIrp = IoAllocateIrp(Ext->LowerDeviceObject->StackSize, FALSE);
        if (childIrp == NULL) {
            IoFreeMdl(childMdl);
            IcFreePopulateItem(Ext, item);
            ic_free(ctx, IC_DRV_POOL_TAG);
            break;
        }

        NTSTATUS rlSt = IoAcquireRemoveLock(&Ext->RemoveLock, childIrp);
        if (!NT_SUCCESS(rlSt)) {
            IoFreeIrp(childIrp);
            IoFreeMdl(childMdl);
            IcFreePopulateItem(Ext, item);
            ic_free(ctx, IC_DRV_POOL_TAG);
            break;
        }

        BOOLEAN claimed = FALSE;
        {
            KIRQL oldIrql;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            if (Ext->PendingReads == 0 &&
                InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
                InterlockedCompareExchange(&Ext->Removing, 0, 0) == 0 &&
                InterlockedCompareExchange(&Ext->Paused, 0, 0) == 0 &&
                Ext->InflightAsyncWrites == 0 &&
                Ext->PopulateQueued < (IC_MAX_POPULATE_QUEUED / 2L) &&
                !Ext->RaSlots[freeSlot].Active &&
                Ext->RaSlots[freeSlot].ReadyItem == NULL) {
                Ext->RaSlots[freeSlot].Active = TRUE;
                Ext->RaSlots[freeSlot].Offset = raOff;
                Ext->RaSlots[freeSlot].Length = Len;
                KeClearEvent(&Ext->RaSlots[freeSlot].DoneEvent);
                InterlockedIncrement(&Ext->InflightAsyncReads);
                KeClearEvent(&Ext->AsyncIoDrainEvent);
                claimed = TRUE;
            }
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        }
        if (!claimed) {
            IoReleaseRemoveLock(&Ext->RemoveLock, childIrp);
            IoFreeIrp(childIrp);
            IoFreeMdl(childMdl);
            IcFreePopulateItem(Ext, item);
            ic_free(ctx, IC_DRV_POOL_TAG);
            break;
        }

        item->Offset   = raOff;
        item->Length   = Len;
        item->WriteGen = snapGen;

        ctx->Ext      = Ext;
        ctx->ChildMdl = childMdl;
        ctx->Item     = item;
        ctx->Slot     = (ULONG)freeSlot;
        ctx->Length   = Len;
        ctx->WriteGen = snapGen;

        childIrp->MdlAddress          = childMdl;
        childIrp->Flags               = IRP_NOCACHE;
        childIrp->Tail.Overlay.Thread = PsGetCurrentThread();

        PIO_STACK_LOCATION nextSp = IoGetNextIrpStackLocation(childIrp);
        nextSp->MajorFunction                       = IRP_MJ_READ;
        nextSp->Flags                               = 0u;
        nextSp->Parameters.Read.Length              = Len;
        nextSp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)raOff;

        IoSetCompletionRoutine(childIrp, IcAsyncReadAheadCompletion, ctx, TRUE, TRUE, TRUE);
        (void)IoCallDriver(Ext->LowerDeviceObject, childIrp);
    }
}

/* ==================== PASSIVE_LEVEL Per-Volume Worker Execution ==================== */

static void IcMaybeRefreshVolumeLengthInWorker(IC_VOLUME_EXT *Ext) {
    if (!Ext || !Ext->Cache || !Ext->LowerDeviceObject) return;
    GET_LENGTH_INFORMATION lenInfo;
    RtlZeroMemory(&lenInfo, sizeof(lenInfo));
    ULONG_PTR ret = 0;
    if (NT_SUCCESS(IcSendSyncIoctl(Ext->LowerDeviceObject, IOCTL_DISK_GET_LENGTH_INFO,
                                   NULL, 0, &lenInfo, sizeof(lenInfo), &ret)) &&
        lenInfo.Length.QuadPart > 0) {
        ULONGLONG newBytes = (ULONGLONG)lenInfo.Length.QuadPart;
        if (newBytes != ic_cache_volume_bytes(Ext->Cache)) {
            IcResetSeqTracker(Ext);
            (void)ic_cache_resize_volume(Ext->Cache, newBytes);
            Ext->VolumeBytes = newBytes;
        }
    }
}

static void IcInvalidateSealedHotPackInWorker(IC_VOLUME_EXT *Ext) {
    if (!Ext) return;
    BOOLEAN hadSealed = (Ext->HotPackSealed || Ext->HotPackFinalizedOnDisk) ? TRUE : FALSE;
    ULONG extCnt = Ext->HotPackExtentCount;
    Ext->HotPackSealed          = FALSE;
    Ext->HotPackFinalizedOnDisk = FALSE;
    Ext->HotPackPostSealCount   = 0u;
    if (hadSealed && extCnt > 0u && extCnt <= IC_MAX_COW_EXTENTS) {
        (void)ic_hotpack_invalidate(&Ext->DiskOps, Ext->VolumeBytes, Ext->HotPackExtents, extCnt);
        if (Ext->Cache != NULL) {
            ic_cache_invalidate_clean_range(Ext->Cache, Ext->HotPackExtents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
        }
    }
}

static BOOLEAN IcRangeOverlapsHotPackExtents(const IC_VOLUME_EXT *Ext, ULONGLONG Off, ULONGLONG Len) {
    if (!Ext || Len == 0ULL || Ext->HotPackExtentCount == 0u) return FALSE;
    if (Off > (~0ULL) - Len) return TRUE;
    ULONGLONG end = Off + Len;
    for (ULONG i = 0u; i < Ext->HotPackExtentCount && i < IC_MAX_COW_EXTENTS; ++i) {
        ULONGLONG es = Ext->HotPackExtents[i].start_byte_offset;
        ULONGLONG ee = es + Ext->HotPackExtents[i].length_bytes;
        if (Off < ee && end > es) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN IcExtentsEqual(const IC_COW_EXTENT *A, ULONG CountA, const IC_COW_EXTENT *B, ULONG CountB) {
    if (!A || !B || CountA == 0u || CountA != CountB || CountA > IC_MAX_COW_EXTENTS) return FALSE;
    for (ULONG i = 0u; i < CountA; ++i) {
        if (A[i].start_byte_offset != B[i].start_byte_offset ||
            A[i].length_bytes != B[i].length_bytes) {
            return FALSE;
        }
    }
    return TRUE;
}

static void IcHotPackTrackPostSealWrite(IC_VOLUME_EXT *Ext, ULONGLONG Off, ULONG Len) {
    if (!Ext || !Ext->HotPackSealed || Len == 0u) return;
    if (Off > (~0ULL) - (ULONGLONG)Len) {
        IcDrainAsyncIo(Ext);
        IcInvalidateSealedHotPackInWorker(Ext);
        return;
    }

    /* If NTFS/OS writes into the HotPack container extents themselves (e.g. file deletion/rewrite),
     * immediately invalidate & disarm sealed state BEFORE the write executes so shutdown never
     * touches reassigned clusters! */
    if (IcRangeOverlapsHotPackExtents(Ext, Off, (ULONGLONG)Len)) {
        IcDrainAsyncIo(Ext);
        IcInvalidateSealedHotPackInWorker(Ext);
        return;
    }

    /* If a late write arrives AFTER an earlier shutdown finalize pass, immediately clear
     * IC_HOTPACK_FLAG_FINALIZED on disk before executing the write so no power-cut window
     * can leave Page 0 marked FINALIZED while missing this late write! */
    if (Ext->HotPackFinalizedOnDisk) {
        IcDrainAsyncIo(Ext);
        IC_RESULT ur = ic_hotpack_unfinalize(
            &Ext->DiskOps, Ext->VolumeBytes, Ext->HotPackExtents, Ext->HotPackExtentCount);
        if (Ext->Cache != NULL && Ext->HotPackExtentCount > 0u) {
            ic_cache_invalidate_clean_range(Ext->Cache, Ext->HotPackExtents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
        }
        if (ur != IC_OK) {
            IcInvalidateSealedHotPackInWorker(Ext);
            return;
        }
        Ext->HotPackFinalizedOnDisk = FALSE;
    }

    ic_u64 startBlk = Off >> IC_BLOCK_SHIFT;
    ic_u64 endBlk   = (Off + (ULONGLONG)Len - 1ULL) >> IC_BLOCK_SHIFT;
    for (ic_u64 bidx = startBlk; bidx <= endBlk; ++bidx) {
        if (!ic_cache_block_may_be_in_hotpack(Ext->Cache, bidx)) {
            continue;
        }
        BOOLEAN dup = FALSE;
        if (Ext->HotPackPostSealDirty != NULL) {
            for (ULONG i = 0u; i < Ext->HotPackPostSealCount; ++i) {
                if (Ext->HotPackPostSealDirty[i] == bidx) {
                    dup = TRUE;
                    break;
                }
            }
        }
        if (dup) continue;

        if (Ext->HotPackPostSealDirty != NULL && Ext->HotPackPostSealCount < IC_HOTPACK_MAX_EXCLUDED) {
            Ext->HotPackPostSealDirty[Ext->HotPackPostSealCount++] = bidx;
        } else {
            /* Overflow (> 496 unique HotPack blocks modified post-seal): invalidate on disk immediately! */
            IcDrainAsyncIo(Ext);
            IcInvalidateSealedHotPackInWorker(Ext);
            return;
        }
    }
}

static void IcProcessSingleIrp(IC_VOLUME_EXT *Ext, PIRP Irp) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    if (sp->MajorFunction == IRP_MJ_FLUSH_BUFFERS) {
        IcDrainAsyncIo(Ext);
        IC_RESULT r = ic_cache_flush(Ext->Cache, 0, 0);
        status = IcResultToNtStatus(r);
        info = 0;
    } else if (sp->MajorFunction == IRP_MJ_READ) {
        ULONG len = sp->Parameters.Read.Length;
        ULONGLONG off = (ULONGLONG)sp->Parameters.Read.ByteOffset.QuadPart;
        if (len == 0) {
            status = STATUS_SUCCESS;
            info = 0;
        } else {
            BOOLEAN singleContig = IcIrpHasSingleContiguousMdl(Irp, len);
            BOOLEAN allowRa = ((sp->Flags & SL_OVERRIDE_VERIFY_VOLUME) == 0u) ? TRUE : FALSE;

            /* Record foreground read timestamp so speculative background ticks never steal the HDD head mid-stream! */
            Ext->LastForegroundReadMs = ic_now_ms();

            /* Strict read-after-write linearizability: wait if any async bypass write is in flight */
            if (InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) > 0) {
                IcDrainAsyncIo(Ext);
            }

            ULONGLONG volBytes = ic_cache_volume_bytes(Ext->Cache);
            if (off > volBytes || (ULONGLONG)len > volBytes - off) {
                /* Online extend via \Device\VolMgrControl: re-query lower partition size seamlessly */
                IcDrainAsyncIo(Ext);
                IcMaybeRefreshVolumeLengthInWorker(Ext);
                volBytes = ic_cache_volume_bytes(Ext->Cache);
            }

            /* Track back-to-back sequential reads in 32..128 KiB range (worker-thread only) */
            BOOLEAN streakBroken = FALSE;
            if (len >= (32u * 1024u) && len <= IC_POPULATE_MAX_BYTES) {
                if (Ext->SeqStreak > 0u && off == Ext->SeqNextOff) {
                    if (Ext->SeqStreak < 0xFFFFFFFFu) Ext->SeqStreak++;
                } else {
                    if (Ext->SeqStreak > 0u) streakBroken = TRUE;
                    Ext->SeqStreak = 1u;
                }
                Ext->SeqNextOff = (off <= (~0ULL) - (ULONGLONG)len) ? (off + (ULONGLONG)len) : (~0ULL);
                Ext->SeqLastLen = len;
            } else if (len >= (256u * 1024u)) {
                IcResetSeqTracker(Ext);
            } else {
                Ext->SeqNextOff = 0ULL;
                Ext->SeqLastLen = 0u;
                Ext->SeqStreak  = 0u;
                streakBroken    = TRUE;
            }

            /* 1. Fast Large Sequential Read-Around (>= 256 KiB, clean disk):
             *    Forward ORIGINAL IRP asynchronously at full QD=32 NCQ (zero copy, zero PTE map, zero read-back!) */
            if (len >= (256u * 1024u) && ic_cache_range_is_clean_disk(Ext->Cache, off, len)) {
                if (IcForwardAsyncPassThrough(Ext, Irp, off, len, FALSE)) {
                    ic_cache_record_async_read_bypass(Ext->Cache, off, len, 0);
                    return; /* IcAsyncIoCompletion completes IRP & releases RemoveLock */
                }
            }

            /* 1.5 Overlap In-Flight Read-Ahead Wait + Direct ReadyItem Consumption + Selective Overlap Populate:
             *     - Covering hit on staged ReadyItem: single direct memcpy into Irp (0 foreground L1 pool allocs!),
             *       then enqueue ReadyItem onto PopulateQueue so Priority 4 populates T1 ONCE in background
             *       (preserving exact TinyLFU freq=1, 1 MISS, 0 fake T2 promotion!).
             *     - Partial overlap: apply ReadyItem before checking L1.
             *     - Abandoned streak: discard any unconsumed ReadyItems so unused speculative RA never pollutes T1. */
            IcWaitOverlappingReadAhead(Ext, off, len);
            {
                LONG64 curGen = InterlockedCompareExchange64(&Ext->WriteGen, 0, 0);
                BOOLEAN reqNoWrap = (off <= (~0ULL) - (ULONGLONG)len) ? TRUE : FALSE;
                ULONGLONG reqEnd = reqNoWrap ? (off + (ULONGLONG)len) : (~0ULL);
                IC_POPULATE_ITEM *matchedRa[IC_MAX_READAHEAD_SLOTS];
                IC_POPULATE_ITEM *staleRa[IC_MAX_READAHEAD_SLOTS];
                ULONG matchedCount = 0u;
                ULONG staleCount = 0u;

                KIRQL oldIrql;
                KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
                for (ULONG s = 0u; s < IC_MAX_READAHEAD_SLOTS; ++s) {
                    IC_POPULATE_ITEM *ri = Ext->RaSlots[s].ReadyItem;
                    if (ri == NULL) continue;
                    if (ri->WriteGen != curGen) {
                        staleRa[staleCount++] = ri;
                        Ext->RaSlots[s].ReadyItem = NULL;
                        continue;
                    }
                    ULONGLONG riEnd = (ri->Offset > (~0ULL) - (ULONGLONG)ri->Length)
                                      ? (~0ULL) : (ri->Offset + (ULONGLONG)ri->Length);
                    if (off < riEnd && ri->Offset < reqEnd) {
                        matchedRa[matchedCount++] = ri;
                        Ext->RaSlots[s].ReadyItem = NULL;
                    }
                }
                KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

                for (ULONG i = 0u; i < staleCount; ++i) {
                    IcFreePopulateItem(Ext, staleRa[i]);
                }

                if (matchedCount > 0u) {
                    LONG coverIdx = -1;
                    if (reqNoWrap && ic_cache_range_is_clean_disk(Ext->Cache, off, len)) {
                        for (ULONG i = 0u; i < matchedCount; ++i) {
                            IC_POPULATE_ITEM *ri = matchedRa[i];
                            ULONGLONG riEnd = (ri->Offset > (~0ULL) - (ULONGLONG)ri->Length)
                                              ? (~0ULL) : (ri->Offset + (ULONGLONG)ri->Length);
                            if (ri->Offset <= off && reqEnd <= riEnd) {
                                coverIdx = (LONG)i;
                                break;
                            }
                        }
                    }

                    if (coverIdx >= 0) {
                        for (ULONG i = 0u; i < matchedCount; ++i) {
                            if ((LONG)i != coverIdx) {
                                IcApplyAndRecyclePopulateItem(Ext, matchedRa[i], TRUE);
                            }
                        }
                        IC_POPULATE_ITEM *coverItem = matchedRa[coverIdx];
                        ULONG relOff = (ULONG)(off - coverItem->Offset);
                        BOOLEAN copied = IcCopyToIrpBuffer(Irp, coverItem->Data + relOff, len, NormalPagePriority);
                        if (!copied) {
                            IcFreePopulateItem(Ext, coverItem);
                            if (streakBroken) {
                                IcDiscardReadyReadAhead(Ext);
                            }
                            status = STATUS_INSUFFICIENT_RESOURCES;
                            info = 0;
                            goto complete_irp;
                        }

                        BOOLEAN queued = FALSE;
                        {
                            KIRQL popIrql;
                            KeAcquireSpinLock(&Ext->QueueLock, &popIrql);
                            if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
                                InterlockedCompareExchange64(&Ext->WriteGen, 0, 0) == coverItem->WriteGen &&
                                InterlockedCompareExchange(&Ext->PopulateQueued, 0, 0) < IC_MAX_POPULATE_QUEUED) {
                                InsertTailList(&Ext->PopulateQueue, &coverItem->ListEntry);
                                InterlockedIncrement(&Ext->PopulateQueued);
                                KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
                                queued = TRUE;
                            }
                            KeReleaseSpinLock(&Ext->QueueLock, popIrql);
                        }
                        if (!queued) {
                            IcFreePopulateItem(Ext, coverItem);
                        }
                        if (streakBroken) {
                            IcDiscardReadyReadAhead(Ext);
                        }
                        if (allowRa) {
                            IcMaybeTriggerSeqReadAhead(Ext, off, len, volBytes);
                        }
                        status = STATUS_SUCCESS;
                        info = len;
                        goto complete_irp;
                    } else {
                        for (ULONG i = 0u; i < matchedCount; ++i) {
                            IcApplyAndRecyclePopulateItem(Ext, matchedRa[i], TRUE);
                        }
                    }
                }
            }
            if (streakBroken) {
                IcDiscardReadyReadAhead(Ext);
            }
            IcApplyOverlappingPopulates(Ext, off, len);

            /* 2. Fast 100% L1 RAM Hit (~0.5 us!):
             *    Check ic_cache_is_full_hit FIRST so cold misses NEVER pay system PTE mapping cost! */
            if (ic_cache_is_full_hit(Ext->Cache, off, len)) {
                if (singleContig) {
                    PVOID flatBuf = (Irp->MdlAddress != NULL)
                                    ? MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute)
                                    : Irp->AssociatedIrp.SystemBuffer;
                    if (flatBuf != NULL && ic_cache_try_read_hit(Ext->Cache, off, flatBuf, len)) {
                        if (allowRa) {
                            IcMaybeTriggerSeqReadAhead(Ext, off, len, volBytes);
                        }
                        status = STATUS_SUCCESS;
                        info = len;
                        goto complete_irp;
                    }
                } else {
                    UCHAR *hitBounce = (UCHAR *)ic_alloc_uninit(len, IC_DRV_POOL_TAG);
                    if (hitBounce != NULL) {
                        if (ic_cache_try_read_hit(Ext->Cache, off, hitBounce, len)) {
                            BOOLEAN copied = IcCopyToIrpBuffer(Irp, hitBounce, len, NormalPagePriority);
                            ic_free(hitBounce, IC_DRV_POOL_TAG);
                            if (copied && allowRa) {
                                IcMaybeTriggerSeqReadAhead(Ext, off, len, volBytes);
                            }
                            status = copied ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
                            info = copied ? len : 0;
                            goto complete_irp;
                        }
                        ic_free(hitBounce, IC_DRV_POOL_TAG);
                    }
                }
            }

            /* 3. Clean Cold Miss -> Async NCQ QD=32:
             *    - Single-MDL <= 128 KiB (ALL paging & non-paging reads!):
             *      Check ML GBDT admission pre-filter FIRST: if ML predicts one-shot scan bypass,
             *      skip NonPagedPoolNx bounce alloc/copy & forward zero-copy pass-through + B1 shadow!
             *      Otherwise, private NonPagedPoolNx bounce read (ZERO MmDummyPage / TOCTOU!)
             *      followed immediately by 2-slot sequential read-ahead when SeqStreak >= 2.
             *    - > 128 KiB OR chained MDL: zero-copy uncached pass-through (ZERO read-back, ZERO PTE map!). */
            if (ic_cache_range_is_clean_disk(Ext->Cache, off, len)) {
                if (len <= IC_POPULATE_MAX_BYTES && singleContig) {
                    if (ic_cache_predict_bypass_read_async(Ext->Cache, off, len)) {
                        if (IcForwardAsyncPassThrough(Ext, Irp, off, len, FALSE)) {
                            ic_cache_record_async_read_bypass(Ext->Cache, off, len, 1);
                            return; /* Pure zero-copy ML scan bypass (B1 shadow tracked!) */
                        }
                    } else {
                        LONG64 snapGen = InterlockedCompareExchange64(&Ext->WriteGen, 0, 0);
                        if (IcForwardAsyncBounceRead(Ext, Irp, off, len, snapGen)) {
                            if (allowRa) {
                                IcMaybeTriggerSeqReadAhead(Ext, off, len, volBytes);
                            }
                            return; /* IcAsyncBounceCompletion completes OrigIrp & releases RemoveLock */
                        }
                    }
                }
                if (IcForwardAsyncPassThrough(Ext, Irp, off, len, FALSE)) {
                    ic_cache_record_async_read_bypass(Ext->Cache, off, len, 0);
                    return; /* Pure uncached pass-through: NEVER reads OrigIrp->MdlAddress! */
                }
            }

            /* 4. Sync Fallback (partial dirty L1 hit / active CoW redirect / unaligned read / OOM):
             *    ALWAYS DMA into private NonPagedPoolNx bounce (100% immune to MmDummyPage, user TOCTOU,
             *    chained MDLs, and Driver Verifier MmBuildMdlForNonPagedPool rules!). */
            IcDrainAsyncIo(Ext);
            {
                ULONG secMask = (Ext->SectorSize > 0u) ? (Ext->SectorSize - 1u) : (IC_SECTOR_SIZE - 1u);
                BOOLEAN aligned = (((off & (ULONGLONG)secMask) == 0ULL) && ((len & secMask) == 0u)) ? TRUE : FALSE;
                ULONG bufCap = (len <= (256u * 1024u)) ? len : (aligned ? (256u * 1024u) : len);
                UCHAR *bounce = (UCHAR *)ic_alloc_uninit(bufCap, IC_DRV_POOL_TAG);
                if (bounce == NULL && aligned && bufCap > (16u * 1024u)) {
                    bufCap = 16u * 1024u;
                    bounce = (UCHAR *)ic_alloc_uninit(bufCap, IC_DRV_POOL_TAG);
                }
                if (bounce != NULL) {
                    ULONG done = 0u;
                    status = STATUS_SUCCESS;
                    while (done < len) {
                        ULONG chunk = len - done;
                        if (chunk > bufCap) chunk = bufCap;
                        IC_RESULT r = ic_cache_read(Ext->Cache, off + (ULONGLONG)done, bounce, chunk);
                        if (r != IC_OK) {
                            status = IcResultToNtStatus(r);
                            break;
                        }
                        if (!IcCopyToIrpBufferAt(Irp, done, bounce, chunk, NormalPagePriority)) {
                            status = STATUS_INSUFFICIENT_RESOURCES;
                            break;
                        }
                        done += chunk;
                    }
                    ic_free(bounce, IC_DRV_POOL_TAG);
                    info = NT_SUCCESS(status) ? len : 0;
                } else {
                    /* Extreme OOM fallback: strictly flush dirty L1 + destage CoW, then pass through */
                    IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
                    if (fr != IC_OK) {
                        status = IcResultToNtStatus(fr);
                        info = 0;
                    } else {
                        status = IcForwardSyncPassThrough(Ext, Irp, &info);
                    }
                }
            }
        }
    } else if (sp->MajorFunction == IRP_MJ_WRITE) {
        ULONG len = sp->Parameters.Write.Length;
        ULONGLONG off = (ULONGLONG)sp->Parameters.Write.ByteOffset.QuadPart;
        if (len == 0) {
            status = STATUS_SUCCESS;
            info = 0;
        } else {
            /* Bump WriteGen & reset sequential read-ahead streak immediately on write */
            InterlockedIncrement64(&Ext->WriteGen);
            IcResetSeqTracker(Ext);

            /* Writes NEVER overtake in-flight async reads! */
            if (InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) > 0) {
                IcDrainAsyncIo(Ext);
            }

            ULONGLONG volBytes = ic_cache_volume_bytes(Ext->Cache);
            if (off > volBytes || (ULONGLONG)len > volBytes - off) {
                /* Online extend via \Device\VolMgrControl: re-query lower partition size seamlessly */
                IcDrainAsyncIo(Ext);
                IcMaybeRefreshVolumeLengthInWorker(Ext);
            }

            /* Track every post-seal write across ALL write paths (async bypass, paging, WT, deferred, OOM) */
            if (Ext->HotPackSealed) {
                IcHotPackTrackPostSealWrite(Ext, off, len);
            }

            ic_u32 wflags = IC_WRITE_FLAG_NONE;
            if ((Irp->Flags & (IRP_PAGING_IO | IRP_SYNCHRONOUS_PAGING_IO)) != 0) {
                wflags |= IC_WRITE_FLAG_PAGING_IO;
            }
            if ((sp->Flags & SL_WRITE_THROUGH) != 0) {
                wflags |= IC_WRITE_FLAG_WRITE_THROUGH;
            }

            /* 1. Fast Async NCQ Bypass Write (Write-Through / PagingIO / Write-Around >= 1 MiB on clean disk):
             *    Invalidates clean L1 range & forwards ORIGINAL IRP asynchronously at full QD=32 NCQ
             *    with active range-slot WAW tracking (drains overlapping writes automatically!). */
            if (ic_cache_should_bypass_write_async(Ext->Cache, off, len, wflags)) {
                ic_cache_invalidate_clean_range(Ext->Cache, off, len);
                if (IcForwardAsyncPassThrough(Ext, Irp, off, len, TRUE)) {
                    return; /* IcAsyncIoCompletion completes IRP & releases RemoveLock */
                }
            }

            /* 2. Sync Write (deferred L1 write OR dirty/CoW/unaligned overlap):
             *    Drain all in-flight async writes first for strict WAW linearizability. */
            if (InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) > 0) {
                IcDrainAsyncIo(Ext);
            }

            BOOLEAN isBypassWrite = ((wflags & (IC_WRITE_FLAG_PAGING_IO | IC_WRITE_FLAG_WRITE_THROUGH)) != 0u ||
                                     Ext->DeferWriteMs == 0u ||
                                     len >= IC_WRITE_AROUND_THRESHOLD) ? TRUE : FALSE;
            ULONG secMask = (Ext->SectorSize > 0u) ? (Ext->SectorSize - 1u) : (IC_SECTOR_SIZE - 1u);
            BOOLEAN aligned = (((off & (ULONGLONG)secMask) == 0ULL) && ((len & secMask) == 0u)) ? TRUE : FALSE;

            if (len <= (256u * 1024u)) {
                /* Private NonPagedPoolNx copy: chained-MDL safe, TOCTOU-free, Driver Verifier DMA-safe! */
                UCHAR *bounce = (UCHAR *)ic_alloc_uninit(len, IC_DRV_POOL_TAG);
                if (bounce != NULL) {
                    if (!IcCopyFromIrpBuffer(Irp, bounce, len, NormalPagePriority)) {
                        ic_free(bounce, IC_DRV_POOL_TAG);
                        status = STATUS_INSUFFICIENT_RESOURCES;
                    } else {
                        IC_RESULT r = ic_cache_write(Ext->Cache, off, bounce, len, wflags);
                        ic_free(bounce, IC_DRV_POOL_TAG);
                        status = IcResultToNtStatus(r);
                        info = NT_SUCCESS(status) ? len : 0;
                    }
                } else {
                    /* Zero-alloc low-memory fallback (critical for IRP_PAGING_IO writes under memory pressure!):
                     * strictly flush dirty L1 + destage CoW using pre-allocated flush_buf, then pass ORIGINAL IRP through! */
                    IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
                    if (fr != IC_OK) {
                        status = IcResultToNtStatus(fr);
                        info = 0;
                    } else {
                        status = IcForwardSyncPassThrough(Ext, Irp, &info);
                        if (NT_SUCCESS(status)) {
                            ic_cache_invalidate_clean_range(Ext->Cache, off, len);
                        }
                    }
                }
            } else if (isBypassWrite || !aligned) {
                /* Large bypass write (> 256 KiB, e.g., >= 1 MiB write-around overlapping dirty L1/CoW):
                 * strictly flush dirty L1 + destage CoW first, then forward ORIGINAL IRP directly (zero large alloc!). */
                IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
                if (fr != IC_OK) {
                    status = IcResultToNtStatus(fr);
                    info = 0;
                } else {
                    status = IcForwardSyncPassThrough(Ext, Irp, &info);
                    if (NT_SUCCESS(status)) {
                        ic_cache_invalidate_clean_range(Ext->Cache, off, len);
                    }
                }
            } else {
                /* Deferred aligned write in (256 KiB .. 1 MiB): chunk through 256 KiB private NonPagedPoolNx */
                ULONG bufCap = 256u * 1024u;
                UCHAR *bounce = (UCHAR *)ic_alloc_uninit(bufCap, IC_DRV_POOL_TAG);
                if (bounce == NULL) {
                    bufCap = 64u * 1024u;
                    bounce = (UCHAR *)ic_alloc_uninit(bufCap, IC_DRV_POOL_TAG);
                }
                if (bounce != NULL) {
                    ULONG done = 0u;
                    status = STATUS_SUCCESS;
                    while (done < len) {
                        ULONG chunk = len - done;
                        if (chunk > bufCap) chunk = bufCap;
                        if (!IcCopyFromIrpBufferAt(Irp, done, bounce, chunk, NormalPagePriority)) {
                            status = STATUS_INSUFFICIENT_RESOURCES;
                            break;
                        }
                        IC_RESULT r = ic_cache_write(Ext->Cache, off + (ULONGLONG)done, bounce, chunk, wflags);
                        if (r != IC_OK) {
                            status = IcResultToNtStatus(r);
                            break;
                        }
                        done += chunk;
                    }
                    ic_free(bounce, IC_DRV_POOL_TAG);
                    info = NT_SUCCESS(status) ? len : 0;
                } else {
                    IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
                    if (fr != IC_OK) {
                        status = IcResultToNtStatus(fr);
                        info = 0;
                    } else {
                        status = IcForwardSyncPassThrough(Ext, Irp, &info);
                        if (NT_SUCCESS(status)) {
                            ic_cache_invalidate_clean_range(Ext->Cache, off, len);
                        }
                    }
                }
            }
        }
    }

complete_irp:
    /* If lower device rejected FLUSH_BUFFERS, downgrade immediately to 0ms Write-Through outside ic_cache_* */
    if (Ext->LowerFlushUnsupported && Ext->Cache != NULL && Ext->DeferWriteMs != 0u) {
        Ext->DeferWriteMs  = 0u;
        Ext->HonorAppFlush = TRUE;
        ic_cache_update_defer_ms(Ext->Cache, 0u, 1u);
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_DISK_INCREMENT);
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
}

static BOOLEAN IcPopOneQueuedIoIrp(IC_VOLUME_EXT *Ext, PIRP *OutIrp) {
    *OutIrp = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (!IsListEmpty(&Ext->ReadQueue)) {
        PLIST_ENTRY e = RemoveHeadList(&Ext->ReadQueue);
        *OutIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
        if (IoGetCurrentIrpStackLocation(*OutIrp)->MajorFunction == IRP_MJ_READ) {
            InterlockedDecrement(&Ext->PendingReads);
            if (Ext->SpindleSlot >= 0) {
                InterlockedDecrement(&g_Ic.DiskPendingReads[Ext->SpindleSlot]);
            }
        }
    } else if (!IsListEmpty(&Ext->WriteQueue)) {
        PLIST_ENTRY e = RemoveHeadList(&Ext->WriteQueue);
        *OutIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    return (*OutIrp != NULL) ? TRUE : FALSE;
}

static void IcPauseVolumeCleanly(IC_VOLUME_EXT *Ext) {
    /*
     * Atomically transition Caching -> Pass-Through (Paused = 1) with ZERO stale L1/CoW blocks,
     * ZERO in-flight async NCQ IRPs, and ZERO Write-After-Write reordering against pass-through IRPs.
     */
    IcDrainAsyncIo(Ext);
    IcResetSeqTracker(Ext);
    IcInvalidateSealedHotPackInWorker(Ext);
    for (ULONG round = 0; round < 32u; ++round) {
        PIRP queuedIrp = NULL;
        while (IcPopOneQueuedIoIrp(Ext, &queuedIrp)) {
            IcProcessSingleIrp(Ext, queuedIrp);
        }
        IcDrainAsyncIo(Ext);
        InterlockedIncrement64(&Ext->WriteGen);
        IcDrainPopulateQueue(Ext, FALSE);
        (void)ic_cache_invalidate_clean(Ext->Cache);

        KIRQL oldIrql;
        BOOLEAN lockedEmpty = FALSE;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (IsListEmpty(&Ext->ReadQueue) &&
            IsListEmpty(&Ext->WriteQueue) &&
            Ext->InflightAsyncReads == 0 &&
            Ext->InflightAsyncWrites == 0) {
            InterlockedExchange(&Ext->Paused, 1);
            lockedEmpty = TRUE;
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        if (lockedEmpty) {
            return;
        }
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        InterlockedExchange(&Ext->Paused, 1);
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }
    {
        PIRP queuedIrp = NULL;
        while (IcPopOneQueuedIoIrp(Ext, &queuedIrp)) {
            IcProcessSingleIrp(Ext, queuedIrp);
        }
    }
    IcDrainAsyncIo(Ext);
    InterlockedIncrement64(&Ext->WriteGen);
    IcDrainPopulateQueue(Ext, FALSE);
    (void)ic_cache_invalidate_clean(Ext->Cache);
}

static void IcResumeVolumeCleanly(IC_VOLUME_EXT *Ext) {
    IcDrainAsyncIo(Ext);
    IcResetSeqTracker(Ext);
    InterlockedIncrement64(&Ext->WriteGen);
    IcDrainPopulateQueue(Ext, FALSE);
    (void)ic_cache_invalidate_clean(Ext->Cache);
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    InterlockedExchange(&Ext->Paused, 0);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
}

static void IcApplyPowerTierInWorker(IC_VOLUME_EXT *Ext, ULONG Tier) {
    if (!Ext || !Ext->Cache) return;

    /* Hardware-flush-unsupported device or Tier 3 emergency low battery -> ALWAYS 0 ms Write-Through! */
    if (Ext->LowerFlushUnsupported || Tier == (ULONG)IC_POWER_TIER_LOW_BATTERY_WT) {
        Ext->DeferWriteMs  = 0u;
        Ext->HonorAppFlush = TRUE;
        ic_cache_update_defer_ms(Ext->Cache, 0u, 1u);
        (void)ic_cache_flush(Ext->Cache, 1, 1);
        return;
    }

    LONG mode = InterlockedCompareExchange(&g_Ic.RegPowerPolicyMode, 0, 0);

    /* Without an attached Outer-Track CoW log, default to 0 ms Write-Through unless PowerPolicyMode == 1 */
    if (Ext->CowLog == NULL && mode != 1) {
        Ext->DeferWriteMs  = 0u;
        Ext->HonorAppFlush = TRUE;
        ic_cache_update_defer_ms(Ext->Cache, 0u, 1u);
        return;
    }

    if (Tier == (ULONG)IC_POWER_TIER_SAFE_DESKTOP) {
        ULONG baseDefer = Ext->UserCustomDefer ? Ext->UserDeferWriteMs : g_Ic.RegDeferWriteMs;
        if (!Ext->UserCustomDefer || mode == 2) {
            if (baseDefer == IC_DEFAULT_DEFER_MS || baseDefer > IC_SAFE_DESKTOP_DEFER_MS) {
                baseDefer = IC_SAFE_DESKTOP_DEFER_MS;
            }
        }
        /* With CoW attached, HonorAppFlush=FALSE lets ic_cache_flush(c,0,0) commit sequentially to CoW+flush_disk;
         * without CoW attached, HonorAppFlush=TRUE guarantees every FlushFileBuffers hits platter! */
        BOOLEAN honor = (Ext->CowLog == NULL)
                        ? TRUE
                        : (Ext->UserCustomHonorFlush ? Ext->UserHonorAppFlush : FALSE);
        Ext->DeferWriteMs  = baseDefer;
        Ext->HonorAppFlush = honor;
        ic_cache_update_defer_ms(Ext->Cache, baseDefer, honor ? 1u : 0u);
        return;
    }

    /* Tier 1 (IC_POWER_TIER_BATTERY_OK): 15000 ms defer-write with CoW (or explicit PowerPolicyMode=1) */
    {
        ULONG deferMs = Ext->UserCustomDefer ? Ext->UserDeferWriteMs : g_Ic.RegDeferWriteMs;
        BOOLEAN honor = (Ext->CowLog == NULL)
                        ? TRUE
                        : (Ext->UserCustomHonorFlush ? Ext->UserHonorAppFlush : FALSE);
        Ext->DeferWriteMs  = deferMs;
        Ext->HonorAppFlush = honor;
        ic_cache_update_defer_ms(Ext->Cache, deferMs, honor ? 1u : 0u);
    }
}

static void IcProcessWorkerCommand(IC_VOLUME_EXT *Ext, IC_WORKER_CMD *Cmd) {
    NTSTATUS st = STATUS_SUCCESS;

    /* Drain all in-flight async NCQ reads/writes & pending populates before ANY state-mutating command! */
    if (Cmd->Type != IC_CMD_GET_STATS &&
        Cmd->Type != IC_CMD_GET_BOOT_TRACE &&
        Cmd->Type != IC_CMD_READ_ML_TRACE &&
        Cmd->Type != IC_CMD_GET_ML_STATS) {
        IcDrainAsyncIo(Ext);
        IcDiscardReadyReadAhead(Ext);
        IcDrainPopulateQueue(Ext, TRUE);
    }

    switch (Cmd->Type) {
        case IC_CMD_FLUSH:
            st = IcResultToNtStatus(ic_cache_flush(Ext->Cache, 1, Cmd->BoolArg1 ? 1 : 0));
            break;

        case IC_CMD_SHUTDOWN_FLUSH: {
            IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
            st = IcResultToNtStatus(fr);
            if (NT_SUCCESS(st) && Ext->HotPackSealed && !Ext->HotPackFinalizedOnDisk) {
                IC_RESULT hfr = ic_hotpack_finalize(
                    &Ext->DiskOps,
                    Ext->VolumeBytes,
                    Ext->HotPackExtents,
                    Ext->HotPackExtentCount,
                    Ext->HotPackPostSealDirty,
                    Ext->HotPackPostSealCount
                );
                if (hfr == IC_OK) {
                    ic_cache_invalidate_clean_range(Ext->Cache, Ext->HotPackExtents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
                    Ext->HotPackFinalizedOnDisk = TRUE;
                } else {
                    IcInvalidateSealedHotPackInWorker(Ext);
                }
            } else if (!NT_SUCCESS(st) && Ext->HotPackSealed) {
                IcInvalidateSealedHotPackInWorker(Ext);
            }
            break;
        }

        case IC_CMD_SET_POLICY: {
            const IC_POLICY_REQUEST *req = (const IC_POLICY_REQUEST *)Cmd->InPtr;
            if (req->set_mask & IC_POLICY_SET_PAUSED) {
                if (req->paused) {
                    IcPauseVolumeCleanly(Ext);
                } else {
                    IcResumeVolumeCleanly(Ext);
                }
            }
            if ((req->set_mask & IC_POLICY_SET_DEFER_MS) || (req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH)) {
                if (req->set_mask & IC_POLICY_SET_DEFER_MS) {
                    ULONG deferMs = req->defer_write_ms;
                    if (deferMs > 60000u) deferMs = 60000u;
                    Ext->UserCustomDefer  = TRUE;
                    Ext->UserDeferWriteMs = deferMs;
                }
                if (req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH) {
                    Ext->UserCustomHonorFlush = TRUE;
                    Ext->UserHonorAppFlush    = (req->honor_app_flush != 0) ? TRUE : FALSE;
                }
                IcApplyPowerTierInWorker(Ext, (ULONG)InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0));
            }
            if (req->set_mask & IC_POLICY_SET_MAX_RAM) {
                if (req->max_ram_mb == 0) {
                    Ext->UserCustomMaxRam = FALSE;
                    LONG activeCnt = InterlockedCompareExchange(&g_Ic.ActiveHddCount, 0, 0);
                    IC_RAM_BUDGET b = ic_compute_auto_ram_budget(
                        g_Ic.TotalPhysicalRamBytes,
                        (ic_u32)(activeCnt > 0 ? activeCnt : 1)
                    );
                    st = IcResultToNtStatus(ic_cache_set_limits(Ext->Cache, b.max_blocks, b.target_blocks, b.min_blocks));
                    Ext->MaxRamMb = (ULONG)(((ULONGLONG)b.max_blocks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                    Ext->MinRamMb = (ULONG)(((ULONGLONG)b.min_blocks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                } else {
                    Ext->UserCustomMaxRam = TRUE;
                    ULONGLONG rawTarget = ((ULONGLONG)req->max_ram_mb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE;
                    if (rawTarget > 0x00FFFFFFULL) rawTarget = 0x00FFFFFFULL;
                    ic_u32 targetBlks = (ic_u32)rawTarget;
                    if (targetBlks < 32u) targetBlks = 32u;
                    ic_u32 minBlks = (Ext->MinRamMb > 0)
                        ? (ic_u32)(((ULONGLONG)Ext->MinRamMb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE) : 32u;
                    if (minBlks < 32u) minBlks = 32u;
                    if (minBlks > targetBlks) minBlks = targetBlks;
                    st = IcResultToNtStatus(ic_cache_set_limits(Ext->Cache, targetBlks, targetBlks, minBlks));
                    Ext->MaxRamMb = (ULONG)(((ULONGLONG)targetBlks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                    Ext->MinRamMb = (ULONG)(((ULONGLONG)minBlks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                }
            }
            if (req->set_mask & IC_POLICY_SET_MIN_RAM) {
                IC_STATS curSt;
                ic_cache_get_stats(Ext->Cache, &curSt);
                ic_u32 minBlks;
                if (req->min_ram_mb == 0u) {
                    LONG activeCnt = InterlockedCompareExchange(&g_Ic.ActiveHddCount, 0, 0);
                    IC_RAM_BUDGET b = ic_compute_auto_ram_budget(
                        g_Ic.TotalPhysicalRamBytes,
                        (ic_u32)(activeCnt > 0 ? activeCnt : 1)
                    );
                    minBlks = b.min_blocks;
                } else {
                    ULONGLONG rawMin = ((ULONGLONG)req->min_ram_mb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE;
                    minBlks = (rawMin > (ULONGLONG)curSt.target_blocks) ? curSt.target_blocks : (ic_u32)rawMin;
                }
                if (minBlks < 32u) minBlks = 32u;
                if (minBlks > curSt.target_blocks) minBlks = curSt.target_blocks;
                NTSTATUS minSt = IcResultToNtStatus(
                    ic_cache_set_limits(Ext->Cache, curSt.max_blocks, curSt.target_blocks, minBlks));
                if (!NT_SUCCESS(minSt)) {
                    st = minSt;
                } else {
                    Ext->MinRamMb = (ULONG)(((ULONGLONG)minBlks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                }
            }
            break;
        }

        case IC_CMD_LOW_MEMORY:
            InterlockedExchange(&Ext->LowMemShrunk, 1);
            IcFreePopulatePool(Ext);
            st = IcResultToNtStatus(ic_cache_on_low_memory(Ext->Cache));
            break;

        case IC_CMD_MEM_RECOVERED:
            st = IcResultToNtStatus(ic_cache_on_memory_recovered(Ext->Cache));
            InterlockedExchange(&Ext->LowMemShrunk, 0);
            break;

        case IC_CMD_GET_STATS: {
            IC_STATS *out = (IC_STATS *)Cmd->OutPtr;
            ic_cache_get_stats(Ext->Cache, out);
            break;
        }

        case IC_CMD_GET_BOOT_TRACE: {
            ic_u64 *outBlocks = (ic_u64 *)Cmd->OutPtr;
            Cmd->OutCount = ic_cache_copy_boot_trace(Ext->Cache, outBlocks, Cmd->UlongArg1);
            break;
        }

        case IC_CMD_PREFETCH: {
            if (InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0) {
                st = STATUS_INVALID_DEVICE_STATE;
                break;
            }
            const ic_u64 *blocks = (const ic_u64 *)Cmd->InPtr;
            st = IcResultToNtStatus(ic_cache_prefetch_blocks(Ext->Cache, blocks, Cmd->UlongArg1));
            break;
        }

        case IC_CMD_ATTACH_COW: {
            const IC_COW_ATTACH_REQUEST *req = (const IC_COW_ATTACH_REQUEST *)Cmd->InPtr;
            if (Ext->HotPackSealed || Ext->HotPackFinalizedOnDisk) {
                for (ULONG i = 0u; i < req->extent_count && i < IC_MAX_COW_EXTENTS; ++i) {
                    if (IcRangeOverlapsHotPackExtents(Ext, req->extents[i].start_byte_offset, req->extents[i].length_bytes)) {
                        IcInvalidateSealedHotPackInWorker(Ext);
                        break;
                    }
                }
            }
            if (Ext->CowLog != NULL) {
                (void)ic_cache_flush(Ext->Cache, 1, 1);
                ic_cache_set_cow_log(Ext->Cache, NULL);
                ic_cow_close(Ext->CowLog, 1);
                Ext->CowLog = NULL;
            }
            /* Release any previous owner & return old backing FILE_OBJECT for caller PASSIVE_LEVEL deref AFTER closing old CowLog */
            InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, NULL);
            Cmd->OutPtr = InterlockedExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, NULL);

            IC_RESULT cerr = IC_OK;
            IC_COW_OPEN_MODE openMode = req->format_fresh ? IC_COW_OPEN_FORMAT_FRESH : IC_COW_OPEN_RECOVER_OR_FORMAT;
            IC_COW_LOG *cow = ic_cow_open(&Ext->DiskOps, Ext->VolumeBytes, req->extents, req->extent_count,
                                          openMode, &cerr);
            if (cow == NULL) {
                st = IcResultToNtStatus(cerr);
            } else {
                if (InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0) {
                    /* Paused volume bypasses WAW tombstones: destage any recovered CoW entries immediately so active_blocks == 0! */
                    IC_RESULT dr = ic_cow_destage(cow, 1, 0);
                    if (dr != IC_OK) {
                        ic_cow_close(cow, 0);
                        st = IcResultToNtStatus(dr);
                        break;
                    }
                }
                Ext->CowLog = cow;
                ic_cache_set_cow_log(Ext->Cache, cow);
                InterlockedExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, Cmd->PtrArg1);
                InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, Cmd->PtrArg2);
                IcApplyPowerTierInWorker(Ext, (ULONG)InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0));
                st = STATUS_SUCCESS;
            }
            break;
        }

        case IC_CMD_DETACH_COW: {
            if (Cmd->PtrArg1 != NULL && Ext->CowOwnerCtrlFileObj != (PFILE_OBJECT)Cmd->PtrArg1) {
                /* Conditional cleanup detach: another handle (or explicit detach) already owns/cleared CoW */
                break;
            }
            if (Ext->CowLog != NULL) {
                if (Cmd->BoolArg1) (void)ic_cache_flush(Ext->Cache, 1, 1);
                ic_cache_set_cow_log(Ext->Cache, NULL);
                ic_cow_close(Ext->CowLog, Cmd->BoolArg1 ? 1 : 0);
                Ext->CowLog = NULL;
                Cmd->BoolArg2 = TRUE; /* Notify caller that CoW was actually detached */
            }
            InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, NULL);
            Cmd->OutPtr = InterlockedExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, NULL);
            IcApplyPowerTierInWorker(Ext, (ULONG)InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0));
            break;
        }

        case IC_CMD_HOTPACK_SAVE: {
            const IC_HOTPACK_REQUEST *req = (const IC_HOTPACK_REQUEST *)Cmd->InPtr;
            IC_HOTPACK_RESPONSE *resp = (IC_HOTPACK_RESPONSE *)Cmd->OutPtr;
            if (InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0) {
                IcInvalidateSealedHotPackInWorker(Ext);
                if (resp) RtlZeroMemory(resp, sizeof(*resp));
                st = STATUS_INVALID_DEVICE_STATE;
                break;
            }
            IC_HOTPACK_RESULT hr;
            RtlZeroMemory(&hr, sizeof(hr));
            IcInvalidateSealedHotPackInWorker(Ext);
            IC_RESULT r = ic_hotpack_save(Ext->Cache, &Ext->DiskOps, req->extents, req->extent_count,
                                          req->anchor_offsets, req->anchor_count, &hr);
            if (r == IC_OK && hr.blocks_processed > 0u) {
                if (Ext->HotPackPostSealDirty == NULL) {
                    Ext->HotPackPostSealDirty = (ic_u64 *)ic_alloc_uninit(
                        (ic_u64)IC_HOTPACK_MAX_EXCLUDED * sizeof(ic_u64), IC_DRV_POOL_TAG);
                }
                if (Ext->HotPackPostSealDirty == NULL ||
                    req->extent_count == 0u || req->extent_count > IC_MAX_COW_EXTENTS) {
                    /* Fail closed: never leave an untracked sealed HotPack on disk! */
                    (void)ic_hotpack_invalidate(&Ext->DiskOps, Ext->VolumeBytes, req->extents, req->extent_count);
                    if (req->extent_count > 0u) {
                        ic_cache_invalidate_clean_range(Ext->Cache, req->extents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
                    }
                    Ext->HotPackSealed          = FALSE;
                    Ext->HotPackFinalizedOnDisk = FALSE;
                    Ext->HotPackPostSealCount   = 0u;
                    hr.blocks_processed         = 0u;
                    r = IC_ERR_NO_MEMORY;
                } else {
                    RtlCopyMemory(Ext->HotPackExtents, req->extents,
                                  (SIZE_T)req->extent_count * sizeof(IC_COW_EXTENT));
                    Ext->HotPackExtentCount     = req->extent_count;
                    Ext->HotPackPostSealCount   = 0u;
                    Ext->HotPackSealed          = TRUE;
                    Ext->HotPackFinalizedOnDisk = FALSE;
                }
            } else {
                IcInvalidateSealedHotPackInWorker(Ext);
            }
            if (resp) {
                resp->blocks_processed = hr.blocks_processed;
                resp->rejected_offline_modified = hr.rejected_offline_modified;
                resp->rejected_corrupt = hr.rejected_corrupt;
            }
            st = IcResultToNtStatus(r);
            break;
        }

        case IC_CMD_HOTPACK_LOAD: {
            const IC_HOTPACK_REQUEST *req = (const IC_HOTPACK_REQUEST *)Cmd->InPtr;
            IC_HOTPACK_RESPONSE *resp = (IC_HOTPACK_RESPONSE *)Cmd->OutPtr;
            if (InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0) {
                if (resp) RtlZeroMemory(resp, sizeof(*resp));
                st = STATUS_INVALID_DEVICE_STATE;
                break;
            }
            IC_HOTPACK_RESULT hr;
            RtlZeroMemory(&hr, sizeof(hr));
            if (Ext->HotPackSealed &&
                IcExtentsEqual(req->extents, req->extent_count, Ext->HotPackExtents, Ext->HotPackExtentCount)) {
                /* Same-boot load of our sealed HotPack: flush & finalize with exact post-seal exclusions first! */
                IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
                if (fr == IC_OK && !Ext->HotPackFinalizedOnDisk) {
                    IC_RESULT hfr = ic_hotpack_finalize(
                        &Ext->DiskOps,
                        Ext->VolumeBytes,
                        Ext->HotPackExtents,
                        Ext->HotPackExtentCount,
                        Ext->HotPackPostSealDirty,
                        Ext->HotPackPostSealCount
                    );
                    if (hfr == IC_OK) {
                        ic_cache_invalidate_clean_range(Ext->Cache, Ext->HotPackExtents[0].start_byte_offset, IC_HOTPACK_PAGE_SIZE);
                        Ext->HotPackFinalizedOnDisk = TRUE;
                    } else {
                        IcInvalidateSealedHotPackInWorker(Ext);
                    }
                } else if (fr != IC_OK) {
                    IcInvalidateSealedHotPackInWorker(Ext);
                }
                Ext->HotPackSealed          = FALSE;
                Ext->HotPackFinalizedOnDisk = FALSE;
                Ext->HotPackPostSealCount   = 0u;
            } else if (Ext->HotPackSealed) {
                for (ULONG i = 0u; i < req->extent_count && i < IC_MAX_COW_EXTENTS; ++i) {
                    if (IcRangeOverlapsHotPackExtents(Ext, req->extents[i].start_byte_offset, req->extents[i].length_bytes)) {
                        IcInvalidateSealedHotPackInWorker(Ext);
                        break;
                    }
                }
            }
            /* Single-use Consume-on-Load + Mandatory Finalization Gate: rejects any unfinalized pre-crash snapshot! */
            IC_RESULT r = ic_hotpack_load_ex(Ext->Cache, &Ext->DiskOps, req->extents, req->extent_count,
                                             IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN, &hr);
            if (resp) {
                resp->blocks_processed = hr.blocks_processed;
                resp->rejected_offline_modified = hr.rejected_offline_modified;
                resp->rejected_corrupt = hr.rejected_corrupt;
            }
            st = IcResultToNtStatus(r);
            break;
        }

        case IC_CMD_FLUSH_AND_INVALIDATE:
            IcResetSeqTracker(Ext);
            IcInvalidateSealedHotPackInWorker(Ext);
            InterlockedIncrement64(&Ext->WriteGen);
            st = IcResultToNtStatus(ic_cache_invalidate_clean(Ext->Cache));
            break;

        case IC_CMD_RESIZE_VOLUME:
            if (Cmd->UlonglongArg1 >= IC_SECTOR_SIZE) {
                IcResetSeqTracker(Ext);
                IcInvalidateSealedHotPackInWorker(Ext);
                InterlockedIncrement64(&Ext->WriteGen);
                st = IcResultToNtStatus(ic_cache_resize_volume(Ext->Cache, Cmd->UlonglongArg1));
                if (NT_SUCCESS(st)) {
                    Ext->VolumeBytes = Cmd->UlonglongArg1;
                }
            } else {
                st = STATUS_INVALID_PARAMETER;
            }
            break;

        case IC_CMD_REBALANCE_BUDGET: {
            if (!Ext->UserCustomMaxRam && Cmd->InPtr != NULL) {
                const IC_RAM_BUDGET *b = (const IC_RAM_BUDGET *)Cmd->InPtr;
                ic_u32 effTarget = (InterlockedCompareExchange(&Ext->LowMemShrunk, 0, 0) != 0)
                                   ? b->min_blocks : b->target_blocks;
                st = IcResultToNtStatus(ic_cache_set_limits(Ext->Cache, b->max_blocks, effTarget, b->min_blocks));
                Ext->MaxRamMb = (ULONG)(((ULONGLONG)b->max_blocks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                Ext->MinRamMb = (ULONG)(((ULONGLONG)b->min_blocks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
            }
            break;
        }

        case IC_CMD_APPLY_POWER_TIER:
            IcApplyPowerTierInWorker(Ext, Cmd->UlongArg1);
            break;

        case IC_CMD_PAUSE_VOLUME:
            IcPauseVolumeCleanly(Ext);
            break;

        case IC_CMD_SET_ML_MODEL: {
            const IC_ML_SET_MODEL_REQUEST *req = (const IC_ML_SET_MODEL_REQUEST *)Cmd->InPtr;
            if (!req) {
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            if ((req->set_mask & IC_ML_SET_MODEL) != 0u) {
                IC_RESULT mr = ic_cache_set_ml_model(Ext->Cache, &req->model);
                if (mr != IC_OK) {
                    st = IcResultToNtStatus(mr);
                    break;
                }
            } else if ((req->set_mask & IC_ML_RESET_DEFAULT) != 0u) {
                ic_cache_reset_ml_model(Ext->Cache);
            }
            if ((req->set_mask & IC_ML_SET_ENABLED) != 0u) {
                int en = (req->ml_enabled != 0u) ? 1 : 0;
                ic_cache_set_ml_enabled(Ext->Cache, en);
                InterlockedExchange(&Ext->MlEnabled, en);
            }
            st = STATUS_SUCCESS;
            break;
        }

        case IC_CMD_READ_ML_TRACE: {
            IC_ML_TRACE_RESPONSE *meta = (IC_ML_TRACE_RESPONSE *)Cmd->PtrArg1;
            IC_ML_TRACE_EVENT *evts = (IC_ML_TRACE_EVENT *)Cmd->OutPtr;
            Cmd->OutCount = ic_cache_read_ml_trace(Ext->Cache, evts, Cmd->UlongArg1, meta);
            if (meta != NULL) {
                meta->volume_id = Ext->VolumeId;
            }
            st = STATUS_SUCCESS;
            break;
        }

        case IC_CMD_GET_ML_STATS: {
            IC_ML_STATS *out = (IC_ML_STATS *)Cmd->OutPtr;
            ic_cache_get_ml_stats(Ext->Cache, out);
            if (out != NULL) {
                out->volume_id = Ext->VolumeId;
            }
            st = STATUS_SUCCESS;
            break;
        }

        default:
            st = STATUS_INVALID_PARAMETER;
            break;
    }

    Cmd->Status = st;
    KeSetEvent(&Cmd->DoneEvent, IO_DISK_INCREMENT, FALSE);
}

static void IcVolumeWorkerThread(PVOID Context) {
    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)Context;
    /* Priority 12 (above normal 8, safely below audio/video/DWM realtime threads >= 16) */
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY - 4);

    /*
     * Boot-Start Phase-0 Pre-NTFS CoW Crash Replay (strictly FIRST before dequeuing ANY IRP!):
     * Uses IC_COW_OPEN_RECOVER_ONLY so unformatted/stale regions perform ZERO disk writes!
     */
    if (Ext->Phase0CowArmed && Ext->Cache != NULL &&
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0) {
        Ext->Phase0CowArmed = FALSE;
        IC_RESULT cerr = IC_OK;
        IC_COW_LOG *bootCow = ic_cow_open(
            &Ext->DiskOps,
            Ext->VolumeBytes,
            &Ext->Phase0CowExtent,
            1u,
            IC_COW_OPEN_RECOVER_ONLY,
            &cerr
        );
        if (bootCow != NULL) {
            BOOLEAN hadPending = (ic_cow_pending_blocks(bootCow) > 0u) ? TRUE : FALSE;
            ic_cow_close(bootCow, 1);
            (void)IcLowerDiskFlush(Ext);
            if (hadPending) {
                InterlockedExchange(&Ext->EarlyCowReplayed, 1);
            }
        }
    }

    /* Boot-Start Phase-0 Early HotPack Preload: streams shutdown-finalized outer-track HotPack
     * sequentially into L1 RAM T2 ~10 seconds before services.exe / AnertiaSvc starts, using
     * single-use Consume-on-Load + Require-Finalized so stale/crashed snapshots NEVER replay! */
    if (Ext->EarlyHotPackArmed && Ext->Cache != NULL &&
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0) {
        Ext->EarlyHotPackArmed = FALSE;
        IC_HOTPACK_RESULT hpRes;
        RtlZeroMemory(&hpRes, sizeof(hpRes));
        IC_RESULT hpr = ic_hotpack_load_ex(
            Ext->Cache,
            &Ext->DiskOps,
            &Ext->EarlyHotPackExtent,
            1u,
            IC_HOTPACK_LOAD_CONSUME | IC_HOTPACK_LOAD_REQUIRE_FIN,
            &hpRes
        );
        if (hpr == IC_OK && hpRes.blocks_processed > 0u) {
            InterlockedExchange(&Ext->EarlyHotPackLoaded, 1);
        }
    }

    LARGE_INTEGER timeout;
    timeout.QuadPart = -10000000LL; /* 1000 ms periodic elevator & CoW destage heartbeat */
    ULONG idleTicks = 0;
    ULONGLONG lastBgTickMs = ic_now_ms();

    for (;;) {
        KeWaitForSingleObject(&Ext->WorkEvent, Executive, KernelMode, FALSE, &timeout);

        BOOLEAN didWork = FALSE;
        BOOLEAN stopNow = (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0) ? TRUE : FALSE;
        ULONG writeBatchCount = 0;

        for (;;) {
            PIRP nextIrp = NULL;
            IC_WORKER_CMD *nextCmd = NULL;
            IC_POPULATE_ITEM *nextPop = NULL;
            BOOLEAN yieldForAgedTick = FALSE;

            KIRQL oldIrql;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            if (!IsListEmpty(&Ext->ReadQueue)) {
                /* Priority 1: Interactive reads & prioritized paging writes ALWAYS preempt PopulateQueue! */
                PLIST_ENTRY e = RemoveHeadList(&Ext->ReadQueue);
                nextIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
                if (IoGetCurrentIrpStackLocation(nextIrp)->MajorFunction == IRP_MJ_READ) {
                    InterlockedDecrement(&Ext->PendingReads);
                    if (Ext->SpindleSlot >= 0) {
                        InterlockedDecrement(&g_Ic.DiskPendingReads[Ext->SpindleSlot]);
                    }
                }
            } else if (!IsListEmpty(&Ext->CmdQueue)) {
                /* Priority 2: Synchronous maintenance / IOCTL commands */
                PLIST_ENTRY e = RemoveHeadList(&Ext->CmdQueue);
                nextCmd = CONTAINING_RECORD(e, IC_WORKER_CMD, ListEntry);
            } else if (!IsListEmpty(&Ext->WriteQueue)) {
                /* Priority 3: During nonstop continuous write streams, yield briefly every >=1000 ms
                 * (leaving WorkEvent signaled!) so aged DeferWriteMs blocks still sweep on schedule. */
                if (!stopNow && writeBatchCount >= 256u && (ic_now_ms() - lastBgTickMs) >= 1000ULL) {
                    yieldForAgedTick = TRUE;
                } else {
                    PLIST_ENTRY e = RemoveHeadList(&Ext->WriteQueue);
                    nextIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
                    writeBatchCount++;
                }
            } else if (!IsListEmpty(&Ext->PopulateQueue)) {
                /* Priority 4: Pop AT MOST ONE populate item only when Read/Cmd/Write queues are empty
                 * so any newly arrived foreground read preempts remaining populate work immediately! */
                PLIST_ENTRY e = RemoveHeadList(&Ext->PopulateQueue);
                nextPop = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
                InterlockedDecrement(&Ext->PopulateQueued);
            } else {
                KeClearEvent(&Ext->WorkEvent);
            }
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

            if (yieldForAgedTick) {
                break;
            }
            if (nextIrp != NULL) {
                IcProcessSingleIrp(Ext, nextIrp);
                didWork = TRUE;
                continue;
            }
            if (nextCmd != NULL) {
                IcProcessWorkerCommand(Ext, nextCmd);
                didWork = TRUE;
                continue;
            }
            if (nextPop != NULL) {
                IcApplyAndRecyclePopulateItem(Ext, nextPop, TRUE);
                didWork = TRUE;
                continue;
            }
            break;
        }

        if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0) {
            /* Drain all in-flight async NCQ I/Os & free any staged/pending populate items before exit! */
            IcDrainAsyncIo(Ext);
            IcDiscardReadyReadAhead(Ext);
            IcDrainPopulateQueue(Ext, FALSE);
            IcFreePopulatePool(Ext);

            KIRQL oldIrql;
            BOOLEAN moreQueued;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            moreQueued = (!IsListEmpty(&Ext->ReadQueue) ||
                          !IsListEmpty(&Ext->CmdQueue) ||
                          !IsListEmpty(&Ext->WriteQueue) ||
                          !IsListEmpty(&Ext->PopulateQueue) ||
                          Ext->InflightAsyncReads != 0 ||
                          Ext->InflightAsyncWrites != 0) ? TRUE : FALSE;
            if (moreQueued) {
                KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
            }
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
            if (!moreQueued) {
                break;
            }
            continue;
        }

        /* Periodic / idle background tick:
         *   1. Runs on idle OR every >=1000 ms under continuous write load so DeferWriteMs age bound holds.
         *   2. Foreground-read grace window (500 ms): never steal the HDD head during active Q1 sequential
         *      read gaps unless DeferWriteMs (min 3000 ms) has elapsed since the last background tick!
         *   3. Skips immediately if ANY partition on this physical spindle has pending foreground reads
         *      or if this volume has active async NCQ reads/writes in flight!
         *   4. Non-blocking per-spindle lock serializes background elevator sweeps across C: + D: on Disk 0! */
        if (Ext->Cache != NULL &&
            InterlockedCompareExchange(&Ext->Paused, 0, 0) == 0 &&
            InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) == 0 &&
            InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) == 0) {
            ULONGLONG nowMs = ic_now_ms();
            ULONGLONG maxBgDeferMs = (Ext->DeferWriteMs > 3000ULL)
                                     ? (ULONGLONG)Ext->DeferWriteMs : 3000ULL;
            BOOLEAN inFgReadGrace = (Ext->LastForegroundReadMs != 0ULL &&
                                     nowMs >= Ext->LastForegroundReadMs &&
                                     (nowMs - Ext->LastForegroundReadMs) < 500ULL)
                                    ? TRUE : FALSE;
            BOOLEAN allowBgTick = (!inFgReadGrace ||
                                   (nowMs >= lastBgTickMs && (nowMs - lastBgTickMs) >= maxBgDeferMs))
                                  ? TRUE : FALSE;
            if (allowBgTick &&
                (!didWork || (nowMs - lastBgTickMs) >= 1000ULL) &&
                IcHasForegroundWaiters(Ext) == 0) {
                LONG slot = Ext->SpindleSlot;
                BOOLEAN gotSpindle = TRUE;
                if (slot >= 0) {
                    gotSpindle = (InterlockedCompareExchange(&g_Ic.DiskBgFlushBusy[slot], 1, 0) == 0)
                                 ? TRUE : FALSE;
                }
                if (gotSpindle) {
                    lastBgTickMs = nowMs;
                    idleTicks++;
                    if ((idleTicks % 5u) == 0) {
                        /* Catch silent \Device\VolMgrControl online shrinks in background too */
                        IcMaybeRefreshVolumeLengthInWorker(Ext);
                    }
                    (void)ic_cache_background_tick(Ext->Cache, 64u);
                    if (slot >= 0) {
                        InterlockedExchange(&g_Ic.DiskBgFlushBusy[slot], 0);
                    }
                }
            }
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS IcStartVolumeWorker(IC_VOLUME_EXT *Ext) {
    InterlockedExchange(&Ext->StopWorker, 0);
    HANDLE hThread = NULL;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = PsCreateSystemThread(
        &hThread,
        THREAD_ALL_ACCESS,
        &oa,
        NULL,
        NULL,
        IcVolumeWorkerThread,
        Ext
    );
    if (!NT_SUCCESS(st)) return st;

    st = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                   (PVOID *)&Ext->WorkerThreadObj, NULL);
    ZwClose(hThread);
    return st;
}

void IcStopVolumeWorker(IC_VOLUME_EXT *Ext) {
    if (!Ext || Ext->WorkerThreadObj == NULL) return;
    InterlockedExchange(&Ext->StopWorker, 1);
    KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
    KeWaitForSingleObject(Ext->WorkerThreadObj, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Ext->WorkerThreadObj);
    Ext->WorkerThreadObj = NULL;
}

NTSTATUS IcSubmitWorkerCommandSync(IC_VOLUME_EXT *Ext, IC_WORKER_CMD *Cmd) {
    if (!Ext || !Cmd || Ext->WorkerThreadObj == NULL ||
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    KeInitializeEvent(&Cmd->DoneEvent, NotificationEvent, FALSE);
    Cmd->Status = STATUS_UNSUCCESSFUL;

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0) {
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }
    InsertTailList(&Ext->CmdQueue, &Cmd->ListEntry);
    KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

    KeWaitForSingleObject(&Cmd->DoneEvent, Executive, KernelMode, FALSE, NULL);
    return Cmd->Status;
}

NTSTATUS IcFlushVolumeSync(IC_VOLUME_EXT *Ext, BOOLEAN DestageCow) {
    if (!Ext || Ext->WorkerThreadObj == NULL) return STATUS_SUCCESS;
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_FLUSH;
    cmd.BoolArg1 = DestageCow;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcShutdownVolumeSync(IC_VOLUME_EXT *Ext) {
    if (!Ext || Ext->WorkerThreadObj == NULL) return STATUS_SUCCESS;
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_SHUTDOWN_FLUSH;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcFlushAndInvalidateVolumeSync(IC_VOLUME_EXT *Ext) {
    if (!Ext || Ext->WorkerThreadObj == NULL) return STATUS_SUCCESS;
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_FLUSH_AND_INVALIDATE;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcPauseVolumeSync(IC_VOLUME_EXT *Ext) {
    if (!Ext || Ext->WorkerThreadObj == NULL) return STATUS_SUCCESS;
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_PAUSE_VOLUME;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcResizeVolumeSync(IC_VOLUME_EXT *Ext, ULONGLONG NewVolumeBytes) {
    if (!Ext || Ext->WorkerThreadObj == NULL || NewVolumeBytes < IC_SECTOR_SIZE) return STATUS_SUCCESS;
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_RESIZE_VOLUME;
    cmd.UlonglongArg1 = NewVolumeBytes;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

void IcFlushAllVolumesSync(BOOLEAN DestageCow) {
    IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
    ULONG n = 0;

    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        if (g_Ic.Volumes[i] != NULL &&
            InterlockedCompareExchange(&g_Ic.Volumes[i]->CachingActive, 0, 0) != 0) {
            if (NT_SUCCESS(IoAcquireRemoveLock(&g_Ic.Volumes[i]->RemoveLock, (PVOID)snapshot))) {
                snapshot[n++] = g_Ic.Volumes[i];
            }
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    for (ULONG i = 0; i < n; ++i) {
        (void)IcFlushVolumeSync(snapshot[i], DestageCow);
        IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
    }
}

void IcShutdownAllVolumesSync(void) {
    IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
    ULONG n = 0;

    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        if (g_Ic.Volumes[i] != NULL &&
            InterlockedCompareExchange(&g_Ic.Volumes[i]->CachingActive, 0, 0) != 0) {
            if (NT_SUCCESS(IoAcquireRemoveLock(&g_Ic.Volumes[i]->RemoveLock, (PVOID)snapshot))) {
                snapshot[n++] = g_Ic.Volumes[i];
            }
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    for (ULONG i = 0; i < n; ++i) {
        (void)IcShutdownVolumeSync(snapshot[i]);
        IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
    }
}

void IcAutoDetachCowOnControlCleanup(PFILE_OBJECT CtrlFileObj) {
    if (CtrlFileObj == NULL) return;

    IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
    ULONG n = 0;

    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        IC_VOLUME_EXT *v = g_Ic.Volumes[i];
        if (v != NULL &&
            InterlockedCompareExchange(&v->CachingActive, 0, 0) != 0 &&
            InterlockedCompareExchangePointer((PVOID volatile *)&v->CowOwnerCtrlFileObj, NULL, NULL) == CtrlFileObj) {
            if (NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snapshot))) {
                snapshot[n++] = v;
            }
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    BOOLEAN clearBootCow = FALSE;
    for (ULONG i = 0; i < n; ++i) {
        IC_WORKER_CMD cmd;
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.Type = IC_CMD_DETACH_COW;
        cmd.BoolArg1 = TRUE;        /* Flush L1 + destage all CoW entries to home LBAs before closing */
        cmd.PtrArg1  = CtrlFileObj; /* Detach only if CtrlFileObj is still the registered owner */
        (void)IcSubmitWorkerCommandSync(snapshot[i], &cmd);
        if (cmd.OutPtr != NULL) {
            ObDereferenceObject(cmd.OutPtr);
        }
        if (snapshot[i]->IsSystemBoot && cmd.BoolArg2) {
            clearBootCow = TRUE;
        }
        IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
    }
    /* Clear BootCowArmed=0 on caller PASSIVE_LEVEL thread AFTER worker detach completes (zero C: deadlock!) */
    if (clearBootCow) {
        IcClearBootCowArmedRegistry();
    }
}
