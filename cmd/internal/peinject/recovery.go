package peinject

import (
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

type cleanCow struct {
	bytes, serial uint64
	extent        ioctl.CowExtent
}

func cowIdentityConflict(oldSize, oldSerial, size, serial uint64) error {
	if size < oldSize {
		return fmt.Errorf("volume shrank from %d to %d bytes. After verifying the same journal, use cow-rebind --drive <system-drive> --previous-serial %#x --confirm-layout-change", oldSize, size, oldSerial)
	}
	if oldSerial != serial {
		return fmt.Errorf("boot NTFS serial changed from %#x to %#x. For a verified clone only, use anertia-ctl cow-rebind --drive <system-drive> --previous-serial %#x", oldSerial, serial, oldSerial)
	}
	return fmt.Errorf("boot volume length changed. Check and retire the clean journal before replacing its map")
}

// This is registry metadata only. The previous sectors may now belong
// to another file or lie outside the volume. Never read or write them.
type recordedCow struct {
	bytes, serial uint64
	extent        ioctl.CowExtent
}

func readCowLayout(p bootParameters) (recordedCow, error) {
	var old recordedCow
	var err error
	if old.bytes, old.serial, err = bootIdentity(p); err != nil {
		return old, err
	}
	if old.extent.StartByteOffset, err = p.number("BootCowOffset", 8); err != nil {
		return old, err
	}
	if old.extent.LengthBytes, err = p.number("BootCowLength", 8); err != nil {
		return old, err
	}
	if err := ioctl.ValidateBootExtents([]ioctl.CowExtent{old.extent}, old.bytes, 1); err != nil {
		return old, fmt.Errorf("invalid previous CoW region: %w", err)
	}
	return old, nil
}

func (old recordedCow) compare(j cleanCow, expectedSerial uint64, confirmLayout bool) (bool, error) {
	if j.serial == 0 || (confirmLayout && expectedSerial == 0) {
		return false, fmt.Errorf("missing NTFS serial for CoW validation")
	}
	if expectedSerial != 0 && old.serial != expectedSerial {
		return false, fmt.Errorf("previous serial mismatch, recorded --previous-serial %#x", old.serial)
	}
	if err := ioctl.ValidateBootExtents([]ioctl.CowExtent{j.extent}, j.bytes, 1); err != nil {
		return false, fmt.Errorf("invalid current CoW region: %w", err)
	}
	if old.extent.LengthBytes != j.extent.LengthBytes {
		return false, fmt.Errorf("journal length changed. Preserve both journals for offline recovery")
	}
	if !confirmLayout && old.extent.StartByteOffset != j.extent.StartByteOffset {
		return false, fmt.Errorf("CoW offset changed from %d to %d. After verifying the same journal, use cow-rebind --drive <system-drive> --previous-serial %#x --confirm-layout-change", old.extent.StartByteOffset, j.extent.StartByteOffset, old.serial)
	}
	if (!confirmLayout && old.bytes > j.bytes) || (expectedSerial == 0 && old.serial != j.serial) {
		return false, cowIdentityConflict(old.bytes, old.serial, j.bytes, j.serial)
	}
	return old.bytes != j.bytes || old.serial != j.serial || old.extent != j.extent, nil
}

func (j cleanCow) matches(p bootParameters, expectedSerial uint64) (bool, error) {
	old, err := readCowLayout(p)
	if err != nil {
		return false, err
	}
	return old.compare(j, expectedSerial, false)
}

// Save the last explicitly retired mapping as a single REG_BINARY value.
// Four little-endian uint64 values are for manual recovery only. The driver
// never consumes this value. Persist it before clearing either armed flag.
func (old recordedCow) save(p bootParameters) error {
	var buf [32]byte
	binary.LittleEndian.PutUint64(buf[0:], old.bytes)
	binary.LittleEndian.PutUint64(buf[8:], old.serial)
	binary.LittleEndian.PutUint64(buf[16:], old.extent.StartByteOffset)
	binary.LittleEndian.PutUint64(buf[24:], old.extent.LengthBytes)
	if err := p.putBinary("PreviousCowLayout", buf[:]); err != nil {
		return err
	}
	return p.flush()
}

func (j cleanCow) retire(p bootParameters, expectedSerial uint64) error {
	return j.retireMap(p, expectedSerial, false)
}

func (j cleanCow) retireMap(p bootParameters, expectedSerial uint64, confirmLayout bool) error {
	armed, err := p.number(bootCowArmed, 4)
	if err != nil {
		return err
	}
	if armed == 0 {
		if expectedSerial != 0 || confirmLayout {
			return fmt.Errorf("no armed CoW journal to rebind")
		}
		return p.flush()
	}
	if armed != 1 {
		return fmt.Errorf("invalid BootCowArmed value %#x", armed)
	}
	old, err := readCowLayout(p)
	if err != nil {
		return err
	}
	changed, err := old.compare(j, expectedSerial, confirmLayout)
	if err != nil {
		return err
	}
	if changed {
		if confirmLayout {
			if err := old.save(p); err != nil {
				return fmt.Errorf("save previous CoW layout: %w", err)
			}
		}
		// Drop hints first. Leave CoW recoverable on any earlier failure.
		if err := setBootFlag(p, bootHotPackArmed, 0); err != nil {
			return err
		}
	}
	return setBootFlag(p, bootCowArmed, 0)
}

// RetireVerifiedCowMap must be called after VALIDATE_ONLY succeeds,
// before releasing the system volume's protected journal handle.
func RetireVerifiedCowMap(volumeBytes, serial, offset, length uint64) error {
	j := cleanCow{volumeBytes, serial, ioctl.CowExtent{StartByteOffset: offset, LengthBytes: length}}
	return withBootParameters(func(p bootParameters) error { return j.retire(p, 0) })
}

// RebindCleanCowMap explicitly retires a map after cloning, shrinking
// or relocating a journal. Only the next normal service attach can arm
// a new map. This operation never formats, moves, replays or deletes a log.
func RebindCleanCowMap(c *ioctl.Client, drive string, previousSerial uint64, confirmLayout bool) error {
	if c == nil || previousSerial == 0 {
		return fmt.Errorf("an active driver and the previous NTFS serial are required")
	}
	return withCheckedSystemCow(c, drive, confirmLayout, func(j cleanCow) error {
		return withBootParameters(func(p bootParameters) error {
			return j.retireMap(p, previousSerial, confirmLayout)
		})
	})
}

func withCleanSystemCow(c *ioctl.Client, drive string, fn func(cleanCow) error) error {
	return withCheckedSystemCow(c, drive, false, fn)
}

func checkCowValidationDriver(status ioctl.GlobalStatus, confirmLayout bool) error {
	const safeBootMaps = 1
	const layoutGuard = 1 << 4 // IC_GLOBAL_COW_LAYOUT_GUARD
	if status.ABIVersion != ioctl.ABIVersion || status.GlobalFlags&safeBootMaps == 0 {
		return fmt.Errorf("the active driver does not support clean-only journal validation")
	}
	if confirmLayout && status.GlobalFlags&layoutGuard == 0 {
		return fmt.Errorf("upgrade the driver and reboot before confirming a changed CoW layout")
	}
	return nil
}

func withCheckedSystemCow(c *ioctl.Client, drive string, confirmLayout bool, fn func(cleanCow) error) (result error) {
	dl := NormalizeDriveRoot(drive)
	if len(dl) != 2 || dl[0] < 'A' || dl[0] > 'Z' || dl[1] != ':' ||
		!strings.EqualFold(dl, filepath.VolumeName(os.Getenv("SystemRoot"))) {
		return fmt.Errorf("select the running Windows system drive")
	}
	status, err := c.GetGlobalStatus()
	if err != nil {
		return err
	}
	if err := checkCowValidationDriver(status, confirmLayout); err != nil {
		return err
	}
	d, err := ioctl.QueryDriveDiskInfo(dl)
	if err != nil {
		return err
	}
	volumes, err := c.ListVolumes()
	if err != nil {
		return err
	}
	v, err := systemCowVolume(d, volumes)
	if err != nil {
		return err
	}
	// Match tuner.DataDirForDrive for installations outside C: as well.
	root := filepath.Join(dl+string(os.PathSeparator), ".Anertia")
	if dl == "C:" {
		root = filepath.Join(dl+string(os.PathSeparator), "ProgramData", "Anertia")
	}
	path := filepath.Join(root, "anertia_cow.bin")
	f, err := ioctl.OpenAndLockFileClusters(dl, path)
	if err != nil {
		return fmt.Errorf("lock existing CoW journal: %w", err)
	}
	defer func() { result = errors.Join(result, f.Close()) }()
	if f.Handle == 0 || f.Handle == ^uintptr(0) || !f.Metrics.ClusterProtected ||
		f.Drive != dl || f.DiskNumber != d.DiskNumber || f.PartitionNumber != d.PartitionNumber ||
		f.NtfsSerialNumber != d.NtfsSerialNumber || f.Metrics.VolumeBytes != d.VolumeBytes ||
		f.Metrics.BytesPerCluster != d.BytesPerCluster {
		return fmt.Errorf("journal volume changed or cluster protection unavailable")
	}
	if err := ioctl.ValidateBootExtents(f.Metrics.Extents, d.VolumeBytes, 1); err != nil {
		return err
	}
	e := f.Metrics.Extents[0]
	if e.LengthBytes != f.Metrics.FileBytes {
		return fmt.Errorf("journal map does not cover the entire file")
	}
	const validateOnly = 2
	req := ioctl.CowAttachRequest{VolumeID: v.VolumeID, ExtentCount: 1, Flags: validateOnly, BackingFileHandle: uint64(f.Handle)}
	req.Extents[0] = e
	if err := c.AttachCowLog(req); err != nil {
		return fmt.Errorf("cannot confirm CoW journal is clean. Preserve it for boot recovery: %w", err)
	}
	return fn(cleanCow{d.VolumeBytes, d.NtfsSerialNumber, e})
}

func systemCowVolume(d ioctl.VolumeDiskInfo, volumes []ioctl.VolumeInfo) (ioctl.VolumeInfo, error) {
	const required = ioctl.VolFlagCachingActive | ioctl.VolFlagSystemBoot
	const busy = ioctl.VolFlagCowLogAttached | ioctl.VolFlagCowPinned
	var match *ioctl.VolumeInfo
	for i := range volumes {
		v := &volumes[i]
		if v.DiskNumber != d.DiskNumber || v.PartitionNumber != d.PartitionNumber {
			continue
		}
		if match != nil || v.VolumeBytes != d.VolumeBytes || d.NtfsSerialNumber == 0 || d.BytesPerCluster == 0 ||
			v.Flags&required != required || v.Flags&busy != 0 {
			return ioctl.VolumeInfo{}, fmt.Errorf("need a single active NTFS system volume with CoW detached")
		}
		match = v
	}
	if match == nil {
		return ioctl.VolumeInfo{}, fmt.Errorf("could not match the running system volume")
	}
	return *match, nil
}

// Only the protected control sets reach this check. A live removal may proceed if
// every armed entry identifies the same journal the driver just proved
// clean under a protected handle. WinPE lacks that proof and must stop.
func uninstallCowCheck(records []bootParameters, volumes []ioctl.VolumeInfo, verify func(func(cleanCow) error) error) error {
	needProof := false
	for _, v := range volumes {
		if v.Flags&(ioctl.VolFlagCowLogAttached|ioctl.VolFlagCowPinned) != 0 {
			return fmt.Errorf("volume %d still owns a CoW journal. Complete a clean detach before uninstalling", v.VolumeID)
		}
		if v.Flags&ioctl.VolFlagEarlyCowUnavailable != 0 {
			if v.Flags&ioctl.VolFlagSystemBoot == 0 || needProof {
				return fmt.Errorf("unresolved CoW recovery on volume %d", v.VolumeID)
			}
			needProof = true
		}
	}
	var armed []bootParameters
	for _, p := range records {
		flag, err := p.number(bootCowArmed, 4)
		if err != nil {
			return err
		}
		if flag != 0 {
			armed = append(armed, p)
		}
	}
	if !needProof && len(armed) == 0 {
		return nil
	}
	if verify == nil {
		return fmt.Errorf("CoW boot recovery is armed. Recover the volume and journal first. For emergency driver removal only, --force leaves uncommitted data at risk")
	}
	return verify(func(j cleanCow) error {
		for _, p := range armed {
			if _, err := j.matches(p, 0); err != nil {
				return err
			}
		}
		return nil
	})
}
