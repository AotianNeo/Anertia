#ifndef ANERTIA_DRV_H
#define ANERTIA_DRV_H

#ifndef _KERNEL_MODE
#define _KERNEL_MODE 1
#endif

#include <ntddk.h>
#include <ntdddisk.h>
#include <ntddstor.h>
#include <ntddvol.h>
#include <wdmsec.h>

#ifndef FSCTL_LOCK_VOLUME
#define FSCTL_LOCK_VOLUME     CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 6, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
#ifndef FSCTL_DISMOUNT_VOLUME
#define FSCTL_DISMOUNT_VOLUME CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 8, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

/* Declared in <ntifs.h> and exported by ntoskrnl.exe across Win10/Win11 x64 & ARM64 */
NTKERNELAPI
NTSTATUS
ObQueryNameString(
    _In_ PVOID Object,
    _Out_writes_bytes_opt_(Length) POBJECT_NAME_INFORMATION ObjectNameInfo,
    _In_ ULONG Length,
    _Out_ PULONG ReturnLength
);

NTKERNELAPI
PDEVICE_OBJECT
IoGetDeviceAttachmentBaseRef(
    _In_ PDEVICE_OBJECT DeviceObject
);

#include "../shared/anertia_ioctl.h"
#include "../core/cache_core.h"
#include "../core/read_epoch.h"
#include "../core/boot_map.h"
#include "../core/ram_pool.h"
#include "../core/cow_log.h"
#include "../core/hotpack.h"
#include "read_window.h"
#include "async_slots.h"

/* Compile-time ABI layout verification (identical across x64 & ARM64) */
C_ASSERT(sizeof(IC_IO_STATS) == 56);
C_ASSERT(sizeof(IC_GLOBAL_STATUS) == 64);
C_ASSERT(sizeof(IC_VOLUME_INFO) == 176);
C_ASSERT(sizeof(IC_COW_ATTACH_REQUEST) == 1048);
C_ASSERT(sizeof(IC_HOTPACK_REQUEST) == 1072);
C_ASSERT(sizeof(IC_ML_NODE) == 8);
C_ASSERT(sizeof(IC_ML_TREE) == 256);
C_ASSERT(sizeof(IC_ML_MODEL_BLOB) == 4128);
C_ASSERT(sizeof(IC_ML_SET_MODEL_REQUEST) == 4144);
C_ASSERT(sizeof(IC_ML_TRACE_EVENT) == 16);
C_ASSERT(sizeof(IC_ML_TRACE_REQUEST) == 8);
C_ASSERT(sizeof(IC_ML_TRACE_RESPONSE) == 40);
C_ASSERT(sizeof(IC_ML_STATS_REQUEST) == 8);
C_ASSERT(sizeof(IC_ML_STATS) == 88);

#define IC_DEV_MAGIC_CTRL   0x43544E41u /* 'ANTC' */
#define IC_DEV_MAGIC_VOL    0x564F4E41u /* 'ANOV' */
#define IC_DRV_POOL_TAG     'tEnA'

/* Per-spindle physical actuator coordination slots (indexed by DiskNumber & 15) */
#define IC_SPINDLE_SLOTS             16u
#define IC_SPINDLE_MASK              (IC_SPINDLE_SLOTS - 1u)
#define IC_MAX_POPULATE_QUEUED       128L
#define IC_POPULATE_MAX_BYTES        (128u * 1024u)
#define IC_POPULATE_BUCKETS          3u
/* Default registry parameter values */
#define IC_DEFAULT_DEFER_MS       15000u
#define IC_SAFE_DESKTOP_DEFER_MS  3000u
#define IC_MIN_VOLUME_BYTES       (4ULL * 1024ULL * 1024ULL * 1024ULL) /* Skip tiny ESP/MSR/WinRE < 4 GiB */
#define IC_DEFAULT_BOOT_WINDOW_MS 150000u

/* Power-aware adaptive defer-write tiers */
typedef enum _IC_POWER_TIER {
    IC_POWER_TIER_BATTERY_OK     = 1, /* Battery/UPS backed (AC or >=25%) -> 15000 ms defer */
    IC_POWER_TIER_SAFE_DESKTOP   = 2, /* Unbacked desktop -> 3000 ms defer + safe flush barrier */
    IC_POWER_TIER_LOW_BATTERY_WT = 3  /* Discharging <25% -> emergency flushed + 0 ms write-through */
} IC_POWER_TIER;

/* Exact binary mirror of WDK <ntpoapi.h> SYSTEM_BATTERY_STATE for ZwPowerInformation(SystemBatteryState) */
typedef struct _IC_SYSTEM_BATTERY_STATE {
    BOOLEAN AcOnLine;
    BOOLEAN BatteryPresent;
    BOOLEAN Charging;
    BOOLEAN Discharging;
    BOOLEAN Spare1[3];
    UCHAR   Tag;
    ULONG   MaxCapacity;
    ULONG   RemainingCapacity;
    ULONG   Rate;
    ULONG   EstimatedTime;
    ULONG   DefaultAlert1;
    ULONG   DefaultAlert2;
} IC_SYSTEM_BATTERY_STATE;
C_ASSERT(sizeof(IC_SYSTEM_BATTERY_STATE) == 32);

/* Synchronous worker command types (submitted by PnP/Power/Shutdown/IOCTL to volume's PASSIVE_LEVEL thread) */
typedef enum _IC_CMD_TYPE {
    IC_CMD_NONE = 0,
    IC_CMD_FLUSH,
    IC_CMD_SET_POLICY,
    IC_CMD_GET_STATS,
    IC_CMD_GET_BOOT_TRACE,
    IC_CMD_PREFETCH,
    IC_CMD_ATTACH_COW,
    IC_CMD_DETACH_COW,
    IC_CMD_HOTPACK_SAVE,
    IC_CMD_HOTPACK_LOAD,
    IC_CMD_FLUSH_AND_INVALIDATE,
    IC_CMD_RESIZE_VOLUME,
    IC_CMD_REBALANCE_BUDGET,
    IC_CMD_APPLY_POWER_TIER,
    IC_CMD_PAUSE_VOLUME,
    IC_CMD_SET_ML_MODEL,
    IC_CMD_READ_ML_TRACE,
    IC_CMD_GET_ML_STATS,
    IC_CMD_GET_IO_STATS,
    IC_CMD_SHUTDOWN_FLUSH
} IC_CMD_TYPE;

typedef struct _IC_WORKER_CMD {
    LIST_ENTRY  ListEntry;
    IC_CMD_TYPE Type;
    ULONGLONG   OrderedBefore; /* snapshot of older ordered IRPs under QueueLock */
    KEVENT      DoneEvent;
    NTSTATUS    Status;

    /* Command-specific arguments / outputs */
    BOOLEAN     BoolArg1;
    BOOLEAN     BoolArg2;
    ULONG       UlongArg1;
    ULONGLONG   UlonglongArg1;
    PVOID       InPtr;
    PVOID       OutPtr;
    PVOID       PtrArg1;
    PVOID       PtrArg2;
    ULONG       OutCount;
} IC_WORKER_CMD;

/* Common header shared by Control Device and Volume Filter Device extensions */
typedef struct _IC_DEV_COMMON {
    ULONG   Magic;
    BOOLEAN IsControlDevice;
} IC_DEV_COMMON;

typedef struct _IC_CONTROL_EXT {
    IC_DEV_COMMON Common;
    PDEVICE_OBJECT Self;
    BOOLEAN        SymLinkCreated;
} IC_CONTROL_EXT;

typedef struct _IC_VOLUME_EXT {
    IC_DEV_COMMON   Common;
    PDEVICE_OBJECT  Self;
    PDEVICE_OBJECT  PhysicalDeviceObject;
    PDEVICE_OBJECT  LowerDeviceObject;

    ULONG           VolumeId;
    ULONG           DiskNumber;
    ULONG           PartitionNumber;
    LONG            SpindleSlot;        /* 0..15 physical disk actuator slot, or -1 if unknown */
    ULONG           SectorSize;
    ULONGLONG       VolumeBytes;

    /* Probe & state flags */
    BOOLEAN         Probed;
    BOOLEAN         IsSystemBoot;
    BOOLEAN         SingleDiskExtent;
    BOOLEAN         IsRotationalHdd;
    BOOLEAN         IsRemovable;
    BOOLEAN         UserCustomDefer;
    BOOLEAN         CowFailureWriteThrough;
    BOOLEAN         UserCustomHonorFlush;
    BOOLEAN         Phase0BootChecked;
    BOOLEAN         BeforeCacheIo;      /* Data I/O forwarded before activation, protected by QueueLock */
    volatile LONG   EarlyCowUnavailable;
    BOOLEAN         Phase0CowArmed;
    BOOLEAN         EarlyHotPackArmed;
    BOOLEAN         LowerFlushUnsupported;
    volatile LONG   EarlyCowReplayed;
    volatile LONG   EarlyHotPackLoaded;
    volatile LONG   MlEnabled;          /* 1 = ML GBDT engine active, 0 = Pure ARC */
    IC_COW_EXTENT   Phase0CowExtent;
    IC_COW_EXTENT   EarlyHotPackExtents[IC_BOOT_HOTPACK_EXTENTS];
    ic_u32          EarlyHotPackCount;
    volatile LONG   CachingActive;      /* 1 = intercepted by worker thread, 0 = direct pass-through */
    volatile LONG   PermanentBypass;    /* Confirmed non-rotating disk, immutable until detach */
    volatile LONG   StoppingCache;      /* 1 = stop/cleanup serialization guard */
    volatile LONG   Paused;             /* 1 = user paused */
    volatile LONG   LowMemShrunk;       /* 1 = shrunk under memory pressure */
    volatile LONG   Removing;           /* 1 = remove/surprise-remove in progress */
    volatile LONG   StopWorker;         /* 1 = tell worker thread to exit */

    /* Paging / Hibernation / Crashdump usage counts */
    volatile LONG   PagingCount;
    volatile LONG   HibernationCount;
    volatile LONG   DumpCount;
    IO_REMOVE_LOCK  RemoveLock;

    /* Policy & config */
    ULONG           DeferWriteMs;
    ULONG           UserDeferWriteMs;
    ULONG           MaxRamMb;
    ULONG           MinRamMb;
    /* Requested caps and EWMA history are separate from applied worker limits. */
    ic_u32          UserMaxBlocks;
    ic_u32          UserMinBlocks;
    IC_POOL_HISTORY PoolHistory;
    BOOLEAN         HonorAppFlush;
    BOOLEAN         UserHonorAppFlush;

    /* Non-paged IRP & control queues processed at PASSIVE_LEVEL by per-volume worker thread */
    KSPIN_LOCK      QueueLock;
    IC_READ_EPOCH   ReadEpoch;
    KEVENT          EpochEmpty;
    KEVENT          PausedIoEmpty;
    LONG            PausedIo;
    LONG            PausedQueueOnly;    /* Direct paused I/O closed until queued fences finish */
    ULONGLONG       OrderedIssued;
    ULONGLONG       OrderedTaken;
    IC_IO_STATS     IoStats;
    LIST_ENTRY      ReadQueue;          /* Foreground reads (highest priority!) */
    LIST_ENTRY      WriteQueue;         /* Writes & flushes */
    LIST_ENTRY      CmdQueue;           /* Synchronous maintenance / IOCTL commands */
    LIST_ENTRY      PopulateQueue;      /* Completed async clean reads queued for L1 population */
    LIST_ENTRY      FreePopulateList[IC_POPULATE_BUCKETS];
    volatile LONG   PendingReads;
    volatile LONG   PopulateQueued;     /* Bounded at IC_MAX_POPULATE_QUEUED */
    ULONG           FreePopulateCount[IC_POPULATE_BUCKETS]; /* QueueLock protects 4/64/128 KiB bins */
    IC_READ_WINDOW  ReadWindow;         /* Updated by worker with exclusive cache access */
    volatile LONG   InflightAsyncReads; /* Concurrent lower-driver NCQ async reads & read-aheads */
    volatile LONG   InflightAsyncWrites;/* Concurrent lower-driver NCQ async bypass writes */
    IC_ASYNC_IO_SLOT AsyncWriteSlots[IC_MAX_INFLIGHT_ASYNC_WRITES];
    IC_ASYNC_IO_SLOT AsyncReadSlots[IC_MAX_INFLIGHT_ASYNC_READS];
    KEVENT          RangeProgressEvent; /* Only the volume worker waits for conflicting ranges. */
    BOOLEAN         RangeWaiter;        /* QueueLock protects slots and waiter registration. */
    IC_READAHEAD_SLOT   RaSlots[IC_MAX_READAHEAD_SLOTS];               /* Back-to-back async sequential read-ahead slots */
    ULONGLONG       SeqNextOff;         /* Worker-thread only: expected next sequential read offset */
    ULONG           SeqLastLen;         /* Worker-thread only: last sequential read length */
    ULONG           SeqStreak;          /* Worker-thread only: consecutive sequential read count */
    ULONGLONG       LastForegroundReadMs; /* Worker-thread only: timestamp of latest foreground read */
    volatile LONG64 WriteGen;           /* Monotonic write epoch guarding async L1 populate */
    BOOLEAN         ActivationPublished;
    KEVENT          ActivationReady;
    KEVENT          WorkEvent;
    KEVENT          AsyncIoDrainEvent;  /* NotificationEvent: signaled when both InflightAsync == 0 */
    PETHREAD        WorkerThreadObj;

    /* Portable C11 cache & CoW engine (worker writes, epoch readers share a stable view) */
    IC_CACHE       *Cache;
    IC_COW_LOG     *CowLog;
    IC_DISK_OPS     DiskOps;
    PFILE_OBJECT    CowOwnerCtrlFileObj; /* Control device FILE_OBJECT when IC_COW_ATTACH_AUTO_DETACH_ON_CLOSE is set */
    PFILE_OBJECT    CowBackingFileObj;   /* Kernel-referenced backing FILE_OBJECT pinning outer-track clusters */

} IC_VOLUME_EXT;

/* Global driver state */
typedef struct _IC_GLOBALS {
    PDRIVER_OBJECT  DriverObject;
    PDEVICE_OBJECT  ControlDevice;
    UNICODE_STRING  RegistryPath;

    ULONGLONG       TotalPhysicalRamBytes;
    ULONG           RegDeferWriteMs;
    ULONG           RegMaxRamMb;
    ULONG           RegMinRamMb;
    volatile LONG   LegacyMaxRamMb;     /* ABI 1 per-volume caps until an explicit global policy */
    volatile LONG   RegCowStrictFlush;   /* Applied only when CoW is attached and pinned */
    ULONG           RegForceAllDisks;        /* Debug/VM override: bypass !IsRotationalHdd SSD check only */
    ULONG           RegCacheNonSystemDisks;  /* 0 (default) = cache ONLY partitions on SystemDiskNumber */
    volatile LONG   RegPowerPolicyMode;      /* 0=Auto, 1=ForceAggressive15s, 2=ForceSafeDesktop3s */
    volatile LONG   RegSimulatePowerTier;    /* 0=Real, 1=SimBatteryOK, 2=SimSafeDesktop, 3=SimLowBatteryWT */
    volatile LONG   CurrentPowerTier;        /* Active IC_POWER_TIER (1..3) */

    /* Boot-Start Phase-0 persisted system-volume extents (verified against sector-0 NTFS serial!) */
    ULONGLONG       RegBootVolumeBytes;
    ULONGLONG       RegBootNtfsSerial;
    volatile LONG   RegBootCowArmed;
    ULONGLONG       RegBootCowOffset;
    ULONGLONG       RegBootCowLength;
    ULONG           RegBootHotPackArmed;
    ULONGLONG       RegBootHotPackOffset;
    ULONGLONG       RegBootHotPackLength;
    BOOLEAN         RegBootHotPackMapPresent;
    UCHAR           RegBootHotPackMap[IC_BOOT_MAP_BYTES];

    volatile LONG   SystemDiskNumber;        /* Physical DiskNumber hosting \SystemRoot (-1 until resolved) */
    KMUTEX          ProbeMutex;              /* Serializes PASSIVE_LEVEL volume activation & system-disk discovery */
    KMUTEX          PowerMutex;              /* Serializes PASSIVE_LEVEL power-tier transitions & emergency flushes */

    /* BudgetMutex serializes activation, demand sampling and shrink-before-grow.
     * Keep the planning workspace here, off the kernel stack and available under pressure. */
    KMUTEX          BudgetMutex;
    BOOLEAN         BudgetPressure;
    IC_POOL_ROW     BudgetRows[IC_MAX_VOLUMES];

    FAST_MUTEX      VolumeListLock;
    IC_VOLUME_EXT  *Volumes[IC_MAX_VOLUMES];
    ULONG           NextVolumeId;
    volatile LONG   ActiveHddCount;
    volatile LONG   LowMemoryEvents;

    /* Per-spindle cross-partition actuator coordination (C: + D: sharing one physical head) */
    volatile LONG   DiskPendingReads[IC_SPINDLE_SLOTS];
    volatile LONG   DiskBgFlushBusy[IC_SPINDLE_SLOTS];

    /* Memory pressure watcher thread */
    KEVENT          MemWatchStopEvent;
    PETHREAD        MemWatchThreadObj;
} IC_GLOBALS;

extern IC_GLOBALS g_Ic;
extern ULONG      g_IcNonPagedPoolType;
extern ULONG      g_IcMdlNoExecFlag;

/* ==================== Cross-file Prototypes ==================== */

/* disk_probe.c */
ULONGLONG IcQueryTotalPhysicalRamBytes(void);
void      IcLoadRegistryParameters(PUNICODE_STRING RegistryPath);
void      IcReloadDynamicPowerRegistryParams(void);
void      IcClearBootCowArmedRegistry(void);
NTSTATUS  IcProbeAndStartVolumeCache(IC_VOLUME_EXT *Ext);
void      IcTryResolveAndActivateSystemVolumes(void);
NTSTATUS  IcRebalanceActiveVolumeBudgets(const IC_POLICY_REQUEST *Policy);
NTSTATUS  IcSetVolumePolicy(IC_POLICY_REQUEST *Policy);
NTSTATUS  IcPollMemoryBudgets(BOOLEAN Pressure);
void      IcStopAndCleanupVolumeCache(IC_VOLUME_EXT *Ext, BOOLEAN FlushDirty);
NTSTATUS  IcSendSyncIoctl(
    PDEVICE_OBJECT TargetDevice,
    ULONG IoControlCode,
    PVOID InputBuffer,
    ULONG InputLength,
    PVOID OutputBuffer,
    ULONG OutputLength,
    ULONG_PTR *OutBytesReturned
);

/* io_path.c */
NTSTATUS  IcDispatchReadWriteFlush(PDEVICE_OBJECT DeviceObject, PIRP Irp);
NTSTATUS  IcSubmitWorkerCommandSync(IC_VOLUME_EXT *Ext, IC_WORKER_CMD *Cmd);
NTSTATUS  IcFlushVolumeSync(IC_VOLUME_EXT *Ext, BOOLEAN DestageCow);
NTSTATUS  IcShutdownVolumeSync(IC_VOLUME_EXT *Ext);
NTSTATUS  IcFlushAndInvalidateVolumeSync(IC_VOLUME_EXT *Ext);
NTSTATUS  IcPauseVolumeSync(IC_VOLUME_EXT *Ext);
NTSTATUS  IcResizeVolumeSync(IC_VOLUME_EXT *Ext, ULONGLONG NewVolumeBytes);
NTSTATUS  IcFlushAllVolumesSync(BOOLEAN DestageCow);
NTSTATUS  IcShutdownAllVolumesSync(void);
void      IcAutoDetachCowOnControlCleanup(PFILE_OBJECT CtrlFileObj);
NTSTATUS  IcStartVolumeWorker(IC_VOLUME_EXT *Ext);
void      IcStopVolumeWorker(IC_VOLUME_EXT *Ext);
void      IcDiscardReadyReadAhead(IC_VOLUME_EXT *Ext);
void      IcFreePopulatePool(IC_VOLUME_EXT *Ext);

/* mem_watch.c */
IC_POWER_TIER IcQueryEffectivePowerTier(LONG PrevTier);
void          IcEvaluateAndApplyPowerPolicy(BOOLEAN ForceBroadcast);
NTSTATUS      IcStartMemoryWatcher(void);
void          IcStopMemoryWatcher(void);

/* ioctl_api.c */
NTSTATUS  IcDispatchControlIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp);

/* driver.c */
void      IcRegisterVolume(IC_VOLUME_EXT *Ext);
void      IcUnregisterVolume(IC_VOLUME_EXT *Ext);
IC_VOLUME_EXT *IcFindVolumeByIdLocked(ULONG VolumeId);
NTSTATUS  IcPassThroughIrp(PDEVICE_OBJECT LowerDevice, PIRP Irp);
NTSTATUS  IcPassThroughIrpReleaseRemoveLock(IC_VOLUME_EXT *Ext, PIRP Irp);
NTSTATUS  IcPowerPassThroughReleaseRemoveLock(IC_VOLUME_EXT *Ext, PIRP Irp);
NTSTATUS  IcForwardIrpSync(PDEVICE_OBJECT LowerDevice, PIRP Irp);

#endif /* ANERTIA_DRV_H */
