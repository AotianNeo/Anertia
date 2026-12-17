/* Run the driver's real budget and flush decisions with a host-side volume
 * registry. No Windows calls, actual portable CoW engine on a RAM disk. */
#define main anertia_host_tests_main
#include "test_anertia.c"
#undef main
#include "../ram_pool.h"
#include "../boot_map.h"

typedef ic_u32 ULONG;
typedef ic_i32 LONG;
typedef int BOOLEAN;
typedef int NTSTATUS;
typedef void *PVOID;
enum { STATUS_SUCCESS=0, STATUS_DEVICE_NOT_READY=-1, STATUS_INSUFFICIENT_RESOURCES=-2,
       STATUS_NOT_FOUND=-3, STATUS_OBJECT_NAME_NOT_FOUND=-4,
       IC_CMD_GET_STATS=1, IC_CMD_REBALANCE_BUDGET=2, IC_CMD_SET_POLICY=3 };
#define NT_SUCCESS(v) ((v) >= 0)
#define InterlockedCompareExchange(p,a,b) (*(p))
#define InterlockedExchange(p,v) (*(p) = (v))
#define RtlZeroMemory(p,n) memset(p,0,n)
#define ExAcquireFastMutex(p) assert(++*(p) == 1)
#define ExReleaseFastMutex(p) assert(--*(p) == 0)
#define IoAcquireRemoveLock(p,tag) (*(p)<0 ? -1 : (++*(p),0))
#define IoReleaseRemoveLock(p,tag) assert(--*(p) == 0)
#define MB(n) ((n) * IC_POOL_BLOCKS_PER_MB)

typedef struct {
    int Type;
    void *OutPtr;
    const void *InPtr;
    BOOLEAN BoolArg1;
} IC_WORKER_CMD;
typedef struct {
    ULONG VolumeId, UserMaxBlocks, UserMinBlocks;
    LONG CachingActive, Removing, StoppingCache, Paused, LowMemShrunk;
    IC_POOL_HISTORY PoolHistory;
    int RemoveLock, failStats, failShrink, updates;
    IC_STATS s;
    int failPolicy;
    ic_u64 VolumeBytes;
    IC_COW_EXTENT Phase0CowExtent, EarlyHotPackExtents[IC_BOOT_HOTPACK_EXTENTS];
    LONG EarlyCowUnavailable;
    BOOLEAN Phase0CowArmed, EarlyHotPackArmed;
    ULONG EarlyHotPackCount;
    IC_COW_LOG *CowLog;
    void *CowBackingFileObj;
    BOOLEAN UserCustomHonorFlush, UserHonorAppFlush, LowerFlushUnsupported, CowFailureWriteThrough;
} IC_VOLUME_EXT;
static struct {
    IC_VOLUME_EXT *Volumes[IC_MAX_VOLUMES];
    IC_POOL_ROW BudgetRows[IC_MAX_VOLUMES];
    int VolumeListLock;
    ULONG RegMaxRamMb, RegMinRamMb;
    LONG RegCowStrictFlush, RegBootCowArmed;
    ULONG RegBootHotPackArmed;
    ic_u64 RegBootCowOffset, RegBootCowLength, RegBootHotPackOffset, RegBootHotPackLength;
    ic_u64 RegBootNtfsSerial;
    BOOLEAN RegBootHotPackMapPresent;
    ic_u8 RegBootHotPackMap[IC_BOOT_MAP_BYTES];
    LONG LegacyMaxRamMb;
    BOOLEAN BudgetPressure;
    ic_u64 TotalPhysicalRamBytes;
} g_Ic;

static NTSTATUS IcSubmitWorkerCommandSync(IC_VOLUME_EXT *v, IC_WORKER_CMD *cmd) {
    assert(!g_Ic.VolumeListLock && v->RemoveLock == 1);
    if (cmd->Type == IC_CMD_GET_STATS) {
        if (v->failStats) return STATUS_DEVICE_NOT_READY;
        *(IC_STATS *)cmd->OutPtr = v->s;
        return STATUS_SUCCESS;
    }
    if (cmd->Type == IC_CMD_SET_POLICY) {
        const IC_POLICY_REQUEST *req = cmd->InPtr;
        if (v->failPolicy) return STATUS_DEVICE_NOT_READY;
        if (req->set_mask & IC_POLICY_SET_HONOR_APP_FLUSH) {
            v->UserCustomHonorFlush = TRUE;
            v->UserHonorAppFlush = req->honor_app_flush != 0;
        }
        return STATUS_SUCCESS;
    }
    assert(cmd->Type == IC_CMD_REBALANCE_BUDGET);
    const IC_RAM_BUDGET *b = cmd->InPtr;
    ++v->updates;
    v->LowMemShrunk = cmd->BoolArg1;
    v->s.target_blocks = b->target_blocks;
    v->s.max_blocks = b->max_blocks;
    v->s.min_blocks = b->min_blocks;
    if (v->failShrink) return STATUS_DEVICE_NOT_READY;
    if (v->s.live_blocks > v->s.target_blocks) v->s.live_blocks = v->s.target_blocks;
    return STATUS_SUCCESS;
}

#include "../../driver/boot_policy.h"
#include "../../driver/budget_plan.h"
#include "../../driver/flush_policy.h"

static void test_boot_policy(void) {
    g_Ic.TotalPhysicalRamBytes = 8ULL << 30;
    IcInitializeRamPolicy(STATUS_OBJECT_NAME_NOT_FOUND, 0, 512u, 0);
    assert(g_Ic.LegacyMaxRamMb == 512 && !g_Ic.RegMaxRamMb);
    IcInitializeRamPolicy(STATUS_SUCCESS, ~0u, 512u, ~0u);
    assert(!g_Ic.LegacyMaxRamMb && g_Ic.RegMaxRamMb == 1024u && g_Ic.RegMinRamMb == 128u);
    IcInitializeRamPolicy(STATUS_SUCCESS, 0, 512u, 0);
    assert(!g_Ic.LegacyMaxRamMb && !g_Ic.RegMaxRamMb);
    IcInitializeRamPolicy(STATUS_DEVICE_NOT_READY, 123u, 512u, 0);
    assert(!g_Ic.LegacyMaxRamMb && !g_Ic.RegMaxRamMb);
    IcInitializeRamPolicy(STATUS_OBJECT_NAME_NOT_FOUND, 0, ~0u, 0);
    assert(g_Ic.LegacyMaxRamMb == 1024 && !g_Ic.RegMaxRamMb);

    IC_VOLUME_EXT v = {0};
    v.VolumeBytes = 64ULL << 20;
    g_Ic.RegBootCowOffset = 8ULL << 20;
    g_Ic.RegBootCowLength = 8ULL << 20;
    g_Ic.RegBootHotPackArmed = 1;
    g_Ic.RegBootHotPackOffset = 16ULL << 20;
    g_Ic.RegBootHotPackLength = 8ULL << 20;
    IcSelectBootMaps(&v, FALSE);
    assert(!v.EarlyCowUnavailable && !v.Phase0CowArmed && !v.EarlyHotPackArmed);
    g_Ic.RegBootCowArmed = 1;
    IcSelectBootMaps(&v, FALSE); /* serial/length mismatch or VBR read failure */
    assert(v.EarlyCowUnavailable && !v.Phase0CowArmed && !v.EarlyHotPackArmed);
    v.EarlyCowUnavailable = 0;
    g_Ic.RegBootCowLength = 64ULL << 20;
    IcSelectBootMaps(&v, TRUE); /* journal runs past the end of the volume */
    assert(v.EarlyCowUnavailable && !v.Phase0CowArmed && !v.EarlyHotPackArmed);
    v.EarlyCowUnavailable = 0;
    g_Ic.RegBootCowLength = 8ULL << 20;
    IcSelectBootMaps(&v, TRUE);
    assert(!v.EarlyCowUnavailable && v.Phase0CowArmed && v.EarlyHotPackArmed);
    assert(v.Phase0CowExtent.start_byte_offset == g_Ic.RegBootCowOffset);
    memset(&g_Ic, 0, sizeof(g_Ic));
    puts("Boot policy: missing/zero/invalid pool values, identity mismatch and extent warning OK");
}

static void test_live_policy(void) {
    IC_POLICY_REQUEST r = {0};
    IC_VOLUME_EXT v = {0};
    g_Ic.TotalPhysicalRamBytes = 8ULL << 30;
    g_Ic.Volumes[0] = &v;
    v.VolumeId = 42;
    r.volume_id = 0xFFFFFFFFu;
    r.set_mask = IC_POLICY_SET_HONOR_APP_FLUSH;
    r.honor_app_flush = 1;
    assert(!IcApplyPolicyLocked(&r) && g_Ic.RegCowStrictFlush == 1);
    r.honor_app_flush = 0;
    r.set_mask |= IC_POLICY_SET_MAX_RAM;
    r.max_ram_mb = 512;
    assert(!IcApplyPolicyLocked(&r) && g_Ic.RegMaxRamMb == 512 && !g_Ic.RegCowStrictFlush);
    r.set_mask |= IC_POLICY_SET_DEFER_MS;
    assert(IcApplyPolicyLocked(&r) == STATUS_NOT_FOUND);
    r.volume_id = v.VolumeId;
    r.set_mask = IC_POLICY_SET_HONOR_APP_FLUSH;
    assert(IcApplyPolicyLocked(&r) == STATUS_NOT_FOUND);
    v.CachingActive = 1;
    r.honor_app_flush = 1;
    assert(!IcApplyPolicyLocked(&r) && !g_Ic.RegCowStrictFlush && v.UserHonorAppFlush);
    r.volume_id = 0xFFFFFFFFu;
    v.failPolicy = 1;
    assert(IcApplyPolicyLocked(&r) == STATUS_DEVICE_NOT_READY && !g_Ic.RegCowStrictFlush);
    assert(!v.RemoveLock);
    v.failPolicy = 0;
    assert(!IcApplyPolicyLocked(&r) && g_Ic.RegCowStrictFlush == 1 && !v.RemoveLock);
    memset(&g_Ic, 0, sizeof(g_Ic));
    puts("Global flush policy: no active volume, combined RAM, local override and worker failure OK");
}

static void test_budget(void) {
    IC_VOLUME_EXT v[4] = {0};
    g_Ic.TotalPhysicalRamBytes = 8ULL << 30;
    g_Ic.LegacyMaxRamMb = 256;
    for (ULONG i = 0; i < 3; ++i) {
        v[i].VolumeId = i + 1;
        v[i].CachingActive = TRUE;
        g_Ic.Volumes[i] = &v[i];
    }
    assert(IcPlanBudgetsLocked(NULL, FALSE, NULL) == STATUS_SUCCESS);
    for (ULONG i = 0; i < 3; ++i) {
        assert(v[i].s.target_blocks == MB(256u));
        assert(v[i].s.max_blocks == MB(256u));
    }
    g_Ic.LegacyMaxRamMb = 1536;
    assert(IcPlanBudgetsLocked(NULL, FALSE, NULL) == STATUS_SUCCESS);
    assert(v[0].s.target_blocks + v[1].s.target_blocks + v[2].s.target_blocks == MB(2048u));
    IC_POLICY_REQUEST req = {0};
    req.volume_id = 0xFFFFFFFFu;
    req.set_mask = IC_POLICY_SET_MAX_RAM;
    req.max_ram_mb = 1536;
    assert(!IcPlanBudgetsLocked(&req, FALSE, NULL));
    assert(g_Ic.LegacyMaxRamMb == 0 && g_Ic.RegMaxRamMb == 1536);
    for (ULONG i = 0; i < 3; ++i) {
        assert(v[i].s.target_blocks == MB(512u));
        v[i].s.live_blocks = MB(512u);
        v[i].updates = 0;
    }
    v[0].Removing = TRUE;
    v[1].failStats = TRUE;
    v[3].CachingActive = TRUE;
    v[3].RemoveLock = -1;
    g_Ic.Volumes[3] = &v[3];
    g_Ic.BudgetPressure = TRUE;
    assert(!IcPlanBudgetsLocked(NULL, TRUE, NULL));
    assert(!v[0].updates && !v[1].updates && !v[3].updates);
    assert(v[2].updates == 1 && v[2].s.live_blocks < MB(512u) && v[2].LowMemShrunk);
    assert(!IcPlanBudgetsLocked(NULL, TRUE, NULL));
    assert(v[2].updates == 1);
    v[1].failStats = FALSE;
    v[1].failShrink = TRUE;
    assert(IcPlanBudgetsLocked(NULL, TRUE, NULL) == STATUS_DEVICE_NOT_READY);
    assert(v[1].s.live_blocks > v[1].s.target_blocks);
    v[1].failShrink = FALSE;
    assert(!IcPlanBudgetsLocked(NULL, TRUE, NULL));
    assert(v[1].updates == 2 && v[1].s.live_blocks <= v[1].s.target_blocks);
    /* Growth must not reuse any capacity held by a disappearing donor. */
    g_Ic.BudgetPressure = FALSE;
    assert(IcPlanBudgetsLocked(NULL, TRUE, NULL) == STATUS_DEVICE_NOT_READY);
    for (ULONG i = 0; i < 3; ++i) assert(v[i].RemoveLock == 0);
    puts("Budget: legacy limits, explicit pool, removal, pressure, no-op and failed-shrink retry OK");
}

static void test_flush(void) {
    MOCK_DISK d = mock_disk_create(8ULL << 20);
    IC_DISK_OPS ops = mock_ops(&d);
    IC_COW_EXTENT region = {6ULL << 20, 2ULL << 20};
    IC_VOLUME_EXT v = {0};
    assert(IcUseStrictAppFlush(&v, 3000));
    assert(!IcRequireNoLogWriteThrough(&v, 1));
    IcUpdateCowFallback(&v); /* startup failed */
    assert(IcRequireNoLogWriteThrough(&v, 1) && !v.UserCustomHonorFlush);
    IC_RESULT err = IC_OK;
    v.CowLog = ic_cow_open(&ops,d.size,&region,1,IC_COW_OPEN_FORMAT_FRESH,&err);
    assert(v.CowLog && IcUseStrictAppFlush(&v, 3000));
    IcUpdateCowFallback(&v); /* rebind + service restart */
    IcUpdateCowFallback(&v); /* late failure report */
    assert(!v.CowFailureWriteThrough && !IcRequireNoLogWriteThrough(&v, 0));
    v.CowBackingFileObj = &d;
    assert(!IcUseStrictAppFlush(&v, 3000) && IcUseStrictAppFlush(&v, 0));
    IC_CONFIG cfg = {0};
    cfg.volume_bytes = d.size;
    cfg.max_blocks = cfg.target_blocks = 64;
    cfg.defer_write_ms = 3000;
    cfg.honor_app_flush = (ic_u32)IcUseStrictAppFlush(&v,3000);
    IC_CACHE *cache = ic_cache_create(&cfg,&ops);
    assert(cache);
    ic_cache_set_cow_log(cache,v.CowLog);
    ic_u8 data[4096];
    memset(data,0x91,sizeof(data));
    ic_u64 before = d.flush_ops;
    assert(ic_cache_write(cache,0,data,sizeof(data),0) == IC_OK);
    assert(ic_cache_flush(cache,0,0) == IC_OK);
    assert(d.flush_ops > before && d.mem[0] != 0x91 && ic_cow_pending_blocks(v.CowLog) > 0u);
    assert(ic_cache_flush(cache,1,1) == IC_OK && d.mem[0] == 0x91);
    g_Ic.RegCowStrictFlush = 1;
    assert(IcUseStrictAppFlush(&v,3000));
    ic_cache_update_defer_ms(cache,3000,(ic_u32)IcUseStrictAppFlush(&v,3000));
    memset(data,0x92,sizeof(data));
    assert(ic_cache_write(cache,0,data,sizeof(data),0) == IC_OK);
    assert(ic_cache_flush(cache,0,0) == IC_OK && d.mem[0] == 0x92);
    v.UserCustomHonorFlush = TRUE;
    assert(!IcUseStrictAppFlush(&v,3000));
    v.LowerFlushUnsupported = TRUE;
    assert(IcUseStrictAppFlush(&v,3000));
    ic_cache_set_cow_log(cache,NULL);
    ic_cache_destroy(cache);
    ic_cow_close(v.CowLog,0);
    free(d.mem);
    puts("App flush: pinned journal + hardware flush, mandatory destage, strict home write OK");
}
int main(void) {
    test_boot_policy();
    test_live_policy();
    test_budget();
    test_flush();
    return 0;
}
