//go:build windows

package ioctl

import (
	"fmt"
	"os"
	"path/filepath"
	"syscall"
	"unsafe"
)

const (
	fsctlGetVolumeBitmap = 0x0009006F
	fsctlMoveFile        = 0x00090074
	fsctlMarkHandle      = 0x000900FC

	// From Windows SDK winioctl.h: #define MARK_HANDLE_PROTECT_CLUSTERS (0x00000001)
	markHandleProtectClusters = uint32(0x00000001)

	// FILE_ATTRIBUTE_HIDDEN (0x2) | FILE_ATTRIBUTE_SYSTEM (0x4) | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED (0x2000)
	fileAttrPinnedSystem = uint32(0x00002006)

	accessDelete = uint32(0x00010000)

	tokenAdjustPrivileges = uint32(0x0020)
	tokenQuery            = uint32(0x0008)
	sePrivilegeEnabled    = uint32(0x00000002)

	// FILE_INFO_BY_HANDLE_CLASS: FileAllocationInfo = 5 (from minwinbase.h)
	fileAllocationInfoClass = uint32(5)

	errorInvalidFunction  = syscall.Errno(1)
	errorSharingViolation = syscall.Errno(32)
)

// 64-bit Windows MOVE_FILE_DATA layout (32 bytes on amd64 & arm64)
type moveFileData struct {
	FileHandle   uintptr // Offset 0 (8 bytes)
	StartingVcn  int64   // Offset 8 (8 bytes)
	StartingLcn  int64   // Offset 16 (8 bytes)
	ClusterCount uint32  // Offset 24 (4 bytes)
	Reserved     uint32  // Offset 28 (4 bytes padding -> 32 bytes total)
}

// 64-bit Windows MARK_HANDLE_INFO layout (24 bytes on amd64 & arm64)
type markHandleInfo struct {
	UsnSourceInfo uint32  // Offset 0 (4 bytes)
	Pad0          uint32  // Offset 4 (4 bytes padding)
	VolumeHandle  uintptr // Offset 8 (8 bytes handle to \\.\C:)
	HandleInfo    uint32  // Offset 16 (4 bytes: MARK_HANDLE_PROTECT_CLUSTERS = 0x00000001)
	Pad1          uint32  // Offset 20 (4 bytes padding -> 24 bytes total)
}

type winLUID struct {
	LowPart  uint32
	HighPart int32
}

type tokenPrivileges struct {
	PrivilegeCount uint32
	Luid           winLUID
	Attributes     uint32
}

// Compile-time 64-bit Windows layout assertions
var (
	_ [32 - unsafe.Sizeof(moveFileData{})]byte
	_ [unsafe.Sizeof(moveFileData{}) - 32]byte
	_ [24 - unsafe.Sizeof(markHandleInfo{})]byte
	_ [unsafe.Sizeof(markHandleInfo{}) - 24]byte
	_ [16 - unsafe.Sizeof(tokenPrivileges{})]byte
	_ [unsafe.Sizeof(tokenPrivileges{}) - 16]byte
)

var (
	kernel32DLL                    = syscall.NewLazyDLL("kernel32.dll")
	procSetFileInformationByHandle = kernel32DLL.NewProc("SetFileInformationByHandle")
	procSetFilePointerEx           = kernel32DLL.NewProc("SetFilePointerEx")
	procSetEndOfFile               = kernel32DLL.NewProc("SetEndOfFile")
	procSetFileValidData           = kernel32DLL.NewProc("SetFileValidData")

	advapi32DLL               = syscall.NewLazyDLL("advapi32.dll")
	procOpenProcessToken      = advapi32DLL.NewProc("OpenProcessToken")
	procLookupPrivilegeValueW = advapi32DLL.NewProc("LookupPrivilegeValueW")
	procAdjustTokenPrivileges = advapi32DLL.NewProc("AdjustTokenPrivileges")
)

// EnableManageVolumePrivilege enables SeManageVolumePrivilege in the current process token
// (present but disabled by default in elevated Administrator tokens; required by ntfs.sys for
// FSCTL_MARK_HANDLE, SetFileValidData (MUST be enabled BEFORE CreateFile!), and volume FSCTLs).
func EnableManageVolumePrivilege() {
	enableManageVolumePrivilege()
}

func enableManageVolumePrivilege() {
	curProc, err := syscall.GetCurrentProcess()
	if err != nil {
		return
	}
	var tok syscall.Handle
	r1, _, _ := procOpenProcessToken.Call(
		uintptr(curProc),
		uintptr(tokenAdjustPrivileges|tokenQuery),
		uintptr(unsafe.Pointer(&tok)),
	)
	if r1 == 0 || tok == 0 {
		return
	}
	defer syscall.CloseHandle(tok)

	privName, err := syscall.UTF16PtrFromString("SeManageVolumePrivilege")
	if err != nil {
		return
	}
	var luid winLUID
	r2, _, _ := procLookupPrivilegeValueW.Call(0, uintptr(unsafe.Pointer(privName)), uintptr(unsafe.Pointer(&luid)))
	if r2 == 0 {
		return
	}
	tp := tokenPrivileges{
		PrivilegeCount: 1,
		Luid:           luid,
		Attributes:     sePrivilegeEnabled,
	}
	procAdjustTokenPrivileges.Call(
		uintptr(tok),
		0,
		uintptr(unsafe.Pointer(&tp)),
		uintptr(unsafe.Sizeof(tp)),
		0,
		0,
	)
}

func openVolumeForFsctl(driveLetter string, wantWrite bool) (syscall.Handle, error) {
	enableManageVolumePrivilege()
	dl := normalizeDriveLetter(driveLetter)
	p, err := syscall.UTF16PtrFromString(`\\.\` + dl)
	if err != nil {
		return syscall.InvalidHandle, err
	}
	if wantWrite {
		h, werr := syscall.CreateFile(
			p,
			syscall.GENERIC_READ|syscall.GENERIC_WRITE,
			syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE,
			nil,
			syscall.OPEN_EXISTING,
			0,
			0,
		)
		if werr == nil {
			return h, nil
		}
	}
	return syscall.CreateFile(
		p,
		syscall.GENERIC_READ,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		0,
		0,
	)
}

func readNtfsVolumeBitmap(hVol syscall.Handle, totalClusters uint64) ([]byte, error) {
	allocSize := uint64(16) + (totalClusters+7)/8 + 4096
	buf := make([]byte, allocSize)
	var inLCN [8]byte // StartingLcn = 0
	var ret uint32
	err := syscall.DeviceIoControl(
		hVol,
		fsctlGetVolumeBitmap,
		&inLCN[0], 8,
		&buf[0], uint32(len(buf)),
		&ret,
		nil,
	)
	if err != nil {
		if errno, ok := err.(syscall.Errno); !ok || errno != syscall.ERROR_MORE_DATA {
			return nil, err
		}
	}
	if ret <= 16 {
		return nil, fmt.Errorf("FSCTL_GET_VOLUME_BITMAP returned short buffer (%d bytes)", ret)
	}
	return buf[16:ret], nil
}

// PreallocateFileAllocationSize hints the exact target byte length upfront via
// SetFileInformationByHandle(FileAllocationInfo = 5) so NTFS allocates 1 single contiguous cluster run.
func PreallocateFileAllocationSize(handle uintptr, totalBytes int64) error {
	if handle == 0 || totalBytes <= 0 {
		return nil
	}
	allocInfo := totalBytes // FILE_ALLOCATION_INFO { LARGE_INTEGER AllocationSize; } (8 bytes)
	r, _, err := procSetFileInformationByHandle.Call(
		handle,
		uintptr(fileAllocationInfoClass),
		uintptr(unsafe.Pointer(&allocInfo)),
		unsafe.Sizeof(allocInfo),
	)
	if r == 0 {
		return err
	}
	return nil
}

// FastPreallocateFileValidData instantaneously materializes a non-sparse NTFS backing file of exact
// totalBytes in < 10 ms (zero full-file platter zero-fill!) using SetEndOfFile + SetFileValidData
// under SeManageVolumePrivilege. Caller MUST apply SYSTEM/Admin-only ACL lockdown BEFORE calling
// and overwrite header/superblock pages at offset 0 so stale disk clusters are never exposed.
func FastPreallocateFileValidData(handle uintptr, totalBytes int64) error {
	if handle == 0 || totalBytes <= 0 {
		return fmt.Errorf("invalid handle or size")
	}
	enableManageVolumePrivilege()
	var newPos int64
	// FILE_BEGIN = 0
	r1, _, err1 := procSetFilePointerEx.Call(
		handle,
		uintptr(totalBytes),
		uintptr(unsafe.Pointer(&newPos)),
		0,
	)
	if r1 == 0 {
		return fmt.Errorf("SetFilePointerEx: %w", err1)
	}
	r2, _, err2 := procSetEndOfFile.Call(handle)
	if r2 == 0 {
		return fmt.Errorf("SetEndOfFile: %w", err2)
	}
	r3, _, err3 := procSetFileValidData.Call(handle, uintptr(totalBytes))
	if r3 == 0 {
		return fmt.Errorf("SetFileValidData: %w", err3)
	}
	return nil
}

// ClearSystemHiddenAttrs resets SYSTEM/HIDDEN attributes back to FILE_ATTRIBUTE_NORMAL when unlocked
// so os.OpenFile(O_CREATE|O_TRUNC) does not fail with ERROR_ACCESS_DENIED during resizing.
func ClearSystemHiddenAttrs(filePath string) {
	if p, err := syscall.UTF16PtrFromString(filePath); err == nil {
		_ = syscall.SetFileAttributes(p, syscall.FILE_ATTRIBUTE_NORMAL)
	}
}

// EnsureContiguousOuterTrack inspects filePath's physical extents and:
//   - Fast-paths immediately with zero disk-copy I/O if the file is ALREADY 1 single contiguous extent
//     (len(extents) == 1) and forceOuter is false!
//   - Invokes FSCTL_GET_VOLUME_BITMAP (scanning from LCN 0 upward — outermost platter tracks!) + FSCTL_MOVE_FILE
//     to defragment/consolidate whenever len(extents) > 1 or forceOuter is true.
func EnsureContiguousOuterTrack(driveLetter string, filePath string, maxSplits int, forceOuter bool) (OuterTrackMetrics, error) {
	if maxSplits <= 0 {
		maxSplits = DefaultMaxOuterSplits
	}
	dinfo, derr := QueryDriveDiskInfo(driveLetter)
	if derr != nil {
		dinfo = VolumeDiskInfo{
			DriveLetter:     normalizeDriveLetter(driveLetter),
			BytesPerSector:  512,
			BytesPerCluster: 4096,
		}
	}

	curExtents, err := QueryFilePhysicalExtents(filePath, dinfo.BytesPerCluster)
	if err != nil {
		return OuterTrackMetrics{}, err
	}
	metrics := ComputeOuterTrackMetrics(filePath, curExtents, dinfo.BytesPerCluster, dinfo.VolumeBytes, uint64(dinfo.BytesPerSector))

	// Contiguous-first policy (zero unnecessary outer-track relocation churn!):
	// If the backing container is ALREADY 1 single contiguous extent anywhere on the platter
	// (the 99% case after PreallocateFileAllocationSize), lock it in-place with zero disk-copy I/O!
	// Only invoke FSCTL_MOVE_FILE when fragmented (len(curExtents) > 1) or --force-outer was explicitly requested.
	if !forceOuter && len(curExtents) == 1 {
		metrics.RelocateNote = fmt.Sprintf("in-place 1 contiguous extent (%.1f%% from LBA 0, zero migration)", metrics.OuterZonePct)
		return metrics, nil
	}

	if dinfo.TotalClusters == 0 || dinfo.BytesPerCluster == 0 {
		metrics.RelocateNote = "non-NTFS volume; keeping existing extents"
		return metrics, nil
	}

	neededClusters := (metrics.FileBytes + dinfo.BytesPerCluster - 1) / dinfo.BytesPerCluster
	if neededClusters == 0 {
		return metrics, nil
	}

	hVol, verr := openVolumeForFsctl(dinfo.DriveLetter, true)
	if verr != nil {
		metrics.RelocateNote = fmt.Sprintf("volume open skipped relocation: %v", verr)
		return metrics, nil
	}
	defer syscall.CloseHandle(hVol)

	bitmap, berr := readNtfsVolumeBitmap(hVol, dinfo.TotalClusters)
	if berr != nil {
		metrics.RelocateNote = fmt.Sprintf("FSCTL_GET_VOLUME_BITMAP skipped relocation: %v", berr)
		return metrics, nil
	}

	bestRuns := FindOutermostFreeRuns(bitmap, dinfo.TotalClusters, neededClusters, maxSplits)
	curStartLCN := curExtents[0].StartByteOffset / dinfo.BytesPerCluster

	if len(curExtents) == 1 {
		if len(bestRuns) == 0 {
			metrics.RelocateNote = "already 1 contiguous extent"
			return metrics, nil
		}
		if len(bestRuns) == 1 && curStartLCN <= bestRuns[0].StartLCN+neededClusters {
			metrics.RelocateNote = "already contiguous in outermost platter zone"
			return metrics, nil
		}
		if len(bestRuns) > 1 {
			metrics.RelocateNote = "preserving existing 1 contiguous extent over split holes"
			return metrics, nil
		}
	}
	if len(bestRuns) == 0 {
		metrics.RelocateNote = "no free run window available; keeping existing extents"
		return metrics, nil
	}

	fpPtr, err := syscall.UTF16PtrFromString(filePath)
	if err != nil {
		return metrics, nil
	}
	hFile, ferr := syscall.CreateFile(
		fpPtr,
		syscall.GENERIC_READ|syscall.GENERIC_WRITE,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		syscall.FILE_ATTRIBUTE_NORMAL,
		0,
	)
	if ferr != nil {
		metrics.RelocateNote = fmt.Sprintf("file open for FSCTL_MOVE_FILE skipped: %v", ferr)
		return metrics, nil
	}
	defer syscall.CloseHandle(hFile)

	movedOK, _, lastMoveErr := ExecuteMoveRunsWithRetry(
		bestRuns,
		dinfo.TotalClusters,
		neededClusters,
		maxSplits,
		3,
		func(startingVcn int64, startingLcn int64, clusterCount uint32) error {
			mfd := moveFileData{
				FileHandle:   uintptr(hFile),
				StartingVcn:  startingVcn,
				StartingLcn:  startingLcn,
				ClusterCount: clusterCount,
			}
			var ret uint32
			return syscall.DeviceIoControl(
				hVol,
				fsctlMoveFile,
				(*byte)(unsafe.Pointer(&mfd)),
				uint32(unsafe.Sizeof(mfd)),
				nil, 0,
				&ret,
				nil,
			)
		},
		func() ([]byte, error) {
			return readNtfsVolumeBitmap(hVol, dinfo.TotalClusters)
		},
	)

	if updated, qerr := queryHandlePhysicalExtents(hFile, filePath, dinfo.BytesPerCluster); qerr == nil {
		metrics = ComputeOuterTrackMetrics(filePath, updated, dinfo.BytesPerCluster, dinfo.VolumeBytes, uint64(dinfo.BytesPerSector))
	}
	if movedOK {
		metrics.Relocated = true
	} else if lastMoveErr != nil {
		metrics.RelocateNote = fmt.Sprintf("FSCTL_MOVE_FILE note (continuing with current extents): %v", lastMoveErr)
	}
	return metrics, nil
}

// RelocateFileToOuterTrack unconditionally requests outermost-LCN relocation (equivalent to forceOuter=true).
func RelocateFileToOuterTrack(driveLetter string, filePath string, maxSplits int) (OuterTrackMetrics, error) {
	return EnsureContiguousOuterTrack(driveLetter, filePath, maxSplits, true)
}

// OpenAndLockFileClusters marks filePath SYSTEM|HIDDEN|NOT_CONTENT_INDEXED, opens it exclusively
// (dwShareMode = 0 -> blocks all external data opens, deletes, renames, truncates), pins its clusters
// via FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS) so Windows Defragmenter / FSCTL_MOVE_FILE cannot
// relocate a single cluster, and queries physical extents AFTER locking for 100% TOC-TOU safety.
func OpenAndLockFileClusters(driveLetter string, filePath string) (*LockedClusterFile, error) {
	enableManageVolumePrivilege()
	dl := normalizeDriveLetter(driveLetter)
	dinfo, derr := QueryDriveDiskInfo(dl)
	if derr != nil {
		dinfo = VolumeDiskInfo{
			DriveLetter:     dl,
			BytesPerSector:  512,
			BytesPerCluster: 4096,
		}
	}

	fpPtr, err := syscall.UTF16PtrFromString(filePath)
	if err != nil {
		return nil, err
	}
	_ = LockdownPathSystemAdminOnly(filepath.Dir(filePath))
	_ = LockdownPathSystemAdminOnly(filePath)
	_ = syscall.SetFileAttributes(fpPtr, fileAttrPinnedSystem)

	hFile, err := syscall.CreateFile(
		fpPtr,
		syscall.GENERIC_READ|syscall.GENERIC_WRITE,
		0, // dwShareMode = 0 (exclusive handle!)
		nil,
		syscall.OPEN_EXISTING,
		fileAttrPinnedSystem,
		0,
	)
	if err != nil {
		return nil, fmt.Errorf("exclusive open %s (dwShareMode=0) failed: %w", filePath, err)
	}

	clusterProtected := false
	hVol, verr := openVolumeForFsctl(dl, false)
	if verr != nil {
		_ = syscall.CloseHandle(hFile)
		return nil, fmt.Errorf("open volume %s for FSCTL_MARK_HANDLE failed: %w", dl, verr)
	}
	mhi := markHandleInfo{
		VolumeHandle: uintptr(hVol),
		HandleInfo:   markHandleProtectClusters,
	}
	var ret uint32
	merr := syscall.DeviceIoControl(
		hFile,
		fsctlMarkHandle,
		(*byte)(unsafe.Pointer(&mhi)),
		uint32(unsafe.Sizeof(mhi)),
		nil, 0,
		&ret,
		nil,
	)
	_ = syscall.CloseHandle(hVol)
	if merr != nil {
		if errno, ok := merr.(syscall.Errno); ok && errno == errorInvalidFunction {
			// Non-NTFS filesystem that does not implement FSCTL_MARK_HANDLE; exclusive dwShareMode=0 still active.
			clusterProtected = false
		} else {
			_ = syscall.CloseHandle(hFile)
			return nil, fmt.Errorf("FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS) failed on %s: %w", filePath, merr)
		}
	} else {
		clusterProtected = true
	}

	// CRITICAL TOC-TOU SAFETY: Query physical LBA extents directly on hFile AFTER FSCTL_MARK_HANDLE succeeds!
	extents, qerr := queryHandlePhysicalExtents(hFile, filePath, dinfo.BytesPerCluster)
	if qerr != nil {
		_ = syscall.CloseHandle(hFile)
		return nil, qerr
	}

	metrics := ComputeOuterTrackMetrics(filePath, extents, dinfo.BytesPerCluster, dinfo.VolumeBytes, uint64(dinfo.BytesPerSector))
	metrics.ClusterProtected = clusterProtected

	return &LockedClusterFile{
		Handle:  uintptr(hFile),
		Path:    filePath,
		Drive:   dl,
		Metrics: metrics,
	}, nil
}

func (l *LockedClusterFile) Close() error {
	if l == nil || l.Handle == 0 || syscall.Handle(l.Handle) == syscall.InvalidHandle {
		return nil
	}
	err := syscall.CloseHandle(syscall.Handle(l.Handle))
	l.Handle = 0
	return err
}

// InspectFileOuterTrack queries live physical LBA/LCN placement and checks whether the file
// is currently locked exclusively by AnertiaSvc.
func InspectFileOuterTrack(driveLetter string, filePath string) (OuterTrackMetrics, error) {
	if _, err := os.Stat(filePath); err != nil {
		return OuterTrackMetrics{}, err
	}
	dl := normalizeDriveLetter(driveLetter)
	dinfo, derr := QueryDriveDiskInfo(dl)
	if derr != nil {
		dinfo = VolumeDiskInfo{
			DriveLetter:     dl,
			BytesPerSector:  512,
			BytesPerCluster: 4096,
		}
	}
	extents, err := QueryFilePhysicalExtents(filePath, dinfo.BytesPerCluster)
	if err != nil {
		return OuterTrackMetrics{}, err
	}
	m := ComputeOuterTrackMetrics(filePath, extents, dinfo.BytesPerCluster, dinfo.VolumeBytes, uint64(dinfo.BytesPerSector))

	// Probe whether an external data-read open hits ERROR_SHARING_VIOLATION (held exclusively by AnertiaSvc)
	if fpPtr, perr := syscall.UTF16PtrFromString(filePath); perr == nil {
		probeH, oerr := syscall.CreateFile(
			fpPtr,
			syscall.GENERIC_READ,
			syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
			nil,
			syscall.OPEN_EXISTING,
			0,
			0,
		)
		if oerr != nil {
			if errno, ok := oerr.(syscall.Errno); ok && errno == errorSharingViolation {
				m.ClusterProtected = true
			}
		} else {
			_ = syscall.CloseHandle(probeH)
		}
	}
	return m, nil
}

// VerifyFileClusterLock attempts external read/write/delete opens and a defragmenter-style
// FILE_READ_ATTRIBUTES + FSCTL_MOVE_FILE relocation from outside AnertiaSvc to prove
// dwShareMode=0 + MARK_HANDLE_PROTECT_CLUSTERS enforcement.
func VerifyFileClusterLock(driveLetter string, filePath string) (VerifyLockReport, error) {
	var rep VerifyLockReport
	rep.FilePath = filePath

	if _, err := os.Stat(filePath); err != nil {
		return rep, fmt.Errorf("target file %s does not exist: %w", filePath, err)
	}

	dl := normalizeDriveLetter(driveLetter)
	if m, merr := InspectFileOuterTrack(dl, filePath); merr == nil {
		rep.Metrics = m
	}

	fpPtr, err := syscall.UTF16PtrFromString(filePath)
	if err != nil {
		return rep, err
	}

	// 1. Attempt normal GENERIC_READ open with full sharing
	hRead, rerr := syscall.CreateFile(
		fpPtr,
		syscall.GENERIC_READ,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		0,
		0,
	)
	if rerr != nil {
		rep.ExclusiveOpenBlocked = true
		rep.ExclusiveOpenErr = rerr.Error()
	} else {
		_ = syscall.CloseHandle(hRead)
	}

	// 2. Attempt GENERIC_WRITE | DELETE open
	hWrite, werr := syscall.CreateFile(
		fpPtr,
		syscall.GENERIC_WRITE|accessDelete,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		0,
		0,
	)
	if werr != nil {
		rep.WriteDeleteBlocked = true
		rep.WriteDeleteErr = werr.Error()
	} else {
		_ = syscall.CloseHandle(hWrite)
	}

	// 3. Attempt defragmenter-style FILE_READ_ATTRIBUTES open + FSCTL_MOVE_FILE of VCN 0 (1 cluster)
	enableManageVolumePrivilege()
	hMeta, merr := syscall.CreateFile(
		fpPtr,
		fileReadAttributes,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		fileFlagBackupSemantic,
		0,
	)
	if merr != nil {
		rep.MoveFileAttempted = true
		rep.MoveFileBlocked = true
		rep.MoveFileErr = merr.Error()
	} else {
		defer syscall.CloseHandle(hMeta)
		dinfo, derr := QueryDriveDiskInfo(dl)
		if derr == nil && dinfo.TotalClusters > 0 {
			if hVol, verr := openVolumeForFsctl(dl, true); verr == nil {
				defer syscall.CloseHandle(hVol)
				if bm, berr := readNtfsVolumeBitmap(hVol, dinfo.TotalClusters); berr == nil {
					freeRun := FindOutermostFreeRuns(bm, dinfo.TotalClusters, 1, 1)
					if len(freeRun) == 1 {
						rep.MoveFileAttempted = true
						origLCN := int64(rep.Metrics.StartLCN)
						mfd := moveFileData{
							FileHandle:   uintptr(hMeta),
							StartingVcn:  0,
							StartingLcn:  int64(freeRun[0].StartLCN),
							ClusterCount: 1,
						}
						var ret uint32
						mvErr := syscall.DeviceIoControl(
							hVol,
							fsctlMoveFile,
							(*byte)(unsafe.Pointer(&mfd)),
							uint32(unsafe.Sizeof(mfd)),
							nil, 0,
							&ret,
							nil,
						)
						if mvErr != nil {
							rep.MoveFileBlocked = true
							rep.MoveFileErr = mvErr.Error()
						} else {
							// File was NOT protected! Restore cluster 0 back to origLCN so we leave it tidy.
							rep.MoveFileBlocked = false
							if origLCN > 0 {
								restore := moveFileData{
									FileHandle:   uintptr(hMeta),
									StartingVcn:  0,
									StartingLcn:  origLCN,
									ClusterCount: 1,
								}
								_ = syscall.DeviceIoControl(
									hVol,
									fsctlMoveFile,
									(*byte)(unsafe.Pointer(&restore)),
									uint32(unsafe.Sizeof(restore)),
									nil, 0,
									&ret,
									nil,
								)
							}
						}
					}
				}
			}
		}
	}

	return rep, nil
}
