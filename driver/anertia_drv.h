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

#include "../shared/anertia_ioctl.h"
#include "../core/cache_core.h"
#include "../core/cow_log.h"
#include "../core/hotpack.h"

/* Compile-time ABI layout verification (identical across x64 & ARM64) */
C_ASSERT(sizeof(IC_GLOBAL_STATUS) == 64);
C_ASSERT(sizeof(IC_VOLUME_INFO) == 176);
C_ASSERT(sizeof(IC_COW_ATTACH_REQUEST) == 1048);
C_ASSERT(sizeof(IC_HOTPACK_REQUEST) == 1072);

#define IC_DEV_MAGIC_CTRL   0x43544349u /* 'ICTC' */
#define IC_DEV_MAGIC_VOL    0x564F4349u /* 'ICOV' */
#define IC_DRV_POOL_TAG     'DCrI'

/* Default registry parameter values */
#define IC_DEFAULT_DEFER_MS       15000u
#define IC_MIN_VOLUME_BYTES       (4ULL * 1024ULL * 1024ULL * 1024ULL) /* Skip tiny ESP/MSR/WinRE < 4 GiB */
#define IC_DEFAULT_BOOT_WINDOW_MS 60000u

/* Synchronous worker command types (submitted by PnP/Power/Shutdown/IOCTL to volume's PASSIVE_LEVEL thread) */
typedef enum _IC_CMD_TYPE {
    IC_CMD_NONE = 0,
    IC_CMD_FLUSH,
    IC_CMD_SET_POLICY,
    IC_CMD_LOW_MEMORY,
    IC_CMD_MEM_RECOVERED,
    IC_CMD_GET_STATS,
    IC_CMD_GET_BOOT_TRACE,
    IC_CMD_PREFETCH,
    IC_CMD_ATTACH_COW,
    IC_CMD_DETACH_COW,
    IC_CMD_HOTPACK_SAVE,
    IC_CMD_HOTPACK_LOAD,
    IC_CMD_FLUSH_AND_INVALIDATE,
    IC_CMD_RESIZE_VOLUME,
    IC_CMD_REBALANCE_BUDGET
} IC_CMD_TYPE;

typedef struct _IC_WORKER_CMD {
    LIST_ENTRY  ListEntry;
    IC_CMD_TYPE Type;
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
    ULONG           SectorSize;
    ULONGLONG       VolumeBytes;

    /* Probe & state flags */
    BOOLEAN         Probed;
    BOOLEAN         IsSystemBoot;
    BOOLEAN         SingleDiskExtent;
    BOOLEAN         IsRotationalHdd;
    BOOLEAN         IsRemovable;
    BOOLEAN         UserCustomMaxRam;
    volatile LONG   CachingActive;      /* 1 = intercepted by worker thread, 0 = direct pass-through */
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
    ULONG           MaxRamMb;
    ULONG           MinRamMb;
    BOOLEAN         HonorAppFlush;

    /* Non-paged IRP & control queues processed at PASSIVE_LEVEL by per-volume worker thread */
    KSPIN_LOCK      QueueLock;
    LIST_ENTRY      ReadQueue;          /* Foreground reads (highest priority!) */
    LIST_ENTRY      WriteQueue;         /* Writes & flushes */
    LIST_ENTRY      CmdQueue;           /* Synchronous maintenance / IOCTL commands */
    volatile LONG   PendingReads;
    KEVENT          WorkEvent;
    PETHREAD        WorkerThreadObj;

    /* Portable C11 cache & CoW engine (owned exclusively by the Volume Worker Thread -> zero lock contention!) */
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
    ULONG           RegHonorAppFlush;
    ULONG           RegForceAllDisks;        /* Debug/VM override: bypass !IsRotationalHdd SSD check only */
    ULONG           RegCacheNonSystemDisks;  /* 0 (default) = cache ONLY partitions on SystemDiskNumber */
    volatile LONG   SystemDiskNumber;        /* Physical DiskNumber hosting \SystemRoot (-1 until resolved) */
    KMUTEX          ProbeMutex;              /* Serializes PASSIVE_LEVEL volume activation & system-disk discovery */

    FAST_MUTEX      VolumeListLock;
    IC_VOLUME_EXT  *Volumes[IC_MAX_VOLUMES];
    ULONG           NextVolumeId;
    volatile LONG   ActiveHddCount;
    volatile LONG   LowMemoryEvents;

    /* Memory pressure watcher thread */
    KEVENT          MemWatchStopEvent;
    PETHREAD        MemWatchThreadObj;
} IC_GLOBALS;

extern IC_GLOBALS g_Ic;

/* ==================== Cross-file Prototypes ==================== */

/* disk_probe.c */
ULONGLONG IcQueryTotalPhysicalRamBytes(void);
void      IcLoadRegistryParameters(PUNICODE_STRING RegistryPath);
NTSTATUS  IcProbeAndStartVolumeCache(IC_VOLUME_EXT *Ext);
void      IcTryResolveAndActivateSystemVolumes(void);
void      IcRebalanceActiveVolumeBudgets(void);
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
NTSTATUS  IcFlushAndInvalidateVolumeSync(IC_VOLUME_EXT *Ext);
NTSTATUS  IcResizeVolumeSync(IC_VOLUME_EXT *Ext, ULONGLONG NewVolumeBytes);
void      IcFlushAllVolumesSync(BOOLEAN DestageCow);
void      IcAutoDetachCowOnControlCleanup(PFILE_OBJECT CtrlFileObj);
NTSTATUS  IcStartVolumeWorker(IC_VOLUME_EXT *Ext);
void      IcStopVolumeWorker(IC_VOLUME_EXT *Ext);

/* mem_watch.c */
NTSTATUS  IcStartMemoryWatcher(void);
void      IcStopMemoryWatcher(void);

/* ioctl_api.c */
NTSTATUS  IcDispatchControlIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp);

/* driver.c */
void      IcRegisterVolume(IC_VOLUME_EXT *Ext);
void      IcUnregisterVolume(IC_VOLUME_EXT *Ext);
IC_VOLUME_EXT *IcFindVolumeByIdLocked(ULONG VolumeId);
NTSTATUS  IcPassThroughIrp(PDEVICE_OBJECT LowerDevice, PIRP Irp);
NTSTATUS  IcForwardIrpSync(PDEVICE_OBJECT LowerDevice, PIRP Irp);

#endif /* ANERTIA_DRV_H */
