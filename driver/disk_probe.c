#include "anertia_drv.h"
#include "boot_policy.h"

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

static NTSTATUS QueryRegDword(HANDLE Key, PCWSTR ValueName, ULONG *Value) {
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, ValueName);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG resultLen = 0;
    NTSTATUS st = ZwQueryValueKey(Key, &name, KeyValuePartialInformation, buf, sizeof(buf), &resultLen);
    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            RtlCopyMemory(Value, info->Data, sizeof(ULONG));
            return STATUS_SUCCESS;
        }
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
    return st;
}

static ULONG ReadRegDword(HANDLE Key, PCWSTR ValueName, ULONG DefaultVal) {
    ULONG value = 0;
    return NT_SUCCESS(QueryRegDword(Key, ValueName, &value)) ? value : DefaultVal;
}

static ULONGLONG ReadRegQword(HANDLE Key, PCWSTR ValueName, ULONGLONG DefaultVal) {
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, ValueName);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONGLONG)];
    ULONG resultLen = 0;
    NTSTATUS st = ZwQueryValueKey(Key, &name, KeyValuePartialInformation, buf, sizeof(buf), &resultLen);
    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_QWORD && info->DataLength == sizeof(ULONGLONG)) {
            ULONGLONG val = 0;
            RtlCopyMemory(&val, info->Data, sizeof(ULONGLONG));
            return val;
        }
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            ULONG val32 = 0;
            RtlCopyMemory(&val32, info->Data, sizeof(ULONG));
            return (ULONGLONG)val32;
        }
    }
    return DefaultVal;
}

/* Only a missing value permits an old single-extent map. An unreadable,
 * incomplete or corrupt new map must never revive a stale legacy offset. */
static void ReadBootHotPackMap(HANDLE key) {
    UNICODE_STRING name;
    ULONG buf[(sizeof(KEY_VALUE_PARTIAL_INFORMATION) + IC_BOOT_MAP_BYTES + 3u) / 4u];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    ULONG used = 0;
    RtlInitUnicodeString(&name, L"BootHotPackMap");
    NTSTATUS st = ZwQueryValueKey(key, &name, KeyValuePartialInformation, buf, sizeof(buf), &used);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND) return;
    g_Ic.RegBootHotPackMapPresent = TRUE;
    if (NT_SUCCESS(st) && info->Type == REG_BINARY && info->DataLength == IC_BOOT_MAP_BYTES)
        RtlCopyMemory(g_Ic.RegBootHotPackMap, info->Data, IC_BOOT_MAP_BYTES);
}

void IcLoadRegistryParameters(PUNICODE_STRING RegistryPath) {
    g_Ic.RegDeferWriteMs        = IC_DEFAULT_DEFER_MS;
    g_Ic.RegMaxRamMb            = 0; /* 0 = automatic elastic sizing */
    g_Ic.RegMinRamMb            = 0;
    g_Ic.LegacyMaxRamMb         = 0;
    g_Ic.RegCowStrictFlush      = 0; /* No CoW always implies strict flush. */
    g_Ic.RegForceAllDisks       = 0;
    g_Ic.RegCacheNonSystemDisks = 0;
    g_Ic.RegPowerPolicyMode     = 0;
    g_Ic.RegSimulatePowerTier   = 0;
    g_Ic.RegBootVolumeBytes     = 0;
    g_Ic.RegBootNtfsSerial      = 0;
    g_Ic.RegBootCowArmed        = 0;
    g_Ic.RegBootCowOffset       = 0;
    g_Ic.RegBootCowLength       = 0;
    g_Ic.RegBootHotPackArmed    = 0;
    g_Ic.RegBootHotPackOffset   = 0;
    g_Ic.RegBootHotPackLength   = 0;
    g_Ic.RegBootHotPackMapPresent = FALSE;
    RtlZeroMemory(g_Ic.RegBootHotPackMap, sizeof(g_Ic.RegBootHotPackMap));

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
        g_Ic.RegDeferWriteMs        = ReadRegDword(hKey, L"DeferWriteMs", IC_DEFAULT_DEFER_MS);
        ULONG sharedMb = 0;
        NTSTATUS sharedStatus = QueryRegDword(hKey, L"PoolMaxRamMB", &sharedMb);
        ULONG legacyMb = sharedStatus == STATUS_OBJECT_NAME_NOT_FOUND
                       ? ReadRegDword(hKey, L"MaxRamMB", 0) : 0;
        IcInitializeRamPolicy(sharedStatus, sharedMb, legacyMb, ReadRegDword(hKey, L"MinRamMB", 0));
        g_Ic.RegCowStrictFlush      = ReadRegDword(hKey, L"CowStrictFlush", 0) ? 1 : 0;
        g_Ic.RegForceAllDisks       = ReadRegDword(hKey, L"ForceEnableOnAllDisks", 0);
        g_Ic.RegCacheNonSystemDisks = ReadRegDword(hKey, L"CacheNonSystemDisks", 0);
        g_Ic.RegPowerPolicyMode     = (LONG)ReadRegDword(hKey, L"PowerPolicyMode", 0);
        g_Ic.RegSimulatePowerTier   = (LONG)ReadRegDword(hKey, L"SimulatePowerTier", 0);

        g_Ic.RegBootVolumeBytes     = ReadRegQword(hKey, L"BootVolumeBytes", 0);
        g_Ic.RegBootNtfsSerial      = ReadRegQword(hKey, L"BootNtfsSerial", 0);
        g_Ic.RegBootCowArmed        = ReadRegDword(hKey, L"BootCowArmed", 0) ? 1 : 0;
        g_Ic.RegBootCowOffset       = ReadRegQword(hKey, L"BootCowOffset", 0);
        g_Ic.RegBootCowLength       = ReadRegQword(hKey, L"BootCowLength", 0);
        g_Ic.RegBootHotPackArmed    = ReadRegDword(hKey, L"BootHotPackArmed", 0);
        g_Ic.RegBootHotPackOffset   = ReadRegQword(hKey, L"BootHotPackOffset", 0);
        g_Ic.RegBootHotPackLength   = ReadRegQword(hKey, L"BootHotPackLength", 0);
        if (g_Ic.RegBootHotPackArmed) ReadBootHotPackMap(hKey);
        ZwClose(hKey);
    }
    ic_free(buf, IC_DRV_POOL_TAG);
}

void IcReloadDynamicPowerRegistryParams(void) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (g_Ic.RegistryPath.Buffer == NULL || g_Ic.RegistryPath.Length == 0) return;

    USHORT extraBytes = (USHORT)(sizeof(L"\\Parameters"));
    USHORT totalLen = (USHORT)(g_Ic.RegistryPath.Length + extraBytes);
    PWCHAR buf = (PWCHAR)ic_alloc_zero(totalLen, IC_DRV_POOL_TAG);
    if (!buf) return;

    UNICODE_STRING paramPath;
    paramPath.Buffer = buf;
    paramPath.Length = 0;
    paramPath.MaximumLength = totalLen;
    RtlCopyUnicodeString(&paramPath, &g_Ic.RegistryPath);
    RtlAppendUnicodeToString(&paramPath, L"\\Parameters");

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &paramPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE hKey = NULL;
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_READ, &oa))) {
        ULONG mode = ReadRegDword(hKey, L"PowerPolicyMode", 0);
        ULONG sim  = ReadRegDword(hKey, L"SimulatePowerTier", 0);
        InterlockedExchange(&g_Ic.RegPowerPolicyMode, (LONG)mode);
        InterlockedExchange(&g_Ic.RegSimulatePowerTier, (LONG)sim);
        ZwClose(hKey);
    }
    ic_free(buf, IC_DRV_POOL_TAG);
}

/* Clear Parameters\BootCowArmed = 0 + ZwFlushKey on caller PASSIVE_LEVEL thread (NEVER inside C: worker!) */
void IcClearBootCowArmedRegistry(void) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (g_Ic.RegistryPath.Buffer == NULL || g_Ic.RegistryPath.Length == 0) return;

    USHORT extraBytes = (USHORT)(sizeof(L"\\Parameters"));
    USHORT totalLen = (USHORT)(g_Ic.RegistryPath.Length + extraBytes);
    PWCHAR buf = (PWCHAR)ic_alloc_zero(totalLen, IC_DRV_POOL_TAG);
    if (!buf) return;

    UNICODE_STRING paramPath;
    paramPath.Buffer = buf;
    paramPath.Length = 0;
    paramPath.MaximumLength = totalLen;
    RtlCopyUnicodeString(&paramPath, &g_Ic.RegistryPath);
    RtlAppendUnicodeToString(&paramPath, L"\\Parameters");

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &paramPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE hKey = NULL;
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_SET_VALUE, &oa))) {
        UNICODE_STRING valName;
        ULONG zeroVal = 0u;
        RtlInitUnicodeString(&valName, L"BootCowArmed");
        if (NT_SUCCESS(ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &zeroVal, sizeof(zeroVal))) &&
            NT_SUCCESS(ZwFlushKey(hKey))) {
            InterlockedExchange(&g_Ic.RegBootCowArmed, 0);
        }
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

    UCHAR *buf = (UCHAR *)ic_alloc_zero(512u, IC_DRV_POOL_TAG);
    if (!buf) return;
    ULONG_PTR ret = 0;
    NTSTATUS st = IcSendSyncIoctl(
        LowerDev,
        IOCTL_STORAGE_QUERY_PROPERTY,
        &q, sizeof(q),
        buf, 512u,
        &ret
    );
    if (NT_SUCCESS(st) && ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        PSTORAGE_DEVICE_DESCRIPTOR dd = (PSTORAGE_DEVICE_DESCRIPTOR)buf;
        if (dd->RemovableMedia || dd->BusType == BusTypeUsb) {
            *OutRemovable = TRUE;
        }
    }
    ic_free(buf, IC_DRV_POOL_TAG);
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

/* ==================== System Boot Partition & Physical Disk Discovery ==================== */

/*
 * Iteratively resolves \SystemRoot in Object Manager (up to 8 hops) down to a 2-component
 * device path such as \Device\HarddiskVolume3, using ONLY ZwOpenSymbolicLinkObject +
 * ZwQuerySymbolicLinkObject (zero filesystem mount and zero IoGetDeviceObjectPointer re-entrancy!).
 */
static BOOLEAN ResolveSystemRootVolumeName(UNICODE_STRING *OutName, PWCHAR OutBuf, USHORT OutBufBytes) {
    if (!OutName || !OutBuf || OutBufBytes < 64u || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    const USHORT scratchBytes = 1024u;
    const USHORT maxChars = (USHORT)((scratchBytes / sizeof(WCHAR)) - 1u);
    PWCHAR curBuf = (PWCHAR)ic_alloc_zero(scratchBytes, IC_DRV_POOL_TAG);
    PWCHAR tgtBuf = (PWCHAR)ic_alloc_zero(scratchBytes, IC_DRV_POOL_TAG);
    if (!curBuf || !tgtBuf) {
        ic_free(curBuf, IC_DRV_POOL_TAG);
        ic_free(tgtBuf, IC_DRV_POOL_TAG);
        return FALSE;
    }

    UNICODE_STRING initStr;
    RtlInitUnicodeString(&initStr, L"\\SystemRoot");
    RtlCopyMemory(curBuf, initStr.Buffer, initStr.Length);
    USHORT curChars = (USHORT)(initStr.Length / sizeof(WCHAR));

    for (ULONG hop = 0; hop < 8u; ++hop) {
        while (curChars > 1u && curBuf[curChars - 1u] == L'\\') {
            curChars--;
        }

        BOOLEAN resolvedHop = FALSE;
        USHORT tryChars = curChars;
        while (tryChars > 1u) {
            UNICODE_STRING prefix;
            prefix.Buffer = curBuf;
            prefix.Length = (USHORT)(tryChars * sizeof(WCHAR));
            prefix.MaximumLength = prefix.Length;

            OBJECT_ATTRIBUTES oa;
            InitializeObjectAttributes(&oa, &prefix, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
            HANDLE hLink = NULL;
            if (NT_SUCCESS(ZwOpenSymbolicLinkObject(&hLink, SYMBOLIC_LINK_QUERY, &oa))) {
                UNICODE_STRING target;
                target.Buffer = tgtBuf;
                target.Length = 0;
                target.MaximumLength = (USHORT)(scratchBytes - sizeof(WCHAR));
                ULONG retLen = 0;
                NTSTATUS qst = ZwQuerySymbolicLinkObject(hLink, &target, &retLen);
                ZwClose(hLink);

                if (NT_SUCCESS(qst) && target.Length > 0) {
                    USHORT tgtChars = (USHORT)(target.Length / sizeof(WCHAR));
                    while (tgtChars > 1u && tgtBuf[tgtChars - 1u] == L'\\') {
                        tgtChars--;
                    }
                    USHORT suffixChars = (USHORT)(curChars - tryChars);
                    if ((ULONG)tgtChars + (ULONG)suffixChars <= (ULONG)maxChars) {
                        if (suffixChars > 0) {
                            /* Move suffix via tgtBuf tail before copying back to curBuf */
                            RtlCopyMemory(tgtBuf + tgtChars, curBuf + tryChars, (SIZE_T)suffixChars * sizeof(WCHAR));
                        }
                        curChars = (USHORT)(tgtChars + suffixChars);
                        RtlCopyMemory(curBuf, tgtBuf, (SIZE_T)curChars * sizeof(WCHAR));
                        curBuf[curChars] = L'\0';
                        resolvedHop = TRUE;
                    }
                    break;
                }
            }

            /* Peel rightmost '\component' and try the parent prefix (e.g. strip '\Windows') */
            USHORT pos = tryChars;
            while (pos > 0 && curBuf[pos - 1u] != L'\\') {
                pos--;
            }
            if (pos <= 1u) {
                break;
            }
            tryChars = (USHORT)(pos - 1u);
        }

        if (!resolvedHop) {
            break;
        }
    }

    /* Strip any remaining filesystem subpath (such as '\Windows') down to 2-component '\Device\<VolumeName>' */
    BOOLEAN ok = FALSE;
    if (curChars > 2u && curBuf[0] == L'\\') {
        ULONG slashes = 0;
        USHORT cutChars = curChars;
        for (USHORT i = 0; i < curChars; ++i) {
            if (curBuf[i] == L'\\') {
                slashes++;
                if (slashes == 3u) {
                    cutChars = i;
                    break;
                }
            }
        }
        if (slashes >= 2u && (ULONG)cutChars * sizeof(WCHAR) + sizeof(WCHAR) <= (ULONG)OutBufBytes) {
            RtlZeroMemory(OutBuf, OutBufBytes);
            RtlCopyMemory(OutBuf, curBuf, (SIZE_T)cutChars * sizeof(WCHAR));
            OutName->Buffer = OutBuf;
            OutName->Length = (USHORT)(cutChars * sizeof(WCHAR));
            OutName->MaximumLength = OutBufBytes;
            ok = TRUE;
        }
    }

    ic_free(curBuf, IC_DRV_POOL_TAG);
    ic_free(tgtBuf, IC_DRV_POOL_TAG);
    return ok;
}

/*
 * Verifies sector 0 (512B VBR at byte offset 0) on Ext->LowerDeviceObject against registry-persisted
 * BootVolumeBytes + BootNtfsSerial ("NTFS    " @ 0x03..0x0A and 64-bit LE VolumeSerialNumber @ 0x48).
 * Safe to invoke right inside IRP_MN_START_DEVICE BEFORE ntfs.sys mounts C: or IopMarkBootPartition runs!
 */
static BOOLEAN VerifyBootNtfsIdentityForLength(IC_VOLUME_EXT *Ext, ULONGLONG VolBytes) {
    if (!Ext || !Ext->LowerDeviceObject || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    if (g_Ic.RegBootVolumeBytes == 0 || g_Ic.RegBootNtfsSerial == 0) {
        return FALSE;
    }
    if (VolBytes != g_Ic.RegBootVolumeBytes) {
        return FALSE;
    }

    ULONG readLen = (Ext->SectorSize >= 4096u) ? 4096u : IC_SECTOR_SIZE;
    ic_u8 *sec0 = (ic_u8 *)ic_alloc_zero(readLen, IC_DRV_POOL_TAG);
    if (sec0 == NULL) {
        return FALSE;
    }

    IC_RESULT rr = IcLowerDiskRead(Ext, 0ULL, sec0, readLen);
    BOOLEAN matched = FALSE;
    if (rr == IC_OK && memcmp(sec0 + 0x03u, "NTFS    ", 8u) == 0) {
        ULONGLONG liveSerial = 0;
        RtlCopyMemory(&liveSerial, sec0 + 0x48u, sizeof(ULONGLONG));
        if (liveSerial == g_Ic.RegBootNtfsSerial) {
            matched = TRUE;
        }
    }

    ic_free(sec0, IC_DRV_POOL_TAG);
    return matched;
}

static BOOLEAN CheckIsVolumeSystemBoot(IC_VOLUME_EXT *Ext, const UNICODE_STRING *SysRootDevName) {
    if (!Ext) return FALSE;
    if (Ext->PhysicalDeviceObject != NULL &&
        (Ext->PhysicalDeviceObject->Flags & DO_SYSTEM_BOOT_PARTITION) != 0) {
        return TRUE;
    }
    if (Ext->LowerDeviceObject != NULL &&
        (Ext->LowerDeviceObject->Flags & DO_SYSTEM_BOOT_PARTITION) != 0) {
        return TRUE;
    }
    if (VerifyBootNtfsIdentityForLength(Ext, Ext->VolumeBytes)) {
        return TRUE;
    }
    if (SysRootDevName != NULL && SysRootDevName->Buffer != NULL && SysRootDevName->Length > 0 &&
        Ext->PhysicalDeviceObject != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        const ULONG nameBufBytes = 512u;
        POBJECT_NAME_INFORMATION nameInfo =
            (POBJECT_NAME_INFORMATION)ic_alloc_zero(nameBufBytes, IC_DRV_POOL_TAG);
        if (nameInfo != NULL) {
            ULONG retLen = 0;
            NTSTATUS st = ObQueryNameString(Ext->PhysicalDeviceObject, nameInfo, nameBufBytes, &retLen);
            BOOLEAN match = (NT_SUCCESS(st) &&
                             nameInfo->Name.Buffer != NULL &&
                             nameInfo->Name.Length > 0 &&
                             RtlEqualUnicodeString(&nameInfo->Name, SysRootDevName, TRUE))
                            ? TRUE : FALSE;
            ic_free(nameInfo, IC_DRV_POOL_TAG);
            if (match) return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN IcIsVolumeEligibleToCache(IC_VOLUME_EXT *Ext) {
    if (!Ext || !Ext->Probed || ReadAcquire(&Ext->PermanentBypass)) return FALSE;
    if (InterlockedCompareExchange(&Ext->Removing, 0, 0) != 0) return FALSE;
    if (Ext->IsRemovable || Ext->VolumeBytes < IC_MIN_VOLUME_BYTES) return FALSE;
    if (!Ext->SingleDiskExtent || Ext->DiskNumber == 0xFFFFFFFFu) return FALSE;
    if (!Ext->IsRotationalHdd && g_Ic.RegForceAllDisks == 0) return FALSE;

    if (g_Ic.RegCacheNonSystemDisks == 0) {
        LONG sysDisk = InterlockedCompareExchange(&g_Ic.SystemDiskNumber, 0, 0);
        if (sysDisk < 0 || Ext->DiskNumber != (ULONG)sysDisk) {
            return FALSE;
        }
    }
    return TRUE;
}

#include "budget_plan.h"

/* Activation and policy publication use the same mutex. No caller holds a
 * spin lock or a list lock while waiting for the worker or for this mutex. */
NTSTATUS IcSetVolumePolicy(IC_POLICY_REQUEST *Policy) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    KeWaitForSingleObject(&g_Ic.BudgetMutex, Executive, KernelMode, FALSE, NULL);
    NTSTATUS st = IcApplyPolicyLocked(Policy);
    KeReleaseMutex(&g_Ic.BudgetMutex, FALSE);
    return st;
}

NTSTATUS IcRebalanceActiveVolumeBudgets(const IC_POLICY_REQUEST *Policy) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    KeWaitForSingleObject(&g_Ic.BudgetMutex, Executive, KernelMode, FALSE, NULL);
    NTSTATUS st = IcPlanBudgetsLocked(Policy, FALSE, NULL);
    KeReleaseMutex(&g_Ic.BudgetMutex, FALSE);
    return st;
}

NTSTATUS IcPollMemoryBudgets(BOOLEAN Pressure) {
    KeWaitForSingleObject(&g_Ic.BudgetMutex, Executive, KernelMode, FALSE, NULL);
    g_Ic.BudgetPressure = Pressure;
    NTSTATUS st = IcPlanBudgetsLocked(NULL, TRUE, NULL);
    KeReleaseMutex(&g_Ic.BudgetMutex, FALSE);
    return st;
}

static BOOLEAN IcActivateVolumeCacheLocked(IC_VOLUME_EXT *Ext) {
    if (!Ext || InterlockedCompareExchange(&Ext->CachingActive, 0, 0) != 0) {
        return FALSE;
    }
    if (!IcIsVolumeEligibleToCache(Ext)) {
        return FALSE;
    }

    IC_RAM_BUDGET budget;
    if (!NT_SUCCESS(IcPlanBudgetsLocked(NULL, FALSE, &budget))) return FALSE;
    Ext->MaxRamMb = budget.max_blocks / IC_POOL_BLOCKS_PER_MB;
    Ext->MinRamMb = budget.min_blocks / IC_POOL_BLOCKS_PER_MB;
    InterlockedExchange(&Ext->LowMemShrunk, g_Ic.BudgetPressure ? 1 : 0);
    RtlZeroMemory(&Ext->PoolHistory, sizeof(Ext->PoolHistory));
    Ext->SpindleSlot   = (Ext->DiskNumber != 0xFFFFFFFFu)
                         ? (LONG)(Ext->DiskNumber & IC_SPINDLE_MASK) : -1;

    /* Compute safe initial DeferWriteMs & HonorAppFlush before first block enters cache:
     * Without an attached Outer-Track CoW log, default to 0 ms Write-Through + HonorAppFlush=TRUE
     * unless the user explicitly opted into PowerPolicyMode=1 (ForceAggressive15s). */
    {
        LONG curTier = InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0);
        if (curTier < (LONG)IC_POWER_TIER_BATTERY_OK || curTier > (LONG)IC_POWER_TIER_LOW_BATTERY_WT) {
            curTier = (LONG)IcQueryEffectivePowerTier(0);
            InterlockedExchange(&g_Ic.CurrentPowerTier, curTier);
        }
        LONG mode = InterlockedCompareExchange(&g_Ic.RegPowerPolicyMode, 0, 0);
        if (Ext->LowerFlushUnsupported || curTier == (LONG)IC_POWER_TIER_LOW_BATTERY_WT) {
            Ext->DeferWriteMs  = 0u;
            Ext->HonorAppFlush = TRUE;
        } else if (mode == 1) {
            Ext->DeferWriteMs  = g_Ic.RegDeferWriteMs;
            Ext->HonorAppFlush = TRUE; /* Follow the configured flush policy once a journal is attached. */
        } else {
            Ext->DeferWriteMs  = 0u;
            Ext->HonorAppFlush = TRUE;
        }
    }

    RtlZeroMemory(&Ext->DiskOps, sizeof(Ext->DiskOps));
    Ext->DiskOps.ctx                    = Ext;
    Ext->DiskOps.read_bytes             = IcLowerDiskRead;
    Ext->DiskOps.write_bytes            = IcLowerDiskWrite;
    Ext->DiskOps.flush_disk             = IcLowerDiskFlush;
    Ext->DiskOps.has_foreground_waiters = IcHasForegroundWaiters;
    Ext->DiskOps.now_ms                 = IcKernelNowMs;

    /*
     * Boot-Start Phase-0 Pre-NTFS CoW Crash Replay & Early HotPack Arming (Non-Blocking PnP!):
     * We validate the NTFS VBR identity here and arm Ext->Phase0CowArmed / Ext->EarlyHotPackArmed
     * so IcVolumeWorkerThread executes heavy CoW replay + HotPack preload BEFORE dequeuing the
     * very first NTFS IRP — zero IRP_MN_START_DEVICE blocking and strict causal ordering!
     */
    if (Ext->IsSystemBoot && !Ext->Phase0BootChecked) {
        Ext->Phase0BootChecked = TRUE;
        IcSelectBootMaps(Ext, VerifyBootNtfsIdentityForLength(Ext, Ext->VolumeBytes));
    }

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
    cfg.sector_size          = Ext->SectorSize;

    Ext->Cache = ic_cache_create(&cfg, &Ext->DiskOps);
    if (Ext->Cache == NULL) {
        return FALSE;
    }
    InterlockedExchange(&Ext->MlEnabled, ic_cache_get_ml_enabled(Ext->Cache) ? 1 : 0);

    /* Never reset PnP's one-way stop flag. Removal can start while the
     * budget is being computed, before thread creation, or before publish. */
    if (ReadAcquire(&Ext->Removing) || ReadAcquire(&Ext->StoppingCache)) {
        ic_cache_destroy(Ext->Cache);
        Ext->Cache = NULL;
        return FALSE;
    }
    NTSTATUS st = IcStartVolumeWorker(Ext);
    if (!NT_SUCCESS(st)) {
        ic_cache_destroy(Ext->Cache);
        Ext->Cache = NULL;
        return FALSE;
    }

    KIRQL irql;
    KeAcquireSpinLock(&Ext->QueueLock, &irql);
    if (Ext->Removing || Ext->StoppingCache) {
        KeReleaseSpinLock(&Ext->QueueLock, irql);
        IcStopVolumeWorker(Ext);
        ic_cache_destroy(Ext->Cache);
        Ext->Cache = NULL;
        return FALSE;
    }
    InterlockedIncrement(&g_Ic.ActiveHddCount);
    InterlockedExchange(&Ext->CachingActive, 1);
    Ext->ActivationPublished = TRUE;
    KeSetEvent(&Ext->ActivationReady, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&Ext->QueueLock, irql);
    return TRUE;
}

void IcTryResolveAndActivateSystemVolumes(void) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    KeWaitForSingleObject(&g_Ic.ProbeMutex, Executive, KernelMode, FALSE, NULL);

    IC_VOLUME_EXT *snap[IC_MAX_VOLUMES];
    ULONG n = 0;
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        IC_VOLUME_EXT *v = g_Ic.Volumes[i];
        if (v != NULL && InterlockedCompareExchange(&v->Removing, 0, 0) == 0) {
            if (NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snap))) {
                snap[n++] = v;
            }
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    PWCHAR sysBuf = (PWCHAR)ic_alloc_zero(512u, IC_DRV_POOL_TAG);
    UNICODE_STRING sysVolName;
    RtlZeroMemory(&sysVolName, sizeof(sysVolName));
    BOOLEAN hasSysName = (sysBuf != NULL) ? ResolveSystemRootVolumeName(&sysVolName, sysBuf, 512u) : FALSE;

    for (ULONG i = 0; i < n; ++i) {
        IC_VOLUME_EXT *v = snap[i];
        if (v->Probed && !v->IsSystemBoot) {
            if (CheckIsVolumeSystemBoot(v, hasSysName ? &sysVolName : NULL)) {
                /* A non-system volume may already be cached before SystemRoot
                 * resolves. Never attempt late recovery behind mounted NTFS. */
                if (InterlockedCompareExchange(&v->CachingActive, 0, 0) && !v->Phase0BootChecked) {
                    v->Phase0BootChecked = TRUE;
                    if (InterlockedCompareExchange(&g_Ic.RegBootCowArmed, 0, 0))
                        InterlockedExchange(&v->EarlyCowUnavailable, 1);
                }
                v->IsSystemBoot = TRUE;
            }
        }
        if (v->IsSystemBoot && v->SingleDiskExtent && v->DiskNumber != 0xFFFFFFFFu) {
            InterlockedCompareExchange(&g_Ic.SystemDiskNumber, (LONG)v->DiskNumber, -1);
        }
    }
    if (sysBuf != NULL) {
        ic_free(sysBuf, IC_DRV_POOL_TAG);
    }

    for (ULONG i = 0; i < n; ++i) {
        IC_VOLUME_EXT *v = snap[i];
        if (InterlockedCompareExchange(&v->CachingActive, 0, 0) == 0 && IcIsVolumeEligibleToCache(v)) {
            KeWaitForSingleObject(&g_Ic.BudgetMutex, Executive, KernelMode, FALSE, NULL);
            (void)IcActivateVolumeCacheLocked(v);
            KeReleaseMutex(&g_Ic.BudgetMutex, FALSE);
        }
    }

    for (ULONG i = 0; i < n; ++i) {
        IoReleaseRemoveLock(&snap[i]->RemoveLock, (PVOID)snap);
    }

    KeReleaseMutex(&g_Ic.ProbeMutex, FALSE);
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

    /* 2. Query Disk / Partition Numbers + Single-Disk Volume Extent verification */
    ULONG diskNum = 0xFFFFFFFFu;
    ULONG partNum = 0xFFFFFFFFu;
    STORAGE_DEVICE_NUMBER devNum;
    RtlZeroMemory(&devNum, sizeof(devNum));
    if (NT_SUCCESS(IcSendSyncIoctl(Ext->LowerDeviceObject, IOCTL_STORAGE_GET_DEVICE_NUMBER,
                                   NULL, 0, &devNum, sizeof(devNum), &ret))) {
        diskNum = devNum.DeviceNumber;
        partNum = devNum.PartitionNumber;
    }

    BOOLEAN singleDiskExtent = FALSE;
    UCHAR extBuf[sizeof(VOLUME_DISK_EXTENTS) + 4u * sizeof(DISK_EXTENT)];
    RtlZeroMemory(extBuf, sizeof(extBuf));
    ULONG_PTR extRet = 0;
    NTSTATUS extSt = IcSendSyncIoctl(
        Ext->LowerDeviceObject,
        IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
        NULL, 0,
        extBuf, sizeof(extBuf),
        &extRet
    );
    if (NT_SUCCESS(extSt) && extRet >= sizeof(VOLUME_DISK_EXTENTS)) {
        const VOLUME_DISK_EXTENTS *vde = (const VOLUME_DISK_EXTENTS *)extBuf;
        if (vde->NumberOfDiskExtents == 1u) {
            singleDiskExtent = TRUE;
            if (diskNum == 0xFFFFFFFFu) {
                diskNum = vde->Extents[0].DiskNumber;
            }
        } else {
            /* Spanned / striped / mirrored multi-disk volume -> never cache! */
            singleDiskExtent = FALSE;
        }
    } else if (extSt == STATUS_BUFFER_OVERFLOW) {
        singleDiskExtent = FALSE;
    } else if (diskNum != 0xFFFFFFFFu) {
        singleDiskExtent = TRUE;
    }

    /* 3. Probe Sector Alignment, Removable Flag, and Seek Penalty (Mechanical HDD detection) */
    ULONG sectorSize = IC_SECTOR_SIZE;
    BOOLEAN isRemovable = FALSE;
    BOOLEAN isHdd = FALSE;
    ProbeSectorAlignment(Ext->LowerDeviceObject, &sectorSize);
    ProbeDeviceDescriptor(Ext->LowerDeviceObject, &isRemovable);
    BOOLEAN probedPenalty = ProbeSeekPenalty(Ext->LowerDeviceObject, &isHdd);

    KeWaitForSingleObject(&g_Ic.ProbeMutex, Executive, KernelMode, FALSE, NULL);
    Ext->VolumeBytes      = (ULONGLONG)lenInfo.Length.QuadPart;
    Ext->DiskNumber       = diskNum;
    Ext->PartitionNumber  = partNum;
    Ext->SingleDiskExtent = singleDiskExtent;
    Ext->SectorSize       = sectorSize;
    Ext->IsRemovable      = isRemovable;
    Ext->IsRotationalHdd  = (probedPenalty && isHdd) ? TRUE : FALSE;
    Ext->Probed           = TRUE;
    /* ProbeMutex also serializes activation. This decision is sticky for
     * this device extension. Unknown seek penalty, removable media and
     * force-enabled disks retain the normal activation/ordering path. */
    if (probedPenalty && !isHdd && !isRemovable && !g_Ic.RegForceAllDisks &&
        !Ext->CachingActive && !Ext->StoppingCache && !Ext->Removing)
        InterlockedExchange(&Ext->PermanentBypass, 1);
    KeReleaseMutex(&g_Ic.ProbeMutex, FALSE);

    /* Resolve system disk (if C: just arrived) and activate all eligible system-disk partitions */
    IcTryResolveAndActivateSystemVolumes();
    return STATUS_SUCCESS;
}

void IcStopAndCleanupVolumeCache(IC_VOLUME_EXT *Ext, BOOLEAN FlushDirty) {
    if (!Ext) return;
    if (InterlockedCompareExchange(&Ext->StoppingCache, 1, 0) != 0) return;

    if (InterlockedCompareExchange(&Ext->CachingActive, 0, 0) != 0) {
        /*
         * P0-E.4 Race-Free Stop Sequence:
         *   When FlushDirty is TRUE (normal REMOVE_DEVICE), pause cleanly FIRST while CachingActive==1
         *   so the worker drains all queued IRPs, flushes L1 + destages CoW, and flips Paused=1
         *   atomically under QueueLock BEFORE CachingActive drops to 0!
         */
        if (FlushDirty && Ext->WorkerThreadObj != NULL) {
            NTSTATUS pauseStatus = IcPauseVolumeSync(Ext);
            if (!NT_SUCCESS(pauseStatus)) {
                /* IRP_MN_REMOVE_DEVICE cannot be vetoed. */
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                           "Anertia: final pause failed on volume %lu (0x%08X)\n",
                           Ext->VolumeId, pauseStatus);
            }
        }

        KIRQL oldIrql;
        KeAcquireSpinLock(&Ext->QueueLock, &oldIrql);
        InterlockedExchange(&Ext->CachingActive, 0);
        KeReleaseSpinLock(&Ext->QueueLock, oldIrql);

        IcStopVolumeWorker(Ext);
        IcDiscardReadyReadAhead(Ext);
        IcFreePopulatePool(Ext);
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
        (void)IcRebalanceActiveVolumeBudgets(NULL);
    }
}
