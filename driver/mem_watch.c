#include "anertia_drv.h"

/*
 * Elastic Memory Pressure Watcher:
 * Monitors Windows' official \KernelObjects\LowMemoryCondition event.
 * On 16 GB RAM + HDD machines, the instant Chrome / a heavy game triggers low memory,
 * Anertia immediately flushes dirty blocks in LBA order and frees clean RAM pages
 * back to Windows down to MinRamMb, then smoothly re-expands once memory pressure subsides!
 */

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
    interval.QuadPart = -50000000LL; /* 5 seconds */
    LARGE_INTEGER bootPollInterval;
    bootPollInterval.QuadPart = -2500000LL; /* 250 ms early-boot poll until \SystemRoot resolves */

    for (;;) {
        if (InterlockedCompareExchange(&g_Ic.SystemDiskNumber, -1, -1) == -1) {
            IcTryResolveAndActivateSystemVolumes();
        }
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
                if (calmTicks >= 6u) { /* 30 seconds of calm RAM -> gently re-expand toward target */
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
