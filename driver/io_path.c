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
    if (!Ext || !Ext->LowerDeviceObject) return IC_OK;

    PIRP irp = IoAllocateIrp(Ext->LowerDeviceObject->StackSize, FALSE);
    if (irp == NULL) return IC_ERR_NO_MEMORY;

    IC_LOWER_IO_CTX ctxSync;
    KeInitializeEvent(&ctxSync.Event, NotificationEvent, FALSE);
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));
    irp->UserIosb = &iosb;

    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = IRP_MJ_FLUSH_BUFFERS;

    IoSetCompletionRoutine(irp, IcLowerIoCompletion, &ctxSync, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(Ext->LowerDeviceObject, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ctxSync.Event, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    IoFreeIrp(irp);

    /* Some virtual/storage stacks return STATUS_INVALID_DEVICE_REQUEST for flush; treat gracefully */
    if (NT_SUCCESS(st) || st == STATUS_INVALID_DEVICE_REQUEST || st == STATUS_NOT_SUPPORTED) {
        return IC_OK;
    }
    return IC_ERR_IO;
}

int IcHasForegroundWaiters(void *ctx) {
    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)ctx;
    return (Ext != NULL && InterlockedCompareExchange(&Ext->PendingReads, 0, 0) > 0) ? 1 : 0;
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
        NTSTATUS st = IcPassThroughIrp(Ext->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
        return st;
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    KIRQL oldIrql;
    KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
    if (InterlockedCompareExchange(&Ext->StopWorker, 0, 0) != 0 ||
        InterlockedCompareExchange(&Ext->CachingActive, 0, 0) == 0) {
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);
        NTSTATUS st = IcPassThroughIrp(Ext->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
        return st;
    }

    IoMarkIrpPending(Irp);
    if (sp->MajorFunction == IRP_MJ_READ) {
        InsertTailList(&Ext->ReadQueue, &Irp->Tail.Overlay.ListEntry);
        InterlockedIncrement(&Ext->PendingReads);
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
                if (off + (ULONGLONG)len > ic_cache_volume_bytes(Ext->Cache)) {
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
                if (off + (ULONGLONG)len > ic_cache_volume_bytes(Ext->Cache)) {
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

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_DISK_INCREMENT);
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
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
                    (void)ic_cache_flush(Ext->Cache, 1, 1);
                    InterlockedExchange(&Ext->Paused, 1);
                } else {
                    InterlockedExchange(&Ext->Paused, 0);
                }
            }
            if ((req->set_mask & IC_POLICY_SET_DEFER_MS) || (req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH)) {
                ULONG deferMs = (req->set_mask & IC_POLICY_SET_DEFER_MS) ? req->defer_write_ms : Ext->DeferWriteMs;
                if (deferMs > 60000u) deferMs = 60000u;
                BOOLEAN honor = (req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH)
                                ? (req->honor_app_flush != 0) : Ext->HonorAppFlush;
                Ext->DeferWriteMs = deferMs;
                Ext->HonorAppFlush = honor;
                ic_cache_update_defer_ms(Ext->Cache, deferMs, honor ? 1u : 0u);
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
            IC_COW_LOG *cow = ic_cow_open(&Ext->DiskOps, req->extents, req->extent_count,
                                          req->format_fresh ? 1 : 0, &cerr);
            if (cow == NULL) {
                st = IcResultToNtStatus(cerr);
            } else {
                Ext->CowLog = cow;
                ic_cache_set_cow_log(Ext->Cache, cow);
                InterlockedExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, Cmd->PtrArg1);
                InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, Cmd->PtrArg2);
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
            }
            InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, NULL);
            Cmd->OutPtr = InterlockedExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, NULL);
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

        default:
            st = STATUS_INVALID_PARAMETER;
            break;
    }

    Cmd->Status = st;
    KeSetEvent(&Cmd->DoneEvent, IO_DISK_INCREMENT, FALSE);
}

static void IcVolumeWorkerThread(PVOID Context) {
    IC_VOLUME_EXT *Ext = (IC_VOLUME_EXT *)Context;
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

    LARGE_INTEGER timeout;
    timeout.QuadPart = -10000000LL; /* 1000 ms periodic elevator & CoW destage heartbeat */
    ULONG idleTicks = 0;

    for (;;) {
        KeWaitForSingleObject(&Ext->WorkEvent, Executive, KernelMode, FALSE, &timeout);

        BOOLEAN didWork = FALSE;
        for (;;) {
            PIRP nextIrp = NULL;
            IC_WORKER_CMD *nextCmd = NULL;

            KIRQL oldIrql;
            KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
            if (!IsListEmpty(&Ext->ReadQueue)) {
                /* Interactive reads ALWAYS go first! */
                PLIST_ENTRY e = RemoveHeadList(&Ext->ReadQueue);
                nextIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
                InterlockedDecrement(&Ext->PendingReads);
            } else if (!IsListEmpty(&Ext->CmdQueue)) {
                PLIST_ENTRY e = RemoveHeadList(&Ext->CmdQueue);
                nextCmd = CONTAINING_RECORD(e, IC_WORKER_CMD, ListEntry);
            } else if (!IsListEmpty(&Ext->WriteQueue)) {
                PLIST_ENTRY e = RemoveHeadList(&Ext->WriteQueue);
                nextIrp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
            } else {
                KeClearEvent(&Ext->WorkEvent);
            }
            KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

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
            break;
        }

        /* Idle / periodic background tick: flush aged dirty blocks in elevator order & destage CoW */
        if (!didWork && Ext->Cache != NULL) {
            idleTicks++;
            if ((idleTicks % 5u) == 0) {
                /* Catch silent \Device\VolMgrControl online shrinks in background too */
                IcMaybeRefreshVolumeLengthInWorker(Ext);
            }
            (void)ic_cache_background_tick(Ext->Cache, 64u);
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
        IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
    }
}
