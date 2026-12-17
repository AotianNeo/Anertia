package ioctl

import "unsafe"

const (
	ABIVersion      = 2
	GlobalLegacyRAM = uint32(1 << 3)
	DeviceType      = 0x8055
	MethodBuffered  = 0
	FileReadAccess  = 1
	FileWriteAccess = 2
	Win32DeviceName = `\\.\Anertia`

	MaxVolumes        = 16
	MaxCowExtents     = 64
	MaxPrefetchBlocks = 65536
	BlockSize         = 16384
	AllVolumesID      = 0xFFFFFFFF
)

func ctlCode(devType, fn, method, access uint32) uint32 {
	return (devType << 16) | (access << 14) | (fn << 2) | method
}

var (
	IoctlGetGlobalStatus = ctlCode(DeviceType, 0x800, MethodBuffered, FileReadAccess)
	IoctlListVolumes     = ctlCode(DeviceType, 0x801, MethodBuffered, FileReadAccess)
	IoctlFlushVolume     = ctlCode(DeviceType, 0x802, MethodBuffered, FileWriteAccess)
	IoctlSetPolicy       = ctlCode(DeviceType, 0x80F, MethodBuffered, FileWriteAccess)
	IoctlGetBootTrace    = ctlCode(DeviceType, 0x804, MethodBuffered, FileReadAccess)
	IoctlPrefetchBlocks  = ctlCode(DeviceType, 0x805, MethodBuffered, FileWriteAccess)
	IoctlAttachCowLog    = ctlCode(DeviceType, 0x806, MethodBuffered, FileWriteAccess)
	IoctlDetachCowLog    = ctlCode(DeviceType, 0x807, MethodBuffered, FileWriteAccess)
	IoctlHotPackSave     = ctlCode(DeviceType, 0x808, MethodBuffered, FileWriteAccess)
	IoctlHotPackLoad     = ctlCode(DeviceType, 0x809, MethodBuffered, FileWriteAccess)
)

const (
	VolFlagRotational          = uint32(1 << 0)
	VolFlagCachingActive       = uint32(1 << 1)
	VolFlagDeferWrite          = uint32(1 << 2)
	VolFlagPaused              = uint32(1 << 3)
	VolFlagLowMemShrink        = uint32(1 << 4)
	VolFlagCowLogAttached      = uint32(1 << 5)
	VolFlagBootTracing         = uint32(1 << 6)
	VolFlagHasPaging           = uint32(1 << 7)
	VolFlagHonorAppFlush       = uint32(1 << 8)
	VolFlagCowPinned           = uint32(1 << 9)
	VolFlagSystemBoot          = uint32(1 << 10)
	VolFlagSystemDisk          = uint32(1 << 11)
	VolFlagEarlyCowUnavailable = uint32(1 << 18)
	VolFlagEarlyCowReplayed    = uint32(1 << 12)
	VolFlagEarlyHotPackLoaded  = uint32(1 << 13)
	VolFlagPowerBatteryOK      = uint32(1 << 14)
	VolFlagPowerSafeDesktop    = uint32(1 << 15)
	VolFlagPowerLowBatteryWT   = uint32(1 << 16)

	CowAttachAutoDetachOnClose = uint32(1 << 0)

	PolicySetPaused        = uint32(1 << 0)
	PolicySetDeferMs       = uint32(1 << 1)
	PolicySetMaxRam        = uint32(1 << 2)
	PolicySetMinRam        = uint32(1 << 3)
	PolicySetHonorAppFlush = uint32(1 << 4)
	PolicyCowFallback      = uint32(1 << 5)
)

// Exact binary ABI mirrors of shared/anertia_ioctl.h (#pragma pack(push, 8))

type GlobalStatus struct {
	ABIVersion            uint32
	VersionMajor          uint32
	VersionMinor          uint32
	VersionPatch          uint32
	TotalPhysicalRamBytes uint64
	TotalCacheBudgetBytes uint64
	TotalCacheUsedBytes   uint64
	TotalDirtyBytes       uint64
	VolumeCount           uint32
	ActiveHddVolumes      uint32
	LowMemoryEvents       uint32
	GlobalFlags           uint32
}

type VolumeInfo struct {
	VolumeID              uint32
	DiskNumber            uint32
	PartitionNumber       uint32
	SectorSize            uint32
	BlockSize             uint32
	Flags                 uint32
	VolumeBytes           uint64
	CacheBudgetBytes      uint64
	CacheUsedBytes        uint64
	DirtyBytes            uint64
	ReadHits              uint64
	ReadMisses            uint64
	ReadPartialHits       uint64
	WriteAbsorbed         uint64
	WriteCoalesced        uint64
	WriteAroundBypass     uint64
	PagingBypassWrites    uint64
	ElevatorFlushes       uint64
	ElevatorBlocksFlushed uint64
	CowSegmentsWritten    uint64
	CowBlocksLogged       uint64
	CowBlocksDestaged     uint64
	CowReadHits           uint64
	DeferWriteMs          uint32
	BootTraceCount        uint32
	MaxRamMB              uint32
	MinRamMB              uint32
}

type VolumeList struct {
	Count    uint32
	Reserved uint32
	Volumes  [MaxVolumes]VolumeInfo
}

type FlushRequest struct {
	VolumeID   uint32
	DestageCow uint32
}

type PolicyRequest struct {
	VolumeID      uint32
	SetMask       uint32
	Paused        uint32
	DeferWriteMs  uint32
	MaxRamMB      uint32
	MinRamMB      uint32
	HonorAppFlush uint32
	Reserved      uint32
}

type BootTraceRequest struct {
	VolumeID   uint32
	MaxEntries uint32
}

type BootTraceResponseHeader struct {
	VolumeID  uint32
	BlockSize uint32
	Count     uint32
	Reserved  uint32
}

type PrefetchRequestHeader struct {
	VolumeID uint32
	Count    uint32
}

type CowExtent struct {
	StartByteOffset uint64
	LengthBytes     uint64
}

type CowAttachRequest struct {
	VolumeID          uint32
	ExtentCount       uint32
	FormatFresh       uint32
	Flags             uint32
	BackingFileHandle uint64
	Extents           [MaxCowExtents]CowExtent
}

type CowDetachRequest struct {
	VolumeID          uint32
	FlushBeforeDetach uint32
}

type HotPackRequest struct {
	VolumeID      uint32
	ExtentCount   uint32
	AnchorCount   uint32
	Reserved      uint32
	AnchorOffsets [4]uint64
	Extents       [MaxCowExtents]CowExtent
}

type HotPackResponse struct {
	BlocksProcessed         uint32
	RejectedOfflineModified uint32
	RejectedCorrupt         uint32
	Reserved                uint32
}

// Compile-time ABI size assertions matching shared/anertia_ioctl.h on 64-bit Windows
var (
	_ [64 - unsafe.Sizeof(GlobalStatus{})]byte
	_ [unsafe.Sizeof(GlobalStatus{}) - 64]byte
	_ [176 - unsafe.Sizeof(VolumeInfo{})]byte
	_ [unsafe.Sizeof(VolumeInfo{}) - 176]byte
	_ [32 - unsafe.Sizeof(PolicyRequest{})]byte
	_ [unsafe.Sizeof(PolicyRequest{}) - 32]byte
	_ [16 - unsafe.Sizeof(CowExtent{})]byte
	_ [unsafe.Sizeof(CowExtent{}) - 16]byte
	_ [1048 - unsafe.Sizeof(CowAttachRequest{})]byte
	_ [unsafe.Sizeof(CowAttachRequest{}) - 1048]byte
	_ [1072 - unsafe.Sizeof(HotPackRequest{})]byte
	_ [unsafe.Sizeof(HotPackRequest{}) - 1072]byte
	_ [16 - unsafe.Sizeof(HotPackResponse{})]byte
	_ [unsafe.Sizeof(HotPackResponse{}) - 16]byte
)
