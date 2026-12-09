#ifndef ANERTIA_IOCTL_H
#define ANERTIA_IOCTL_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  ic_u8;
typedef UINT16 ic_u16;
typedef UINT32 ic_u32;
typedef UINT64 ic_u64;
typedef INT32  ic_i32;
typedef INT64  ic_i64;
#else
#include <stdint.h>
typedef uint8_t  ic_u8;
typedef uint16_t ic_u16;
typedef uint32_t ic_u32;
typedef uint64_t ic_u64;
typedef int32_t  ic_i32;
typedef int64_t  ic_i64;
#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif
#ifndef METHOD_BUFFERED
#define METHOD_BUFFERED 0
#endif
#ifndef FILE_ANY_ACCESS
#define FILE_ANY_ACCESS 0
#endif
#ifndef FILE_READ_ACCESS
#define FILE_READ_ACCESS 1
#endif
#ifndef FILE_WRITE_ACCESS
#define FILE_WRITE_ACCESS 2
#endif
#endif

#define ANERTIA_ABI_VERSION          1u
#define ANERTIA_VERSION_MAJOR        1u
#define ANERTIA_VERSION_MINOR        1u
#define ANERTIA_VERSION_PATCH        0u

#define ANERTIA_DEVICE_TYPE          0x8055u
#define ANERTIA_NT_DEVICE_NAME       L"\\Device\\AnertiaCtl"
#define ANERTIA_DOS_DEVICE_NAME      L"\\DosDevices\\Anertia"
#define ANERTIA_WIN32_DEVICE_NAME    "\\\\.\\Anertia"

/* Control IOCTLs */
#define IOCTL_ANERTIA_GET_GLOBAL_STATUS \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_ANERTIA_LIST_VOLUMES \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_ANERTIA_FLUSH_VOLUME \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_SET_POLICY \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_GET_BOOT_TRACE \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_ANERTIA_PREFETCH_BLOCKS \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_ATTACH_COW_LOG \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_DETACH_COW_LOG \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x807, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_HOTPACK_SAVE \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x808, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_HOTPACK_LOAD \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x809, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_REFRESH_POWER \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x80A, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/* Volume flags */
#define IC_VOL_FLAG_ROTATIONAL           (1u << 0)  /* Seek penalty detected (mechanical HDD) */
#define IC_VOL_FLAG_CACHING_ACTIVE       (1u << 1)  /* L1 RAM cache currently active */
#define IC_VOL_FLAG_DEFER_WRITE          (1u << 2)  /* Defer-Write + Elevator coalescing active */
#define IC_VOL_FLAG_PAUSED               (1u << 3)  /* Manually paused (pass-through) */
#define IC_VOL_FLAG_LOW_MEM_SHRINK       (1u << 4)  /* Currently shrunk due to low RAM pressure */
#define IC_VOL_FLAG_COW_LOG_ATTACHED     (1u << 5)  /* L2 Sequential CoW Write-Log attached */
#define IC_VOL_FLAG_BOOT_TRACING         (1u << 6)  /* Currently recording boot hotset LBAs */
#define IC_VOL_FLAG_HAS_PAGING           (1u << 7)  /* Volume hosts Windows pagefile/hiber/dump */
#define IC_VOL_FLAG_HONOR_APP_FLUSH      (1u << 8)  /* Strict flush barrier mode */
#define IC_VOL_FLAG_COW_PINNED           (1u << 9)  /* CoW backing file clusters pinned in kernel */
#define IC_VOL_FLAG_SYSTEM_BOOT          (1u << 10) /* Windows \SystemRoot boot partition (C:) */
#define IC_VOL_FLAG_SYSTEM_DISK          (1u << 11) /* Partition resides on the system physical disk */
#define IC_VOL_FLAG_EARLY_COW_REPLAYED   (1u << 12) /* Boot-Start Phase-0 replayed pre-crash CoW before NTFS mount */
#define IC_VOL_FLAG_EARLY_HOTPACK_LOADED (1u << 13) /* Boot-Start Phase-0 preloaded HotPack into RAM T2 */
#define IC_VOL_FLAG_POWER_BATTERY_OK     (1u << 14) /* Battery/UPS backed (AC or >=25%) -> 15s defer-write */
#define IC_VOL_FLAG_POWER_SAFE_DESKTOP   (1u << 15) /* No battery/UPS -> safe 3s defer + sync flush barrier */
#define IC_VOL_FLAG_POWER_LOW_BATTERY_WT (1u << 16) /* On battery <25% -> emergency flushed + 0ms write-through */

#define IC_MAX_VOLUMES               16u
#define IC_MAX_COW_EXTENTS           64u
#define IC_MAX_PREFETCH_BLOCKS       16384u

#pragma pack(push, 8)

typedef struct _IC_GLOBAL_STATUS {
    ic_u32 abi_version;
    ic_u32 version_major;
    ic_u32 version_minor;
    ic_u32 version_patch;
    ic_u64 total_physical_ram_bytes;
    ic_u64 total_cache_budget_bytes;
    ic_u64 total_cache_used_bytes;
    ic_u64 total_dirty_bytes;
    ic_u32 volume_count;
    ic_u32 active_hdd_volumes;
    ic_u32 low_memory_events;
    ic_u32 global_flags;
} IC_GLOBAL_STATUS;

typedef struct _IC_VOLUME_INFO {
    ic_u32 volume_id;
    ic_u32 disk_number;
    ic_u32 partition_number;
    ic_u32 sector_size;
    ic_u32 block_size;
    ic_u32 flags;
    ic_u64 volume_bytes;
    ic_u64 cache_budget_bytes;
    ic_u64 cache_used_bytes;
    ic_u64 dirty_bytes;
    ic_u64 read_hits;
    ic_u64 read_misses;
    ic_u64 read_partial_hits;
    ic_u64 write_absorbed;
    ic_u64 write_coalesced;
    ic_u64 write_around_bypass;
    ic_u64 paging_bypass_writes;
    ic_u64 elevator_flushes;
    ic_u64 elevator_blocks_flushed;
    ic_u64 cow_segments_written;
    ic_u64 cow_blocks_logged;
    ic_u64 cow_blocks_destaged;
    ic_u64 cow_read_hits;
    ic_u32 defer_write_ms;
    ic_u32 boot_trace_count;
    ic_u32 max_ram_mb;
    ic_u32 min_ram_mb;
} IC_VOLUME_INFO;

typedef struct _IC_VOLUME_LIST {
    ic_u32 count;
    ic_u32 reserved;
    IC_VOLUME_INFO volumes[IC_MAX_VOLUMES];
} IC_VOLUME_LIST;

typedef struct _IC_FLUSH_REQUEST {
    ic_u32 volume_id;      /* 0xFFFFFFFFu = flush all active volumes */
    ic_u32 destage_cow;    /* 1 = also destage L2 CoW log to home LBAs */
} IC_FLUSH_REQUEST;

typedef struct _IC_POLICY_REQUEST {
    ic_u32 volume_id;      /* 0xFFFFFFFFu = apply to all HDD volumes */
    ic_u32 set_mask;       /* Bitmask of fields to update */
    ic_u32 paused;         /* bit 0: 1=pause (flushes & invalidates first), 0=resume */
    ic_u32 defer_write_ms; /* bit 1: defer write latency in ms (0=write-through, 1000..60000) */
    ic_u32 max_ram_mb;     /* bit 2: max elastic RAM budget per volume (0=auto) */
    ic_u32 min_ram_mb;     /* bit 3: min elastic RAM floor under low memory */
    ic_u32 honor_app_flush;/* bit 4: 1=strict flush barrier, 0=smart coalescing */
    ic_u32 reserved;
} IC_POLICY_REQUEST;

#define IC_POLICY_SET_PAUSED          (1u << 0)
#define IC_POLICY_SET_DEFER_MS        (1u << 1)
#define IC_POLICY_SET_MAX_RAM         (1u << 2)
#define IC_POLICY_SET_MIN_RAM         (1u << 3)
#define IC_POLICY_SET_HONOR_APP_FLUSH (1u << 4)

typedef struct _IC_BOOT_TRACE_REQUEST {
    ic_u32 volume_id;
    ic_u32 max_entries;
} IC_BOOT_TRACE_REQUEST;

typedef struct _IC_BOOT_TRACE_RESPONSE {
    ic_u32 volume_id;
    ic_u32 block_size;
    ic_u32 count;
    ic_u32 reserved;
    /* Followed by ic_u64 block_indices[count] */
} IC_BOOT_TRACE_RESPONSE;

typedef struct _IC_PREFETCH_REQUEST {
    ic_u32 volume_id;
    ic_u32 count;
    /* Followed by ic_u64 block_indices[count] */
} IC_PREFETCH_REQUEST;

typedef struct _IC_COW_EXTENT {
    ic_u64 start_byte_offset; /* Physical byte offset within the target volume */
    ic_u64 length_bytes;      /* Must be multiple of 4096 bytes */
} IC_COW_EXTENT;

#define IC_COW_ATTACH_AUTO_DETACH_ON_CLOSE (1u << 0)

typedef struct _IC_COW_ATTACH_REQUEST {
    ic_u32 volume_id;
    ic_u32 extent_count;        /* 1..IC_MAX_COW_EXTENTS */
    ic_u32 format_fresh;        /* 1 = initialize fresh superblock, 0 = recover existing */
    ic_u32 flags;               /* bit 0: IC_COW_ATTACH_AUTO_DETACH_ON_CLOSE */
    ic_u64 backing_file_handle; /* Optional Win32 HANDLE to open MARK_HANDLE_PROTECT_CLUSTERS file (0 if none) */
    IC_COW_EXTENT extents[IC_MAX_COW_EXTENTS];
} IC_COW_ATTACH_REQUEST;

typedef struct _IC_COW_DETACH_REQUEST {
    ic_u32 volume_id;
    ic_u32 flush_before_detach; /* 1 = destage all committed CoW entries before detaching */
} IC_COW_DETACH_REQUEST;

typedef struct _IC_HOTPACK_REQUEST {
    ic_u32 volume_id;
    ic_u32 extent_count;        /* 1..IC_MAX_COW_EXTENTS contiguous outer-track file extents */
    ic_u32 anchor_count;        /* 0..4 live volume anchor offsets (NTFS $Boot/$Mft/$LogFile) */
    ic_u32 reserved;
    ic_u64 anchor_offsets[4];
    IC_COW_EXTENT extents[IC_MAX_COW_EXTENTS];
} IC_HOTPACK_REQUEST;

typedef struct _IC_HOTPACK_RESPONSE {
    ic_u32 blocks_processed;
    ic_u32 rejected_offline_modified;
    ic_u32 rejected_corrupt;
    ic_u32 reserved;
} IC_HOTPACK_RESPONSE;

#pragma pack(pop)

#endif /* ANERTIA_IOCTL_H */
