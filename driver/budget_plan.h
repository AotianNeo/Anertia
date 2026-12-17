#ifndef ANERTIA_BUDGET_PLAN_H
#define ANERTIA_BUDGET_PLAN_H

/* Include a not-yet-active volume during admission. Donors must release their
 * lines before either the new worker or an existing borrower can consume them.
 * IoAcquireRemoveLock pins the snapshot. Never wait under VolumeListLock. */
static NTSTATUS IcPlanBudgetsLocked(const IC_POLICY_REQUEST *Policy, BOOLEAN Sample,
                                    IC_RAM_BUDGET *Joining) {
    IC_VOLUME_EXT *snapshot[IC_MAX_VOLUMES];
    IC_POOL_ROW *rows = g_Ic.BudgetRows;
    ULONG n = 0, maxMb = g_Ic.RegMaxRamMb, minMb = g_Ic.RegMinRamMb;
    BOOLEAN global = (!Policy || Policy->volume_id == 0xFFFFFFFFu) ? TRUE : FALSE;
    BOOLEAN found = global;
    /* Emergency shrink never lends released space. Do not abort a shrink
     * of healthy volumes if another device disappears during this pass. */
    const BOOLEAN shrinkOnly = (g_Ic.BudgetPressure && !Joining && !Policy) ? TRUE : FALSE;
    ULONG skipped = 0;
    ULONG legacyMb = (ULONG)InterlockedCompareExchange(&g_Ic.LegacyMaxRamMb, 0, 0);
    if (Policy && global && (Policy->set_mask & IC_POLICY_SET_MAX_RAM)) legacyMb = 0;
    NTSTATUS status = STATUS_SUCCESS;

    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        IC_VOLUME_EXT *v = g_Ic.Volumes[i];
        if (!v || !InterlockedCompareExchange(&v->CachingActive, 0, 0)) continue;
        if (InterlockedCompareExchange(&v->Removing, 0, 0) ||
            InterlockedCompareExchange(&v->StoppingCache, 0, 0) ||
            !NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snapshot))) {
            if (shrinkOnly) continue;
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        snapshot[n++] = v;
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);
    if (!NT_SUCCESS(status)) goto done;
    if (Joining && n == IC_MAX_VOLUMES) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto done;
    }
    if (Policy && global) {
        if (Policy->set_mask & IC_POLICY_SET_MAX_RAM) maxMb = Policy->max_ram_mb;
        if (Policy->set_mask & IC_POLICY_SET_MIN_RAM) minMb = Policy->min_ram_mb;
    }

    RtlZeroMemory(rows, sizeof(g_Ic.BudgetRows));
    for (ULONG i = 0; i < n; ++i) {
        IC_VOLUME_EXT *v = snapshot[i];
        IC_POOL_ROW *r = &rows[i];
        IC_STATS s;
        IC_WORKER_CMD cmd;
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.Type = IC_CMD_GET_STATS;
        cmd.OutPtr = &s;
        status = IcSubmitWorkerCommandSync(v, &cmd);
        if (!NT_SUCCESS(status)) {
            if (!shrinkOnly) goto done;
            skipped |= 1u << i;
            r->paused = 1u;
            status = STATUS_SUCCESS;
            continue;
        }
        r->current = s.target_blocks;
        r->live = s.live_blocks;
        r->dirty = s.dirty_blocks;
        r->old_max = s.max_blocks;
        r->old_min = s.min_blocks;
        r->limit = v->UserMaxBlocks;
        r->floor = v->UserMinBlocks;
        if (Policy && !global && v->VolumeId == Policy->volume_id) {
            found = TRUE;
            if (Policy->set_mask & IC_POLICY_SET_MAX_RAM)
                r->limit = Policy->max_ram_mb * IC_POOL_BLOCKS_PER_MB;
            if (Policy->set_mask & IC_POLICY_SET_MIN_RAM)
                r->floor = Policy->min_ram_mb * IC_POOL_BLOCKS_PER_MB;
        }
        r->paused = InterlockedCompareExchange(&v->Paused, 0, 0) ? 1u : 0u;
        r->heat = (Sample || r->paused)
            ? ic_pool_sample(&v->PoolHistory, &s, r->paused) : v->PoolHistory.heat;
    }
    if (!found) {
        status = STATUS_NOT_FOUND;
        goto done;
    }
    {
        IC_RAM_BUDGET base = ic_compute_auto_ram_budget(g_Ic.TotalPhysicalRamBytes, 1u);
        const ULONG total = n + (Joining ? 1u : 0u);
        ULONG effective = maxMb;
        if (legacyMb && total) {
            /* Keep the old per-volume ceiling. Do not multiply it without
             * bound when several partitions appear at once. */
            ic_u64 quarter = g_Ic.TotalPhysicalRamBytes >> 22;
            ic_u32 safe = quarter > IC_POOL_MAX_MB ? IC_POOL_MAX_MB : (ic_u32)quarter;
            effective = ic_pool_min(legacyMb * total, safe ? safe : 1u);
            for (ULONG i = 0; i < total; ++i) {
                if (!rows[i].limit) rows[i].limit = legacyMb * IC_POOL_BLOCKS_PER_MB;
            }
        }
        ic_pool_plan(rows, total, ic_pool_profile(base, effective, minMb), g_Ic.BudgetPressure, Sample);
    }
    for (ULONG pass = 0; pass < 2; ++pass) {
        for (ULONG i = 0; i < n; ++i) {
            if (skipped & (1u << i)) continue;
            IC_VOLUME_EXT *v = snapshot[i];
            IC_POOL_ROW *r = &rows[i];
            IC_RAM_BUDGET *b = &r->next;
            BOOLEAN grow = (b->target_blocks > r->current && b->target_blocks >= r->live)
                         ? TRUE : FALSE;
            if ((grow ? 1u : 0u) != pass) continue;
            /* A failed dirty eviction may have changed target without freeing
             * live lines. Always retry that shrink before crediting borrowers. */
            if ((g_Ic.BudgetPressure ? 1 : 0) == InterlockedCompareExchange(&v->LowMemShrunk, 0, 0) &&
                r->current == b->target_blocks && r->live <= r->current &&
                r->old_min == b->min_blocks && r->old_max == b->max_blocks) continue;
            IC_WORKER_CMD cmd;
            RtlZeroMemory(&cmd, sizeof(cmd));
            cmd.Type = IC_CMD_REBALANCE_BUDGET;
            cmd.InPtr = b;
            cmd.BoolArg1 = g_Ic.BudgetPressure;
            NTSTATUS cs = IcSubmitWorkerCommandSync(v, &cmd);
            if (!NT_SUCCESS(cs)) status = cs;
        }
        if (!NT_SUCCESS(status)) goto done;
    }
    g_Ic.RegMaxRamMb = maxMb;
    g_Ic.RegMinRamMb = minMb;
    InterlockedExchange(&g_Ic.LegacyMaxRamMb, (LONG)legacyMb);
    if (Policy && !global) {
        for (ULONG i = 0; i < n; ++i) {
            if (snapshot[i]->VolumeId != Policy->volume_id) continue;
            if (Policy->set_mask & IC_POLICY_SET_MAX_RAM)
                snapshot[i]->UserMaxBlocks = Policy->max_ram_mb * IC_POOL_BLOCKS_PER_MB;
            if (Policy->set_mask & IC_POLICY_SET_MIN_RAM)
                snapshot[i]->UserMinBlocks = Policy->min_ram_mb * IC_POOL_BLOCKS_PER_MB;
        }
    }
    if (Joining) *Joining = rows[n].next;
done:
    for (ULONG i = 0; i < n; ++i) {
        IoReleaseRemoveLock(&snapshot[i]->RemoveLock, (PVOID)snapshot);
    }
    return status;
}

/* Serialize SET_POLICY with activation and other policy updates. Worker-owned
 * overrides are assigned by IC_CMD_SET_POLICY, in order with power changes.
 * Publish the default for future attachments only after successful fan-out.
 * A global strict-flush or RAM setting has meaning with zero active volumes.
 * Pause, defer, fallback and single-volume commands still require a worker. */
static NTSTATUS IcApplyPolicyLocked(IC_POLICY_REQUEST *req) {
    const ic_u32 ram = IC_POLICY_SET_MAX_RAM | IC_POLICY_SET_MIN_RAM;
    const BOOLEAN all = req->volume_id == 0xFFFFFFFFu;
    if ((req->set_mask & ~ram) == 0u && (req->set_mask & ram))
        return IcPlanBudgetsLocked(req, FALSE, NULL);

    IC_VOLUME_EXT *snap[IC_MAX_VOLUMES];
    ULONG n = 0;
    NTSTATUS status = STATUS_SUCCESS;
    ExAcquireFastMutex(&g_Ic.VolumeListLock);
    for (ULONG i = 0; i < IC_MAX_VOLUMES; ++i) {
        IC_VOLUME_EXT *v = g_Ic.Volumes[i];
        if (!v || (!all && v->VolumeId != req->volume_id) ||
            !InterlockedCompareExchange(&v->CachingActive, 0, 0) ||
            InterlockedCompareExchange(&v->Removing, 0, 0) ||
            InterlockedCompareExchange(&v->StoppingCache, 0, 0)) continue;
        if (NT_SUCCESS(IoAcquireRemoveLock(&v->RemoveLock, (PVOID)snap)))
            snap[n++] = v;
    }
    ExReleaseFastMutex(&g_Ic.VolumeListLock);

    if (!n && (!all || !(req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH) ||
               (req->set_mask & ~(ram | IC_POLICY_SET_HONOR_APP_FLUSH))))
        return STATUS_NOT_FOUND;
    for (ULONG i = 0; i < n; ++i) {
        IC_WORKER_CMD cmd;
        RtlZeroMemory(&cmd, sizeof(cmd));
        cmd.Type = IC_CMD_SET_POLICY;
        cmd.InPtr = req;
        NTSTATUS cs = IcSubmitWorkerCommandSync(snap[i], &cmd);
        if (!NT_SUCCESS(cs)) status = cs;
        IoReleaseRemoveLock(&snap[i]->RemoveLock, (PVOID)snap);
    }
    if (req->set_mask & (ram | IC_POLICY_SET_PAUSED)) {
        NTSTATUS st = IcPlanBudgetsLocked(NT_SUCCESS(status) ? req : NULL, FALSE, NULL);
        if (NT_SUCCESS(status)) status = st;
    }
    if (NT_SUCCESS(status) && all && (req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH))
        InterlockedExchange(&g_Ic.RegCowStrictFlush, req->honor_app_flush ? 1 : 0);
    return status;
}

#endif
