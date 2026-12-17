#ifndef ANERTIA_ACTIVATION_H
#define ANERTIA_ACTIVATION_H

/* QueueLock is the single admission point. A thread object can exist
 * before activation commits. Do not publish a stack-owned command until
 * there is a consumer that will run through the normal queue drain. */
static NTSTATUS IcQueueCommandLocked(IC_VOLUME_EXT *Ext, IC_WORKER_CMD *Cmd) {
    if (!Ext->ActivationPublished || !Ext->CachingActive || Ext->StopWorker ||
        Ext->WorkerThreadObj == NULL) return STATUS_DEVICE_NOT_READY;
    /* Only the internal final pause may enter while removing. User pause
     * requests use IC_CMD_SET_POLICY, which is rejected like all other IOCTLs. */
    if ((Ext->Removing || Ext->StoppingCache) && Cmd->Type != IC_CMD_PAUSE_VOLUME)
        return STATUS_DELETE_PENDING;
    if (Ext->Paused) Ext->PausedQueueOnly = 1;
    Cmd->OrderedBefore = Ext->OrderedIssued;
    InsertTailList(&Ext->CmdQueue, &Cmd->ListEntry);
    KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* ActivationPublished records the outcome of a single activation attempt.
 * Keep it set until a successfully published thread has actually exited:
 * stop can win the race against that thread's first wait. */
static void IcSignalWorkerStopLocked(IC_VOLUME_EXT *Ext) {
    InterlockedExchange(&Ext->StopWorker, 1);
    KeSetEvent(&Ext->ActivationReady, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Ext->WorkEvent, IO_DISK_INCREMENT, FALSE);
}

/* An aborted activation normally has no commands. Even in a failed
 * initialization, no caller may be left waiting on a dead worker.
 * The caller's stack can disappear as soon as DoneEvent is signaled. */
static void IcFailAbortedCommands(IC_VOLUME_EXT *Ext) {
    for (;;) {
        KIRQL irql;
        KeAcquireSpinLock(&Ext->QueueLock, &irql);
        if (IsListEmpty(&Ext->CmdQueue)) {
            KeReleaseSpinLock(&Ext->QueueLock, irql);
            break;
        }
        PLIST_ENTRY e = RemoveHeadList(&Ext->CmdQueue);
        IC_WORKER_CMD *cmd = CONTAINING_RECORD(e, IC_WORKER_CMD, ListEntry);
        KeReleaseSpinLock(&Ext->QueueLock, irql);
        cmd->Status = STATUS_DEVICE_NOT_READY;
        KeSetEvent(&cmd->DoneEvent, IO_NO_INCREMENT, FALSE);
    }
}

#endif
