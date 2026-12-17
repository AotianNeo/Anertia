#ifndef ANERTIA_BOOT_POLICY_H
#define ANERTIA_BOOT_POLICY_H

/* Only a missing key enables the pre-ABI-2 per-volume limit. An invalid
 * type must not resurrect an old cap. For out-of-domain DWORDs use the
 * machine's automatic ceiling/floor, never an enormous nonpaged pool. */
static void IcInitializeRamPolicy(NTSTATUS sharedStatus, ULONG sharedMb, ULONG legacyMb, ULONG minMb) {
    IC_RAM_BUDGET safe = ic_compute_auto_ram_budget(g_Ic.TotalPhysicalRamBytes, 1u);
    ULONG ceiling = safe.max_blocks / IC_POOL_BLOCKS_PER_MB;
    ULONG floorMb = safe.min_blocks / IC_POOL_BLOCKS_PER_MB;
    g_Ic.RegMaxRamMb = 0;
    g_Ic.LegacyMaxRamMb = 0;
    if (sharedStatus == STATUS_OBJECT_NAME_NOT_FOUND) {
        g_Ic.LegacyMaxRamMb = (LONG)(legacyMb <= IC_POOL_MAX_MB ? legacyMb : ceiling);
    } else if (NT_SUCCESS(sharedStatus)) {
        g_Ic.RegMaxRamMb = sharedMb <= IC_POOL_MAX_MB ? sharedMb : ceiling;
    }
    g_Ic.RegMinRamMb = minMb <= IC_POOL_MAX_MB ? minMb : floorMb;
}

/* Called before activation. An armed but unverified map is a recovery
 * warning, even if the worker never gets an extent to attempt replay. */
static void IcSelectBootMaps(IC_VOLUME_EXT *v, BOOLEAN verified) {
    if (InterlockedCompareExchange(&g_Ic.RegBootCowArmed, 0, 0)) {
        IC_COW_EXTENT journal = {g_Ic.RegBootCowOffset, g_Ic.RegBootCowLength};
        if (!verified || !ic_boot_ranges_valid(&journal, 1u, v->VolumeBytes, NULL)) {
            InterlockedExchange(&v->EarlyCowUnavailable, 1);
            return;
        }
        v->Phase0CowExtent = journal;
        v->Phase0CowArmed = TRUE;
    }
    if (!verified || !g_Ic.RegBootHotPackArmed) return;
    const IC_COW_EXTENT *cow = v->Phase0CowArmed ? &v->Phase0CowExtent : NULL;
    if (g_Ic.RegBootHotPackMapPresent) {
        v->EarlyHotPackCount = ic_decode_boot_map(g_Ic.RegBootHotPackMap,
            IC_BOOT_MAP_BYTES, v->VolumeBytes, g_Ic.RegBootNtfsSerial,
            cow, v->EarlyHotPackExtents);
    } else {
        v->EarlyHotPackExtents[0].start_byte_offset = g_Ic.RegBootHotPackOffset;
        v->EarlyHotPackExtents[0].length_bytes = g_Ic.RegBootHotPackLength;
        v->EarlyHotPackCount = ic_boot_ranges_valid(v->EarlyHotPackExtents, 1u,
            v->VolumeBytes, cow) ? 1u : 0u;
    }
    v->EarlyHotPackArmed = (v->EarlyHotPackCount != 0u);
}

#endif
