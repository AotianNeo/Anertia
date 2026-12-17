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

#define ANERTIA_ABI_VERSION          2u
#define IC_GLOBAL_COW_LAYOUT_GUARD   (1u << 4) /* Clean probes reject pending writes outside a changed layout */
#define IC_GLOBAL_LEGACY_RAM         (1u << 3) /* MaxRamMB still means a per-volume cap */
#define IC_GLOBAL_SHARED_BUDGET      (1u << 2)
#define IC_GLOBAL_IO_STATS           (1u << 1)
#define IC_GLOBAL_SAFE_BOOT_MAPS     1u /* Validate-only CoW and multi-extent HotPack boot hints */
#define ANERTIA_VERSION_MAJOR        1u
#define ANERTIA_VERSION_MINOR        3u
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

/* Retire ABI 1 function 0x803 so old tools cannot reinterpret a per-volume cap as a pool. */
#define IOCTL_ANERTIA_SET_POLICY \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x80F, METHOD_BUFFERED, FILE_WRITE_ACCESS)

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

#define IOCTL_ANERTIA_SET_ML_MODEL \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x80B, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_ANERTIA_READ_ML_TRACE \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x80C, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_ANERTIA_GET_ML_STATS \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x80D, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Input: a single ic_u32 volume_id. Output: IC_IO_STATS. */
#define IOCTL_ANERTIA_GET_IO_STATS \
    CTL_CODE(ANERTIA_DEVICE_TYPE, 0x80E, METHOD_BUFFERED, FILE_READ_ACCESS)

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
#define IC_VOL_FLAG_EARLY_HOTPACK_LOADED (1u << 13) /* Phase-0 accepted hints, including a scheduled idle continuation */
#define IC_VOL_FLAG_POWER_BATTERY_OK     (1u << 14) /* Battery/UPS backed (AC or >=25%) -> 15s defer-write */
#define IC_VOL_FLAG_POWER_SAFE_DESKTOP   (1u << 15) /* No battery/UPS -> safe 3s defer + sync flush barrier */
#define IC_VOL_FLAG_POWER_LOW_BATTERY_WT (1u << 16) /* On battery <25% -> emergency flushed + 0ms write-through */
#define IC_VOL_FLAG_EARLY_COW_UNAVAILABLE (1u << 18) /* Recovery failed or ordinary volume I/O already began */
#define IC_VOL_FLAG_ML_ENABLED           (1u << 17) /* Control-plane ML integer data-plane active */

/* ML Data-Plane ABI Constants (Pure-Integer Fixed-Point Q10 GBDT + 16B Trace Ring) */
#define IC_ML_MODEL_MAGIC                0x4C4D4E41u /* 'ANML' */
#define IC_ML_MODEL_ABI_VERSION          1u
#define IC_ML_NUM_FEATURES               8u
#define IC_ML_MAX_TREES                  16u
#define IC_ML_MAX_TREE_DEPTH             4u
#define IC_ML_MAX_NODES_PER_TREE         31u         /* Complete binary tree of depth <= 4: 2^(4+1)-1 */
#define IC_ML_NODE_LEAF                  0xFFu
#define IC_ML_FIXED_SCALE                1024        /* Q10 fixed-point: 1024 == 1.0 */
#define IC_ML_DEFAULT_EVICT_K            4u
#define IC_ML_MAX_EVICT_K                8u
#define IC_ML_TRACE_RING_CAPACITY        4096u       /* Power-of-2 per-volume ring buffer */

/* Shared 8-feature contract (must match exactly between kernel ml_cache.c & user-mode gbdt.go) */
#define IC_ML_FEAT_IO_BLOCKS             0u /* I/O size in 16 KiB blocks, clamped [1..256] */
#define IC_ML_FEAT_IS_WRITE              1u /* 0 = read, 1 = write */
#define IC_ML_FEAT_LBA_ZONE_PCT          2u /* (block_idx * 100) / total_blocks, clamped [0..100] */
#define IC_ML_FEAT_LBA_DELTA_LOG2        3u /* floor(log2(|block_idx - prev_block_idx| + 1)), [0..31] */
#define IC_ML_FEAT_GHOST_REUSE_LOG2      4u /* floor(log2(reuse_ops + 1)) if seen in ghost/L1, else 31 */
#define IC_ML_FEAT_FREQ_SKETCH           5u /* 4-bit saturating TinyLFU frequency estimate [0..15] */
#define IC_ML_FEAT_IN_BOOT_WINDOW        6u /* 1 if within boot_trace_window_ms of creation, else 0 */
#define IC_ML_FEAT_FILL_PCT              7u /* (live_blocks * 100) / target_blocks, clamped [0..100] */

/* IC_ML_MODEL_BLOB.flags */
#define IC_ML_MODEL_FLAG_NONE            0u
#define IC_ML_MODEL_FLAG_USE_ADMISSION   (1u << 0) /* Gate cold misses with GBDT admit_threshold */
#define IC_ML_MODEL_FLAG_USE_EVICTION    (1u << 1) /* k-way Relaxed Belady-MIN tail eviction rescue */
#define IC_ML_MODEL_FLAG_CIRCUIT_BREAKER (1u << 2) /* Auto-soften admission on high shadow_false_bypass */
#define IC_ML_MODEL_FLAG_ALL             (IC_ML_MODEL_FLAG_USE_ADMISSION | IC_ML_MODEL_FLAG_USE_EVICTION | IC_ML_MODEL_FLAG_CIRCUIT_BREAKER)

/* IC_ML_SET_MODEL_REQUEST.set_mask */
#define IC_ML_SET_ENABLED                (1u << 0) /* Apply ml_enabled (0=Pure ARC, 1=ML active) */
#define IC_ML_SET_MODEL                  (1u << 1) /* Validate CRC32C/bounds & hot-swap IC_ML_MODEL_BLOB */
#define IC_ML_RESET_DEFAULT              (1u << 2) /* Restore built-in default integer GBDT model */

/* IC_ML_TRACE_EVENT.flags */
#define IC_ML_EVT_READ                   (1u << 0)
#define IC_ML_EVT_WRITE                  (1u << 1)
#define IC_ML_EVT_HIT                    (1u << 2)
#define IC_ML_EVT_MISS                   (1u << 3)
#define IC_ML_EVT_BYPASS                 (1u << 4)
#define IC_ML_EVT_EVICT                  (1u << 5)
#define IC_ML_EVT_PREFETCH               (1u << 6)
#define IC_ML_EVT_BOOT_WINDOW            (1u << 7)
#define IC_ML_EVT_PARTIAL_HIT            (1u << 8)
#define IC_ML_EVT_SHADOW_HIT             (1u << 9)
/* First retained event after intentional sampling. Consumers must not infer
 * adjacency across this boundary. No change to the 16-byte record layout. */
#define IC_ML_EVT_GAP_BEFORE             (1u << 10)

#define IC_MAX_VOLUMES               16u
#define IC_MAX_COW_EXTENTS           64u
#define IC_MAX_PREFETCH_BLOCKS       65536u

#pragma pack(push, 8)

/* Per-volume counts since attachment. Read counters use requests, not blocks.
 * Packet counts include speculative read-ahead. Range waits count sleeps. */
typedef struct _IC_IO_STATS {
    ic_u64 inline_hits;
    ic_u64 inline_bypasses;
    ic_u64 worker_reads;
    ic_u64 packet_allocations;
    ic_u64 packet_reuses;
    ic_u64 scan_bypasses;
    ic_u64 range_waits;
} IC_IO_STATS;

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
    ic_u32 max_ram_mb;     /* bit 2: global pool if all, otherwise volume ceiling (0=auto) */
    ic_u32 min_ram_mb;     /* bit 3: global or volume floor, subject to pool limits */
    ic_u32 honor_app_flush;/* bit 4: 1=strict flush barrier, 0=smart coalescing */
    ic_u32 reserved;
} IC_POLICY_REQUEST;

#define IC_POLICY_SET_PAUSED          (1u << 0)
#define IC_POLICY_SET_DEFER_MS        (1u << 1)
#define IC_POLICY_SET_MAX_RAM         (1u << 2)
#define IC_POLICY_SET_MIN_RAM         (1u << 3)
#define IC_POLICY_SET_HONOR_APP_FLUSH (1u << 4)
/* ABI 2: temporary write-through after service attach failure. Never
 * overwrite manual policy. Cleared by a successful pinned attach. */
#define IC_POLICY_COW_FALLBACK        (1u << 5)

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
#define IC_COW_ATTACH_VALIDATE_ONLY        (1u << 1) /* No runtime attachment or replay */
#define IC_COW_ATTACH_PREPARE_ONLY         (1u << 2) /* Only for a new marked staging file. No live attach. */

typedef struct _IC_COW_ATTACH_REQUEST {
    ic_u32 volume_id;
    ic_u32 extent_count;        /* Exactly one for a boot-recoverable log */
    ic_u32 format_fresh;        /* Reserved in ABI 2. Must be zero. */
    ic_u32 flags;               /* Zero or one IC_COW_ATTACH_* flag */
    ic_u64 backing_file_handle; /* Required, protected Win32 backing file handle */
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

/* ==================== Control-Plane ML / Integer Data-Plane ABI ==================== */

typedef struct _IC_ML_NODE {
    ic_i32 threshold_or_leaf; /* Internal: split threshold (<= goes left, > goes right). Leaf: Q10 signed value */
    ic_u8  feature_idx;       /* 0..7 for internal node, IC_ML_NODE_LEAF (0xFF) for leaf */
    ic_u8  left_child;        /* Child node index [1..30] (strictly > self index; 0 for leaf) */
    ic_u8  right_child;       /* Child node index [1..30] (strictly > self index; 0 for leaf) */
    ic_u8  reserved;          /* Must be 0 */
} IC_ML_NODE;                 /* 8 bytes */

typedef struct _IC_ML_TREE {
    ic_u32     node_count;                      /* 1..IC_ML_MAX_NODES_PER_TREE (31) */
    ic_u32     reserved;                        /* Must be 0 */
    IC_ML_NODE nodes[IC_ML_MAX_NODES_PER_TREE]; /* 31 * 8 = 248 bytes */
} IC_ML_TREE;                                   /* 256 bytes */

typedef struct _IC_ML_MODEL_BLOB {
    ic_u32     magic;                    /* IC_ML_MODEL_MAGIC (0x4C4D4E41 'ANML') */
    ic_u32     version;                  /* 0 = built-in default, >= 1 = uploaded trained model */
    ic_u32     crc32c;                   /* Castagnoli CRC32C over entire blob with crc32c field = 0 */
    ic_u32     flags;                    /* IC_ML_MODEL_FLAG_* bitmask */
    ic_i32     base_score;               /* Q10 initial score bias */
    ic_i32     admit_threshold;          /* Q10 admission cutoff: admit iff score >= admit_threshold */
    ic_u32     evict_k;                  /* Tail eviction candidates [1..IC_ML_MAX_EVICT_K] (default 4) */
    ic_u32     tree_count;               /* Active trees [1..IC_ML_MAX_TREES] */
    IC_ML_TREE trees[IC_ML_MAX_TREES];   /* 16 * 256 = 4096 bytes */
} IC_ML_MODEL_BLOB;                      /* 4128 bytes */

typedef struct _IC_ML_SET_MODEL_REQUEST {
    ic_u32           volume_id;          /* Target volume ID, or 0xFFFFFFFFu = all active volumes */
    ic_u32           set_mask;           /* IC_ML_SET_ENABLED | IC_ML_SET_MODEL | IC_ML_RESET_DEFAULT */
    ic_u32           ml_enabled;         /* 0 = Pure ARC (ML disabled), 1 = ML enabled */
    ic_u32           reserved;           /* Must be 0 */
    IC_ML_MODEL_BLOB model;              /* Validated & applied when IC_ML_SET_MODEL is set */
} IC_ML_SET_MODEL_REQUEST;               /* 4144 bytes */

typedef struct _IC_ML_TRACE_EVENT {
    ic_u64 block_idx;                    /* 16 KiB block index (byte_offset >> 14) */
    ic_u16 sectors;                      /* I/O length in 512-byte sectors, clamped [1..65535] */
    ic_u16 flags;                        /* IC_ML_EVT_* bitmask */
    ic_u16 delta_ops_bucket;             /* Ops since prior access to block [0..65534], 0xFFFF = unseen/cold */
    ic_u8  zone_pct;                     /* Physical platter zone [0..100] */
    ic_u8  reserved;                     /* Cache fill_pct snapshot [0..100] at event time */
} IC_ML_TRACE_EVENT;                     /* 16 bytes */

typedef struct _IC_ML_TRACE_REQUEST {
    ic_u32 volume_id;                    /* Target volume ID */
    ic_u32 max_entries;                  /* Max entries to drain (1..IC_ML_TRACE_RING_CAPACITY) */
} IC_ML_TRACE_REQUEST;                   /* 8 bytes */

typedef struct _IC_ML_TRACE_RESPONSE {
    ic_u32 volume_id;                    /* Volume ID */
    ic_u32 count;                        /* Number of IC_ML_TRACE_EVENT entries immediately following */
    ic_u64 dropped_total;                /* Cumulative ring overwrite drops */
    ic_u64 total_ops;                    /* Monotonic I/O op sequence counter */
    ic_u64 timestamp_ms;                 /* Monotonic kernel clock ms at drain time */
    ic_u32 fill_pct;                     /* Current cache fill percentage [0..100] */
    ic_u32 in_boot_window;               /* 1 if within boot_trace_window_ms, else 0 */
    /* Followed immediately by IC_ML_TRACE_EVENT events[count] */
} IC_ML_TRACE_RESPONSE;                  /* 40 bytes */

typedef struct _IC_ML_STATS_REQUEST {
    ic_u32 volume_id;                    /* Target volume ID */
    ic_u32 reserved;                     /* Must be 0 */
} IC_ML_STATS_REQUEST;                   /* 8 bytes */

typedef struct _IC_ML_STATS {
    ic_u32 volume_id;                    /* Volume ID (0 in standalone C core) */
    ic_u32 ml_enabled;                   /* 1 = ML active, 0 = Pure ARC */
    ic_u32 model_version;                /* 0 = built-in default, >= 1 = uploaded model */
    ic_u32 model_active;                 /* 1 = valid GBDT model loaded & active */
    ic_i32 effective_admit_thr;          /* Effective Q10 threshold after circuit-breaker adjustment */
    ic_u32 circuit_breaker_lvl;          /* 0 = nominal, 1..4 = softened, 5 = bypass paused */
    ic_u64 trace_dropped;                /* Cumulative trace ring drops */
    ic_u64 admitted;                     /* Cold misses admitted by ML gate */
    ic_u64 bypassed;                     /* Cold misses bypassed by ML gate */
    ic_u64 shadow_false_bypass;          /* Bypassed blocks re-accessed while in B1 shadow */
    ic_u64 evict_rescues;                /* Tail evictions where k-way GBDT rescued the LRU tail block */
    ic_u64 prefetch_issued;              /* Blocks populated via prefetch */
    ic_u64 prefetch_hits;                /* Prefetched blocks subsequently hit by real read */
    ic_u64 total_inferences;             /* Total GBDT ic_ml_score() calls */
} IC_ML_STATS;                           /* 88 bytes */

#pragma pack(pop)

#endif /* ANERTIA_IOCTL_H */
