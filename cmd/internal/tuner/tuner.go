package tuner

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

func isSystemBootVolume(vol ioctl.VolumeInfo, _ string) bool {
	return (vol.Flags & ioctl.VolFlagSystemBoot) != 0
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

// ComputeAdaptiveBackingSizes estimates legacy full-payload HotPack and current CoW file sizes based on physical RAM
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

// Only the LBA index is saved by current drivers. The minimum supported
// container fits all hints, including the aligned header and index.
func AutoHotPackSizeMB(_ *ioctl.Client, _ string) uint32 {
	return MinBackingSizeMB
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

// MatchVolumeForDrive accepts every supported filesystem for cache controls,
// telemetry and benchmarks. It deliberately leaves NTFS geometry unset.
func MatchVolumeForDrive(c *ioctl.Client, drive string) (ioctl.VolumeInfo, ioctl.VolumeDiskInfo, error) {
	return matchDrive(c, drive, ioctl.QueryDriveIdentity)
}

// MatchNTFSVolumeForDrive requires NTFS before touching backing files,
// stopping a service, or changing any boot mapping.
func MatchNTFSVolumeForDrive(c *ioctl.Client, drive string) (ioctl.VolumeInfo, ioctl.VolumeDiskInfo, error) {
	return matchDrive(c, drive, ioctl.QueryDriveDiskInfo)
}

func matchDrive(c *ioctl.Client, drive string, query func(string) (ioctl.VolumeDiskInfo, error)) (ioctl.VolumeInfo, ioctl.VolumeDiskInfo, error) {
	dinfo, err := query(drive)
	if err != nil {
		return ioctl.VolumeInfo{}, dinfo, err
	}
	vols, err := c.ListVolumes()
	if err != nil {
		return ioctl.VolumeInfo{}, dinfo, err
	}
	vol, err := matchListedVolume(vols, dinfo)
	return vol, dinfo, err
}

func matchListedVolume(vols []ioctl.VolumeInfo, d ioctl.VolumeDiskInfo) (ioctl.VolumeInfo, error) {
	var matched *ioctl.VolumeInfo
	for i := range vols {
		v := &vols[i]
		if v.DiskNumber != d.DiskNumber || v.PartitionNumber != d.PartitionNumber {
			continue
		}
		if v.VolumeBytes != d.VolumeBytes {
			return ioctl.VolumeInfo{}, fmt.Errorf("volume size changed for %s", d.DriveLetter)
		}
		if matched != nil {
			return ioctl.VolumeInfo{}, fmt.Errorf("ambiguous volume for %s", d.DriveLetter)
		}
		matched = v
	}
	if matched == nil {
		return ioctl.VolumeInfo{}, fmt.Errorf("drive %s (Disk %d Part %d) not found in Anertia volume table", d.DriveLetter, d.DiskNumber, d.PartitionNumber)
	}
	return *matched, nil
}

// FindDriveForVolume maps a kernel VolumeInfo back to its mounted Windows drive letter ("C:".."Z:"), or "".
func FindDriveForVolume(v ioctl.VolumeInfo) string {
	if runtime.GOOS != "windows" {
		return ""
	}
	for ch := 'C'; ch <= 'Z'; ch++ {
		dl := fmt.Sprintf("%c:", ch)
		if dinfo, err := ioctl.QueryDriveIdentity(dl); err == nil {
			if dinfo.DiskNumber == v.DiskNumber && dinfo.PartitionNumber == v.PartitionNumber && dinfo.VolumeBytes == v.VolumeBytes {
				return dinfo.DriveLetter
			}
		}
	}
	return ""
}

// prepareCowResizeOrPreserve never treats an existing file as a new journal.
// A resize or explicit reformat requires a successful clean-only preflight.
func prepareCowResizeOrPreserve(cowPath string, targetMB uint32, forceFormat bool, validate func() error) (bool, uint32, error) {
	st, err := os.Lstat(cowPath)
	if os.IsNotExist(err) {
		return false, targetMB, nil
	}
	if err != nil {
		return false, 0, err
	}
	if !st.Mode().IsRegular() || st.Size() < MinBackingSizeMB<<20 || st.Size()%4096 != 0 {
		return false, 0, fmt.Errorf("refusing to overwrite an invalid existing CoW journal")
	}
	preserve := st.Size() >= int64(targetMB)<<20
	if !preserve || forceFormat {
		if validate == nil {
			return false, 0, fmt.Errorf("existing CoW journal requires clean-only preflight")
		}
		if err := validate(); err != nil {
			return false, 0, err
		}
	}
	if preserve {
		return true, 0, nil
	}
	return false, targetMB, nil
}

const cowValidateOnly = uint32(2) // IC_COW_ATTACH_VALIDATE_ONLY

func requireSafeBootMaps(c *ioctl.Client) error {
	if c == nil {
		return fmt.Errorf("cannot verify Anertia driver capability")
	}
	status, err := c.GetGlobalStatus()
	if err != nil {
		return err
	}
	const safeBootMaps = uint32(1) // IC_GLOBAL_SAFE_BOOT_MAPS
	if status.ABIVersion != ioctl.ABIVersion || status.GlobalFlags&safeBootMaps == 0 {
		return fmt.Errorf("active driver lacks CoW preflight or safe HotPack support. Reboot after updating anertia.sys")
	}
	return nil
}

// Both access paths use only the final extent map from the protected handle.
// A recycled drive letter, replaced partition or released handle invalidates it.
func verifyBacking(vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, f *ioctl.LockedClusterFile, name string, maxExtents int) error {
	if f == nil || f.Handle == 0 || f.Handle == ^uintptr(0) || !f.Metrics.ClusterProtected ||
		vol.Flags&ioctl.VolFlagCachingActive == 0 || f.Drive != d.DriveLetter ||
		!strings.EqualFold(f.Path, filepath.Join(DataDirForDrive(d.DriveLetter), name)) ||
		f.DiskNumber != d.DiskNumber || f.PartitionNumber != d.PartitionNumber ||
		vol.DiskNumber != d.DiskNumber || vol.PartitionNumber != d.PartitionNumber ||
		f.NtfsSerialNumber != d.NtfsSerialNumber || d.NtfsSerialNumber == 0 ||
		f.Metrics.VolumeBytes != vol.VolumeBytes || vol.VolumeBytes != d.VolumeBytes ||
		f.Metrics.BytesPerCluster != d.BytesPerCluster || d.BytesPerCluster == 0 {
		return fmt.Errorf("%s requires a protected handle on the current active volume", name)
	}
	if err := ioctl.ValidateBootExtents(f.Metrics.Extents, vol.VolumeBytes, maxExtents); err != nil {
		return err
	}
	var total uint64
	for _, e := range f.Metrics.Extents {
		total += e.LengthBytes
	}
	if total != f.Metrics.FileBytes {
		return fmt.Errorf("%s mapping does not cover the complete file", name)
	}
	return nil
}

func validateLockedCow(c *ioctl.Client, vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, locked *ioctl.LockedClusterFile) error {
	if err := verifyBacking(vol, d, locked, CowFileName, 1); err != nil {
		return err
	}
	req := ioctl.CowAttachRequest{VolumeID: vol.VolumeID, ExtentCount: 1, Flags: cowValidateOnly, BackingFileHandle: uint64(locked.Handle)}
	req.Extents[0] = locked.Metrics.Extents[0]
	if err := c.AttachCowLog(req); err != nil {
		return fmt.Errorf("existing CoW journal is not confirmed clean. Preserve it for boot recovery: %w", err)
	}
	return nil
}

// PrepareAndLockHotPackForDrive protects the final VCN-ordered map. A
// successful allocation alone must never arm boot-time reads.
func PrepareAndLockHotPackForDrive(c *ioctl.Client, drive string, targetSizeMB uint32) (*ioctl.LockedClusterFile, bool, error) {
	return prepareHotPack(c, drive, targetSizeMB, false)
}

func prepareHotPack(c *ioctl.Client, drive string, targetSizeMB uint32, forceOuter bool) (*ioctl.LockedClusterFile, bool, error) {
	if err := requireSafeBootMaps(c); err != nil {
		return nil, false, err
	}
	vol, d, err := MatchNTFSVolumeForDrive(c, drive)
	if err != nil {
		return nil, false, err
	}
	if vol.Flags&ioctl.VolFlagCachingActive == 0 {
		return nil, false, fmt.Errorf("drive %s is not an active cached volume", d.DriveLetter)
	}
	if targetSizeMB == 0 {
		targetSizeMB = AutoHotPackSizeMB(c, d.DriveLetter)
	}
	if targetSizeMB < MinBackingSizeMB {
		targetSizeMB = MinBackingSizeMB
	}
	path := filepath.Join(DataDirForDrive(d.DriveLetter), HotPackFileName)
	if isSystemBootVolume(vol, d.DriveLetter) {
		if err := peinject.DisarmBootPhase0HotPackForVolume(vol.VolumeBytes, d.NtfsSerialNumber); err != nil {
			return nil, false, err
		}
	}
	// Complete allocation and placement in a private temporary file.
	// The published name remains untouched if the staged layout is unusable.
	var reloc ioctl.OuterTrackMetrics
	placeStaged := func(name string) error {
		m, err := ioctl.EnsureContiguousOuterTrack(d.DriveLetter, name, ioctl.MaxBootHotPackExtents, forceOuter)
		if err != nil {
			return err
		}
		reloc = m
		f, err := ioctl.OpenAndLockFileClusters(d.DriveLetter, name)
		if err != nil {
			return err
		}
		_, err = hotPackIndexExtents(vol, d, f, filepath.Base(name))
		return errors.Join(err, f.Close())
	}
	created, err := ensurePreparedFile(path, targetSizeMB, false, true, placeStaged)
	if err != nil {
		return nil, false, err
	}
	if !created {
		// Do not move a legacy 1 GiB payload just to save a small index.
		// If the prefix cannot be locked (e.g. >64 legacy extents or unaligned)
		// or spans too many extents, replace oversized legacy containers with a
		// fresh target-sized file instead of relocating up to 1 GiB in place.
		st, statErr := os.Lstat(path)
		if !forceOuter && statErr == nil && st.Size() > MinBackingSizeMB<<20 {
			if f, lockErr := ioctl.OpenAndLockFileClusters(d.DriveLetter, path); lockErr == nil {
				if _, idxErr := HotPackIndexExtents(vol, d, f); idxErr == nil {
					f.Metrics.RelocateNote = "retained usable HotPack index prefix"
					return f, true, nil
				}
				if closeErr := f.Close(); closeErr != nil {
					return nil, true, closeErr
				}
			}
		}
		if statErr == nil && st.Size() > int64(targetSizeMB)<<20 {
			if err := stagePrivateFile(path, st, func(f *os.File) error {
				return fillBackingFile(f, targetSizeMB)
			}, placeStaged); err != nil {
				return nil, true, err
			}
			created = true
		} else {
			reloc, err = ioctl.EnsureContiguousOuterTrack(d.DriveLetter, path, ioctl.MaxBootHotPackExtents, forceOuter)
			if err != nil {
				return nil, true, err
			}
		}
	}
	locked, err := ioctl.OpenAndLockFileClusters(d.DriveLetter, path)
	if err != nil {
		return nil, !created, err
	}
	locked.Metrics.Relocated, locked.Metrics.RelocateNote = reloc.Relocated, reloc.RelocateNote
	if _, err := HotPackIndexExtents(vol, d, locked); err != nil {
		return nil, !created, errors.Join(err, locked.Close())
	}
	return locked, !created, nil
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
) (result ioctl.OuterTrackMetrics, confirmed bool, retErr error) {
	if err := requireSafeBootMaps(c); err != nil {
		return ioctl.OuterTrackMetrics{}, false, err
	}

	vol, dinfo, err := MatchNTFSVolumeForDrive(c, drive)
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
	if !isSystemBootVolume(vol, dinfo.DriveLetter) {
		return ioctl.OuterTrackMetrics{}, false, fmt.Errorf("CoW requires a boot-replay capable system volume")
	}
	restore, err := serviceRunning(ServiceName)
	if err != nil {
		return ioctl.OuterTrackMetrics{}, false, err
	}
	if err := StopServiceAndWait(ServiceName, 15*time.Second); err != nil {
		return ioctl.OuterTrackMetrics{}, false, err
	}
	// A failed preparation must not silently leave a previously running
	// service stopped. Its own clean-only preflight protects pending journals.
	defer func() {
		if restore && retErr != nil {
			if err := StartServiceAndWait(ServiceName, 10*time.Second); err != nil {
				retErr = errors.Join(retErr, fmt.Errorf("restore %s: %w", ServiceName, err))
			}
		}
	}()
	cowPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), CowFileName)
	// Prepare a clean, formatted journal while pinned. The service can
	// subsequently attach it without inferring freshness from file size.
	locked, err := attachLockedCowForDrive(c, drive, sizeMB, forceFormat, true, forceOuter)
	if err != nil {
		return ioctl.OuterTrackMetrics{}, false, err
	}
	relocMetrics := locked.Metrics
	if err := c.DetachCowLog(vol.VolumeID, true); err != nil {
		_ = locked.Close()
		return relocMetrics, false, err
	}
	if err := locked.Close(); err != nil {
		return relocMetrics, false, err
	}
	if err := peinject.DisarmBootPhase0CowForVolume(vol.VolumeBytes, dinfo.NtfsSerialNumber); err != nil {
		return relocMetrics, false, err
	}
	restore = false
	if serr := StartServiceAndWait(ServiceName, 10*time.Second); serr != nil {
		return relocMetrics, false, fmt.Errorf("prepared %s, but %s failed to start: %w", cowPath, ServiceName, serr)
	}

	// Wait up to 8s for AnertiaSvc to lock & attach CoW log in kernel
	pinned := false
	deadline := time.Now().Add(8 * time.Second)
	for time.Now().Before(deadline) {
		if vNow, dNow, merr := MatchNTFSVolumeForDrive(c, dinfo.DriveLetter); merr == nil && vNow.VolumeID == vol.VolumeID && dNow.NtfsSerialNumber == dinfo.NtfsSerialNumber && (vNow.Flags&ioctl.VolFlagCowLogAttached) != 0 {
			pinned = (vNow.Flags & ioctl.VolFlagCowPinned) != 0
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	if !pinned {
		return relocMetrics, false, fmt.Errorf("%s did not confirm pinned CoW attachment on %s", ServiceName, dinfo.DriveLetter)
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
	if dinfo.MftByteOffset > 0 && vol.VolumeBytes >= 4096 && dinfo.MftByteOffset <= vol.VolumeBytes-4096 {
		req.AnchorOffsets[1] = dinfo.MftByteOffset
		req.AnchorCount = 2
	}
	return req
}

// HotPackIndexExtents validates the original pin and complete VCN map
// before enforcing the four-run boot limit on the used prefix alone.
// An old payload container may legitimately have 5..64 runs in total.
func HotPackIndexExtents(vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, locked *ioctl.LockedClusterFile) ([]ioctl.CowExtent, error) {
	return hotPackIndexExtents(vol, d, locked, HotPackFileName)
}

func hotPackIndexExtents(vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, locked *ioctl.LockedClusterFile, name string) ([]ioctl.CowExtent, error) {
	if err := verifyBacking(vol, d, locked, name, ioctl.MaxCowExtents); err != nil {
		return nil, err
	}
	extents := ioctl.TrimExtentsToBytes(locked.Metrics.Extents, MinBackingSizeMB<<20)
	if err := ioctl.ValidateBootExtents(extents, vol.VolumeBytes, ioctl.MaxBootHotPackExtents); err != nil {
		return nil, err
	}
	return extents, nil
}

// SaveHotPackForDrive honors the requested reservation while using only
// the first 8 MiB for the index. No extents survive release of the pin.
func SaveHotPackForDrive(c *ioctl.Client, drive string, sizeMB uint32, forceOuter bool) (ioctl.HotPackResponse, ioctl.OuterTrackMetrics, error) {
	locked, _, err := prepareHotPack(c, drive, sizeMB, forceOuter)
	if err != nil {
		return ioctl.HotPackResponse{}, ioctl.OuterTrackMetrics{}, err
	}
	defer locked.Close()
	vol, d, err := MatchNTFSVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, locked.Metrics, err
	}
	resp, err := savePinnedHotPack(c, vol, d, locked)
	return resp, locked.Metrics, err
}

func savePinnedHotPack(c *ioctl.Client, vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, locked *ioctl.LockedClusterFile) (ioctl.HotPackResponse, error) {
	extents, err := HotPackIndexExtents(vol, d, locked)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	boot := isSystemBootVolume(vol, d.DriveLetter)
	if boot {
		if err := peinject.DisarmBootPhase0HotPackForVolume(vol.VolumeBytes, d.NtfsSerialNumber); err != nil {
			return ioctl.HotPackResponse{}, err
		}
	}
	resp, err := c.HotPackSave(buildHotPackRequest(vol, d, extents))
	if err != nil {
		return resp, err
	}
	if resp.BlocksProcessed == 0 || resp.RejectedCorrupt != 0 || resp.RejectedOfflineModified != 0 {
		return resp, fmt.Errorf("no usable HotPack hints saved on %s", d.DriveLetter)
	}
	if boot {
		err = peinject.ArmBootPhase0HotPackExtents(vol.VolumeBytes, d.NtfsSerialNumber, extents)
	}
	return resp, err
}

func SaveHotPackLocked(c *ioctl.Client, drive string, locked *ioctl.LockedClusterFile) (ioctl.HotPackResponse, error) {
	if err := requireSafeBootMaps(c); err != nil {
		return ioctl.HotPackResponse{}, err
	}
	if locked == nil {
		return ioctl.HotPackResponse{}, fmt.Errorf("HotPack is not pinned")
	}
	vol, d, err := MatchNTFSVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	return savePinnedHotPack(c, vol, d, locked)
}

func LoadHotPackForDrive(c *ioctl.Client, drive string) (ioctl.HotPackResponse, error) {
	if err := requireSafeBootMaps(c); err != nil {
		return ioctl.HotPackResponse{}, err
	}
	vol, d, err := MatchNTFSVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	path := filepath.Join(DataDirForDrive(d.DriveLetter), HotPackFileName)
	locked, err := ioctl.OpenAndLockFileClusters(d.DriveLetter, path)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	defer locked.Close()
	return loadPinnedHotPack(c, vol, d, locked)
}

// LoadHotPackLocked prefetches current volume data from hints in the protected index.
func LoadHotPackLocked(c *ioctl.Client, drive string, locked *ioctl.LockedClusterFile) (ioctl.HotPackResponse, error) {
	if err := requireSafeBootMaps(c); err != nil {
		return ioctl.HotPackResponse{}, err
	}
	vol, d, err := MatchNTFSVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	return loadPinnedHotPack(c, vol, d, locked)
}

func loadPinnedHotPack(c *ioctl.Client, vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, locked *ioctl.LockedClusterFile) (ioctl.HotPackResponse, error) {
	extents, err := HotPackIndexExtents(vol, d, locked)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	resp, err := c.HotPackLoad(buildHotPackRequest(vol, d, extents))
	if err == nil && (resp.RejectedCorrupt != 0 || resp.RejectedOfflineModified != 0) {
		err = fmt.Errorf("HotPack index rejected on %s", d.DriveLetter)
	}
	return resp, err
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
	old, err := existingPrivateFile(path)
	if err != nil {
		return err
	}
	buf := make([]byte, 8+len(blocks)*8)
	copy(buf[0:4], "ANBT")
	binary.LittleEndian.PutUint32(buf[4:8], uint32(len(blocks)))
	for i, b := range blocks {
		binary.LittleEndian.PutUint64(buf[8+i*8:16+i*8], b)
	}
	return stagePrivateFile(path, old, func(f *os.File) error {
		_, err := f.Write(buf)
		return err
	}, nil)
}

// LoadBootTraceFile reads a previously saved boot hotset block list.
func LoadBootTraceFile(path string) ([]uint64, error) {
	st, err := existingPrivateFile(path)
	if err != nil {
		return nil, err
	}
	if st == nil {
		return nil, os.ErrNotExist
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	if got, err := f.Stat(); err != nil || !os.SameFile(st, got) {
		return nil, fmt.Errorf("boot trace changed before open")
	}
	raw, err := io.ReadAll(io.LimitReader(f, 9+8*ioctl.MaxPrefetchBlocks))
	if err != nil {
		return nil, err
	}
	if len(raw) < 8 || string(raw[0:4]) != "ANBT" {
		return nil, fmt.Errorf("invalid boot trace header")
	}
	n := binary.LittleEndian.Uint32(raw[4:8])
	if n > ioctl.MaxPrefetchBlocks || 8+uint64(n)*8 != uint64(len(raw)) {
		return nil, fmt.Errorf("invalid boot trace count %d", n)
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
