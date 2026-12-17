#include "anertia_drv.h"

IC_GLOBALS g_Ic;

/* Runtime NT-version-aware pool & MDL flags (default safe for Win7 SP1 / NT 6.1; upgraded in DriverEntry on NT >= 6.2) */
ULONG g_IcNonPagedPoolType = 0u;
ULONG g_IcMdlNoExecFlag    = 0u;

C_ASSERT(NonPagedPoolExecute == 0);
C_ASSERT(NonPagedPoolNx == 512);
#ifdef MdlMappingNoExecute
C_ASSERT(MdlMappingNoExecute == 0x40000000u);
#endif

/* ==================== Global Volume Registry ==================== */

void IcRegisterVolume(IC_VOLUME_EXT *Ext) {
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    Ext->VolumeId = ++g_Ic.NextVolumeId;
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        if (g_Ic.Volumes[i] == NULL) {
            g_Ic.Volumes[i] = Ext;
            break;
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);
}

void IcUnregisterVolume(IC_VOLUME_EXT *Ext) {
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        if (g_Ic.Volumes[i] == Ext) {
            g_Ic.Volumes[i] = NULL;
            break;
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);
}

IC_VOLUME_EXT *IcFindVolumeByIdLocked(ULONG VolumeId) {
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        if (g_Ic.Volumes[i] != NULL && g_Ic.Volumes[i]->VolumeId == VolumeId) {
            return g_Ic.Volumes[i];
        }
    }
    return NULL;
}

/* ==================== Standard WDM Forward Helpers ==================== */

NTSTATUS IcPassThroughIrp(PDEVICE_OBJECT LowerDevice, PIRP Irp) {
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(LowerDevice, Irp);
}

static NTSTATUS IcPassThroughRemoveLockCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)Context;
    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }
    IoReleaseRemoveLock(&ext->RemoveLock, Irp);
    return STATUS_SUCCESS;
}

NTSTATUS IcPassThroughIrpReleaseRemoveLock(IC_VOLUME_EXT *Ext, PIRP Irp) {
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, IcPassThroughRemoveLockCompletion, Ext, TRUE, TRUE, TRUE);
    return IoCallDriver(Ext->LowerDeviceObject, Irp);
}

NTSTATUS IcPowerPassThroughReleaseRemoveLock(IC_VOLUME_EXT *Ext, PIRP Irp) {
    PoStartNextPowerIrp(Irp);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, IcPassThroughRemoveLockCompletion, Ext, TRUE, TRUE, TRUE);
    return PoCallDriver(Ext->LowerDeviceObject, Irp);
}

static NTSTATUS IcSyncForwardCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    if (Irp->PendingReturned) {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS IcForwardIrpSync(PDEVICE_OBJECT LowerDevice, PIRP Irp) {
    KEVENT evt;
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, IcSyncForwardCompletion, &evt, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(LowerDevice, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

/* ==================== Idempotent Anti-Double-Attach Check ==================== */

static BOOLEAN IsDriverAlreadyAttached(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    BOOLEAN found = FALSE;
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        if (g_Ic.Volumes[i] != NULL && g_Ic.Volumes[i]->PhysicalDeviceObject == PhysicalDeviceObject) {
            found = TRUE;
            break;
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);
    return found;
}

/* ==================== PnP AddDevice ==================== */

static NTSTATUS AnertiaAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    /* Guard against double attachment if both Class UpperFilters and Device UpperFilters are configured */
    if (IsDriverAlreadyAttached(DriverObject, PhysicalDeviceObject)) {
        return STATUS_SUCCESS;
    }

    PDEVICE_OBJECT filterDev = NULL;
    NTSTATUS st = IoCreateDevice(
        DriverObject,
        sizeof(IC_VOLUME_EXT),
        NULL,
        FILE_DEVICE_DISK,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &filterDev
    );
    if (!NT_SUCCESS(st)) return st;

    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)filterDev->DeviceExtension;
    RtlZeroMemory(ext, sizeof(*ext));
    ext->Common.Magic           = IC_DEV_MAGIC_VOL;
    ext->Common.IsControlDevice = FALSE;
    ext->Self                   = filterDev;
    ext->PhysicalDeviceObject   = PhysicalDeviceObject;
    ext->SpindleSlot            = -1;

    KeInitializeSpinLock(&ext->QueueLock);
    InitializeListHead(&ext->ReadQueue);
    InitializeListHead(&ext->WriteQueue);
    InitializeListHead(&ext->CmdQueue);
    InitializeListHead(&ext->PopulateQueue);
    for (ULONG b = 0u; b < IC_POPULATE_BUCKETS; ++b) {
        InitializeListHead(&ext->FreePopulateList[b]);
    }
    ext->PopulateQueued       = 0;
    ext->InflightAsyncReads   = 0;
    ext->InflightAsyncWrites  = 0;
    for (ULONG r = 0u; r < IC_MAX_READAHEAD_SLOTS; ++r) {
        ext->RaSlots[r].Active    = FALSE;
        ext->RaSlots[r].Offset    = 0ULL;
        ext->RaSlots[r].Length    = 0u;
        ext->RaSlots[r].ReadyItem = NULL;
        KeInitializeEvent(&ext->RaSlots[r].DoneEvent, NotificationEvent, TRUE);
    }
    ext->SeqNextOff           = 0ULL;
    ext->SeqLastLen           = 0u;
    ext->SeqStreak            = 0u;
    ext->LastForegroundReadMs = 0ULL;
    ext->WriteGen             = 0;
    KeInitializeEvent(&ext->WorkEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&ext->EpochEmpty, NotificationEvent, FALSE);
    KeInitializeEvent(&ext->PausedIoEmpty, NotificationEvent, TRUE);
    KeInitializeEvent(&ext->AsyncIoDrainEvent, NotificationEvent, TRUE);
    IoInitializeRemoveLock(&ext->RemoveLock, IC_DRV_POOL_TAG, 0, 0);

    ext->LowerDeviceObject = IoAttachDeviceToDeviceStack(filterDev, PhysicalDeviceObject);
    if (ext->LowerDeviceObject == NULL) {
        IoDeleteDevice(filterDev);
        return STATUS_NO_SUCH_DEVICE;
    }

    filterDev->DeviceType = ext->LowerDeviceObject->DeviceType;
    filterDev->Characteristics = ext->LowerDeviceObject->Characteristics;
    filterDev->Flags |= ext->LowerDeviceObject->Flags & (DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE);
    filterDev->Flags &= ~DO_DEVICE_INITIALIZING;

    IcRegisterVolume(ext);
    return STATUS_SUCCESS;
}

/* ==================== IRP_MJ_CREATE / CLOSE / CLEANUP / DEFAULT ==================== */

static NTSTATUS AnertiaDispatchDefault(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    IC_DEV_COMMON *common = (IC_DEV_COMMON *)DeviceObject->DeviceExtension;
    if (common->IsControlDevice) {
        PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
        if (sp->MajorFunction == IRP_MJ_CLEANUP &&
            sp->FileObject != NULL &&
            KeGetCurrentIrql() == PASSIVE_LEVEL) {
            /* Crash-safe auto-detach: if the owning service dies (e.g. taskkill /F), flush L1 +
             * destage all CoW entries to home LBAs + close CoW BEFORE releasing CowBackingFileObj! */
            IcAutoDetachCowOnControlCleanup(sp->FileObject);
        }
        NTSTATUS st = (sp->MajorFunction == IRP_MJ_CREATE ||
                       sp->MajorFunction == IRP_MJ_CLOSE ||
                       sp->MajorFunction == IRP_MJ_CLEANUP)
                      ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS rl = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(rl)) {
        Irp->IoStatus.Status = rl;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return rl;
    }
    return IcPassThroughIrpReleaseRemoveLock(ext, Irp);
}

/* ==================== IRP_MJ_DEVICE_CONTROL ==================== */

static NTSTATUS IcFailVolumeRequest(IC_VOLUME_EXT *ext, PIRP irp, NTSTATUS status) {
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = 0;
    IoReleaseRemoveLock(&ext->RemoveLock, irp);
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS AnertiaDispatchDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    IC_DEV_COMMON *common = (IC_DEV_COMMON *)DeviceObject->DeviceExtension;
    if (common->IsControlDevice) {
        return IcDispatchControlIoctl(DeviceObject, Irp);
    }

    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS rl = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(rl)) {
        Irp->IoStatus.Status = rl;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return rl;
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;

    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
        InterlockedCompareExchange(&ext->CachingActive, 0, 0) != 0) {
        /* 1. Dismount / Lock / Offline / Format: flush dirty + destage CoW + invalidate clean blocks! */
        if (code == IOCTL_VOLUME_OFFLINE || code == FSCTL_LOCK_VOLUME || code == FSCTL_DISMOUNT_VOLUME) {
            NTSTATUS barrier = IcFlushAndInvalidateVolumeSync(ext);
            if (!NT_SUCCESS(barrier)) return IcFailVolumeRequest(ext, Irp, barrier);
        }

        /* 2. Partition grow / shrink: flush dirty first, forward synchronously, then sync new length */
        if (code == IOCTL_DISK_GROW_PARTITION) {
            NTSTATUS barrier = IcFlushVolumeSync(ext, TRUE);
            if (!NT_SUCCESS(barrier)) return IcFailVolumeRequest(ext, Irp, barrier);
            NTSTATUS st = IcForwardIrpSync(ext->LowerDeviceObject, Irp);
            if (NT_SUCCESS(st)) {
                GET_LENGTH_INFORMATION lenInfo;
                RtlZeroMemory(&lenInfo, sizeof(lenInfo));
                ULONG_PTR ret = 0;
                if (NT_SUCCESS(IcSendSyncIoctl(ext->LowerDeviceObject, IOCTL_DISK_GET_LENGTH_INFO,
                                               NULL, 0, &lenInfo, sizeof(lenInfo), &ret)) &&
                    lenInfo.Length.QuadPart > 0) {
                    (void)IcResizeVolumeSync(ext, (ULONGLONG)lenInfo.Length.QuadPart);
                }
            }
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return st;
        }

        /* 3. Intercept IOCTL_DISK_GET_LENGTH_INFO so online shrinks via \Device\VolMgrControl
         *    immediately purge out-of-range tail blocks & update ext->VolumeBytes! */
        if (code == IOCTL_DISK_GET_LENGTH_INFO) {
            NTSTATUS st = IcForwardIrpSync(ext->LowerDeviceObject, Irp);
            if (NT_SUCCESS(st) &&
                Irp->IoStatus.Information >= sizeof(GET_LENGTH_INFORMATION) &&
                Irp->AssociatedIrp.SystemBuffer != NULL) {
                const GET_LENGTH_INFORMATION *li =
                    (const GET_LENGTH_INFORMATION *)Irp->AssociatedIrp.SystemBuffer;
                if (li->Length.QuadPart > 0 &&
                    (ULONGLONG)li->Length.QuadPart != ext->VolumeBytes) {
                    (void)IcResizeVolumeSync(ext, (ULONGLONG)li->Length.QuadPart);
                }
            }
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return st;
        }
    }

    return IcPassThroughIrpReleaseRemoveLock(ext, Irp);
}

/* ==================== IRP_MJ_PNP (Start, UsageNotification, Remove) ==================== */

static NTSTATUS AnertiaHandleUsageNotification(IC_VOLUME_EXT *Ext, PIRP Irp) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    DEVICE_USAGE_NOTIFICATION_TYPE usageType = sp->Parameters.UsageNotification.Type;
    BOOLEAN inPath = sp->Parameters.UsageNotification.InPath;

    BOOLEAN clearedPageable = FALSE;
    if (inPath && (Ext->Self->Flags & DO_POWER_PAGABLE)) {
        Ext->Self->Flags &= ~DO_POWER_PAGABLE;
        clearedPageable = TRUE;
    }

    NTSTATUS st = IcForwardIrpSync(Ext->LowerDeviceObject, Irp);
    if (NT_SUCCESS(st)) {
        if (usageType == DeviceUsageTypePaging) {
            if (inPath) InterlockedIncrement(&Ext->PagingCount);
            else InterlockedDecrement(&Ext->PagingCount);
        } else if (usageType == DeviceUsageTypeHibernation) {
            if (inPath) InterlockedIncrement(&Ext->HibernationCount);
            else InterlockedDecrement(&Ext->HibernationCount);
        } else if (usageType == DeviceUsageTypeDumpFile) {
            if (inPath) InterlockedIncrement(&Ext->DumpCount);
            else InterlockedDecrement(&Ext->DumpCount);
        }

        if (Ext->PagingCount == 0 && Ext->HibernationCount == 0 && Ext->DumpCount == 0 &&
            (Ext->LowerDeviceObject->Flags & DO_POWER_PAGABLE)) {
            Ext->Self->Flags |= DO_POWER_PAGABLE;
        }

        /* Early boot convergence: IopMarkBootPartition sets DO_SYSTEM_BOOT_PARTITION & \SystemRoot
         * right before pagefile/dump usage notifications arrive at PASSIVE_LEVEL! */
        if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
            InterlockedCompareExchange(&g_Ic.SystemDiskNumber, -1, -1) == -1) {
            IcTryResolveAndActivateSystemVolumes();
        }
    } else if (clearedPageable) {
        Ext->Self->Flags |= DO_POWER_PAGABLE;
    }

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* Serialize removal with the final activation decision and IRP admission. */
static void IcMarkVolumeRemoving(IC_VOLUME_EXT *ext) {
    KIRQL irql;
    KeAcquireSpinLock(&ext->QueueLock, &irql);
    InterlockedExchange(&ext->Removing, 1);
    KeReleaseSpinLock(&ext->QueueLock, irql);
}

static NTSTATUS AnertiaDispatchPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    IC_DEV_COMMON *common = (IC_DEV_COMMON *)DeviceObject->DeviceExtension;
    if (common->IsControlDevice) {
        Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_NOT_SUPPORTED;
    }

    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS rl = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(rl)) {
        Irp->IoStatus.Status = rl;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return rl;
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sp->MinorFunction;
    NTSTATUS st;

    switch (minor) {
        case IRP_MN_START_DEVICE:
            st = IcForwardIrpSync(ext->LowerDeviceObject, Irp);
            if (NT_SUCCESS(st)) {
                (void)IcProbeAndStartVolumeCache(ext);
            }
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return st;

        case IRP_MN_DEVICE_USAGE_NOTIFICATION:
            st = AnertiaHandleUsageNotification(ext, Irp);
            IoReleaseRemoveLock(&ext->RemoveLock, Irp);
            return st;

        case IRP_MN_QUERY_REMOVE_DEVICE:
            if (InterlockedCompareExchange(&ext->CachingActive, 0, 0) != 0) {
                st = IcFlushVolumeSync(ext, TRUE);
                if (!NT_SUCCESS(st)) return IcFailVolumeRequest(ext, Irp, st);
            }
            return IcPassThroughIrpReleaseRemoveLock(ext, Irp);

        case IRP_MN_SURPRISE_REMOVAL:
            IcMarkVolumeRemoving(ext);
            IcStopAndCleanupVolumeCache(ext, FALSE);
            return IcPassThroughIrpReleaseRemoveLock(ext, Irp);

        case IRP_MN_REMOVE_DEVICE:
            IcMarkVolumeRemoving(ext);
            IcStopAndCleanupVolumeCache(ext, TRUE);
            IcUnregisterVolume(ext);

            /* Wait for all in-flight IRPs before detaching and deleting device object */
            IoReleaseRemoveLockAndWait(&ext->RemoveLock, Irp);
            IcDiscardReadyReadAhead(ext);
            IcFreePopulatePool(ext);
            st = IcPassThroughIrp(ext->LowerDeviceObject, Irp);
            IoDetachDevice(ext->LowerDeviceObject);
            IoDeleteDevice(DeviceObject);
            return st;

        default:
            return IcPassThroughIrpReleaseRemoveLock(ext, Irp);
    }
}

/* ==================== IRP_MJ_POWER & IRP_MJ_SHUTDOWN ==================== */

static NTSTATUS AnertiaDispatchPower(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    IC_DEV_COMMON *common = (IC_DEV_COMMON *)DeviceObject->DeviceExtension;
    if (common->IsControlDevice) {
        PoStartNextPowerIrp(Irp);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS rl = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(rl)) {
        PoStartNextPowerIrp(Irp);
        Irp->IoStatus.Status = rl;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return rl;
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    if (sp->MinorFunction == IRP_MN_SET_POWER && KeGetCurrentIrql() == PASSIVE_LEVEL &&
        InterlockedCompareExchange(&ext->CachingActive, 0, 0) != 0) {
        if ((sp->Parameters.Power.Type == SystemPowerState &&
             sp->Parameters.Power.State.SystemState > PowerSystemWorking) ||
            (sp->Parameters.Power.Type == DevicePowerState &&
             sp->Parameters.Power.State.DeviceState > PowerDeviceD0)) {
            /* Flush before a power transition at PASSIVE_LEVEL. Report failures
             * without vetoing the power manager's transition. */
            BOOLEAN isShutdownOrHibernate = (sp->Parameters.Power.Type == SystemPowerState &&
                sp->Parameters.Power.State.SystemState >= PowerSystemHibernate) ? TRUE : FALSE;
            NTSTATUS flSt = isShutdownOrHibernate
                            ? IcShutdownVolumeSync(ext)
                            : IcFlushVolumeSync(ext, TRUE);
            if (!NT_SUCCESS(flSt)) {
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                           "Anertia: Power transition flush failed on vol %lu: 0x%08X\n",
                           ext->VolumeId, flSt);
            }
        }
    }

    return IcPowerPassThroughReleaseRemoveLock(ext, Irp);
}

static NTSTATUS AnertiaDispatchShutdown(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    IC_DEV_COMMON *common = (IC_DEV_COMMON *)DeviceObject->DeviceExtension;
    if (common->IsControlDevice) {
        /* System shutdown barrier: flush ALL active HDD caches, destage CoW, & finalize sealed HotPacks! */
        NTSTATUS shutdownStatus = IcShutdownAllVolumesSync();
        Irp->IoStatus.Status = shutdownStatus;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return shutdownStatus;
    }

    IC_VOLUME_EXT *ext = (IC_VOLUME_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS rl = IoAcquireRemoveLock(&ext->RemoveLock, Irp);
    if (!NT_SUCCESS(rl)) {
        Irp->IoStatus.Status = rl;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return rl;
    }
    if (InterlockedCompareExchange(&ext->CachingActive, 0, 0) != 0) {
        NTSTATUS flSt = IcShutdownVolumeSync(ext);
        if (!NT_SUCCESS(flSt)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "Anertia: Shutdown flush failed on vol %lu: 0x%08X\n",
                       ext->VolumeId, flSt);
        }
    }
    return IcPassThroughIrpReleaseRemoveLock(ext, Irp);
}

/* ==================== DriverEntry (Boot-Start PnP Volume Filter: Non-Unloadable) ==================== */

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    /* VERY FIRST action before ANY allocation, logging, or MDL mapping:
     * detect NT >= 6.2 (Win8 / Win8.1 / Win10 / Win11 / ARM64) vs NT 6.1 (Win7 SP1). */
    {
        RTL_OSVERSIONINFOW osvi;
        RtlZeroMemory(&osvi, sizeof(osvi));
        osvi.dwOSVersionInfoSize = sizeof(osvi);
        if (NT_SUCCESS(RtlGetVersion(&osvi)) &&
            (osvi.dwMajorVersion > 6u || (osvi.dwMajorVersion == 6u && osvi.dwMinorVersion >= 2u))) {
            g_IcNonPagedPoolType = 512u;        /* NonPagedPoolNx (Win8+ / NT 6.2+) */
            g_IcMdlNoExecFlag    = 0x40000000u; /* MdlMappingNoExecute (Win8+ / NT 6.2+) */
        } else {
            g_IcNonPagedPoolType = 0u;          /* NonPagedPool (Win7 SP1 / NT 6.1) */
            g_IcMdlNoExecFlag    = 0u;
        }
    }

    RtlZeroMemory(&g_Ic, sizeof(g_Ic));
    g_Ic.DriverObject = DriverObject;
    g_Ic.SystemDiskNumber = -1;
    ExInitializeFastMutex(&g_Ic.VolumeListLock);
    KeInitializeMutex(&g_Ic.ProbeMutex, 0);
    KeInitializeMutex(&g_Ic.BudgetMutex, 0);
    KeInitializeMutex(&g_Ic.PowerMutex, 0);

    if (RegistryPath != NULL && RegistryPath->Length > 0) {
        g_Ic.RegistryPath.Buffer = (PWCH)ic_alloc_zero(RegistryPath->Length + sizeof(WCHAR), IC_DRV_POOL_TAG);
        if (g_Ic.RegistryPath.Buffer != NULL) {
            g_Ic.RegistryPath.MaximumLength = (USHORT)(RegistryPath->Length + sizeof(WCHAR));
            RtlCopyUnicodeString(&g_Ic.RegistryPath, RegistryPath);
        }
    }

    g_Ic.TotalPhysicalRamBytes = IcQueryTotalPhysicalRamBytes();
    IcLoadRegistryParameters(RegistryPath);
    g_Ic.CurrentPowerTier = (LONG)IcQueryEffectivePowerTier(0);

    /* Wire all WDM dispatch routines */
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
        DriverObject->MajorFunction[i] = AnertiaDispatchDefault;
    }
    DriverObject->MajorFunction[IRP_MJ_READ]           = IcDispatchReadWriteFlush;
    DriverObject->MajorFunction[IRP_MJ_WRITE]          = IcDispatchReadWriteFlush;
    DriverObject->MajorFunction[IRP_MJ_FLUSH_BUFFERS]  = IcDispatchReadWriteFlush;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AnertiaDispatchDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP]            = AnertiaDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]          = AnertiaDispatchPower;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN]       = AnertiaDispatchShutdown;
    DriverObject->DriverExtension->AddDevice           = AnertiaAddDevice;
    DriverObject->DriverUnload                         = NULL; /* Boot-start PnP volume filter: never unload while volumes exist! */

    /* Create Admin-only Control Device (\Device\AnertiaCtl -> \\.\Anertia) */
    UNICODE_STRING ntName;
    RtlInitUnicodeString(&ntName, ANERTIA_NT_DEVICE_NAME);

    /* SDDL_DEVOBJ_SYS_ALL_ADM_ALL: ONLY SYSTEM and Administrators can open \\.\Anertia (fail closed!) */
    PDEVICE_OBJECT ctrlDev = NULL;
    NTSTATUS st = IoCreateDeviceSecure(
        DriverObject,
        sizeof(IC_CONTROL_EXT),
        &ntName,
        ANERTIA_DEVICE_TYPE,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &SDDL_DEVOBJ_SYS_ALL_ADM_ALL,
        NULL,
        &ctrlDev
    );
    if (!NT_SUCCESS(st)) {
        if (g_Ic.RegistryPath.Buffer != NULL) {
            ic_free(g_Ic.RegistryPath.Buffer, IC_DRV_POOL_TAG);
            g_Ic.RegistryPath.Buffer = NULL;
        }
        return st;
    }

    IC_CONTROL_EXT *cext = (IC_CONTROL_EXT *)ctrlDev->DeviceExtension;
    RtlZeroMemory(cext, sizeof(*cext));
    cext->Common.Magic = IC_DEV_MAGIC_CTRL;
    cext->Common.IsControlDevice = TRUE;
    cext->Self = ctrlDev;

    UNICODE_STRING dosName;
    RtlInitUnicodeString(&dosName, ANERTIA_DOS_DEVICE_NAME);
    if (NT_SUCCESS(IoCreateSymbolicLink(&dosName, &ntName))) {
        cext->SymLinkCreated = TRUE;
    }

    ctrlDev->Flags |= DO_BUFFERED_IO;
    ctrlDev->Flags &= ~DO_DEVICE_INITIALIZING;
    g_Ic.ControlDevice = ctrlDev;

    /* Last-chance shutdown notification fires AFTER filesystems (ntfs.sys) flush & dismount,
     * ensuring HotPack finalization captures late shutdown metadata writes cleanly! */
    if (!NT_SUCCESS(IoRegisterLastChanceShutdownNotification(ctrlDev))) {
        (void)IoRegisterShutdownNotification(ctrlDev);
    }
    (void)IcStartMemoryWatcher();
    return STATUS_SUCCESS;
}
