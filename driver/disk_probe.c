#include "anertia_drv.h"

/* Forward declaration of lower-driver disk callbacks defined in io_path.c */
extern IC_RESULT IcLowerDiskRead(void *ctx, ic_u64 byte_offset, void *buf, ic_u32 len);
extern IC_RESULT IcLowerDiskWrite(void *ctx, ic_u64 byte_offset, const void *buf, ic_u32 len);
extern IC_RESULT IcLowerDiskFlush(void *ctx);
extern int       IcHasForegroundWaiters(void *ctx);
extern ic_u64    IcKernelNowMs(void *ctx);

ULONGLONG IcQueryTotalPhysicalRamBytes(void) {
    ULONGLONG total = 0;
#pragma warning(push)
#pragma warning(disable: 4996)
    PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRanges();
    if (ranges != NULL) {
        for (ULONG i = 0; ; ++i) {
            if (ranges[i].BaseAddress.QuadPart == 0 && ranges[i].NumberOfBytes.QuadPart == 0) {
                break;
            }
            total += (ULONGLONG)ranges[i].NumberOfBytes.QuadPart;
        }
        ExFreePool(ranges);
    }
#pragma warning(pop)
    if (total == 0) {
        /* Safe fallback if query fails: assume 8 GiB */
        total = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    return total;
}

static ULONG ReadRegDword(HANDLE Key, PCWSTR ValueName, ULONG DefaultVal) {
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, ValueName);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG resultLen = 0;
    NTSTATUS st = ZwQueryValueKey(Key, &name, KeyValuePartialInformation, buf, sizeof(buf), &resultLen);
    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            ULONG val = 0;
            RtlCopyMemory(&val, info->Data, sizeof(ULONG));
            return val;
        }
    }
    return DefaultVal;
}

void IcLoadRegistryParameters(PUNICODE_STRING RegistryPath) {
    g_Ic.RegDeferWriteMs  = IC_DEFAULT_DEFER_MS;
    g_Ic.RegMaxRamMb      = 0; /* 0 = automatic elastic sizing */
    g_Ic.RegMinRamMb      = 0;
    g_Ic.RegHonorAppFlush = 0;
    g_Ic.RegForceAllDisks = 0;

    if (RegistryPath == NULL || RegistryPath->Length == 0) return;

    USHORT extraBytes = (USHORT)(sizeof(L"\\Parameters"));
    USHORT totalLen = (USHORT)(RegistryPath->Length + extraBytes);
    PWCHAR buf = (PWCHAR)ic_alloc_zero(totalLen, IC_DRV_POOL_TAG);
    if (!buf) return;

    UNICODE_STRING paramPath;
    paramPath.Buffer = buf;
    paramPath.Length = 0;
    paramPath.MaximumLength = totalLen;
    RtlCopyUnicodeString(&paramPath, RegistryPath);
    RtlAppendUnicodeToString(&paramPath, L"\\Parameters");

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &paramPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE hKey = NULL;
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_READ, &oa))) {
        g_Ic.RegDeferWriteMs  = ReadRegDword(hKey, L"DeferWriteMs", IC_DEFAULT_DEFER_MS);
        g_Ic.RegMaxRamMb      = ReadRegDword(hKey, L"MaxRamMB", 0);
        g_Ic.RegMinRamMb      = ReadRegDword(hKey, L"MinRamMB", 0);
        g_Ic.RegHonorAppFlush = ReadRegDword(hKey, L"HonorAppFlush", 0);
        g_Ic.RegForceAllDisks = ReadRegDword(hKey, L"ForceEnableOnAllDisks", 0);
        ZwClose(hKey);
    }
    ic_free(buf, IC_DRV_POOL_TAG);
}

NTSTATUS IcSendSyncIoctl(
    PDEVICE_OBJECT TargetDevice,
    ULONG IoControlCode,
    PVOID InputBuffer,
    ULONG InputLength,
    PVOID OutputBuffer,
    ULONG OutputLength,
    ULONG_PTR *OutBytesReturned
) {
    if (OutBytesReturned) *OutBytesReturned = 0;
    KEVENT evt;
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));

    PIRP irp = IoBuildDeviceIoControlRequest(
        IoControlCode,
        TargetDevice,
        InputBuffer,
        InputLength,
        OutputBuffer,
        OutputLength,
        FALSE,
        &evt,
        &iosb
    );
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS st = IoCallDriver(TargetDevice, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (NT_SUCCESS(st) && OutBytesReturned) {
        *OutBytesReturned = iosb.Information;
    }
    return st;
}

static BOOLEAN ProbeSeekPenalty(PDEVICE_OBJECT LowerDev, BOOLEAN *OutIsRotational) {
    *OutIsRotational = FALSE;
    STORAGE_PROPERTY_QUERY q;
    RtlZeroMemory(&q, sizeof(q));
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    q.QueryType = PropertyStandardQuery;

    DEVICE_SEEK_PENALTY_DESCRIPTOR desc;
    RtlZeroMemory(&desc, sizeof(desc));
    ULONG_PTR ret = 0;
    NTSTATUS st = IcSendSyncIoctl(
        LowerDev,
        IOCTL_STORAGE_QUERY_PROPERTY,
        &q, sizeof(q),
        &desc, sizeof(desc),
        &ret
    );
    if (NT_SUCCESS(st) && ret >= sizeof(DEVICE_SEEK_PENALTY_DESCRIPTOR)) {
        *OutIsRotational = desc.IncursSeekPenalty ? TRUE : FALSE;
        return TRUE;
    }
    return FALSE;
}

static void ProbeDeviceDescriptor(PDEVICE_OBJECT LowerDev, BOOLEAN *OutRemovable) {
    *OutRemovable = FALSE;
    STORAGE_PROPERTY_QUERY q;
    RtlZeroMemory(&q, sizeof(q));
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;

    UCHAR buf[512];
    RtlZeroMemory(buf, sizeof(buf));
    ULONG_PTR ret = 0;
    NTSTATUS st = IcSendSyncIoctl(
        LowerDev,
        IOCTL_STORAGE_QUERY_PROPERTY,
        &q, sizeof(q),
        buf, sizeof(buf),
        &ret
    );
    if (NT_SUCCESS(st) && ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        PSTORAGE_DEVICE_DESCRIPTOR dd = (PSTORAGE_DEVICE_DESCRIPTOR)buf;
        if (dd->RemovableMedia || dd->BusType == BusTypeUsb) {
            *OutRemovable = TRUE;
        }
    }
}

static void ProbeSectorAlignment(PDEVICE_OBJECT LowerDev, ULONG *OutSectorSize) {
    *OutSectorSize = IC_SECTOR_SIZE;
    STORAGE_PROPERTY_QUERY q;
    RtlZeroMemory(&q, sizeof(q));
    q.PropertyId = StorageAccessAlignmentProperty;
    q.QueryType = PropertyStandardQuery;

    STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR ad;
    RtlZeroMemory(&ad, sizeof(ad));
    ULONG_PTR ret = 0;
    NTSTATUS st = IcSendSyncIoctl(
        LowerDev,
        IOCTL_STORAGE_QUERY_PROPERTY,
        &q, sizeof(q),
        &ad, sizeof(ad),
        &ret
    );
    if (NT_SUCCESS(st) && ret >= sizeof(STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR)) {
        if (ad.BytesPerLogicalSector >= 512u && ad.BytesPerLogicalSector <= 4096u) {
            *OutSectorSize = ad.BytesPerLogicalSector;
        }
    }
}

NTSTATUS IcProbeAndStartVolumeCache(IC_VOLUME_EXT *Ext) {
    if (!Ext || !Ext->LowerDeviceObject) return STATUS_INVALID_PARAMETER;

    /* 1. Query Volume Length */
    GET_LENGTH_INFORMATION lenInfo;
    RtlZeroMemory(&lenInfo, sizeof(lenInfo));
    ULONG_PTR ret = 0;
    NTSTATUS st = IcSendSyncIoctl(
        Ext->LowerDeviceObject,
        IOCTL_DISK_GET_LENGTH_INFO,
        NULL, 0,
        &lenInfo, sizeof(lenInfo),
        &ret
    );
    if (!NT_SUCCESS(st) || lenInfo.Length.QuadPart <= 0) {
        return STATUS_SUCCESS; /* Not a standard fixed volume -> leave pass-through */
    }
    Ext->VolumeBytes = (ULONGLONG)lenInfo.Length.QuadPart;

    /* 2. Query Disk / Partition Numbers */
    STORAGE_DEVICE_NUMBER devNum;
    RtlZeroMemory(&devNum, sizeof(devNum));
    if (NT_SUCCESS(IcSendSyncIoctl(Ext->LowerDeviceObject, IOCTL_STORAGE_GET_DEVICE_NUMBER,
                                   NULL, 0, &devNum, sizeof(devNum), &ret))) {
        Ext->DiskNumber = devNum.DeviceNumber;
        Ext->PartitionNumber = devNum.PartitionNumber;
    } else {
        Ext->DiskNumber = 0xFFFFFFFFu;
        Ext->PartitionNumber = 0xFFFFFFFFu;
    }

    /* 3. Probe Sector Alignment, Removable Flag, and Seek Penalty (Mechanical HDD detection!) */
    ProbeSectorAlignment(Ext->LowerDeviceObject, &Ext->SectorSize);
    ProbeDeviceDescriptor(Ext->LowerDeviceObject, &Ext->IsRemovable);

    BOOLEAN isHdd = FALSE;
    BOOLEAN probed = ProbeSeekPenalty(Ext->LowerDeviceObject, &isHdd);
    Ext->IsRotationalHdd = (probed && isHdd) ? TRUE : FALSE;

    /* Decide automatically whether to accelerate this volume:
     *   - Skip removable/USB drives
     *   - Skip tiny system/EFI/MSR/WinRE partitions (< 4 GiB)
     *   - Skip SSDs/NVMe (IncursSeekPenalty == FALSE) unless ForceEnableOnAllDisks == 1 */
    if (Ext->IsRemovable || Ext->VolumeBytes < IC_MIN_VOLUME_BYTES) {
        return STATUS_SUCCESS;
    }
    if (!Ext->IsRotationalHdd && g_Ic.RegForceAllDisks == 0) {
        return STATUS_SUCCESS; /* SSD / NVMe -> pure zero-overhead pass-through! */
    }

    /* 4. Compute automatic elastic RAM budget for this machine (16 GB RAM -> 512 MB..3.5 GB..4.5 GB) */
    LONG hddCount = InterlockedIncrement(&g_Ic.ActiveHddCount);
    IC_RAM_BUDGET budget = ic_compute_auto_ram_budget(g_Ic.TotalPhysicalRamBytes, (ic_u32)hddCount);

    if (g_Ic.RegMaxRamMb > 0) {
        ic_u32 customMax = (ic_u32)(((ULONGLONG)g_Ic.RegMaxRamMb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE);
        if (customMax >= 64u) {
            budget.max_blocks = customMax;
            budget.target_blocks = customMax;
        }
    }
    if (g_Ic.RegMinRamMb > 0) {
        ic_u32 customMin = (ic_u32)(((ULONGLONG)g_Ic.RegMinRamMb * 1024ULL * 1024ULL) / IC_BLOCK_SIZE);
        if (customMin >= 32u && customMin <= budget.target_blocks) {
            budget.min_blocks = customMin;
        }
    }

    Ext->DeferWriteMs  = g_Ic.RegDeferWriteMs;
    Ext->HonorAppFlush = (g_Ic.RegHonorAppFlush != 0) ? TRUE : FALSE;
    Ext->MaxRamMb      = (ULONG)(((ULONGLONG)budget.max_blocks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));
    Ext->MinRamMb      = (ULONG)(((ULONGLONG)budget.min_blocks * IC_BLOCK_SIZE) / (1024ULL * 1024ULL));

    /* 5. Initialize portable C11 ARC + Defer-Write + Elevator Cache Core */
    RtlZeroMemory(&Ext->DiskOps, sizeof(Ext->DiskOps));
    Ext->DiskOps.ctx                    = Ext;
    Ext->DiskOps.read_bytes             = IcLowerDiskRead;
    Ext->DiskOps.write_bytes            = IcLowerDiskWrite;
    Ext->DiskOps.flush_disk             = IcLowerDiskFlush;
    Ext->DiskOps.has_foreground_waiters = IcHasForegroundWaiters;
    Ext->DiskOps.now_ms                 = IcKernelNowMs;

    IC_CONFIG cfg;
    RtlZeroMemory(&cfg, sizeof(cfg));
    cfg.volume_bytes         = Ext->VolumeBytes;
    cfg.max_blocks           = budget.max_blocks;
    cfg.target_blocks        = budget.target_blocks;
    cfg.min_blocks           = budget.min_blocks;
    cfg.defer_write_ms       = Ext->DeferWriteMs;
    cfg.dirty_high_pct       = 65u;
    cfg.dirty_low_pct        = 35u;
    cfg.boot_trace_window_ms = IC_DEFAULT_BOOT_WINDOW_MS;
    cfg.honor_app_flush      = Ext->HonorAppFlush ? 1u : 0u;
    cfg.write_around_bytes   = IC_WRITE_AROUND_THRESHOLD;

    Ext->Cache = ic_cache_create(&cfg, &Ext->DiskOps);
    if (Ext->Cache == NULL) {
        InterlockedDecrement(&g_Ic.ActiveHddCount);
        return STATUS_SUCCESS; /* Graceful fallback to pass-through under extreme boot OOM */
    }

    /* 6. Start dedicated PASSIVE_LEVEL I/O & Elevator Worker Thread */
    st = IcStartVolumeWorker(Ext);
    if (!NT_SUCCESS(st)) {
        ic_cache_destroy(Ext->Cache);
        Ext->Cache = NULL;
        InterlockedDecrement(&g_Ic.ActiveHddCount);
        return STATUS_SUCCESS;
    }

    /* Activate interception atomically */
    InterlockedExchange(&Ext->CachingActive, 1);
    return STATUS_SUCCESS;
}

void IcStopAndCleanupVolumeCache(IC_VOLUME_EXT *Ext, BOOLEAN FlushDirty) {
    if (!Ext) return;

    LONG wasActive = InterlockedExchange(&Ext->CachingActive, 0);
    if (wasActive != 0) {
        if (FlushDirty && Ext->WorkerThreadObj != NULL) {
            (void)IcFlushVolumeSync(Ext, TRUE);
        }
        IcStopVolumeWorker(Ext);
        if (Ext->Cache != NULL) {
            ic_cache_destroy(Ext->Cache);
            Ext->Cache = NULL;
        }
        if (Ext->CowLog != NULL) {
            ic_cow_close(Ext->CowLog, FlushDirty ? 1 : 0);
            Ext->CowLog = NULL;
        }
        InterlockedExchangePointer((PVOID volatile *)&Ext->CowOwnerCtrlFileObj, NULL);
        {
            PFILE_OBJECT oldBacking = (PFILE_OBJECT)InterlockedExchangePointer(
                (PVOID volatile *)&Ext->CowBackingFileObj, NULL);
            if (oldBacking != NULL) {
                ObDereferenceObject(oldBacking);
            }
        }
        InterlockedDecrement(&g_Ic.ActiveHddCount);
    }
}
