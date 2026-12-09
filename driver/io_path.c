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
    if (InterlockedCompareExchange(&Ext->PendingReads, 0, 0) > 0) {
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
            (void)ic_cache_resize_volume(Ext->Cache, newBytes);
            Ext->VolumeBytes = newBytes;
        }
    }
}

static void IcProcessSingleIrp(IC_VOLUME_EXT *Ext, PIRP Irp) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    if (sp->MajorFunction == IRP_MJ_FLUSH_BUFFERS) {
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
            PVOID buf = (Irp->MdlAddress != NULL)
                        ? MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute)
                        : Irp->AssociatedIrp.SystemBuffer;
            if (buf == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                ULONGLONG volBytes = ic_cache_volume_bytes(Ext->Cache);
                if (off > volBytes || (ULONGLONG)len > volBytes - off) {
                    /* Online extend via \Device\VolMgrControl: re-query lower partition size seamlessly */
                    IcMaybeRefreshVolumeLengthInWorker(Ext);
                }
                IC_RESULT r = ic_cache_read(Ext->Cache, off, buf, len);
                status = IcResultToNtStatus(r);
                info = NT_SUCCESS(status) ? len : 0;
            }
        }
    } else if (sp->MajorFunction == IRP_MJ_WRITE) {
        ULONG len = sp->Parameters.Write.Length;
        ULONGLONG off = (ULONGLONG)sp->Parameters.Write.ByteOffset.QuadPart;
        if (len == 0) {
            status = STATUS_SUCCESS;
            info = 0;
        } else {
            PVOID buf = (Irp->MdlAddress != NULL)
                        ? MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute)
                        : Irp->AssociatedIrp.SystemBuffer;
            if (buf == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                ULONGLONG volBytes = ic_cache_volume_bytes(Ext->Cache);
                if (off > volBytes || (ULONGLONG)len > volBytes - off) {
                    /* Online extend via \Device\VolMgrControl: re-query lower partition size seamlessly */
                    IcMaybeRefreshVolumeLengthInWorker(Ext);
                }
                ic_u32 wflags = IC_WRITE_FLAG_NONE;
                if ((Irp->Flags & (IRP_PAGING_IO | IRP_SYNCHRONOUS_PAGING_IO)) != 0) {
                    wflags |= IC_WRITE_FLAG_PAGING_IO;
                }
                if ((sp->Flags & SL_WRITE_THROUGH) != 0) {
                    wflags |= IC_WRITE_FLAG_WRITE_THROUGH;
                }
                IC_RESULT r = ic_cache_write(Ext->Cache, off, buf, len, wflags);
                status = IcResultToNtStatus(r);
                info = NT_SUCCESS(status) ? len : 0;
            }
        }
    }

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
     * Atomically transition Caching -> Pass-Through (Paused = 1) with ZERO stale L1/CoW blocks
     * and ZERO Write-After-Write reordering against bypassing pass-through IRPs.
     */
    for (ULONG round = 0; round < 32u; ++round) {
        PIRP queuedIrp = NULL;
        while (IcPopOneQueuedIoIrp(Ext, &queuedIrp)) {
            IcProcessSingleIrp(Ext, queuedIrp);
        }
        (void)ic_cache_invalidate_clean(Ext->Cache);

        KIRQL oldIrql;
        BOOLEAN lockedEmpty = FALSE;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        if (IsListEmpty(&Ext->ReadQueue) && IsListEmpty(&Ext->WriteQueue)) {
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
    (void)ic_cache_invalidate_clean(Ext->Cache);
}

static void IcResumeVolumeCleanly(IC_VOLUME_EXT *Ext) {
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
    switch (Cmd->Type) {
        case IC_CMD_FLUSH:
            st = IcResultToNtStatus(ic_cache_flush(Ext->Cache, 1, Cmd->BoolArg1 ? 1 : 0));
            break;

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
                    ic_u32 targetBlks = (ic_u32)(((ULONGLONG)req->max_ram_mb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE);
                    if (targetBlks < 32u) targetBlks = 32u;
                    ic_u32 minBlks = (Ext->MinRamMb > 0)
                        ? (ic_u32)(((ULONGLONG)Ext->MinRamMb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE) : 32u;
                    if (minBlks > targetBlks) minBlks = targetBlks;
                    st = IcResultToNtStatus(ic_cache_set_limits(Ext->Cache, targetBlks, targetBlks, minBlks));
                    Ext->MaxRamMb = (ULONG)(((ULONGLONG)targetBlks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
                }
            }
            break;
        }

        case IC_CMD_LOW_MEMORY:
            InterlockedExchange(&Ext->LowMemShrunk, 1);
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
            const ic_u64 *blocks = (const ic_u64 *)Cmd->InPtr;
            st = IcResultToNtStatus(ic_cache_prefetch_blocks(Ext->Cache, blocks, Cmd->UlongArg1));
            break;
        }

        case IC_CMD_ATTACH_COW: {
            const IC_COW_ATTACH_REQUEST *req = (const IC_COW_ATTACH_REQUEST *)Cmd->InPtr;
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
            IC_HOTPACK_RESULT hr;
            IC_RESULT r = ic_hotpack_save(Ext->Cache, &Ext->DiskOps, req->extents, req->extent_count,
                                          req->anchor_offsets, req->anchor_count, &hr);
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
            IC_HOTPACK_RESULT hr;
            IC_RESULT r = ic_hotpack_load(Ext->Cache, &Ext->DiskOps, req->extents, req->extent_count, &hr);
            if (resp) {
                resp->blocks_processed = hr.blocks_processed;
                resp->rejected_offline_modified = hr.rejected_offline_modified;
                resp->rejected_corrupt = hr.rejected_corrupt;
            }
            st = IcResultToNtStatus(r);
            break;
        }

        case IC_CMD_FLUSH_AND_INVALIDATE:
            st = IcResultToNtStatus(ic_cache_invalidate_clean(Ext->Cache));
            break;

        case IC_CMD_RESIZE_VOLUME:
            if (Cmd->UlonglongArg1 >= IC_SECTOR_SIZE) {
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

    /* Boot-Start Phase-0 Early HotPack Preload: streams sealed outer-track HotPack sequentially
     * into L1 RAM T2 ~10 seconds before services.exe / AnertiaSvc starts! */
    if (Ext->EarlyHotPackArmed && Ext->Cache != NULL &&
        InterlockedCompareExchange(&Ext->StopWorker, 0, 0) == 0) {
        Ext->EarlyHotPackArmed = FALSE;
        IC_HOTPACK_RESULT hpRes;
        RtlZeroMemory(&hpRes, sizeof(hpRes));
        IC_RESULT hpr = ic_hotpack_load(Ext->Cache, &Ext->DiskOps, &Ext->EarlyHotPackExtent, 1u, &hpRes);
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
            BOOLEAN yieldForAgedTick = FALSE;

            KIRQL oldIrql;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            if (!IsListEmpty(&Ext->ReadQueue)) {
                /* Interactive reads & prioritized paging writes ALWAYS go first! */
                PLIST_ENTRY e = RemoveHeadList(&Ext->ReadQueue);
                nextIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
                if (IoGetCurrentIrpStackLocation(nextIrp)->MajorFunction == IRP_MJ_READ) {
                    InterlockedDecrement(&Ext->PendingReads);
                    if (Ext->SpindleSlot >= 0) {
                        InterlockedDecrement(&g_Ic.DiskPendingReads[Ext->SpindleSlot]);
                    }
                }
            } else if (!IsListEmpty(&Ext->CmdQueue)) {
                PLIST_ENTRY e = RemoveHeadList(&Ext->CmdQueue);
                nextCmd = CONTAINING_RECORD(e, IC_WORKER_CMD, ListEntry);
            } else if (!IsListEmpty(&Ext->WriteQueue)) {
                /* During nonstop continuous write streams, yield briefly every >=1000 ms
                 * (leaving WorkEvent signaled!) so aged DeferWriteMs blocks still sweep on schedule. */
                if (!stopNow && writeBatchCount >= 256u && (ic_now_ms() - lastBgTickMs) >= 1000ULL) {
                    yieldForAgedTick = TRUE;
                } else {
                    PLIST_ENTRY e = RemoveHeadList(&Ext->WriteQueue);
                    nextIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
                    writeBatchCount++;
                }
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
            break;
        }

        if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0) {
            /* Ensure queues were completely drained if StopWorker tripped mid-yield */
            KIRQL oldIrql;
            BOOLEAN moreQueued;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            moreQueued = (!IsListEmpty(&Ext->ReadQueue) ||
                          !IsListEmpty(&Ext->CmdQueue) ||
                          !IsListEmpty(&Ext->WriteQueue)) ? TRUE : FALSE;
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
         *   2. Skips immediately if ANY partition on this physical spindle has pending foreground reads.
         *   3. Non-blocking per-spindle lock serializes background elevator sweeps across C: + D: on Disk 0! */
        if (Ext->Cache != NULL && InterlockedCompareExchange(&Ext->Paused, 0, 0) == 0) {
            ULONGLONG nowMs = ic_now_ms();
            if ((!didWork || (nowMs - lastBgTickMs) >= 1000ULL) &&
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
