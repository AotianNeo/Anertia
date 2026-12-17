#ifndef ANERTIA_FLUSH_POLICY_H
#define ANERTIA_FLUSH_POLICY_H

/* Record a service attach failure only while the journal is missing.
 * A late failure report must not disable a subsequent successful attach. */
static void IcUpdateCowFallback(IC_VOLUME_EXT *v) {
    v->CowFailureWriteThrough = (v->CowLog == NULL) ? TRUE : FALSE;
}

static BOOLEAN IcRequireNoLogWriteThrough(const IC_VOLUME_EXT *v, LONG mode) {
    return v->CowLog == NULL && (mode != 1 || v->CowFailureWriteThrough);
}

/* Only application flushes on a pinned journal with deferred writes can
 * use the sequential commit path. Mandatory barriers bypass this decision. */
static BOOLEAN IcUseStrictAppFlush(const IC_VOLUME_EXT *v, ULONG deferMs) {
    if (v->CowLog == NULL || v->CowBackingFileObj == NULL || !deferMs ||
        v->LowerFlushUnsupported) return TRUE;
    if (v->UserCustomHonorFlush) return v->UserHonorAppFlush;
    return InterlockedCompareExchange(&g_Ic.RegCowStrictFlush, 0, 0) ? TRUE : FALSE;
}

#endif
