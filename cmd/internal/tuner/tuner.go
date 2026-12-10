package tuner

import (
	"encoding/binary"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

func isSystemBootVolume(vol ioctl.VolumeInfo, driveLetter string) bool {
	return (vol.Flags&ioctl.VolFlagSystemBoot) != 0 || strings.EqualFold(driveLetter, "C:")
}

const (
	DefaultCowSizeMB     = 256
	DefaultHotPackSizeMB = 256
	MaxAutoHotPackSizeMB = 1024
	MaxAutoCowSizeMB     = 512
	MinBackingSizeMB     = 8
	StateSubDir          = `ProgramData\Anertia`
	CowFileName          = "anertia_cow.bin"
	HotPackFileName      = "anertia_hotpack.bin"
	ServiceName          = "AnertiaSvc"
)

// ComputeAdaptiveBackingSizes scales HotPack and CoW backing container sizes based on physical RAM
// and available OS-volume disk space:
//   - >= 14 GiB RAM and >= 25 GiB free: HotPack = 1024 MiB (1 GiB), CoW = 512 MiB
//   - >= 7.5 GiB RAM and >= 15 GiB free: HotPack = 512 MiB, CoW = 256 MiB
//   - Otherwise / constrained disk: HotPack = 256 MiB, CoW = 256 MiB
func ComputeAdaptiveBackingSizes(ramBytes uint64, freeDiskBytes uint64) (hotPackMB uint32, cowMB uint32) {
	const gib = uint64(1024 * 1024 * 1024)
	const ram14GiB = 14 * gib
	const ram7_5GiB = (15 * gib) / 2
	const free25GiB = 25 * gib
	const free15GiB = 15 * gib

	if ramBytes >= ram14GiB && freeDiskBytes >= free25GiB {
		return MaxAutoHotPackSizeMB, MaxAutoCowSizeMB
	}
	if ramBytes >= ram7_5GiB && freeDiskBytes >= free15GiB {
		return 512, DefaultCowSizeMB
	}
	return DefaultHotPackSizeMB, DefaultCowSizeMB
}

func resolveHostAndDiskCapacity(c *ioctl.Client, drive string) (ramBytes uint64, effectiveFreeBytes uint64) {
	if c != nil {
		if gs, err := c.GetGlobalStatus(); err == nil && gs.TotalPhysicalRamBytes > 0 {
			ramBytes = gs.TotalPhysicalRamBytes
		}
	}
	if ramBytes == 0 {
		ramBytes = queryHostPhysicalRAMBytes()
	}
	if freeB, ferr := queryDriveFreeBytes(drive); ferr == nil {
		effectiveFreeBytes = freeB
		// Credit already-allocated Anertia backing files so size checks are hysteresis-free
		dir := DataDirForDrive(drive)
		for _, name := range []string{CowFileName, HotPackFileName} {
			if st, serr := os.Stat(filepath.Join(dir, name)); serr == nil && st.Size() > 0 {
				effectiveFreeBytes += uint64(st.Size())
			}
		}
	}
	return ramBytes, effectiveFreeBytes
}

func AutoHotPackSizeMB(c *ioctl.Client, drive string) uint32 {
	ramB, freeB := resolveHostAndDiskCapacity(c, drive)
	hp, _ := ComputeAdaptiveBackingSizes(ramB, freeB)
	return hp
}

func AutoCowSizeMB(c *ioctl.Client, drive string) uint32 {
	ramB, freeB := resolveHostAndDiskCapacity(c, drive)
	_, cow := ComputeAdaptiveBackingSizes(ramB, freeB)
	return cow
}

// DriveOuterStatus reports physical outer-track LBA/LCN placement and lock state for both backing files.
type DriveOuterStatus struct {
	DriveLetter    string                  `json:"drive_letter"`
	VolumeID       uint32                  `json:"volume_id"`
	VolumeFound    bool                    `json:"volume_found"`
	VolumeFlags    uint32                  `json:"volume_flags"`
	CowAttached    bool                    `json:"cow_attached"`
	CowPinned      bool                    `json:"cow_pinned"`
	CowPresent     bool                    `json:"cow_present"`
	CowMetrics     ioctl.OuterTrackMetrics `json:"cow_metrics"`
	HotPackPresent bool                    `json:"hotpack_present"`
	HotPackMetrics ioctl.OuterTrackMetrics `json:"hotpack_metrics"`
}

func normalizeDrive(drive string) string {
	d := strings.TrimRight(strings.TrimSpace(drive), `\/`)
	if len(d) == 1 {
		d += ":"
	}
	return strings.ToUpper(d)
}

func DataDirForDrive(drive string) string {
	d := normalizeDrive(drive)
	if strings.EqualFold(d, "C:") {
		return filepath.Join(`C:\`, StateSubDir)
	}
	return filepath.Join(d+`\`, ".Anertia")
}

// EnsurePreallocatedFile creates or resizes a non-sparse, fully allocated backing file
// of exact sizeMB MiB so FSCTL_GET_RETRIEVAL_POINTERS returns real physical disk extents.
// Passing sizeMB == 0 preserves any existing 4 KiB-aligned file >= 8 MiB, or creates DefaultCowSizeMB.
func EnsurePreallocatedFile(filePath string, sizeMB uint32) (created bool, err error) {
	if sizeMB == 0 {
		if st, serr := os.Stat(filePath); serr == nil &&
			st.Size() >= int64(MinBackingSizeMB)*1024*1024 &&
			(st.Size()%4096) == 0 {
			return false, nil
		}
		sizeMB = DefaultCowSizeMB
	}
	if sizeMB < MinBackingSizeMB {
		sizeMB = MinBackingSizeMB
	}
	wantBytes := int64(sizeMB) * 1024 * 1024
	if st, serr := os.Stat(filePath); serr == nil && st.Size() == wantBytes {
		_ = ioctl.LockdownPathSystemAdminOnly(filepath.Dir(filePath))
		_ = ioctl.LockdownPathSystemAdminOnly(filePath)
		return false, nil
	}
	if err := os.MkdirAll(filepath.Dir(filePath), 0o700); err != nil {
		return false, err
	}
	_ = ioctl.LockdownPathSystemAdminOnly(filepath.Dir(filePath))
	// Clear SYSTEM|HIDDEN before O_TRUNC in case file existed from a previous run.
	ioctl.ClearSystemHiddenAttrs(filePath)

	// Enable SeManageVolumePrivilege BEFORE os.OpenFile so SetFileValidData succeeds on the
	// very first container handle (anertia_cow.bin) as well as subsequent containers!
	ioctl.EnableManageVolumePrivilege()

	f, err := os.OpenFile(filePath, os.O_CREATE|os.O_RDWR|os.O_TRUNC, 0o600)
	if err != nil {
		return false, err
	}
	// Apply SYSTEM/Administrator-only DACL BEFORE SetFileValidData so unprivileged users can never open it.
	_ = ioctl.LockdownPathSystemAdminOnly(filePath)

	// Hint full target byte allocation upfront (SetFileInformationByHandle FileAllocationInfo)
	// so NTFS allocates 1 single contiguous cluster extent in-place!
	_ = ioctl.PreallocateFileAllocationSize(f.Fd(), wantBytes)

	// Fast path (< 10 ms, zero 512 MiB-1 GiB platter write storm!): materialize non-sparse clusters via
	// SetFileValidData and wipe the first 64 KiB (CoW superblock slots A/B + HotPack header).
	// Falls back transparently to 1 MiB zero-chunk writes if SeManageVolumePrivilege is unavailable.
	if verr := ioctl.FastPreallocateFileValidData(f.Fd(), wantBytes); verr == nil {
		zeros64k := make([]byte, 64*1024)
		if _, werr := f.WriteAt(zeros64k, 0); werr != nil {
			_ = f.Close()
			ioctl.ClearSystemHiddenAttrs(filePath)
			_ = os.Remove(filePath)
			return false, fmt.Errorf("wipe header %s failed: %w", filePath, werr)
		}
	} else {
		// Fallback: write contiguous zero chunks (1 MiB each) so NTFS allocates real clusters (not sparse!).
		chunk := make([]byte, 1024*1024)
		for i := uint32(0); i < sizeMB; i++ {
			if _, err := f.Write(chunk); err != nil {
				_ = f.Close()
				ioctl.ClearSystemHiddenAttrs(filePath)
				_ = os.Remove(filePath)
				return false, fmt.Errorf("preallocate %s failed at %d MiB: %w", filePath, i, err)
			}
		}
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		return false, err
	}
	if err := f.Close(); err != nil {
		return false, err
	}
	_ = ioctl.LockdownPathSystemAdminOnly(filePath)
	return true, nil
}

// EnsurePreallocatedFileAtLeast leaves an existing backing file untouched when its size is already
// >= minSizeMB (allowing hotpack-save --size-mb 64 to operate seamlessly while AnertiaSvc holds
// an exclusive lock on a 256 MiB outer-track anertia_hotpack.bin!).
func EnsurePreallocatedFileAtLeast(filePath string, minSizeMB uint32) (created bool, err error) {
	if minSizeMB < MinBackingSizeMB {
		minSizeMB = MinBackingSizeMB
	}
	wantBytes := int64(minSizeMB) * 1024 * 1024
	if st, serr := os.Stat(filePath); serr == nil && st.Size() >= wantBytes && (st.Size()%4096) == 0 {
		return false, nil
	}
	return EnsurePreallocatedFile(filePath, minSizeMB)
}

// ZeroCowSuperblock overwrites the first 16 KiB (superblock slots A & B) of an unlocked CoW file
// without truncating or disturbing its outer-track cluster allocation.
func ZeroCowSuperblock(filePath string) error {
	ioctl.ClearSystemHiddenAttrs(filePath)
	f, err := os.OpenFile(filePath, os.O_RDWR, 0o600)
	if err != nil {
		return err
	}
	defer f.Close()
	zeros := make([]byte, 16*1024)
	if _, err := f.WriteAt(zeros, 0); err != nil {
		return err
	}
	return f.Sync()
}

// MatchVolumeForDrive maps a drive letter (e.g. "C:") to its Anertia kernel VolumeID + NTFS anchor info.
func MatchVolumeForDrive(c *ioctl.Client, drive string) (ioctl.VolumeInfo, ioctl.VolumeDiskInfo, error) {
	dinfo, err := ioctl.QueryDriveDiskInfo(drive)
	if err != nil {
		return ioctl.VolumeInfo{}, dinfo, err
	}
	vols, err := c.ListVolumes()
	if err != nil {
		return ioctl.VolumeInfo{}, dinfo, err
	}
	for _, v := range vols {
		if v.DiskNumber == dinfo.DiskNumber && v.PartitionNumber == dinfo.PartitionNumber {
			return v, dinfo, nil
		}
	}
	return ioctl.VolumeInfo{}, dinfo, fmt.Errorf("drive %s (Disk %d Part %d) not found in Anertia volume table", dinfo.DriveLetter, dinfo.DiskNumber, dinfo.PartitionNumber)
}

// FindDriveForVolume maps a kernel VolumeInfo back to its mounted Windows drive letter ("C:".."Z:"), or "".
func FindDriveForVolume(v ioctl.VolumeInfo) string {
	if runtime.GOOS != "windows" {
		return ""
	}
	for ch := 'C'; ch <= 'Z'; ch++ {
		dl := fmt.Sprintf("%c:", ch)
		if dinfo, err := ioctl.QueryDriveDiskInfo(dl); err == nil {
			if dinfo.DiskNumber == v.DiskNumber && dinfo.PartitionNumber == v.PartitionNumber {
				return dinfo.DriveLetter
			}
		}
	}
	return ""
}

// prepareCowResizeOrPreserve decides whether an existing CoW backing container can be preserved
// in-place without O_TRUNC (when 4 KiB-aligned and already >= autoMB) or must first be recovered
// and destaged via recoverBeforeResize before an adaptive O_TRUNC upgrade.
func prepareCowResizeOrPreserve(
	cowPath string,
	autoMB uint32,
	forceFormat bool,
	recoverBeforeResize func() error,
) (skipPrealloc bool, targetSizeMB uint32, err error) {
	st, serr := os.Stat(cowPath)
	if serr != nil || st.Size() < int64(MinBackingSizeMB)*1024*1024 || (st.Size()%4096) != 0 {
		return false, autoMB, nil
	}
	wantBytes := int64(autoMB) * 1024 * 1024
	if st.Size() >= wantBytes {
		// Already >= autoMB and 4 KiB-aligned (even if not an exact 1 MiB multiple):
		// NEVER truncate via EnsurePreallocatedFile so an unrecovered pre-crash journal stays intact.
		return true, 0, nil
	}
	if !forceFormat && recoverBeforeResize != nil {
		if rerr := recoverBeforeResize(); rerr != nil {
			return false, 0, rerr
		}
	}
	return false, autoMB, nil
}

// AttachLockedCowForDrive preallocates anertia_cow.bin, relocates it to the outermost contiguous
// platter LCN, locks its clusters exclusively with FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS),
// queries physical extents AFTER locking (TOC-TOU safe!), and attaches it to anertia.sys with
// BackingFileHandle and optional CowAttachAutoDetachOnClose.
func AttachLockedCowForDrive(
	c *ioctl.Client,
	drive string,
	sizeMB uint32,
	forceFormat bool,
	autoDetachOnClose bool,
) (*ioctl.LockedClusterFile, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return nil, err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return nil, fmt.Errorf("drive %s is not an active cached HDD volume (SSD pass-through)", dinfo.DriveLetter)
	}
	if (vol.Flags & ioctl.VolFlagCowLogAttached) != 0 {
		_ = c.DetachCowLog(vol.VolumeID, true)
	}

	cowPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), CowFileName)
	var created bool
	skipPrealloc := false
	if sizeMB == 0 {
		autoMB := AutoCowSizeMB(c, dinfo.DriveLetter)
		skipPrealloc, sizeMB, err = prepareCowResizeOrPreserve(cowPath, autoMB, forceFormat, func() error {
			oldLocked, lerr := ioctl.OpenAndLockFileClusters(dinfo.DriveLetter, cowPath)
			if lerr != nil {
				return fmt.Errorf("lock existing CoW container before adaptive upgrade: %w", lerr)
			}
			var recReq ioctl.CowAttachRequest
			recReq.VolumeID = vol.VolumeID
			recReq.ExtentCount = uint32(len(oldLocked.Metrics.Extents))
			recReq.Flags = ioctl.CowAttachAutoDetachOnClose
			recReq.BackingFileHandle = uint64(oldLocked.Handle)
			copy(recReq.Extents[:], oldLocked.Metrics.Extents)
			aerr := c.AttachCowLog(recReq)
			var derr error
			if aerr == nil {
				derr = c.DetachCowLog(vol.VolumeID, true)
			}
			_ = oldLocked.Close()
			if aerr != nil {
				return fmt.Errorf("recover existing CoW journal before adaptive upgrade: %w", aerr)
			}
			if derr != nil {
				return fmt.Errorf("destage existing CoW journal before adaptive upgrade: %w", derr)
			}
			return nil
		})
		if err != nil {
			return nil, err
		}
	}
	if !skipPrealloc {
		created, err = EnsurePreallocatedFile(cowPath, sizeMB)
		if err != nil {
			return nil, err
		}
	} else {
		_ = ioctl.LockdownPathSystemAdminOnly(filepath.Dir(cowPath))
		_ = ioctl.LockdownPathSystemAdminOnly(cowPath)
	}
	relocMetrics, err := ioctl.EnsureContiguousOuterTrack(dinfo.DriveLetter, cowPath, ioctl.DefaultMaxOuterSplits, false)
	if err != nil {
		return nil, err
	}
	locked, err := ioctl.OpenAndLockFileClusters(dinfo.DriveLetter, cowPath)
	if err != nil {
		return nil, err
	}
	locked.Metrics.Relocated = relocMetrics.Relocated
	locked.Metrics.RelocateNote = relocMetrics.RelocateNote

	var req ioctl.CowAttachRequest
	req.VolumeID = vol.VolumeID
	req.ExtentCount = uint32(len(locked.Metrics.Extents))
	if created || forceFormat {
		req.FormatFresh = 1
	}
	if autoDetachOnClose {
		req.Flags |= ioctl.CowAttachAutoDetachOnClose
	}
	req.BackingFileHandle = uint64(locked.Handle)
	copy(req.Extents[:], locked.Metrics.Extents)

	if err := c.AttachCowLog(req); err != nil {
		_ = locked.Close()
		return nil, err
	}
	if isSystemBootVolume(vol, dinfo.DriveLetter) {
		if len(locked.Metrics.Extents) == 1 {
			_ = peinject.ArmBootPhase0Cow(
				vol.VolumeBytes,
				dinfo.NtfsSerialNumber,
				locked.Metrics.Extents[0].StartByteOffset,
				locked.Metrics.Extents[0].LengthBytes,
			)
		} else {
			_ = peinject.DisarmBootPhase0Cow()
		}
	}
	return locked, nil
}

// PrepareAndLockHotPackForDrive ensures anertia_hotpack.bin is sized to targetSizeMB (using
// AutoHotPackSizeMB when targetSizeMB == 0, seamlessly upgrading an undersized 256 MiB container
// when free space permits), ensures single-extent outer-zone contiguity, and pins its clusters
// with dwShareMode=0 + FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS).
func PrepareAndLockHotPackForDrive(c *ioctl.Client, drive string, targetSizeMB uint32) (*ioctl.LockedClusterFile, bool, error) {
	dinfo, err := ioctl.QueryDriveDiskInfo(drive)
	if err != nil {
		return nil, false, err
	}
	if targetSizeMB == 0 {
		targetSizeMB = AutoHotPackSizeMB(c, dinfo.DriveLetter)
	}
	if targetSizeMB < MinBackingSizeMB {
		targetSizeMB = DefaultHotPackSizeMB
	}
	hpPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), HotPackFileName)

	existedValid := false
	wantBytes := int64(targetSizeMB) * 1024 * 1024
	if st, serr := os.Stat(hpPath); serr == nil &&
		st.Size() >= wantBytes &&
		(st.Size()%4096) == 0 {
		existedValid = true
	} else {
		if _, err := EnsurePreallocatedFile(hpPath, targetSizeMB); err != nil {
			return nil, false, err
		}
	}

	relocMetrics, err := ioctl.EnsureContiguousOuterTrack(dinfo.DriveLetter, hpPath, ioctl.DefaultMaxOuterSplits, false)
	if err != nil {
		return nil, existedValid, err
	}
	locked, err := ioctl.OpenAndLockFileClusters(dinfo.DriveLetter, hpPath)
	if err != nil {
		return nil, existedValid, err
	}
	locked.Metrics.Relocated = relocMetrics.Relocated
	locked.Metrics.RelocateNote = relocMetrics.RelocateNote
	if !existedValid {
		// Newly created or resized zeroed container does not hold a sealed ANERHOT1 header yet
		_ = peinject.DisarmBootPhase0HotPack()
	} else if relocMetrics.Relocated && len(locked.Metrics.Extents) == 1 && c != nil {
		if vol, _, merr := MatchVolumeForDrive(c, dinfo.DriveLetter); merr == nil && isSystemBootVolume(vol, dinfo.DriveLetter) {
			_ = peinject.ArmBootPhase0HotPack(
				vol.VolumeBytes,
				dinfo.NtfsSerialNumber,
				locked.Metrics.Extents[0].StartByteOffset,
				locked.Metrics.Extents[0].LengthBytes,
			)
		}
	}
	return locked, existedValid, nil
}

// EnableCowForDrive preallocates anertia_cow.bin cleanly as 1 contiguous extent (defragging to the
// outermost LCN if fragmented or forceOuter is set) and starts/restarts AnertiaSvc so the long-lived
// service holds an exclusive MARK_HANDLE_PROTECT_CLUSTERS handle + CowAttachAutoDetachOnClose.
// Lockless BackingFileHandle=0 attachment is disallowed for kernel safety.
func EnableCowForDrive(
	c *ioctl.Client,
	drive string,
	sizeMB uint32,
	forceFormat bool,
	forceOuter bool,
) (ioctl.OuterTrackMetrics, bool, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.OuterTrackMetrics{}, false, err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return ioctl.OuterTrackMetrics{}, false, fmt.Errorf("drive %s is not an active cached HDD volume (SSD pass-through)", dinfo.DriveLetter)
	}
	if !IsServiceInstalled(ServiceName) {
		return ioctl.OuterTrackMetrics{}, false, fmt.Errorf("%s service is not installed; run 'anertia-ctl install-live' so CoW backing clusters remain pinned by MARK_HANDLE_PROTECT_CLUSTERS", ServiceName)
	}

	if sizeMB == 0 {
		sizeMB = AutoCowSizeMB(c, dinfo.DriveLetter)
	}
	_ = StopServiceAndWait(ServiceName, 15*time.Second)
	if vNow, _, merr := MatchVolumeForDrive(c, dinfo.DriveLetter); merr == nil && (vNow.Flags&ioctl.VolFlagCowLogAttached) != 0 {
		_ = c.DetachCowLog(vNow.VolumeID, true)
	}

	cowPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), CowFileName)
	created, perr := EnsurePreallocatedFile(cowPath, sizeMB)
	if perr != nil {
		return ioctl.OuterTrackMetrics{}, false, perr
	}
	if forceFormat && !created {
		if zerr := ZeroCowSuperblock(cowPath); zerr != nil {
			return ioctl.OuterTrackMetrics{}, false, zerr
		}
	}
	relocMetrics, rerr := ioctl.EnsureContiguousOuterTrack(dinfo.DriveLetter, cowPath, ioctl.DefaultMaxOuterSplits, forceOuter)
	if rerr != nil {
		return ioctl.OuterTrackMetrics{}, false, rerr
	}

	if serr := StartServiceAndWait(ServiceName, 10*time.Second); serr != nil {
		return relocMetrics, false, fmt.Errorf("prepared %s, but %s failed to start: %w", cowPath, ServiceName, serr)
	}

	// Wait up to 8s for AnertiaSvc to lock & attach CoW log in kernel
	pinned := false
	deadline := time.Now().Add(8 * time.Second)
	for time.Now().Before(deadline) {
		if vNow, _, merr := MatchVolumeForDrive(c, dinfo.DriveLetter); merr == nil && (vNow.Flags&ioctl.VolFlagCowLogAttached) != 0 {
			pinned = (vNow.Flags & ioctl.VolFlagCowPinned) != 0
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	if liveMetrics, ierr := ioctl.InspectFileOuterTrack(dinfo.DriveLetter, cowPath); ierr == nil {
		liveMetrics.Relocated = relocMetrics.Relocated
		liveMetrics.RelocateNote = relocMetrics.RelocateNote
		return liveMetrics, pinned, nil
	}
	return relocMetrics, pinned, nil
}

func buildHotPackRequest(vol ioctl.VolumeInfo, dinfo ioctl.VolumeDiskInfo, extents []ioctl.CowExtent) ioctl.HotPackRequest {
	var req ioctl.HotPackRequest
	req.VolumeID = vol.VolumeID
	req.ExtentCount = uint32(len(extents))
	copy(req.Extents[:], extents)

	// Offline-modification guard anchors:
	//   Anchor 0 = offset 0 (NTFS $Boot VBR)
	//   Anchor 1 = NTFS $Mft start byte offset (mutates on offline WinPE/Linux edits!)
	req.AnchorOffsets[0] = 0
	req.AnchorCount = 1
	if dinfo.MftByteOffset > 0 && dinfo.MftByteOffset+4096 <= vol.VolumeBytes {
		req.AnchorOffsets[1] = dinfo.MftByteOffset
		req.AnchorCount = 2
	}
	return req
}

func SaveHotPackForDrive(c *ioctl.Client, drive string, sizeMB uint32, forceOuter bool) (ioctl.HotPackResponse, ioctl.OuterTrackMetrics, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, ioctl.OuterTrackMetrics{}, err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return ioctl.HotPackResponse{}, ioctl.OuterTrackMetrics{}, fmt.Errorf("drive %s is not an active cached HDD volume", dinfo.DriveLetter)
	}
	if sizeMB == 0 {
		sizeMB = AutoHotPackSizeMB(c, dinfo.DriveLetter)
	}
	if sizeMB < MinBackingSizeMB {
		sizeMB = MinBackingSizeMB
	}
	hpPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), HotPackFileName)

	// Check if AnertiaSvc already holds anertia_hotpack.bin locked on a contiguous extent
	metrics, ierr := ioctl.InspectFileOuterTrack(dinfo.DriveLetter, hpPath)
	if ierr != nil || !metrics.ClusterProtected {
		if _, perr := EnsurePreallocatedFileAtLeast(hpPath, sizeMB); perr != nil {
			return ioctl.HotPackResponse{}, ioctl.OuterTrackMetrics{}, perr
		}
		metrics, err = ioctl.EnsureContiguousOuterTrack(dinfo.DriveLetter, hpPath, ioctl.DefaultMaxOuterSplits, forceOuter)
		if err != nil {
			return ioctl.HotPackResponse{}, ioctl.OuterTrackMetrics{}, err
		}
	}

	useExtents := ioctl.TrimExtentsToBytes(metrics.Extents, uint64(sizeMB)*1024*1024)
	if len(useExtents) == 0 {
		useExtents = metrics.Extents
	}
	req := buildHotPackRequest(vol, dinfo, useExtents)
	resp, err := c.HotPackSave(req)
	if err == nil && isSystemBootVolume(vol, dinfo.DriveLetter) {
		if resp.BlocksProcessed > 0 && len(useExtents) == 1 {
			_ = peinject.ArmBootPhase0HotPack(
				vol.VolumeBytes,
				dinfo.NtfsSerialNumber,
				useExtents[0].StartByteOffset,
				useExtents[0].LengthBytes,
			)
		}
	}
	return resp, metrics, err
}

// SaveHotPackLocked seals the current L1 hot working set directly into an already-locked HotPack file.
func SaveHotPackLocked(c *ioctl.Client, drive string, locked *ioctl.LockedClusterFile) (ioctl.HotPackResponse, error) {
	if locked == nil || len(locked.Metrics.Extents) == 0 {
		resp, _, err := SaveHotPackForDrive(c, drive, 0, false)
		return resp, err
	}
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return ioctl.HotPackResponse{}, fmt.Errorf("drive %s is not an active cached HDD volume", dinfo.DriveLetter)
	}
	req := buildHotPackRequest(vol, dinfo, locked.Metrics.Extents)
	resp, err := c.HotPackSave(req)
	if err == nil && isSystemBootVolume(vol, dinfo.DriveLetter) {
		if resp.BlocksProcessed > 0 && len(locked.Metrics.Extents) == 1 {
			_ = peinject.ArmBootPhase0HotPack(
				vol.VolumeBytes,
				dinfo.NtfsSerialNumber,
				locked.Metrics.Extents[0].StartByteOffset,
				locked.Metrics.Extents[0].LengthBytes,
			)
		}
	}
	return resp, err
}

func LoadHotPackForDrive(c *ioctl.Client, drive string) (ioctl.HotPackResponse, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	hpPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), HotPackFileName)
	if _, err := os.Stat(hpPath); err != nil {
		return ioctl.HotPackResponse{}, err
	}
	extents, err := ioctl.QueryFilePhysicalExtents(hpPath, dinfo.BytesPerCluster)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	req := buildHotPackRequest(vol, dinfo, extents)
	return c.HotPackLoad(req)
}

// LoadHotPackLocked streams a cold-boot HotPack into L1 RAM T2 using already-locked extents.
func LoadHotPackLocked(c *ioctl.Client, drive string, locked *ioctl.LockedClusterFile) (ioctl.HotPackResponse, error) {
	if locked == nil || len(locked.Metrics.Extents) == 0 {
		return LoadHotPackForDrive(c, drive)
	}
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	req := buildHotPackRequest(vol, dinfo, locked.Metrics.Extents)
	return c.HotPackLoad(req)
}

// InspectDriveOuterStatus inspects outer-platter LBA/LCN placement and cluster-lock state on drive.
func InspectDriveOuterStatus(c *ioctl.Client, drive string) (DriveOuterStatus, error) {
	dl := normalizeDrive(drive)
	out := DriveOuterStatus{DriveLetter: dl}
	if c != nil {
		if vol, _, err := MatchVolumeForDrive(c, dl); err == nil {
			out.VolumeFound = true
			out.VolumeID = vol.VolumeID
			out.VolumeFlags = vol.Flags
			out.CowAttached = (vol.Flags & ioctl.VolFlagCowLogAttached) != 0
			out.CowPinned = (vol.Flags & ioctl.VolFlagCowPinned) != 0
		}
	}
	dataDir := DataDirForDrive(dl)
	cowPath := filepath.Join(dataDir, CowFileName)
	if m, err := ioctl.InspectFileOuterTrack(dl, cowPath); err == nil {
		out.CowPresent = true
		out.CowMetrics = m
	}
	hpPath := filepath.Join(dataDir, HotPackFileName)
	if m, err := ioctl.InspectFileOuterTrack(dl, hpPath); err == nil {
		out.HotPackPresent = true
		out.HotPackMetrics = m
	}
	return out, nil
}

// VerifyDriveCowLock runs the external open + FSCTL_MOVE_FILE lock verification suite on anertia_cow.bin.
func VerifyDriveCowLock(drive string) (ioctl.VerifyLockReport, error) {
	dl := normalizeDrive(drive)
	cowPath := filepath.Join(DataDirForDrive(dl), CowFileName)
	rep, err := ioctl.VerifyFileClusterLock(dl, cowPath)
	if err != nil {
		return rep, err
	}
	if c, cerr := ioctl.Open(); cerr == nil {
		defer c.Close()
		if vol, _, merr := MatchVolumeForDrive(c, dl); merr == nil {
			rep.KernelCowPinned = (vol.Flags & ioctl.VolFlagCowPinned) != 0
		}
	}
	return rep, nil
}

// SaveBootTraceFile persists the kernel's recorded boot hotset block list to disk.
func SaveBootTraceFile(path string, blocks []uint64) error {
	if len(blocks) == 0 {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	buf := make([]byte, 8+len(blocks)*8)
	copy(buf[0:4], "ANBT")
	binary.LittleEndian.PutUint32(buf[4:8], uint32(len(blocks)))
	for i, b := range blocks {
		binary.LittleEndian.PutUint64(buf[8+i*8:16+i*8], b)
	}
	return os.WriteFile(path, buf, 0o600)
}

// LoadBootTraceFile reads a previously saved boot hotset block list.
func LoadBootTraceFile(path string) ([]uint64, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(raw) < 8 || string(raw[0:4]) != "ANBT" {
		return nil, fmt.Errorf("invalid boot trace header")
	}
	n := binary.LittleEndian.Uint32(raw[4:8])
	if int(8+n*8) > len(raw) {
		n = uint32((len(raw) - 8) / 8)
	}
	out := make([]uint64, n)
	for i := uint32(0); i < n; i++ {
		out[i] = binary.LittleEndian.Uint64(raw[8+i*8 : 16+i*8])
	}
	return out, nil
}

// ApplyWinHddReliefTweaks applies non-destructive Windows 10 & Windows 11 HDD optimizations
// that eliminate background random-I/O thrashing when Anertia is actively accelerating the OS HDD.
func ApplyWinHddReliefTweaks() []string {
	if runtime.GOOS != "windows" {
		return []string{"skipped (non-Windows host)"}
	}
	var actions []string

	// 1. Disable unnecessary NTFS LastAccess timestamp writes (safe Microsoft official knob)
	if err := exec.Command("fsutil.exe", "behavior", "set", "disablelastaccess", "1").Run(); err == nil {
		actions = append(actions, "NTFS disablelastaccess=1")
	}

	// 2. Disable SysMain (SuperFetch) duplicate thrashing ONLY because Anertia now manages L1 ARC + HotPack!
	if err := exec.Command("sc.exe", "config", "SysMain", "start=", "disabled").Run(); err == nil {
		_ = exec.Command("sc.exe", "stop", "SysMain").Run()
		actions = append(actions, "SysMain disabled (replaced by Anertia ARC + HotPack)")
	}

	// 3. Keep Windows Search Indexer in low-impact backoff mode on HDD
	if err := exec.Command("reg.exe", "add",
		`HKLM\SOFTWARE\Microsoft\Windows Search\Gather\Windows\SystemIndex`,
		"/v", "RespectPowerModes", "/t", "REG_DWORD", "/d", "1", "/f").Run(); err == nil {
		actions = append(actions, "Windows Search backoff enabled")
	}

	return actions
}
