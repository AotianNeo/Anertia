#include "anertia_drv.h"

/*
 * Elastic Memory Pressure & Battery/UPS Power-Aware Watcher:
 *   1. Monitors \KernelObjects\LowMemoryCondition to flush & release RAM immediately under pressure.
 *   2. Polls Windows ACPI battery/UPS state via ZwPowerInformation(SystemBatteryState) (+ live
 *      Parameters\PowerPolicyMode & SimulatePowerTier) every 2 seconds, enforcing:
 *        - Tier 1 (POWER_BATTERY_OK)     : 15000 ms defer-write when battery/UPS backed (AC or >=25%)
 *        - Tier 2 (POWER_SAFE_DESKTOP)   : 3000 ms defer-write + safe sync flush barrier on unbacked desktop
 *        - Tier 3 (POWER_LOW_BATTERY_WT) : immediate emergency dirty flush to 0 B + 0 ms write-through (<25%)
 */

IC_POWER_TIER IcQueryEffectivePowerTier(LONG PrevTier) {
    IcReloadDynamicPowerRegistryParams();

    LONG sim = InterlockedCompareExchange(&g_Ic.RegSimulatePowerTier, 0, 0);
    if (sim == 1) return IC_POWER_TIER_BATTERY_OK;
    if (sim == 2) return IC_POWER_TIER_SAFE_DESKTOP;
    if (sim == 3) return IC_POWER_TIER_LOW_BATTERY_WT;

    LONG mode = InterlockedCompareExchange(&g_Ic.RegPowerPolicyMode, 0, 0);

    IC_SYSTEM_BATTERY_STATE bat;
    RtlZeroMemory(&bat, sizeof(bat));
    NTSTATUS st = STATUS_NOT_SUPPORTED;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        st = ZwPowerInformation(SystemBatteryState, NULL, 0, &bat, sizeof(bat));
    }
    if (!NT_SUCCESS(st)) {
        return (mode == 1) ? IC_POWER_TIER_BATTERY_OK : IC_POWER_TIER_SAFE_DESKTOP;
    }

    if (bat.BatteryPresent && !bat.AcOnLine) {
        ULONG pct = (bat.MaxCapacity > 0u)
                    ? (ULONG)(((ULONGLONG)bat.RemainingCapacity * 100ULL) / (ULONGLONG)bat.MaxCapacity)
                    : 0u;
        /* Low-battery emergency with 25% enter / 30% exit hysteresis (overrides PowerPolicyMode!) */
        ULONG threshold = (PrevTier == (LONG)IC_POWER_TIER_LOW_BATTERY_WT) ? 30u : 25u;
        if (bat.MaxCapacity == 0u || pct < threshold) {
            return IC_POWER_TIER_LOW_BATTERY_WT;
        }
    }

    if (mode == 1) return IC_POWER_TIER_BATTERY_OK;
    if (mode == 2) return IC_POWER_TIER_SAFE_DESKTOP;

    return bat.BatteryPresent ? IC_POWER_TIER_BATTERY_OK : IC_POWER_TIER_SAFE_DESKTOP;
}

void IcEvaluateAndApplyPowerPolicy(BOOLEAN ForceBroadcast) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    KeWaitForSingleObject(&g_Ic.PowerMutex, Executive, KernelMode, FALSE, NULL);

    LONG prevTier = InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0);
    IC_POWER_TIER newTier = IcQueryEffectivePowerTier(prevTier);
    InterlockedExchange(&g_Ic.CurrentPowerTier, (LONG)newTier);

    BOOLEAN needBroadcast = (ForceBroadcast || ((LONG)newTier != prevTier)) ? TRUE : FALSE;
    if (needBroadcast) {
        IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
        ULONG n = 0;

        ExAcquireFastMutex(&g_Ic.VolumeListLock);
        for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
            IC_VOLUME_EXT *v = g_Ic.Volumes[i];
            if (v != NULL &&
                InterlockedCompareExchange(&v->Removing, 0, 0) == 0 &&
                InterlockedCompareExchange(&v->CachingActive, 0, 0) != 0) {
                if (NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snapshot))) {
                    snapshot[n++] = v;
                }
            }
        }
        ExReleaseFastMutex(&g_Ic.VolumeListLock);

        for (ULONG i = 0; i < n; ++i) {
            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type      = IC_CMD_APPLY_POWER_TIER;
            cmd.UlongArg1 = (ULONG)newTier;
            (void)IcSubmitWorkerCommandSync(snapshot[i], &cmd);
            IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
        }

        if (newTier == IC_POWER_TIER_LOW_BATTERY_WT) {
            IcFlushAllVolumesSync(TRUE);
        }
    }

    KeReleaseMutex(&g_Ic.PowerMutex, FALSE);
}

static void IcBroadcastMemoryCommand(IC_CMD_TYPE Type) {
    IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
    ULONG n = 0;

    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        IC_VOLUME_EXT *v = g_Ic.Volumes[i];
        if (v != NULL && InterlockedCompareExchange(&v->CachingActive, 0, 0) != 0) {
            if (NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snapshot))) {
                snapshot[n++] = v;
            }
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    for (ULONG i = 0; i < n; ++i) {
        IC_WORKER_CMD cmd;
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.Type = Type;
        (void)IcSubmitWorkerCommandSync(snapshot[i], &cmd);
        IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
    }
}

static void IcMemoryWatcherThread(PVOID Context) {
    UNREFERENCED_PARAMETER(Context);

    UNICODE_STRING lowMemName;
    RtlInitUnicodeString(&lowMemName, L"\\KernelObjects\\LowMemoryCondition");

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &lowMemName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hLowMem = NULL;
    PKEVENT lowMemEvent = NULL;
    if (NT_SUCCESS(ZwOpenEvent(&hLowMem, SYNCHRONIZE, &oa))) {
        if (!NT_SUCCESS(ObReferenceObjectByHandle(hLowMem, SYNCHRONIZE, *ExEventObjectType,
                                                  KernelMode, (PVOID *)&lowMemEvent, NULL))) {
            lowMemEvent = NULL;
        }
    }

    ULONG calmTicks = 0;
    BOOLEAN currentlyShrunk = FALSE;
    LARGE_INTEGER interval;
    interval.QuadPart = -20000000LL; /* 2 seconds power-tier & memory health poll */
    LARGE_INTEGER bootPollInterval;
    bootPollInterval.QuadPart = -2500000LL; /* 250 ms early-boot poll until \SystemRoot resolves */

    IcEvaluateAndApplyPowerPolicy(TRUE);

    for (;;) {
        if (InterlockedCompareExchange(&g_Ic.SystemDiskNumber, -1, -1) == -1) {
            IcTryResolveAndActivateSystemVolumes();
        }
        IcEvaluateAndApplyPowerPolicy(FALSE);

        PLARGE_INTEGER waitTimeout =
            (InterlockedCompareExchange(&g_Ic.SystemDiskNumber, -1, -1) == -1)
            ? &bootPollInterval : &interval;

        if (lowMemEvent != NULL) {
            PVOID objs[2];
            objs[0] = &g_Ic.MemWatchStopEvent;
            objs[1] = lowMemEvent;

            NTSTATUS st = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode, FALSE, waitTimeout, NULL);
            if (st == STATUS_WAIT_0) {
                break; /* Stop requested */
            }
            if (st == STATUS_WAIT_1) {
                /* Windows signaled LowMemoryCondition! Immediately shrink cache to protect foreground apps */
                InterlockedIncrement(&g_Ic.LowMemoryEvents);
                calmTicks = 0;
                currentlyShrunk = TRUE;
                IcBroadcastMemoryCommand(IC_CMD_LOW_MEMORY);

                /* Cool-down 2 seconds so we don't spin while event stays signaled */
                LARGE_INTEGER cool;
                cool.QuadPart = -20000000LL;
                if (KeWaitForSingleObject(&g_Ic.MemWatchStopEvent, Executive, KernelMode, FALSE, &cool) == STATUS_WAIT_0) {
                    break;
                }
                continue;
            }
            /* STATUS_TIMEOUT: memory is calm */
            if (currentlyShrunk) {
                calmTicks++;
                if (calmTicks >= 15u) { /* 30 seconds (15 x 2s) of calm RAM -> gently re-expand toward target */
                    calmTicks = 0;
                    currentlyShrunk = FALSE;
                    IcBroadcastMemoryCommand(IC_CMD_MEM_RECOVERED);
                }
            }
        } else {
            if (KeWaitForSingleObject(&g_Ic.MemWatchStopEvent, Executive, KernelMode, FALSE, waitTimeout) == STATUS_WAIT_0) {
                break;
            }
        }
    }

    if (lowMemEvent != NULL) ObDereferenceObject(lowMemEvent);
    if (hLowMem != NULL) ZwClose(hLowMem);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS IcStartMemoryWatcher(void) {
    KeInitializeEvent(&g_Ic.MemWatchStopEvent, NotificationEvent, FALSE);
    HANDLE hThread = NULL;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, &oa, NULL, NULL, IcMemoryWatcherThread, NULL);
    if (!NT_SUCCESS(st)) return st;

    st = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                   (PVOID *)&g_Ic.MemWatchThreadObj, NULL);
    ZwClose(hThread);
    return st;
}

void IcStopMemoryWatcher(void) {
    if (g_Ic.MemWatchThreadObj == NULL) return;
    KeSetEvent(&g_Ic.MemWatchStopEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(g_Ic.MemWatchThreadObj, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(g_Ic.MemWatchThreadObj);
    g_Ic.MemWatchThreadObj = NULL;
}
