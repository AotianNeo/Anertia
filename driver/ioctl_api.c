#include "anertia_drv.h"

static ic_u32 BuildVolumeFlags(IC_VOLUME_EXT *Ext) {
    ic_u32 flags = 0;
    LONG sysDisk = InterlockedCompareExchange(&g_Ic.SystemDiskNumber, 0, 0);
    LONG pwrTier = InterlockedCompareExchange(&g_Ic.CurrentPowerTier, 0, 0);

    if (Ext->IsRotationalHdd) flags |= IC_VOL_FLAG_ROTATIONAL;
    if (InterlockedCompareExchange(&Ext->CachingActive, 0, 0) != 0) flags |= IC_VOL_FLAG_CACHING_ACTIVE;
    if (Ext->DeferWriteMs > 0) flags |= IC_VOL_FLAG_DEFER_WRITE;
    if (InterlockedCompareExchange(&Ext->Paused, 0, 0) != 0) flags |= IC_VOL_FLAG_PAUSED;
    if (InterlockedCompareExchange(&Ext->LowMemShrunk, 0, 0) != 0) flags |= IC_VOL_FLAG_LOW_MEM_SHRINK;
    if (Ext->CowLog != NULL) flags |= IC_VOL_FLAG_COW_LOG_ATTACHED;
    if (InterlockedCompareExchangePointer((PVOID volatile *)&Ext->CowBackingFileObj, NULL, NULL) != NULL) {
        flags |= IC_VOL_FLAG_COW_PINNED;
    }
    if (InterlockedCompareExchange(&Ext->PagingCount, 0, 0) > 0) flags |= IC_VOL_FLAG_HAS_PAGING;
    if (Ext->HonorAppFlush) flags |= IC_VOL_FLAG_HONOR_APP_FLUSH;
    if (Ext->IsSystemBoot) flags |= IC_VOL_FLAG_SYSTEM_BOOT;
    if (Ext->SingleDiskExtent && sysDisk >= 0 && Ext->DiskNumber == (ULONG)sysDisk) {
        flags |= IC_VOL_FLAG_SYSTEM_DISK;
    }
    if (InterlockedCompareExchange(&Ext->EarlyCowUnavailable, 0, 0))
        flags |= IC_VOL_FLAG_EARLY_COW_UNAVAILABLE;
    if (InterlockedCompareExchange(&Ext->EarlyCowReplayed, 0, 0) != 0) {
        flags |= IC_VOL_FLAG_EARLY_COW_REPLAYED;
    }
    if (InterlockedCompareExchange(&Ext->EarlyHotPackLoaded, 0, 0) != 0) {
        flags |= IC_VOL_FLAG_EARLY_HOTPACK_LOADED;
    }
    if (pwrTier == (LONG)IC_POWER_TIER_BATTERY_OK) {
        flags |= IC_VOL_FLAG_POWER_BATTERY_OK;
    } else if (pwrTier == (LONG)IC_POWER_TIER_SAFE_DESKTOP) {
        flags |= IC_VOL_FLAG_POWER_SAFE_DESKTOP;
    } else if (pwrTier == (LONG)IC_POWER_TIER_LOW_BATTERY_WT) {
        flags |= IC_VOL_FLAG_POWER_LOW_BATTERY_WT;
    }
    if (InterlockedCompareExchange(&Ext->MlEnabled, 0, 0) != 0) {
        flags |= IC_VOL_FLAG_ML_ENABLED;
    }
    return flags;
}
static void FillVolumeInfo(IC_VOLUME_EXT *Ext, IC_VOLUME_INFO *Out) {
    RtlZeroMemory(Out, sizeof(*Out));

    /* Refresh live partition length at PASSIVE_LEVEL so online diskpart shrink/extend via
     * \Device\VolMgrControl immediately updates VolumeBytes and purges shrunk tail blocks! */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && Ext->LowerDeviceObject != NULL &&
        InterlockedCompareExchange(&Ext->Removing, 0, 0) == 0) {
        GET_LENGTH_INFORMATION lenInfo;
        RtlZeroMemory(&lenInfo, sizeof(lenInfo));
        ULONG_PTR ret = 0;
        if (NT_SUCCESS(IcSendSyncIoctl(Ext->LowerDeviceObject, IOCTL_DISK_GET_LENGTH_INFO,
                                       NULL, 0, &lenInfo, sizeof(lenInfo), &ret)) &&
            lenInfo.Length.QuadPart > 0) {
            ULONGLONG liveBytes = (ULONGLONG)lenInfo.Length.QuadPart;
            if (liveBytes != Ext->VolumeBytes) {
                if (InterlockedCompareExchange(&Ext->CachingActive, 0, 0) != 0) {
                    (void)IcResizeVolumeSync(Ext, liveBytes);
                } else {
                    Ext->VolumeBytes = liveBytes;
                }
            }
        }
    }

    Out->volume_id        = Ext->VolumeId;
    Out->disk_number      = Ext->DiskNumber;
    Out->partition_number = Ext->PartitionNumber;
    Out->sector_size      = Ext->SectorSize;
    Out->block_size       = IC_BLOCK_SIZE;
    Out->volume_bytes     = Ext->VolumeBytes;
    Out->defer_write_ms   = Ext->DeferWriteMs;
    Out->max_ram_mb       = Ext->MaxRamMb;
    Out->min_ram_mb       = Ext->MinRamMb;
    Out->flags            = BuildVolumeFlags(Ext);

    if (InterlockedCompareExchange(&Ext->CachingActive, 0, 0) != 0 && Ext->WorkerThreadObj != NULL) {
        IC_STATS st;
        RtlZeroMemory(&st, sizeof(st));
        IC_WORKER_CMD cmd;
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.Type = IC_CMD_GET_STATS;
        cmd.OutPtr = &st;
        if (NT_SUCCESS(IcSubmitWorkerCommandSync(Ext, &cmd))) {
            Out->cache_budget_bytes      = (ic_u64)st.target_blocks * IC_BLOCK_SIZE;
            Out->cache_used_bytes        = (ic_u64)st.live_blocks * IC_BLOCK_SIZE;
            Out->dirty_bytes             = (ic_u64)st.dirty_blocks * IC_BLOCK_SIZE;
            Out->read_hits               = st.read_hits;
            Out->read_misses             = st.read_misses;
            Out->read_partial_hits       = st.read_partial_hits;
            Out->write_absorbed          = st.write_absorbed;
            Out->write_coalesced         = st.write_coalesced;
            Out->write_around_bypass     = st.write_around_bypass;
            Out->paging_bypass_writes    = st.paging_bypass_writes;
            Out->elevator_flushes        = st.elevator_flushes;
            Out->elevator_blocks_flushed = st.elevator_blocks_flushed;
            Out->cow_segments_written    = st.cow_segments_written;
            Out->cow_blocks_logged       = st.cow_blocks_logged;
            Out->cow_blocks_destaged     = st.cow_blocks_destaged;
            Out->cow_read_hits           = st.cow_read_hits;
            Out->boot_trace_count        = st.boot_trace_count;
            /* Refresh post-worker-fence fields (EarlyHotPackLoaded, CowPinned, PowerTier deferMs) */
            Out->defer_write_ms          = Ext->DeferWriteMs;
            Out->max_ram_mb              = Ext->MaxRamMb;
            Out->min_ram_mb              = Ext->MinRamMb;
            Out->flags                   = BuildVolumeFlags(Ext);
        }
    }
}

static IC_VOLUME_EXT *AcquireVolumeById(ULONG VolumeId, PVOID LockTag) {
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    IC_VOLUME_EXT *v = IcFindVolumeByIdLocked(VolumeId);
    if (v != NULL) {
        if (!NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, LockTag))) {
            v = NULL;
        }
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);
    return v;
}

NTSTATUS IcDispatchControlIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code   = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen  = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf    = Irp->AssociatedIrp.SystemBuffer;

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_STATE;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (InterlockedCompareExchange(&g_Ic.SystemDiskNumber, -1, -1) == -1) {
        IcTryResolveAndActivateSystemVolumes();
    }

    switch (code) {
        case IOCTL_ANERTIA_GET_GLOBAL_STATUS: {
            if (outLen < sizeof(IC_GLOBAL_STATUS) || buf == NULL) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            IC_GLOBAL_STATUS gs;
            RtlZeroMemory(&gs, sizeof(gs));
            gs.abi_version              = ANERTIA_ABI_VERSION;
            gs.global_flags             = IC_GLOBAL_SAFE_BOOT_MAPS | IC_GLOBAL_IO_STATS | IC_GLOBAL_SHARED_BUDGET |
                                          IC_GLOBAL_COW_LAYOUT_GUARD;
            if (InterlockedCompareExchange(&g_Ic.LegacyMaxRamMb, 0, 0))
                gs.global_flags |= IC_GLOBAL_LEGACY_RAM;
            gs.version_major            = ANERTIA_VERSION_MAJOR;
            gs.version_minor            = ANERTIA_VERSION_MINOR;
            gs.version_patch            = ANERTIA_VERSION_PATCH;
            gs.total_physical_ram_bytes = g_Ic.TotalPhysicalRamBytes;
            gs.low_memory_events        = (ic_u32)InterlockedCompareExchange(&g_Ic.LowMemoryEvents, 0, 0);

            IC_VOLUME_EXT *snap[IC_MAX_VOLUMES];
            ULONG n = 0;
            ExAcquireFastMutex(&g_Ic.VolumeListLock);
            for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
                if (g_Ic.Volumes[i] != NULL &&
                    InterlockedCompareExchange(&g_Ic.Volumes[i]->Removing, 0, 0) == 0 &&
                    NT_SUCCESS(IoAcquireRemoveLock(&g_Ic.Volumes[i]->RemoveLock, Irp))) {
                    snap[n++] = g_Ic.Volumes[i];
                }
            }
            ExReleaseFastMutex(&g_Ic.VolumeListLock);

            gs.volume_count = n;
            for (ULONG i = 0; i < n; ++i) {
                IC_VOLUME_INFO vi;
                FillVolumeInfo(snap[i], &vi);
                if (vi.flags & IC_VOL_FLAG_CACHING_ACTIVE) {
                    gs.active_hdd_volumes++;
                    gs.total_cache_budget_bytes += vi.cache_budget_bytes;
                    gs.total_cache_used_bytes   += vi.cache_used_bytes;
                    gs.total_dirty_bytes        += vi.dirty_bytes;
                }
                IoReleaseRemoveLock(&snap[i]->RemoveLock, Irp);
            }
            RtlCopyMemory(buf, &gs, sizeof(gs));
            status = STATUS_SUCCESS;
            info = sizeof(gs);
            break;
        }

        case IOCTL_ANERTIA_LIST_VOLUMES: {
            if (outLen < sizeof(IC_VOLUME_LIST) || buf == NULL) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            IC_VOLUME_LIST *vl = (IC_VOLUME_LIST *)buf;
            RtlZeroMemory(vl, sizeof(*vl));

            IC_VOLUME_EXT *snap[IC_MAX_VOLUMES];
            ULONG n = 0;
            ExAcquireFastMutex(&g_Ic.VolumeListLock);
            for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
                if (g_Ic.Volumes[i] != NULL &&
                    InterlockedCompareExchange(&g_Ic.Volumes[i]->Removing, 0, 0) == 0 &&
                    NT_SUCCESS(IoAcquireRemoveLock(&g_Ic.Volumes[i]->RemoveLock, Irp))) {
                    snap[n++] = g_Ic.Volumes[i];
                }
            }
            ExReleaseFastMutex(&g_Ic.VolumeListLock);

            vl->count = n;
            for (ULONG i = 0; i < n; ++i) {
                FillVolumeInfo(snap[i], &vl->volumes[i]);
                IoReleaseRemoveLock(&snap[i]->RemoveLock, Irp);
            }
            status = STATUS_SUCCESS;
            info = sizeof(*vl);
            break;
        }

        case IOCTL_ANERTIA_FLUSH_VOLUME: {
            if (inLen < sizeof(IC_FLUSH_REQUEST) || buf == NULL) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            IC_FLUSH_REQUEST req;
            RtlCopyMemory(&req, buf, sizeof(req));
            if (req.volume_id == 0xFFFFFFFFu) {
                status = IcFlushAllVolumesSync(req.destage_cow != 0);
            } else {
                IC_VOLUME_EXT *v = AcquireVolumeById(req.volume_id, Irp);
                if (v == NULL) {
                    status = STATUS_NOT_FOUND;
                } else {
                    status = IcFlushVolumeSync(v, req.destage_cow != 0);
                    IoReleaseRemoveLock(&v->RemoveLock, Irp);
                }
            }
            break;
        }

        case IOCTL_ANERTIA_SET_POLICY: {
            if (inLen < sizeof(IC_POLICY_REQUEST) || buf == NULL) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            IC_POLICY_REQUEST req;
            RtlCopyMemory(&req, buf, sizeof(req));

            if ((req.set_mask & IC_POLICY_COW_FALLBACK) &&
                (req.set_mask != (IC_POLICY_COW_FALLBACK | IC_POLICY_SET_DEFER_MS | IC_POLICY_SET_HONOR_APP_FLUSH) ||
                 req.defer_write_ms != 0 || req.honor_app_flush != 1 || req.volume_id == 0xFFFFFFFFu)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            if (((req.set_mask & IC_POLICY_SET_HONOR_APP_FLUSH) && req.honor_app_flush > 1u) ||
                ((req.set_mask & IC_POLICY_SET_MAX_RAM) && req.max_ram_mb > IC_POOL_MAX_MB) ||
                ((req.set_mask & IC_POLICY_SET_MIN_RAM) && req.min_ram_mb > IC_POOL_MAX_MB)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            status = IcSetVolumePolicy(&req);
            break;
        }

        case IOCTL_ANERTIA_GET_BOOT_TRACE: {
            if (inLen < sizeof(IC_BOOT_TRACE_REQUEST) || outLen < sizeof(IC_BOOT_TRACE_RESPONSE) || buf == NULL) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            IC_BOOT_TRACE_REQUEST req;
            RtlCopyMemory(&req, buf, sizeof(req));
            ULONG maxFit = (outLen - sizeof(IC_BOOT_TRACE_RESPONSE)) / sizeof(ic_u64);
            ULONG want = (req.max_entries > 0 && req.max_entries < maxFit) ? req.max_entries : maxFit;
            if (want > IC_MAX_PREFETCH_BLOCKS) want = IC_MAX_PREFETCH_BLOCKS;

            IC_VOLUME_EXT *v = AcquireVolumeById(req.volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }
            IC_BOOT_TRACE_RESPONSE *resp = (IC_BOOT_TRACE_RESPONSE *)buf;
            RtlZeroMemory(resp, sizeof(*resp));
            resp->volume_id = v->VolumeId;
            resp->block_size = IC_BLOCK_SIZE;

            if (want > 0 && InterlockedCompareExchange(&v->CachingActive, 0, 0) != 0) {
                IC_WORKER_CMD cmd;
                RtlZeroMemory(&cmd, sizeof(cmd));
                cmd.Type = IC_CMD_GET_BOOT_TRACE;
                cmd.UlongArg1 = want;
                cmd.OutPtr = (ic_u8 *)buf + sizeof(IC_BOOT_TRACE_RESPONSE);
                status = IcSubmitWorkerCommandSync(v, &cmd);
                if (NT_SUCCESS(status)) {
                    resp->count = cmd.OutCount;
                    info = sizeof(IC_BOOT_TRACE_RESPONSE) + (ULONG_PTR)cmd.OutCount * sizeof(ic_u64);
                }
            } else {
                status = STATUS_SUCCESS;
                info = sizeof(IC_BOOT_TRACE_RESPONSE);
            }
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        case IOCTL_ANERTIA_PREFETCH_BLOCKS: {
            if (inLen < sizeof(IC_PREFETCH_REQUEST) || buf == NULL) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            const IC_PREFETCH_REQUEST *req = (const IC_PREFETCH_REQUEST *)buf;
            if (req->count == 0 || req->count > IC_MAX_PREFETCH_BLOCKS ||
                inLen < sizeof(IC_PREFETCH_REQUEST) + req->count * sizeof(ic_u64)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            IC_VOLUME_EXT *v = AcquireVolumeById(req->volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }
            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type = IC_CMD_PREFETCH;
            cmd.InPtr = (ic_u8 *)buf + sizeof(IC_PREFETCH_REQUEST);
            cmd.UlongArg1 = req->count;
            status = IcSubmitWorkerCommandSync(v, &cmd);
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        case IOCTL_ANERTIA_ATTACH_COW_LOG: {
            if (inLen < sizeof(IC_COW_ATTACH_REQUEST) || buf == NULL) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            const IC_COW_ATTACH_REQUEST *req = (const IC_COW_ATTACH_REQUEST *)buf;
            if (req->extent_count != 1u || req->format_fresh != 0u ||
                (req->flags != 0u && req->flags != IC_COW_ATTACH_AUTO_DETACH_ON_CLOSE &&
                 req->flags != IC_COW_ATTACH_VALIDATE_ONLY && req->flags != IC_COW_ATTACH_PREPARE_ONLY)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            /* Mandatory backing_file_handle: reject 0 or INVALID_HANDLE_VALUE so clusters are ALWAYS kernel-pinned! */
            if (req->backing_file_handle == 0 || req->backing_file_handle == ~(ic_u64)0) {
                status = STATUS_INVALID_HANDLE;
                break;
            }
#if !defined(_WIN64)
            if (req->backing_file_handle > (ic_u64)(~(ULONG_PTR)0)) {
                status = STATUS_INVALID_HANDLE;
                break;
            }
#endif
            if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
                status = STATUS_INVALID_DEVICE_STATE;
                break;
            }

            IC_VOLUME_EXT *v = AcquireVolumeById(req->volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }

            /* Reference user-mode backing file HANDLE in caller's process context at PASSIVE_LEVEL
             * BEFORE queuing to the System worker thread (where user handles are invalid!). */
            PVOID rawFileObj = NULL;
            status = ObReferenceObjectByHandle(
                (HANDLE)(ULONG_PTR)req->backing_file_handle,
                FILE_READ_DATA | FILE_WRITE_DATA,
                *IoFileObjectType,
                UserMode,
                &rawFileObj,
                NULL
            );
            if (!NT_SUCCESS(status)) {
                IoReleaseRemoveLock(&v->RemoveLock, Irp);
                break;
            }
            PFILE_OBJECT backingFileObj = (PFILE_OBJECT)rawFileObj;

            /* P0-B.5 Ownership Guard: reject self-handle (\Device\AnertiaCtl) & cross-volume handles! */
            {
                PDEVICE_OBJECT relDev = IoGetRelatedDeviceObject(backingFileObj);
                if (relDev == g_Ic.ControlDevice || backingFileObj->DeviceObject == g_Ic.ControlDevice) {
                    ObDereferenceObject(backingFileObj);
                    IoReleaseRemoveLock(&v->RemoveLock, Irp);
                    status = STATUS_INVALID_HANDLE;
                    break;
                }
                PDEVICE_OBJECT volDev = (backingFileObj->Vpb != NULL && backingFileObj->Vpb->RealDevice != NULL)
                                        ? backingFileObj->Vpb->RealDevice
                                        : backingFileObj->DeviceObject;
                BOOLEAN sameVol = FALSE;
                if (volDev != NULL) {
                    PDEVICE_OBJECT baseDev = IoGetDeviceAttachmentBaseRef(volDev);
                    if (baseDev != NULL) {
                        if (baseDev == v->PhysicalDeviceObject || baseDev == v->LowerDeviceObject) {
                            sameVol = TRUE;
                        }
                        ObDereferenceObject(baseDev);
                    }
                }
                if (!sameVol) {
                    ObDereferenceObject(backingFileObj);
                    IoReleaseRemoveLock(&v->RemoveLock, Irp);
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }
            }

            PFILE_OBJECT ownerCtrlFileObj =
                ((req->flags & IC_COW_ATTACH_AUTO_DETACH_ON_CLOSE) != 0) ? sp->FileObject : NULL;

            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type    = IC_CMD_ATTACH_COW;
            cmd.InPtr   = (PVOID)req;
            cmd.PtrArg1 = backingFileObj;
            cmd.PtrArg2 = ownerCtrlFileObj;
            status = IcSubmitWorkerCommandSync(v, &cmd);
            if (cmd.OutPtr != NULL) {
                ObDereferenceObject(cmd.OutPtr);
            }
            if (!NT_SUCCESS(status) ||
                (req->flags & (IC_COW_ATTACH_VALIDATE_ONLY | IC_COW_ATTACH_PREPARE_ONLY)) != 0u) {
                ObDereferenceObject(backingFileObj);
            }
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        case IOCTL_ANERTIA_DETACH_COW_LOG: {
            if (inLen < sizeof(IC_COW_DETACH_REQUEST) || buf == NULL) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            IC_COW_DETACH_REQUEST req;
            RtlCopyMemory(&req, buf, sizeof(req));
            IC_VOLUME_EXT *v = AcquireVolumeById(req.volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }
            BOOLEAN isSysBoot = v->IsSystemBoot;
            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type = IC_CMD_DETACH_COW;
            cmd.BoolArg1 = (req.flush_before_detach != 0);
            status = IcSubmitWorkerCommandSync(v, &cmd);
            if (cmd.OutPtr != NULL) {
                ObDereferenceObject(cmd.OutPtr);
            }
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            /* P0-B.2: Clear BootCowArmed=0 on caller thread AFTER worker detach completes (zero C: deadlock!) */
            if (isSysBoot && NT_SUCCESS(status) && cmd.BoolArg2) {
                IcClearBootCowArmedRegistry();
            }
            break;
        }

        case IOCTL_ANERTIA_HOTPACK_SAVE:
        case IOCTL_ANERTIA_HOTPACK_LOAD: {
            if (inLen < sizeof(IC_HOTPACK_REQUEST) || outLen < sizeof(IC_HOTPACK_RESPONSE) || buf == NULL) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            const IC_HOTPACK_REQUEST *req = (const IC_HOTPACK_REQUEST *)buf;
            if (req->extent_count == 0 || req->extent_count > IC_MAX_COW_EXTENTS) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            IC_VOLUME_EXT *v = AcquireVolumeById(req->volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }
            IC_HOTPACK_RESPONSE resp;
            RtlZeroMemory(&resp, sizeof(resp));
            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type = (code == IOCTL_ANERTIA_HOTPACK_SAVE) ? IC_CMD_HOTPACK_SAVE : IC_CMD_HOTPACK_LOAD;
            cmd.InPtr = (PVOID)req;
            cmd.OutPtr = &resp;
            status = IcSubmitWorkerCommandSync(v, &cmd);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(buf, &resp, sizeof(resp));
                info = sizeof(resp);
            }
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        case IOCTL_ANERTIA_REFRESH_POWER: {
            if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                IcEvaluateAndApplyPowerPolicy(TRUE);
                status = STATUS_SUCCESS;
            } else {
                status = STATUS_INVALID_DEVICE_STATE;
            }
            break;
        }

        case IOCTL_ANERTIA_SET_ML_MODEL: {
            /* Header is 16 bytes (volume_id, set_mask, ml_enabled, reserved); full struct adds 4128B IC_ML_MODEL_BLOB */
            const ULONG hdrBytes = (ULONG)FIELD_OFFSET(IC_ML_SET_MODEL_REQUEST, model);
            if (inLen < hdrBytes || buf == NULL) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            const IC_ML_SET_MODEL_REQUEST *req = (const IC_ML_SET_MODEL_REQUEST *)buf;
            const ic_u32 validMask = IC_ML_SET_ENABLED | IC_ML_SET_MODEL | IC_ML_RESET_DEFAULT;
            if (req->set_mask == 0u || (req->set_mask & ~validMask) != 0u) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            if ((req->set_mask & IC_ML_SET_MODEL) != 0u) {
                if (inLen < sizeof(IC_ML_SET_MODEL_REQUEST)) {
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }
                IC_RESULT vr = ic_ml_validate_model(&req->model);
                if (vr != IC_OK) {
                    status = (vr == IC_ERR_CORRUPT) ? STATUS_DATA_ERROR : STATUS_INVALID_PARAMETER;
                    break;
                }
            }

            IC_VOLUME_EXT *snap[IC_MAX_VOLUMES];
            ULONG n = 0;
            ExAcquireFastMutex(&g_Ic.VolumeListLock);
            for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
                IC_VOLUME_EXT *v = g_Ic.Volumes[i];
                if (v != NULL &&
                    InterlockedCompareExchange(&v->Removing, 0, 0) == 0 &&
                    (req->volume_id == 0xFFFFFFFFu || v->VolumeId == req->volume_id)) {
                    if (NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, Irp))) {
                        snap[n++] = v;
                    }
                }
            }
            ExReleaseFastMutex(&g_Ic.VolumeListLock);

            status = (n > 0) ? STATUS_SUCCESS : STATUS_NOT_FOUND;
            for (ULONG i = 0; i < n; ++i) {
                if (InterlockedCompareExchange(&snap[i]->CachingActive, 0, 0) != 0) {
                    IC_WORKER_CMD cmd;
                    RtlZeroMemory(&cmd, sizeof(cmd));
                    cmd.Type = IC_CMD_SET_ML_MODEL;
                    cmd.InPtr = (PVOID)req;
                    NTSTATUS cst = IcSubmitWorkerCommandSync(snap[i], &cmd);
                    if (!NT_SUCCESS(cst)) status = cst;
                } else if (req->volume_id != 0xFFFFFFFFu) {
                    status = STATUS_DEVICE_NOT_READY;
                }
                IoReleaseRemoveLock(&snap[i]->RemoveLock, Irp);
            }
            break;
        }

        case IOCTL_ANERTIA_READ_ML_TRACE: {
            if (inLen < sizeof(IC_ML_TRACE_REQUEST) || outLen < sizeof(IC_ML_TRACE_RESPONSE) || buf == NULL) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            IC_ML_TRACE_REQUEST req;
            RtlCopyMemory(&req, buf, sizeof(req));
            ULONG maxFit = (outLen - (ULONG)sizeof(IC_ML_TRACE_RESPONSE)) / (ULONG)sizeof(IC_ML_TRACE_EVENT);
            ULONG want = (req.max_entries > 0u && req.max_entries < maxFit) ? req.max_entries : maxFit;
            if (want > IC_ML_TRACE_RING_CAPACITY) want = IC_ML_TRACE_RING_CAPACITY;

            IC_VOLUME_EXT *v = AcquireVolumeById(req.volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }

            IC_ML_TRACE_RESPONSE *resp = (IC_ML_TRACE_RESPONSE *)buf;
            RtlZeroMemory(resp, sizeof(*resp));
            resp->volume_id = v->VolumeId;

            if (InterlockedCompareExchange(&v->CachingActive, 0, 0) != 0) {
                IC_WORKER_CMD cmd;
                RtlZeroMemory(&cmd, sizeof(cmd));
                cmd.Type      = IC_CMD_READ_ML_TRACE;
                cmd.UlongArg1 = want;
                cmd.PtrArg1   = resp;
                cmd.OutPtr    = (want > 0u) ? ((ic_u8 *)buf + sizeof(IC_ML_TRACE_RESPONSE)) : NULL;
                status = IcSubmitWorkerCommandSync(v, &cmd);
                if (NT_SUCCESS(status)) {
                    resp->volume_id = v->VolumeId;
                    resp->count     = cmd.OutCount;
                    info = sizeof(IC_ML_TRACE_RESPONSE) + (ULONG_PTR)cmd.OutCount * sizeof(IC_ML_TRACE_EVENT);
                }
            } else {
                status = STATUS_SUCCESS;
                info = sizeof(IC_ML_TRACE_RESPONSE);
            }
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        case IOCTL_ANERTIA_GET_IO_STATS: {
            if (!buf || inLen < sizeof(ic_u32) || outLen < sizeof(IC_IO_STATS)) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            ic_u32 id;
            RtlCopyMemory(&id, buf, sizeof(id));
            IC_VOLUME_EXT *v = AcquireVolumeById(id, Irp);
            if (!v) {
                status = STATUS_NOT_FOUND;
                break;
            }
            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type = IC_CMD_GET_IO_STATS;
            cmd.OutPtr = buf;
            status = IcSubmitWorkerCommandSync(v, &cmd);
            if (NT_SUCCESS(status)) info = sizeof(IC_IO_STATS);
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        case IOCTL_ANERTIA_GET_ML_STATS: {
            if (inLen < sizeof(IC_ML_STATS_REQUEST) || outLen < sizeof(IC_ML_STATS) || buf == NULL) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            IC_ML_STATS_REQUEST req;
            RtlCopyMemory(&req, buf, sizeof(req));

            IC_VOLUME_EXT *v = AcquireVolumeById(req.volume_id, Irp);
            if (v == NULL) {
                status = STATUS_NOT_FOUND;
                break;
            }

            IC_ML_STATS mlSt;
            RtlZeroMemory(&mlSt, sizeof(mlSt));
            mlSt.volume_id = v->VolumeId;
            if (InterlockedCompareExchange(&v->CachingActive, 0, 0) != 0) {
                IC_WORKER_CMD cmd;
                RtlZeroMemory(&cmd, sizeof(cmd));
                cmd.Type   = IC_CMD_GET_ML_STATS;
                cmd.OutPtr = &mlSt;
                status = IcSubmitWorkerCommandSync(v, &cmd);
            } else {
                status = STATUS_SUCCESS;
            }
            if (NT_SUCCESS(status)) {
                mlSt.volume_id = v->VolumeId;
                RtlCopyMemory(buf, &mlSt, sizeof(mlSt));
                info = sizeof(mlSt);
            }
            IoReleaseRemoveLock(&v->RemoveLock, Irp);
            break;
        }

        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}
