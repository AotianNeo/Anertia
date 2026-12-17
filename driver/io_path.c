#include <ntifs.h> /* ZwWaitForSingleObject */
#include "anertia_drv.h"
#include "flush_policy.h"
#include "async_ranges.h"
#include "activation.h"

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
    /* A successful but short transfer cannot satisfy the all-or-error
     * contract of the cache and journal block callbacks. */
    return NT_SUCCESS(st) && NT_SUCCESS(iosb.Status) && iosb.Information == (ULONG_PTR)len
           ? IC_OK : IC_ERR_IO;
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
    }
    if (NT_SUCCESS(st)) st = iosb.Status;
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

static NTSTATUS IcAsyncIoCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context);

static NTSTATUS IcPausedCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)Context;
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
    KIRQL irql;
    KeAcquireSpinLock(&ext->QueueLock, &irql);
    if (--ext->PausedIo == 0) KeSetEvent(&ext->PausedIoEmpty, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&ext->QueueLock, irql);
    IoReleaseRemoveLock(&ext->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

/* Command submission closes paused I/O admission under QueueLock. */
static void IcDrainPausedIo(IC_VOLUME_EXT *Ext) {
    KeWaitForSingleObject(&Ext->PausedIoEmpty, Executive, KernelMode, FALSE, NULL);
}

static void IcAccountPendingRead(IC_VOLUME_EXT *Ext, LONG Delta) {
    InterlockedExchangeAdd(&Ext->PendingReads, Delta);
    if (Ext->SpindleSlot >= 0)
        InterlockedExchangeAdd(&g_Ic.DiskPendingReads[Ext->SpindleSlot], Delta);
}

/* The read queue contains only reads that precede every pending write
 * and control fence. Once a fence exists, preserve arrival order. A failed
 * inline probe was admitted before that fence and retains its priority. */
static void IcEnqueueIoLocked(IC_VOLUME_EXT *Ext, PIRP Irp, BOOLEAN Probed) {
    BOOLEAN read = (IoGetCurrentIrpStackLocation(Irp)->MajorFunction == IRP_MJ_READ);
    IoMarkIrpPending(Irp);
    if (read) IcAccountPendingRead(Ext, 1);
    if (read && (Probed || (IsListEmpty(&Ext->WriteQueue) && IsListEmpty(&Ext->CmdQueue)))) {
        InsertTailList(&Ext->ReadQueue, &Irp->Tail.Overlay.ListEntry);
    } else {
        ++Ext->OrderedIssued;
        InsertTailList(&Ext->WriteQueue, &Irp->Tail.Overlay.ListEntry);
    }
    KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
}

static PIRP IcTakeIoLocked(IC_VOLUME_EXT *Ext, BOOLEAN Ordered) {
    PLIST_ENTRY list = Ordered ? &Ext->WriteQueue : &Ext->ReadQueue;
    PLIST_ENTRY entry = RemoveHeadList(list);
    PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
    if (Ordered) ++Ext->OrderedTaken;
    if (IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_READ) {
        ++Ext->IoStats.worker_reads;
        IcAccountPendingRead(Ext, -1);
    }
    return irp;
}

static BOOLEAN IcCommandReadyLocked(IC_VOLUME_EXT *Ext) {
    if (IsListEmpty(&Ext->CmdQueue)) return FALSE;
    IC_WORKER_CMD *cmd = CONTAINING_RECORD(Ext->CmdQueue.Flink, IC_WORKER_CMD, ListEntry);
    return Ext->OrderedTaken >= cmd->OrderedBefore;
}

/* Called with a read reference, at most APC_LEVEL. No wait, allocation of
 * child IRPs, cache mutation, or caller-buffer readback. Multiple readers
 * can traverse the same hash chains in parallel. */
static NTSTATUS IcInlineRead(IC_VOLUME_EXT *Ext, PIRP Irp, ULONGLONG off, ULONG len) {
    BOOLEAN hit = FALSE, bypass = FALSE;
    if (ic_cache_is_full_hit(Ext->Cache, off, len)) {
        PVOID dst = NULL;
        if (Irp->MdlAddress) {
            PMDL mdl = Irp->MdlAddress;
            if (mdl->Next == NULL && MmGetMdlByteCount(mdl) >= len)
                dst = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | g_IcMdlNoExecFlag);
        } else if ((Irp->Flags & IRP_BUFFERED_IO) != 0) {
            dst = Irp->AssociatedIrp.SystemBuffer;
        }
        if (dst != NULL) {
            ic_cache_copy_probed_hit(Ext->Cache, off, dst, len);
            hit = TRUE;
        }
    } else if (len >= 256u * 1024u && ic_cache_range_is_clean_disk(Ext->Cache, off, len)) {
        bypass = TRUE;
    }

    KIRQL irql;
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    LONG slot = bypass ? IcTryAcquireAsyncSlotLocked(Ext, off, len, FALSE) : -1;
    if (slot >= 0) ++Ext->IoStats.inline_bypasses;
    else if (hit) ++Ext->IoStats.inline_hits;
    else IcEnqueueIoLocked(Ext, Irp, TRUE);

    /* Publish the lower I/O slot or queue entry before allowing mutation.
     * The worker cannot race the copy or reclaim the cache until this point. */
    if (ic_epoch_leave(&Ext->ReadEpoch, off, hit || slot >= 0 ? len : 0u, slot >= 0))
        KeSetEvent(&Ext->EpochEmpty, IO_NO_INCREMENT, FALSE);
    if (Ext->ReadEpoch.used == IC_READ_NOTE_CAPACITY)
        KeSetEvent(&Ext->WorkEvent, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&Ext->QueueLock, irql);

    if (slot >= 0) {
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, IcAsyncIoCompletion, &Ext->AsyncReadSlots[slot], TRUE, TRUE, TRUE);
        return IoCallDriver(Ext->LowerDeviceObject, Irp);
    }
    if (!hit) return STATUS_PENDING;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = len;
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
    IoCompleteRequest(Irp, IO_DISK_INCREMENT);
    return STATUS_SUCCESS;
}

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

    /* A permanently bypassed SSD cannot gain a cache on a later probe.
     * Keep the standard RemoveLock completion, no cache lock or write counter. */
    if (ReadAcquire(&Ext->PermanentBypass) && !ReadAcquire(&Ext->Removing))
        return IcPassThroughIrpReleaseRemoveLock(Ext, Irp);

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (Ext->Removing) {
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        Irp->IoStatus.Status = STATUS_DELETE_PENDING;
        Irp->IoStatus.Information = 0;
        IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_DELETE_PENDING;
    }
    /* A late probe may follow unfiltered traffic. Never start journal
     * replay after an earlier read/write, and finish direct writes before
     * the newly activated worker can cache their LBA range. */
    if (!Ext->CachingActive && sp->MajorFunction != IRP_MJ_FLUSH_BUFFERS)
        Ext->BeforeCacheIo = TRUE;
    if (Ext->CachingActive ? Ext->StopWorker : sp->MajorFunction != IRP_MJ_WRITE) {
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        return IcPassThroughIrpReleaseRemoveLock(Ext, Irp);
    }
    if (!Ext->CachingActive || (Ext->Paused && !Ext->PausedQueueOnly)) {
        if (++Ext->PausedIo == 1) KeClearEvent(&Ext->PausedIoEmpty);
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, IcPausedCompletion, Ext, TRUE, TRUE, TRUE);
        return IoCallDriver(Ext->LowerDeviceObject, Irp);
    }
    if (sp->MajorFunction == IRP_MJ_READ && oldIrql <= APC_LEVEL &&
        !(sp->Flags & SL_OVERRIDE_VERIFY_VOLUME) && !Ext->Paused &&
        !Ext->StoppingCache && Ext->ReadEpoch.open &&
        IsListEmpty(&Ext->ReadQueue) && IsListEmpty(&Ext->WriteQueue) &&
        IsListEmpty(&Ext->CmdQueue)) {
        ULONGLONG off = (ULONGLONG)sp->Parameters.Read.ByteOffset.QuadPart;
        ULONG len = sp->Parameters.Read.Length;
        if (!IcRangeBusyLocked(Ext, off, len, FALSE) &&
            ic_epoch_try_enter(&Ext->ReadEpoch, len)) {
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
            return IcInlineRead(Ext, Irp, off, len);
        }
    }
    IcEnqueueIoLocked(Ext, Irp, FALSE);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    return STATUS_PENDING;
}

/* ==================== Chained-MDL & Zero-Readback Safety Helpers ==================== */

static BOOLEAN IcIrpHasSingleContiguousMdl(PIRP Irp, ULONG Len) {
    if (Irp->MdlAddress == NULL) {
        return ((Irp->Flags & IRP_BUFFERED_IO) != 0 && Irp->AssociatedIrp.SystemBuffer != NULL) ? TRUE : FALSE;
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
        if (!(Irp->Flags & IRP_BUFFERED_IO) || Irp->AssociatedIrp.SystemBuffer == NULL) return FALSE;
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
        PVOID dst = MmGetSystemAddressForMdlSafe(m, Priority | g_IcMdlNoExecFlag);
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
        if (!(Irp->Flags & IRP_BUFFERED_IO) || Irp->AssociatedIrp.SystemBuffer == NULL) return FALSE;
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
        PVOID src = MmGetSystemAddressForMdlSafe(m, Priority | g_IcMdlNoExecFlag);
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
    }
    if (NT_SUCCESS(st)) st = Irp->IoStatus.Status;
    *OutInfo = Irp->IoStatus.Information;
    return st;
}

/* ==================== Async Pass-Through & Private-Bounce Populate ==================== */

/* One packet owns the private DMA buffer, MDL + PFN storage, child IRP and
 * completion context. Only our driver-allocated IRP may ever be reused. */
typedef struct _IC_POPULATE_ITEM {
    LIST_ENTRY     ListEntry;
    IC_VOLUME_EXT *Ext;
    PIRP           ChildIrp;
    PIRP           OrigIrp;        /* NULL for read-ahead */
    LONG           ReadSlot;
    ULONG          RaSlot;
    BOOLEAN        RaLockHeld;
    CCHAR          StackSize;
    ULONG          Bucket;
    ULONGLONG      Offset;
    ULONG          Length;
    LONG64         WriteGen;
    UCHAR         *Data;
    MDL            ChildMdl;
    PFN_NUMBER     PageFrames[IC_POPULATE_MAX_BYTES / PAGE_SIZE + 1u];
} IC_POPULATE_ITEM;

static const ULONG IcPacketBytes[IC_POPULATE_BUCKETS] = {4096u, 65536u, IC_POPULATE_MAX_BYTES};
/* At most 1.625 MiB of idle payload memory per volume. */
static const ULONG IcPacketLimit[IC_POPULATE_BUCKETS] = {32u, 8u, 8u};

static void IcDestroyReadPacket(IC_POPULATE_ITEM *Item) {
    if (Item->ChildIrp != NULL) {
        Item->ChildIrp->MdlAddress = NULL;
        IoFreeIrp(Item->ChildIrp);
    }
    ic_free(Item->Data, IC_DRV_POOL_TAG);
    ic_free(Item, IC_DRV_POOL_TAG);
}

/* Account inline reads through their epoch notes. A volume's worker is
 * the only writer. Explicit pure ARC mode leaves scan bypass disabled. */
static void IcObserveReadForScan(IC_VOLUME_EXT *Ext, ULONG Len, BOOLEAN FullHit) {
    if (!Ext->MlEnabled) return;
    ULONGLONG now = Ext->LastForegroundReadMs;
    ULONGLONG capacity = Ext->ReadWindow.Capacity;
    if (capacity == 0 || Ext->ReadWindow.Tick != now / IC_SCAN_TICK_MS) {
        IC_STATS stats;
        ic_cache_get_stats(Ext->Cache, &stats);
        capacity = (ULONGLONG)stats.target_blocks * IC_BLOCK_SIZE;
    }
    (void)IcReadWindowPush(&Ext->ReadWindow, now, Len, FullHit ? Len : 0u, capacity);
}

static void IcResetSeqTracker(IC_VOLUME_EXT *Ext) {
    if (!Ext) return;
    Ext->SeqNextOff = 0ULL;
    Ext->SeqLastLen = 0u;
    Ext->SeqStreak  = 0u;
    IcDiscardReadyReadAhead(Ext);
}

static IC_POPULATE_ITEM *IcTakeReadPacket(IC_VOLUME_EXT *Ext, ULONG Bucket) {
    IC_POPULATE_ITEM *item = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (!IsListEmpty(&Ext->FreePopulateList[Bucket])) {
        PLIST_ENTRY e = RemoveHeadList(&Ext->FreePopulateList[Bucket]);
        item = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
        Ext->FreePopulateCount[Bucket]--;
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    return item;
}

static IC_POPULATE_ITEM *IcAllocPopulateItem(IC_VOLUME_EXT *Ext, ULONG Len) {
    if (!Ext || !Ext->LowerDeviceObject || !Len || Len > IC_POPULATE_MAX_BYTES ||
        Ext->LowMemShrunk || Ext->Removing || Ext->StopWorker) return NULL;

    ULONG bucket = Len <= IcPacketBytes[0] ? 0u : (Len <= IcPacketBytes[1] ? 1u : 2u);
    CCHAR depth = Ext->LowerDeviceObject->StackSize;
    if (depth < 1 || depth >= 126) return NULL;
    /* Extra stack location for final ownership transfer after DMA completion. */
    CCHAR stackSize = (CCHAR)(depth + 1);
    IC_POPULATE_ITEM *item = IcTakeReadPacket(Ext, bucket);
    if (item && item->StackSize != stackSize) {
        IcDestroyReadPacket(item);
        item = NULL;
    }
    if (!item) {
        item = (IC_POPULATE_ITEM *)ic_alloc_zero(sizeof(*item), IC_DRV_POOL_TAG);
        if (!item) return NULL;
        item->Data = (UCHAR *)ic_alloc_uninit(IcPacketBytes[bucket], IC_DRV_POOL_TAG);
        item->ChildIrp = IoAllocateIrp(stackSize, FALSE);
        if (!item->Data || !item->ChildIrp) {
            IcDestroyReadPacket(item);
            return NULL;
        }
        item->Ext = Ext;
        item->StackSize = stackSize;
        item->Bucket = bucket;
        ++Ext->IoStats.packet_allocations;
    } else {
        ++Ext->IoStats.packet_reuses;
        IoReuseIrp(item->ChildIrp, STATUS_NOT_SUPPORTED);
    }
    /* Own storage, never an IoAllocateMdl descriptor. Rebuild to the exact
     * payload size when different request lengths share a bucket. */
    if (item->Length != Len) {
        MmInitializeMdl(&item->ChildMdl, item->Data, Len);
        MmBuildMdlForNonPagedPool(&item->ChildMdl);
        item->Length = Len;
    }
    item->OrigIrp = NULL;
    item->ChildIrp->MdlAddress = &item->ChildMdl;
    item->ChildIrp->Flags = IRP_NOCACHE;
    item->ChildIrp->Tail.Overlay.Thread = PsGetCurrentThread();
    return item;
}

static void IcFreePopulateItem(IC_VOLUME_EXT *Ext, IC_POPULATE_ITEM *Item) {
    if (!Item) return;
    BOOLEAN recycled = FALSE;
    ULONG bucket = Item->Bucket;
    if (Item->RaLockHeld) {
        /* Ready read-ahead carries its removal tag through consumption.
         * The worker drains both ready items and the populate queue on stop. */
        Item->RaLockHeld = FALSE;
        IoReleaseRemoveLock(&Ext->RemoveLock, Item->ChildIrp);
    }
    Item->ChildIrp->MdlAddress = NULL;
    Item->OrigIrp = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (!Ext->StopWorker && !Ext->Removing && !Ext->LowMemShrunk &&
        Ext->FreePopulateCount[bucket] < IcPacketLimit[bucket]) {
        InsertHeadList(&Ext->FreePopulateList[bucket], &Item->ListEntry);
        Ext->FreePopulateCount[bucket]++;
        recycled = TRUE;
    }
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    if (!recycled) IcDestroyReadPacket(Item);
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
    for (ULONG b = 0u; b < IC_POPULATE_BUCKETS; ++b) {
        IC_POPULATE_ITEM *item;
        while ((item = IcTakeReadPacket(Ext, b)) != NULL) {
            IcDestroyReadPacket(item);
        }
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

static NTSTATUS IcAsyncIoCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_ASYNC_IO_SLOT *slot = (IC_ASYNC_IO_SLOT *)Context;
    IC_VOLUME_EXT *Ext = slot->Ext;
    IcReleaseAsyncSlot(Ext, slot->IsWrite, slot->Index);
    /* The slot can be reused immediately. Do not touch it below this line. */
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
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
    LONG idx = IcTryAcquireAsyncSlot(Ext, Offset, Length, IsWrite);
    if (idx < 0) return FALSE;
    IC_ASYNC_IO_SLOT *slot = IsWrite ? &Ext->AsyncWriteSlots[idx] : &Ext->AsyncReadSlots[idx];
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, IcAsyncIoCompletion, slot, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Ext->LowerDeviceObject, Irp);
    return TRUE;
}

/* DMA completion copies data in one direction only. No packet can be
 * published to another CPU until this callback has returned. */
static NTSTATUS IcReceiveReadData(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_POPULATE_ITEM *item = (IC_POPULATE_ITEM *)Context;
    Irp->MdlAddress = NULL;
    if (NT_SUCCESS(Irp->IoStatus.Status)) {
        ULONG_PTR n = Irp->IoStatus.Information;
        if (n > item->Length) {
            Irp->IoStatus.Status = STATUS_DEVICE_DATA_ERROR;
            Irp->IoStatus.Information = 0;
        } else if (item->OrigIrp && n &&
                   !IcCopyToIrpBuffer(item->OrigIrp, item->Data, (ULONG)n, LowPagePriority) &&
                   !IcCopyToIrpBuffer(item->OrigIrp, item->Data, (ULONG)n, NormalPagePriority)) {
            Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
            Irp->IoStatus.Information = 0;
        }
    }
    /* This intermediate callback has a real stack frame reserved by
     * IoAllocateIrp(depth + 1) and IoSetNextIrpStackLocation below. Propagate
     * pending to our private finalizer only. The finalizer has no higher
     * caller frame and returns STATUS_MORE_PROCESSING_REQUIRED. */
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
    return STATUS_CONTINUE_COMPLETION;
}

/* Install a private finalizer above IcReceiveReadData. The finalizer stops
 * unwinding and never touches a packet once published to the worker. */
static void IcSendReadPacket(IC_POPULATE_ITEM *Item, UCHAR Flags, PIO_COMPLETION_ROUTINE Finish) {
    PIRP irp = Item->ChildIrp;
    IoSetCompletionRoutine(irp, Finish, Item, TRUE, TRUE, TRUE);
    IoSetNextIrpStackLocation(irp);
    IoGetCurrentIrpStackLocation(irp)->DeviceObject = Item->Ext->Self;
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(irp);
    next->MajorFunction = IRP_MJ_READ;
    next->Flags = Flags;
    next->Parameters.Read.Length = Item->Length;
    next->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)Item->Offset;
    IoSetCompletionRoutine(irp, IcReceiveReadData, Item, TRUE, TRUE, TRUE);
    (void)IoCallDriver(Item->Ext->LowerDeviceObject, irp);
}

static NTSTATUS IcAsyncBounceCompletion(PDEVICE_OBJECT DeviceObject, PIRP ChildIrp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_POPULATE_ITEM *item = (IC_POPULATE_ITEM *)Context;
    LONG readSlot = item->ReadSlot;
    IC_VOLUME_EXT *Ext = item->Ext;
    PIRP origIrp = item->OrigIrp;
    origIrp->IoStatus = ChildIrp->IoStatus;
    BOOLEAN queued = FALSE;
    if (NT_SUCCESS(origIrp->IoStatus.Status) && origIrp->IoStatus.Information == item->Length) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (!Ext->StopWorker && !Ext->Removing && !Ext->LowMemShrunk &&
            Ext->PopulateQueued < IC_MAX_POPULATE_QUEUED &&
            InterlockedCompareExchange64(&Ext->WriteGen, 0, 0) == item->WriteGen) {
            InsertTailList(&Ext->PopulateQueue, &item->ListEntry);
            InterlockedIncrement(&Ext->PopulateQueued);
            KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
            queued = TRUE;
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }
    if (!queued) IcFreePopulateItem(Ext, item);
    IcReleaseAsyncSlot(Ext, FALSE, readSlot);
    IoReleaseRemoveLock(&Ext->RemoveLock, origIrp);
    IoCompleteRequest(origIrp, IO_DISK_INCREMENT);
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

    IC_POPULATE_ITEM *item = IcAllocPopulateItem(Ext, Length);
    if (!item) return FALSE;
    item->ReadSlot = IcTryAcquireAsyncSlot(Ext, Offset, Length, FALSE);
    if (item->ReadSlot < 0) {
        IcFreePopulateItem(Ext, item);
        return FALSE;
    }
    item->Offset = Offset;
    item->WriteGen = WriteGen;
    item->OrigIrp = OrigIrp;
    UCHAR flags = (UCHAR)(IoGetCurrentIrpStackLocation(OrigIrp)->Flags & SL_OVERRIDE_VERIFY_VOLUME);
    IcSendReadPacket(item, flags, IcAsyncBounceCompletion);
    return TRUE;
}

/* ==================== 2-Slot Back-to-Back Async Sequential Read-Ahead (32..128 KiB) ==================== */

static NTSTATUS IcAsyncReadAheadCompletion(PDEVICE_OBJECT DeviceObject, PIRP ChildIrp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_POPULATE_ITEM *item = (IC_POPULATE_ITEM *)Context;
    IC_VOLUME_EXT *Ext = item->Ext;
    ULONG slot = item->RaSlot;
    ULONG expectedLen = item->Length;
    LONG64 snapGen = item->WriteGen;
    NTSTATUS finalStatus = ChildIrp->IoStatus.Status;
    ULONG_PTR finalInfo = ChildIrp->IoStatus.Information;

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
        IcSignalAsyncCompletionLocked(Ext);
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    }

    if (!staged) {
        /* The in-flight counter is released. No further extension access. */
        IoReleaseRemoveLock(&Ext->RemoveLock, ChildIrp);
        IcDestroyReadPacket(item);
    }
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
    if (Ext->ReadWindow.Active || Ext->SeqStreak < 2u || Len < (32u * 1024u) || Len > IC_POPULATE_MAX_BYTES) return;
    if (InterlockedCompareExchange(&Ext->PendingReads, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0 ||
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

        IC_POPULATE_ITEM *item = IcAllocPopulateItem(Ext, Len);
        if (!item) break;
        if (!NT_SUCCESS(IoAcquireRemoveLock(&Ext->RemoveLock, item->ChildIrp))) {
            IcFreePopulateItem(Ext, item);
            break;
        }
        item->RaLockHeld = TRUE;
        BOOLEAN claimed = FALSE;
        {
            KIRQL oldIrql;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            if (Ext->PendingReads == 0 &&
                InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0 &&
                InterlockedCompareExchange(&Ext->Removing, 0, 0) == 0 &&
                InterlockedCompareExchange(&Ext->Paused, 0, 0) == 0 &&
                !IcRangeBusyLocked(Ext, raOff, Len, FALSE) &&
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
            IcFreePopulateItem(Ext, item);
            break;
        }
        item->Offset = raOff;
        item->WriteGen = snapGen;
        item->RaSlot = (ULONG)freeSlot;
        IcSendReadPacket(item, 0u, IcAsyncReadAheadCompletion);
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

/* Large or memory-pressure I/O that could overlap dirty data. Retire
 * redirects before direct access. A failing lower write may still modify
 * some sectors, so invalidate the clean copy before submission. */
static NTSTATUS IcForwardAfterStrictFlush(IC_VOLUME_EXT *Ext, PIRP Irp, ULONGLONG Offset,
                                          ULONG Length, ULONG_PTR *Info) {
    IcDrainAsyncIo(Ext);
    IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
    if (fr != IC_OK) return IcResultToNtStatus(fr);
    if (IoGetCurrentIrpStackLocation(Irp)->MajorFunction == IRP_MJ_WRITE)
        ic_cache_invalidate_clean_range(Ext->Cache, Offset, Length);
    return IcForwardSyncPassThrough(Ext, Irp, Info);
}

static void IcProcessSingleIrp(IC_VOLUME_EXT *Ext, PIRP Irp) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    if (Ext->Removing && !Ext->CachingActive) {
        status = STATUS_DELETE_PENDING;
        goto complete_irp;
    }
    if (Ext->Paused) {
        /* Paused requests behind a control fence must remain ordered. */
        status = IcForwardSyncPassThrough(Ext, Irp, &info);
        goto complete_irp;
    }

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

            /* Independent reads can reach the lower NCQ queue while writes run. */
            IcWaitForRange(Ext, off, len, FALSE);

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
            if (len >= (256u * 1024u) && !ic_cache_is_full_hit(Ext->Cache, off, len) &&
                ic_cache_range_is_clean_disk(Ext->Cache, off, len)) {
                if (IcForwardAsyncPassThrough(Ext, Irp, off, len, FALSE)) {
                    IcObserveReadForScan(Ext, len, FALSE);
                    ic_cache_record_async_read_bypass(Ext->Cache, off, len, 0);
                    return; /* IcAsyncIoCompletion completes IRP & releases RemoveLock */
                }
                /* The clean range is already fenced. A full read table needs
                 * only a synchronous lower transfer, not a volume-wide wait. */
                status = IcForwardSyncPassThrough(Ext, Irp, &info);
                IcObserveReadForScan(Ext, len, FALSE);
                ic_cache_record_async_read_bypass(Ext->Cache, off, len, 0);
                goto complete_irp;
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
                        IcObserveReadForScan(Ext, len, FALSE);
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
            BOOLEAN fullHit = ic_cache_is_full_hit(Ext->Cache, off, len) ? TRUE : FALSE;
            IcObserveReadForScan(Ext, len, fullHit);
            if (fullHit) {
                if (singleContig) {
                    PVOID flatBuf = (Irp->MdlAddress != NULL)
                                    ? MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | g_IcMdlNoExecFlag)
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

            /* Clean misses. Scans, large requests and chained MDLs go
             * straight to disk. For other requests the ML admission gate
             * can bypass the private read packet before allocation. */
            if (ic_cache_range_is_clean_disk(Ext->Cache, off, len)) {
                /* Scan misses use the tracked original-IRP path below. */
                if (!Ext->ReadWindow.Active && len <= IC_POPULATE_MAX_BYTES && singleContig) {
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
                    if (Ext->ReadWindow.Active && len <= IC_POPULATE_MAX_BYTES && singleContig)
                        ++Ext->IoStats.scan_bypasses;
                    ic_cache_record_async_read_bypass(Ext->Cache, off, len, 0);
                    return; /* Pure uncached pass-through: NEVER reads OrigIrp->MdlAddress! */
                }
            }

            /* 4. Sync Fallback (partial dirty L1 hit / active CoW redirect / unaligned read / OOM):
             *    ALWAYS DMA into private NonPagedPoolNx bounce (100% immune to MmDummyPage, user TOCTOU,
             *    chained MDLs, and Driver Verifier MmBuildMdlForNonPagedPool rules!). */
            IcWaitForCacheRead(Ext, off, len);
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
                    status = IcForwardAfterStrictFlush(Ext, Irp, off, len, &info);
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

            /* Fence overlapping reads (including read-ahead) and older writes.
             * The generation change above prevents a delayed populate from
             * resurrecting pre-write data after this check. */
            IcWaitForRange(Ext, off, len, TRUE);

            ULONGLONG volBytes = ic_cache_volume_bytes(Ext->Cache);
            if (off > volBytes || (ULONGLONG)len > volBytes - off) {
                /* Online extend via \Device\VolMgrControl: re-query lower partition size seamlessly */
                IcDrainAsyncIo(Ext);
                IcMaybeRefreshVolumeLengthInWorker(Ext);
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
                /* The worker owns admission and already waited for conflicts.
                 * Preserve the original write flags if all slots are busy. */
                status = IcForwardSyncPassThrough(Ext, Irp, &info);
                goto complete_irp;
            }

            /* 2. Sync write. The worker still owns the cache, and the exact
             * target range was fenced above. Global barriers drain separately. */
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
                    status = IcForwardAfterStrictFlush(Ext, Irp, off, len, &info);
                }
            } else if (isBypassWrite || !aligned) {
                /* Large bypass write (> 256 KiB, e.g., >= 1 MiB write-around overlapping dirty L1/CoW):
                 * strictly flush dirty L1 + destage CoW first, then forward ORIGINAL IRP directly (zero large alloc!). */
                status = IcForwardAfterStrictFlush(Ext, Irp, off, len, &info);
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
                    status = IcForwardAfterStrictFlush(Ext, Irp, off, len, &info);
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
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
    IoCompleteRequest(Irp, IO_DISK_INCREMENT);
}

/* A pause is a command fence. The worker has drained all previous lower
 * I/O and closed its read epoch. Leave subsequent requests in queue order. */
static NTSTATUS IcPauseVolumeCleanly(IC_VOLUME_EXT *Ext) {
    if (Ext->Paused) return STATUS_SUCCESS;
    IcResetSeqTracker(Ext);
    InterlockedIncrement64(&Ext->WriteGen);
    IC_RESULT fr = ic_cache_invalidate_clean(Ext->Cache);
    if (fr != IC_OK) return IcResultToNtStatus(fr);

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    Ext->PausedQueueOnly = 1;
    InterlockedExchange(&Ext->Paused, 1);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    return STATUS_SUCCESS;
}

static NTSTATUS IcResumeVolumeCleanly(IC_VOLUME_EXT *Ext) {
    if (!Ext->Paused) return STATUS_SUCCESS;
    /* Admission was closed at command submission. A failed resume keeps the
     * volume paused and the worker forwards queued requests in order. */
    NT_ASSERT(Ext->PausedQueueOnly && !Ext->PausedIo);
    IcResetSeqTracker(Ext);
    InterlockedIncrement64(&Ext->WriteGen);
    IC_RESULT fr = ic_cache_invalidate_clean(Ext->Cache);
    if (fr != IC_OK) return IcResultToNtStatus(fr);

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    InterlockedExchange(&Ext->Paused, 0);
    Ext->PausedQueueOnly = 0;
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    return STATUS_SUCCESS;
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
    if (IcRequireNoLogWriteThrough(Ext, mode)) {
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
        /* Default application flush commits the pinned journal and requests
         * a hardware flush. Explicit strict mode writes to home locations. */
        BOOLEAN honor = IcUseStrictAppFlush(Ext, baseDefer);
        Ext->DeferWriteMs  = baseDefer;
        Ext->HonorAppFlush = honor;
        ic_cache_update_defer_ms(Ext->Cache, baseDefer, honor ? 1u : 0u);
        return;
    }

    /* Tier 1 (IC_POWER_TIER_BATTERY_OK): 15000 ms defer-write with CoW (or explicit PowerPolicyMode=1) */
    {
        ULONG deferMs = Ext->UserCustomDefer ? Ext->UserDeferWriteMs : g_Ic.RegDeferWriteMs;
        BOOLEAN honor = IcUseStrictAppFlush(Ext, deferMs);
        Ext->DeferWriteMs  = deferMs;
        Ext->HonorAppFlush = honor;
        ic_cache_update_defer_ms(Ext->Cache, deferMs, honor ? 1u : 0u);
    }
}

/* Both initial and idle preloads should yield to writes, flushes and
 * maintenance as well as local and cross-partition foreground reads.
 * WorkEvent may still be set by the load command itself, so check the
 * actual queues under the lock before abandoning the index read. */
static int IcYieldHotHints(void *Context) {
    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)Context;
    if (ext->StopWorker || ext->StoppingCache || ext->Removing || ext->LowMemShrunk ||
        ext->Paused || IcHasForegroundWaiters(ext)) return 1;
    if (!KeReadStateEvent(&ext->WorkEvent)) return 0;
    KIRQL irql;
    KeAcquireSpinLock(&ext->QueueLock, &irql);
    int busy = !IsListEmpty(&ext->ReadQueue) || !IsListEmpty(&ext->WriteQueue) ||
               !IsListEmpty(&ext->CmdQueue);
    KeReleaseSpinLock(&ext->QueueLock, irql);
    return busy;
}

static IC_RESULT IcLoadHotHints(IC_VOLUME_EXT *ext, const IC_COW_EXTENT *extents,
                                ic_u32 count, IC_HOTPACK_RESULT *result) {
    IC_DISK_OPS ops = ext->DiskOps;
    ops.has_foreground_waiters = IcYieldHotHints;
    return ic_hotpack_load_ex(ext->Cache, &ops, extents, count,
                              IC_HOTPACK_LOAD_LBA_HINTS | IC_HOTPACK_LOAD_REQUIRE_FIN, result);
}

static void IcProcessWorkerCommand(IC_VOLUME_EXT *Ext, IC_WORKER_CMD *Cmd) {
    NTSTATUS st = STATUS_SUCCESS;

    /* A paused volume can still have direct writes in flight. Do not let
     * a flush, resume, or queued request behind this command overtake them. */
    if (Ext->Paused) IcDrainPausedIo(Ext);

    /* Drain all in-flight async NCQ reads/writes & pending populates before ANY state-mutating command! */
    if (Cmd->Type != IC_CMD_GET_STATS &&
        Cmd->Type != IC_CMD_GET_BOOT_TRACE &&
        Cmd->Type != IC_CMD_READ_ML_TRACE &&
        Cmd->Type != IC_CMD_GET_IO_STATS &&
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
            ic_cache_cancel_hot_hints(Ext->Cache);
            IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
            st = IcResultToNtStatus(fr);
            break;
        }

        case IC_CMD_SET_POLICY: {
            const IC_POLICY_REQUEST *req = (const IC_POLICY_REQUEST *)Cmd->InPtr;
            if (req->set_mask & IC_POLICY_COW_FALLBACK) {
                IcUpdateCowFallback(Ext);
                if (Ext->CowFailureWriteThrough) {
                    IcApplyPowerTierInWorker(Ext, (ULONG)InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0));
                    st = IcResultToNtStatus(ic_cache_flush(Ext->Cache, 1, 1));
                }
                break;
            }
            if (req->set_mask & IC_POLICY_SET_PAUSED) {
                st = req->paused ? IcPauseVolumeCleanly(Ext) : IcResumeVolumeCleanly(Ext);
                if (!NT_SUCCESS(st)) break;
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
            /* The caller applies memory policy once across the whole pool.
             * Never submit a synchronous sibling command from a worker. */
            break;
        }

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
            const BOOLEAN validateOnly = req->flags == IC_COW_ATTACH_VALIDATE_ONLY;
            const BOOLEAN prepareOnly = req->flags == IC_COW_ATTACH_PREPARE_ONLY;
            if (Ext->CowLog != NULL) {
                /* Never replace an active owner's journal behind its back. */
                st = STATUS_DEVICE_BUSY;
                break;
            }
            if (req->extent_count != 1u || req->format_fresh != 0u) {
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            if (!Ext->IsSystemBoot || Ext->Paused || (prepareOnly && Ext->EarlyCowUnavailable)) {
                st = STATUS_INVALID_DEVICE_STATE;
                break;
            }
            /* On a mounted volume valid pending segments require offline
             * recovery. A live attach must never replay older data over NTFS. */
            if (!validateOnly) {
                IC_RESULT fr = ic_cache_prepare_cow_attach(Ext->Cache, &req->extents[0]);
                if (fr != IC_OK) {
                    st = IcResultToNtStatus(fr);
                    break;
                }
            }
            IC_RESULT cerr = IC_OK;
            IC_COW_OPEN_MODE openMode = prepareOnly ? IC_COW_OPEN_PREPARE_STAGED : IC_COW_OPEN_ATTACH_CLEAN;
            IC_COW_LOG *cow = ic_cow_open(&Ext->DiskOps, Ext->VolumeBytes, req->extents, req->extent_count,
                                          openMode, &cerr);
            if (cow == NULL) {
                st = IcResultToNtStatus(cerr);
                break;
            }
            if (validateOnly || prepareOnly) {
                ic_cow_close(cow, 0);
                break;
            }
            Ext->CowLog = cow;
            IcUpdateCowFallback(Ext);
            ic_cache_set_cow_log(Ext->Cache, cow);
            InterlockedExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, Cmd->PtrArg1);
            InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, Cmd->PtrArg2);
            /* A clean, pinned live journal resolves the warning. VALIDATE_ONLY
             * and PREPARE_ONLY never transfer ownership and must not clear it. */
            if (Ext->CowBackingFileObj) InterlockedExchange(&Ext->EarlyCowUnavailable, 0);
            IcApplyPowerTierInWorker(Ext, (ULONG)InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0));
            break;
        }

        case IC_CMD_DETACH_COW: {
            if (Cmd->PtrArg1 != NULL && Ext->CowOwnerCtrlFileObj != (PFILE_OBJECT)Cmd->PtrArg1) {
                /* Conditional cleanup detach: another handle (or explicit detach) already owns/cleared CoW */
                break;
            }
            if (Ext->CowLog != NULL) {
                /* The old optional no-flush detach could discard redirects.
                 * Keep the log and file reference on error for a later retry. */
                IC_RESULT fr = ic_cache_flush(Ext->Cache, 1, 1);
                if (fr != IC_OK) {
                    st = IcResultToNtStatus(fr);
                    if (Cmd->PtrArg1 != NULL) {
                        /* Cleanup ends the owner handle's lifetime. */
                        InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, NULL);
                    }
                    break;
                }
                ic_cache_set_cow_log(Ext->Cache, NULL);
                ic_cow_close(Ext->CowLog, 0);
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
                if (resp) RtlZeroMemory(resp, sizeof(*resp));
                st = STATUS_INVALID_DEVICE_STATE;
                break;
            }
            IC_HOTPACK_RESULT hr;
            RtlZeroMemory(&hr, sizeof(hr));
            /* Finish all container writes while the synchronous caller still
             * pins the mapping. Never update these extents on a later I/O. */
            IC_RESULT r = ic_hotpack_save_hints(Ext->Cache, &Ext->DiskOps, req->extents,
                req->extent_count, req->anchor_offsets, req->anchor_count, &hr);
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
            if (Ext->LowMemShrunk || Ext->StoppingCache || Ext->Removing || Ext->StopWorker) {
                if (resp) RtlZeroMemory(resp, sizeof(*resp));
                st = STATUS_DEVICE_NOT_READY;
                break;
            }
            IC_RESULT r = IcLoadHotHints(Ext, req->extents, req->extent_count, &hr);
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
            InterlockedIncrement64(&Ext->WriteGen);
            st = IcResultToNtStatus(ic_cache_invalidate_clean(Ext->Cache));
            break;

        case IC_CMD_RESIZE_VOLUME:
            if (Cmd->UlonglongArg1 >= IC_SECTOR_SIZE) {
                IcResetSeqTracker(Ext);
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
            const IC_RAM_BUDGET *b = (const IC_RAM_BUDGET *)Cmd->InPtr;
            if (!b) {
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            if (Ext->ReadWindow.Capacity != (ic_u64)b->target_blocks * IC_BLOCK_SIZE)
                RtlZeroMemory(&Ext->ReadWindow, sizeof(Ext->ReadWindow));
            InterlockedExchange(&Ext->LowMemShrunk, Cmd->BoolArg1 ? 1 : 0);
            if (Cmd->BoolArg1) {
                ic_cache_cancel_hot_hints(Ext->Cache);
                IcFreePopulatePool(Ext);
            }
            st = IcResultToNtStatus(ic_cache_set_limits(Ext->Cache,
                b->max_blocks, b->target_blocks, b->min_blocks));
            Ext->MaxRamMb = b->max_blocks / IC_POOL_BLOCKS_PER_MB;
            Ext->MinRamMb = b->min_blocks / IC_POOL_BLOCKS_PER_MB;
            break;
        }

        case IC_CMD_APPLY_POWER_TIER:
            IcApplyPowerTierInWorker(Ext, Cmd->UlongArg1);
            break;

        case IC_CMD_PAUSE_VOLUME:
            st = IcPauseVolumeCleanly(Ext);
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

        case IC_CMD_GET_IO_STATS:
            /* Inline admission is closed and all admitted readers have left. */
            *(IC_IO_STATS *)Cmd->OutPtr = Ext->IoStats;
            break;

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

    if (Cmd->Type == IC_CMD_SET_POLICY || Cmd->Type == IC_CMD_FLUSH_AND_INVALIDATE ||
        Cmd->Type == IC_CMD_PAUSE_VOLUME || Cmd->Type == IC_CMD_RESIZE_VOLUME ||
        (Cmd->Type == IC_CMD_SET_ML_MODEL && Cmd->InPtr &&
         (((const IC_ML_SET_MODEL_REQUEST *)Cmd->InPtr)->set_mask & IC_ML_SET_ENABLED))) {
        RtlZeroMemory(&Ext->ReadWindow, sizeof(Ext->ReadWindow));
    }
    Cmd->Status = st;
    KeSetEvent(&Cmd->DoneEvent, IO_DISK_INCREMENT, FALSE);
}

/* The worker enters exclusive mode before every mutation, including
 * background reclaim, population, pause, and teardown. Early recovery runs
 * before the first read epoch. No wait or L1 traversal holds QueueLock. */
static void IcTakeCacheOwnership(IC_VOLUME_EXT *Ext) {
    IC_READ_EPOCH *e = &Ext->ReadEpoch;
    KIRQL irql;
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    int wait = ic_epoch_close(e);
    if (wait) KeClearEvent(&Ext->EpochEmpty);
    KeReleaseSpinLock(&Ext->QueueLock, irql);
    if (wait) KeWaitForSingleObject(&Ext->EpochEmpty, Executive, KernelMode, FALSE, NULL);
    if (e->used) {
        Ext->LastForegroundReadMs = ic_now_ms();
        for (ic_u32 i = 0; i < e->used; ++i) {
            const IC_READ_NOTE *note = &e->notes[i];
            IcObserveReadForScan(Ext, note->length, note->bypass ? FALSE : TRUE);
            if (note->bypass)
                ic_cache_record_async_read_bypass(Ext->Cache, note->offset, note->length, 0);
            else
                ic_cache_note_probed_hit(Ext->Cache, note->offset, note->length);
        }
        e->used = 0;
    }
}

static void IcVolumeWorkerThread(PVOID Context) {
    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)Context;
    /* Priority 12 (above normal 8, safely below audio/video/DWM realtime threads >= 16) */
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY - 4);

    /* Activation is published under QueueLock. No new direct I/O can race
     * recovery between PsCreateSystemThread and CachingActive becoming true. */
    KeWaitForSingleObject(&Ext->ActivationReady, Executive, KernelMode, FALSE, NULL);
    if (!Ext->ActivationPublished) {
        IcFailAbortedCommands(Ext);
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }
    IcDrainPausedIo(Ext);
    if (Ext->Phase0CowArmed && Ext->BeforeCacheIo) {
        Ext->Phase0CowArmed = FALSE;
        Ext->EarlyHotPackArmed = FALSE;
        InterlockedExchange(&Ext->EarlyCowUnavailable, 1);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "Anertia: skipping late journal replay on volume %lu\n", Ext->VolumeId);
    }

    /*
     * Boot-Start Phase-0 Pre-NTFS CoW Crash Replay (strictly FIRST before dequeuing ANY IRP!):
     * Uses IC_COW_OPEN_RECOVER_ONLY so unformatted/stale regions perform ZERO disk writes!
     */
    if (Ext->Phase0CowArmed && Ext->Cache != NULL &&
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0) {
        Ext->Phase0CowArmed = FALSE;
        IC_RESULT cerr = IC_OK;
        IC_COW_LOG *bootCow = NULL;
        for (ULONG attempt = 0; attempt < 2u; ++attempt) {
            bootCow = ic_cow_open(&Ext->DiskOps, Ext->VolumeBytes, &Ext->Phase0CowExtent,
                                  1u, IC_COW_OPEN_RECOVER_ONLY, &cerr);
            if (bootCow || (cerr != IC_ERR_IO && cerr != IC_ERR_NO_MEMORY)) break;
        }
        if (bootCow) {
            /* Successful recover-only open already committed any pending records. */
            if (ic_cow_pending_blocks(bootCow)) InterlockedExchange(&Ext->EarlyCowReplayed, 1);
            ic_cow_close(bootCow, 0);
        } else {
            Ext->EarlyHotPackArmed = FALSE;
            InterlockedExchange(&Ext->EarlyCowUnavailable, 1);
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "Anertia: phase-0 journal recovery unavailable (%d)\n", (int)cerr);
        }
    }

    /* The map and index are read-only hints. Fetch current bytes from their
     * original LBAs, including after an unclean boot or an offline edit. */
    if (Ext->EarlyHotPackArmed && Ext->Cache != NULL &&
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0) {
        Ext->EarlyHotPackArmed = FALSE;
        IC_HOTPACK_RESULT hpRes;
        RtlZeroMemory(&hpRes, sizeof(hpRes));
        IC_RESULT hpr = IcLoadHotHints(Ext, Ext->EarlyHotPackExtents, Ext->EarlyHotPackCount, &hpRes);
        /* A validated plan can yield to foreground work before its first
         * source read. Do not let the service submit the index a second time. */
        if (hpr == IC_OK && (hpRes.blocks_processed > 0u || ic_cache_has_hot_hints(Ext->Cache))) {
            InterlockedExchange(&Ext->EarlyHotPackLoaded, 1);
        }
    }

    LARGE_INTEGER timeout;
    ULONG idleTicks = 0;
    ULONGLONG lastBgTickMs = ic_now_ms();

    for (;;) {
        /* Pending address hints get short idle slices. Keep ordinary
         * elevator, CoW and volume-size checks at their normal cadence. */
        BOOLEAN hintWait = ic_cache_has_hot_hints(Ext->Cache) ? TRUE : FALSE;
        timeout.QuadPart = hintWait ? -500000LL : -10000000LL;
        KIRQL epochIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &epochIrql);
        if (!Ext->StopWorker && !Ext->Removing && !Ext->StoppingCache && !Ext->Paused)
            Ext->ReadEpoch.open = 1u;
        KeReleaseSpinLock(&Ext->QueueLock, epochIrql);
        KeWaitForSingleObject(&Ext->WorkEvent, Executive, KernelMode, FALSE, &timeout);
        IcTakeCacheOwnership(Ext);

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
                nextIrp = IcTakeIoLocked(Ext, FALSE);
            } else if (IcCommandReadyLocked(Ext)) {
                /* A maintenance fence runs after the older ordered IRPs. */
                PLIST_ENTRY e = RemoveHeadList(&Ext->CmdQueue);
                nextCmd = CONTAINING_RECORD(e, IC_WORKER_CMD, ListEntry);
            } else if (!IsListEmpty(&Ext->WriteQueue)) {
                /* Priority 3: During nonstop continuous write streams, yield briefly every >=1000 ms
                 * (leaving WorkEvent signaled!) so aged DeferWriteMs blocks still sweep on schedule. */
                if (!stopNow && writeBatchCount >= 256u && (ic_now_ms() - lastBgTickMs) >= 1000ULL) {
                    yieldForAgedTick = TRUE;
                } else {
                    nextIrp = IcTakeIoLocked(Ext, TRUE);
                    writeBatchCount++;
                }
            } else if (!IsListEmpty(&Ext->PopulateQueue)) {
                /* Priority 4: Pop AT MOST ONE populate item only when Read/Cmd/Write queues are empty
                 * so any newly arrived foreground read preempts remaining populate work immediately! */
                PLIST_ENTRY e = RemoveHeadList(&Ext->PopulateQueue);
                nextPop = CONTAINING_RECORD(e, IC_POPULATE_ITEM, ListEntry);
                InterlockedDecrement(&Ext->PopulateQueued);
            } else {
                /* Reopen direct paused I/O only when no older queued request
                 * or maintenance command can be overtaken. */
                Ext->PausedQueueOnly = 0;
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
            ic_cache_cancel_hot_hints(Ext->Cache);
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
            BOOLEAN tickDue = allowBgTick &&
                ((!hintWait && !didWork) || (nowMs - lastBgTickMs) >= 1000ULL);
            BOOLEAN hintDue = hintWait && !didWork && !inFgReadGrace && !IcYieldHotHints(Ext);
            if ((tickDue || hintDue) && IcHasForegroundWaiters(Ext) == 0) {
                LONG slot = Ext->SpindleSlot;
                BOOLEAN gotSpindle = TRUE;
                if (slot >= 0) {
                    gotSpindle = (InterlockedCompareExchange(&g_Ic.DiskBgFlushBusy[slot], 1, 0) == 0)
                                 ? TRUE : FALSE;
                }
                if (gotSpindle) {
                    if (tickDue) {
                        lastBgTickMs = nowMs;
                        idleTicks++;
                        if ((idleTicks % 5u) == 0) {
                            /* Catch silent \Device\VolMgrControl online shrinks in background too */
                            IcMaybeRefreshVolumeLengthInWorker(Ext);
                        }
                        (void)ic_cache_background_tick(Ext->Cache, 64u);
                    }
                    if (hintDue) {
                        (void)ic_cache_continue_hot_hints(Ext->Cache, IcYieldHotHints);
                    }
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
    KIRQL irql;
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    if (Ext->Removing || Ext->StoppingCache || Ext->PermanentBypass ||
        Ext->CachingActive || Ext->WorkerThreadObj != NULL) {
        KeReleaseSpinLock(&Ext->QueueLock, irql);
        return STATUS_DEVICE_NOT_READY;
    }
    Ext->ActivationPublished = FALSE;
    KeInitializeEvent(&Ext->ActivationReady, NotificationEvent, FALSE);
    KeInitializeEvent(&Ext->RangeProgressEvent, SynchronizationEvent, FALSE);
    Ext->RangeWaiter = FALSE;
    InterlockedExchange(&Ext->StopWorker, 0);
    KeReleaseSpinLock(&Ext->QueueLock, irql);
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

    PETHREAD thread = NULL;
    st = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                   (PVOID *)&thread, NULL);
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    if (NT_SUCCESS(st)) Ext->WorkerThreadObj = thread;
    else IcSignalWorkerStopLocked(Ext);
    KeReleaseSpinLock(&Ext->QueueLock, irql);
    if (!NT_SUCCESS(st)) {
        /* The system thread is already running. Keep the cache and volume
         * extension alive until it has actually stopped on this failure path. */
        (void)ZwWaitForSingleObject(hThread, FALSE, NULL);
    }
    ZwClose(hThread);
    return st;
}

void IcStopVolumeWorker(IC_VOLUME_EXT *Ext) {
    if (!Ext) return;
    KIRQL irql;
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    PETHREAD thread = Ext->WorkerThreadObj;
    if (thread) IcSignalWorkerStopLocked(Ext);
    KeReleaseSpinLock(&Ext->QueueLock, irql);
    if (!thread) return;
    KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    Ext->WorkerThreadObj = NULL;
    Ext->ActivationPublished = FALSE;
    KeReleaseSpinLock(&Ext->QueueLock, irql);
    ObDereferenceObject(thread);
}

NTSTATUS IcSubmitWorkerCommandSync(IC_VOLUME_EXT *Ext, IC_WORKER_CMD *Cmd) {
    if (!Ext || !Cmd) return STATUS_INVALID_PARAMETER;

    KeInitializeEvent(&Cmd->DoneEvent, NotificationEvent, FALSE);
    Cmd->Status = STATUS_UNSUCCESSFUL;

    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    NTSTATUS status = IcQueueCommandLocked(Ext, Cmd);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    if (!NT_SUCCESS(status)) return status;

    KeWaitForSingleObject(&Cmd->DoneEvent, Executive, KernelMode, FALSE, NULL);
    return Cmd->Status;
}

NTSTATUS IcFlushVolumeSync(IC_VOLUME_EXT *Ext, BOOLEAN DestageCow) {
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_FLUSH;
    cmd.BoolArg1 = DestageCow;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcShutdownVolumeSync(IC_VOLUME_EXT *Ext) {
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_SHUTDOWN_FLUSH;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcFlushAndInvalidateVolumeSync(IC_VOLUME_EXT *Ext) {
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_FLUSH_AND_INVALIDATE;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcPauseVolumeSync(IC_VOLUME_EXT *Ext) {
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_PAUSE_VOLUME;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

NTSTATUS IcResizeVolumeSync(IC_VOLUME_EXT *Ext, ULONGLONG NewVolumeBytes) {
    if (!Ext || NewVolumeBytes < IC_SECTOR_SIZE) return STATUS_INVALID_PARAMETER;
    IC_WORKER_CMD cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.Type = IC_CMD_RESIZE_VOLUME;
    cmd.UlonglongArg1 = NewVolumeBytes;
    return IcSubmitWorkerCommandSync(Ext, &cmd);
}

/* Attempt every selected volume, even after an error, and report the first
 * failure to the caller. A disappearing volume is not a successful fence. */
static NTSTATUS IcFlushVolumeSnapshot(BOOLEAN DestageCow, BOOLEAN Shutdown) {
    NTSTATUS result = STATUS_SUCCESS;
    IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
    ULONG n = 0;
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        IC_VOLUME_EXT *v = g_Ic.Volumes[i];
        if (!v || InterlockedCompareExchange(&v->CachingActive, 0, 0) == 0) continue;
        NTSTATUS st = IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snapshot);
        if (NT_SUCCESS(st)) snapshot[n++] = v;
        else if (NT_SUCCESS(result)) result = st;
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    for (ULONG i = 0; i < n; ++i) {
        IC_VOLUME_EXT *v = snapshot[i];
        NTSTATUS st;
        if (v->Removing || !v->CachingActive || !v->WorkerThreadObj) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            st = Shutdown ? IcShutdownVolumeSync(v) : IcFlushVolumeSync(v, DestageCow);
        }
        if (!NT_SUCCESS(st) && NT_SUCCESS(result)) result = st;
        IoReleaseRemoveLock(&v->RemoveLock, (PVOID)snapshot);
    }
    return result;
}

NTSTATUS IcFlushAllVolumesSync(BOOLEAN DestageCow) {
    return IcFlushVolumeSnapshot(DestageCow, FALSE);
}

NTSTATUS IcShutdownAllVolumesSync(void) {
    return IcFlushVolumeSnapshot(TRUE, TRUE);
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
        NTSTATUS detachSt = IcSubmitWorkerCommandSync(snapshot[i], &cmd);
        if (!NT_SUCCESS(detachSt)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "Anertia: CoW cleanup failed on vol %lu: 0x%08X, keeping recovery state\n",
                       snapshot[i]->VolumeId, detachSt);
        }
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
