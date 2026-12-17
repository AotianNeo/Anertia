#ifndef ANERTIA_ASYNC_RANGES_H
#define ANERTIA_ASYNC_RANGES_H

/* The driver supplies IC_VOLUME_EXT and the kernel synchronization primitives.
 * The host concurrency test uses the same implementation with pthread events. */
static void IcDrainAsyncIo(IC_VOLUME_EXT *Ext) {
    while (InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) != 0 ||
           InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) != 0) {
        KeWaitForSingleObject(&Ext->AsyncIoDrainEvent, Executive, KernelMode, FALSE, NULL);
    }
}

/* All active ranges are half-open volume-relative byte intervals. The worker
 * owns cache changes and request ordering. QueueLock serializes publication
 * with completion and any inline fast-path admission. */
static BOOLEAN IcRangeBusyLocked(IC_VOLUME_EXT *Ext, ULONGLONG Offset, ULONG Length, BOOLEAN ForWrite) {
    if (Length == 0 || Offset > (~0ULL) - Length) return TRUE;
    const ULONGLONG end = Offset + Length;
    LONG left = Ext->InflightAsyncWrites;
    for (ULONG i = 0; left > 0 && i < IC_MAX_INFLIGHT_ASYNC_WRITES; ++i) {
        const IC_ASYNC_IO_SLOT *slot = &Ext->AsyncWriteSlots[i];
        if (!slot->Active) continue;
        if (slot->Offset < end && Offset < slot->End) return TRUE;
        --left;
    }
    if (!ForWrite || Ext->InflightAsyncReads == 0) return FALSE;
    left = Ext->InflightAsyncReads;
    for (ULONG i = 0; i < IC_MAX_READAHEAD_SLOTS; ++i) {
        const IC_READAHEAD_SLOT *ra = &Ext->RaSlots[i];
        if (!ra->Active) continue;
        /* Every admitted read-ahead has already passed the volume bounds check. */
        if (ra->Offset < end && Offset < ra->Offset + ra->Length) return TRUE;
        --left;
    }
    for (ULONG i = 0; left > 0 && i < IC_MAX_INFLIGHT_ASYNC_READS; ++i) {
        const IC_ASYNC_IO_SLOT *slot = &Ext->AsyncReadSlots[i];
        if (!slot->Active) continue;
        if (slot->Offset < end && Offset < slot->End) return TRUE;
        --left;
    }
    return FALSE;
}

/* This is also used by the inline read path. No waits or heap allocations.
 * Slots double as completion contexts, so no IRP is ever issued untracked. */
static LONG IcTryAcquireAsyncSlotLocked(IC_VOLUME_EXT *Ext, ULONGLONG Offset, ULONG Length, BOOLEAN IsWrite) {
    if (Ext->Removing || Ext->StopWorker || Ext->Paused || !Ext->CachingActive ||
        Offset > Ext->VolumeBytes || Length > Ext->VolumeBytes - Offset ||
        IcRangeBusyLocked(Ext, Offset, Length, IsWrite)) return -1;
    IC_ASYNC_IO_SLOT *slots = IsWrite ? Ext->AsyncWriteSlots : Ext->AsyncReadSlots;
    const ULONG capacity = IsWrite ? IC_MAX_INFLIGHT_ASYNC_WRITES : IC_MAX_INFLIGHT_ASYNC_READS;
    for (ULONG i = 0; i < capacity; ++i) {
        if (slots[i].Active) continue;
        slots[i].Offset  = Offset;
        slots[i].End     = Offset + Length;
        slots[i].Ext     = Ext;
        slots[i].Index   = (LONG)i;
        slots[i].IsWrite = IsWrite;
        slots[i].Active  = TRUE;
        if (IsWrite) InterlockedIncrement(&Ext->InflightAsyncWrites);
        else InterlockedIncrement(&Ext->InflightAsyncReads);
        KeClearEvent(&Ext->AsyncIoDrainEvent);
        return (LONG)i;
    }
    return -1;
}

static LONG IcTryAcquireAsyncSlot(IC_VOLUME_EXT *Ext, ULONGLONG Offset, ULONG Length, BOOLEAN IsWrite) {
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    LONG idx = IcTryAcquireAsyncSlotLocked(Ext, Offset, Length, IsWrite);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
    return idx;
}

/* Register under the same spin lock as the conflict check. A completion
 * between unlocking and waiting leaves the event signaled. Only the worker
 * can wait here, so waking on the next completion is sufficient. */
static void IcWaitForRange(IC_VOLUME_EXT *Ext, ULONGLONG Offset, ULONG Length, BOOLEAN ForWrite) {
    if (Length == 0) return;
    if (Offset > (~0ULL) - Length) {
        IcDrainAsyncIo(Ext);
        return;
    }
    if (InterlockedCompareExchange(&Ext->InflightAsyncWrites, 0, 0) == 0 &&
        (!ForWrite || InterlockedCompareExchange(&Ext->InflightAsyncReads, 0, 0) == 0)) return;
    for (;;) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        BOOLEAN busy = IcRangeBusyLocked(Ext, Offset, Length, ForWrite);
        if (busy) {
            KeClearEvent(&Ext->RangeProgressEvent);
            Ext->RangeWaiter = TRUE;
            ++Ext->IoStats.range_waits;
        }
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        if (!busy) return;
        KeWaitForSingleObject(&Ext->RangeProgressEvent, Executive, KernelMode, FALSE, NULL);
    }
}

/* A synchronous miss can read all 16 KiB of a partially requested block.
 * Prevent that extra data from racing a neighboring sector's bypass write. */
static void IcWaitForCacheRead(IC_VOLUME_EXT *Ext, ULONGLONG Offset, ULONG Length) {
    const ULONGLONG mask = IC_BLOCK_SIZE - 1u;
    if (Offset > (~0ULL) - Length - mask) {
        IcDrainAsyncIo(Ext);
        return;
    }
    ULONGLONG base = Offset & ~mask;
    ULONGLONG span = ((Offset + Length + mask) & ~mask) - base;
    if (span > MAXULONG) IcDrainAsyncIo(Ext);
    else IcWaitForRange(Ext, base, (ULONG)span, FALSE);
}

static void IcSignalAsyncCompletionLocked(IC_VOLUME_EXT *Ext) {
    if (Ext->RangeWaiter) {
        Ext->RangeWaiter = FALSE;
        KeSetEvent(&Ext->RangeProgressEvent, IO_DISK_INCREMENT, FALSE);
    }
    if (Ext->InflightAsyncReads == 0 && Ext->InflightAsyncWrites == 0) {
        KeSetEvent(&Ext->AsyncIoDrainEvent, IO_DISK_INCREMENT, FALSE);
    }
}

static void IcReleaseAsyncSlot(IC_VOLUME_EXT *Ext, BOOLEAN IsWrite, LONG Index) {
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    IC_ASYNC_IO_SLOT *slot = IsWrite ? &Ext->AsyncWriteSlots[Index] : &Ext->AsyncReadSlots[Index];
    NT_ASSERT(slot->Active && slot->Ext == Ext && slot->IsWrite == IsWrite);
    slot->Active = FALSE;
    if (IsWrite) InterlockedDecrement(&Ext->InflightAsyncWrites);
    else InterlockedDecrement(&Ext->InflightAsyncReads);
    IcSignalAsyncCompletionLocked(Ext);
    KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
}

#endif
