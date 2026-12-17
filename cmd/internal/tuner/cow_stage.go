package tuner

import (
	"bytes"
	"crypto/rand"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

// Only a new file made by CreateTemp gets this one-shot staging marker.
// The kernel consumes it before either the real path or boot map changes.
// A random generation separates this journal from earlier generations.
func markCowStage(f *os.File, size int64) error {
	var page [4096]byte
	copy(page[:], "ANESTG01")
	if _, err := rand.Read(page[8:16]); err != nil {
		return err
	}
	page[8] |= 1
	page[15] &= 0x7f
	binary.LittleEndian.PutUint64(page[16:], uint64(size))
	if _, err := f.WriteAt(page[:], 0); err != nil {
		return err
	}
	return f.Sync()
}

// Only an unarmed, byte-for-byte blank remnant may bypass clean-journal
// validation with explicit --format. Two empty superblocks alone cannot
// establish that the remaining file contains no recoverable records.
func confirmBlankCow(path string, unarmed func() error) (err error) {
	if err = unarmed(); err != nil {
		return err
	}
	f, err := openCowForBlankCheck(path)
	if err != nil {
		return err
	}
	defer func() { err = errors.Join(err, f.Close()) }()
	info, err := f.Stat()
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() || info.Size()%4096 != 0 {
		return fmt.Errorf("cannot prove an irregular or unaligned journal is blank")
	}
	// FILE_FLAG_NO_BUFFERING requires sector-aligned buffers on Windows.
	raw := make([]byte, (1<<20)+4095)
	start := -uintptr(unsafe.Pointer(&raw[0])) & 4095
	buf := raw[start : start+(1<<20)]
	zero := make([]byte, len(buf))
	for left := info.Size(); left > 0; {
		n := min(int64(len(buf)), left)
		if _, err := io.ReadFull(f, buf[:n]); err != nil {
			return err
		}
		if !bytes.Equal(buf[:n], zero[:n]) {
			return fmt.Errorf("journal contains data. Preserve it for recovery")
		}
		left -= n
	}
	return nil
}

// Retire the previous map only while the verified file is still locked.
func retireCleanCow(c *ioctl.Client, vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, locked *ioctl.LockedClusterFile) error {
	if err := validateLockedCow(c, vol, d, locked); err != nil {
		return err
	}
	e := locked.Metrics.Extents[0]
	return peinject.RetireVerifiedCowMap(vol.VolumeBytes, d.NtfsSerialNumber, e.StartByteOffset, e.LengthBytes)
}

func prepareLockedStage(c *ioctl.Client, vol ioctl.VolumeInfo, d ioctl.VolumeDiskInfo, name string, forceOuter bool) (metrics ioctl.OuterTrackMetrics, err error) {
	metrics, err = ioctl.EnsureContiguousOuterTrack(d.DriveLetter, name, 1, forceOuter)
	if err != nil {
		return metrics, err
	}
	f, err := ioctl.OpenAndLockFileClusters(d.DriveLetter, name)
	if err != nil {
		return metrics, err
	}
	defer func() { err = errors.Join(err, f.Close()) }()
	if err = verifyBacking(vol, d, f, filepath.Base(name), 1); err != nil {
		return metrics, err
	}
	const prepareOnly = uint32(1 << 2) // IC_COW_ATTACH_PREPARE_ONLY in ABI 2
	req := ioctl.CowAttachRequest{VolumeID: vol.VolumeID, ExtentCount: 1, Flags: prepareOnly, BackingFileHandle: uint64(f.Handle)}
	req.Extents[0] = f.Metrics.Extents[0]
	if err = c.AttachCowLog(req); err != nil {
		return metrics, fmt.Errorf("initialize staged journal: %w", err)
	}
	req.Flags = cowValidateOnly
	if err = c.AttachCowLog(req); err != nil {
		return metrics, fmt.Errorf("verify staged journal: %w", err)
	}
	return metrics, nil
}

var errMapUncertain = errors.New("boot mapping uncertain, keeping the staged journal in place")

type cowStageOps struct {
	prepare   func(string) (ioctl.OuterTrackMetrics, error)
	authorize func() error
	attach    func() (*ioctl.LockedClusterFile, error)
}

func sameRegularFile(path string, expected os.FileInfo) bool {
	st, err := os.Lstat(path)
	return err == nil && st.Mode().IsRegular() && os.SameFile(st, expected)
}

// Prepare in the target directory. The old, already clean file remains
// reachable at a rollback path until the new attachment succeeds.
// A new file cannot replace a racing file.
func publishCowStage(path string, old os.FileInfo, sizeMB uint32, ops cowStageOps) (out *ioctl.LockedClusterFile, err error) {
	dir := filepath.Dir(path)
	ioctl.EnableManageVolumePrivilege()
	f, err := os.CreateTemp(dir, ".cow-stage-*")
	if err != nil {
		return nil, err
	}
	name := f.Name()
	info, err := f.Stat()
	if err != nil {
		return nil, errors.Join(err, f.Close(), os.Remove(name))
	}
	defer func() {
		if sameRegularFile(name, info) {
			ioctl.ClearSystemHiddenAttrs(name)
			if remove := os.Remove(name); remove != nil && err != nil {
				err = errors.Join(err, remove)
			}
		}
	}()
	if err = ioctl.LockdownStateFile(f.Name()); err == nil {
		err = fillBackingFile(f, sizeMB)
	}
	if err == nil {
		err = markCowStage(f, int64(sizeMB)<<20)
	}
	if err = errors.Join(err, f.Close()); err != nil {
		return nil, err
	}
	metrics, err := ops.prepare(name)
	if err != nil {
		return nil, err
	}
	if !sameRegularFile(name, info) || (old != nil && !sameRegularFile(path, old)) {
		return nil, fmt.Errorf("journal file changed during staging")
	}
	if err := ops.authorize(); err != nil {
		return nil, err
	}
	backup := name + ".old"
	if old == nil {
		if err := installNew(name, path); err != nil {
			return nil, err
		}
	} else {
		if !sameRegularFile(path, old) {
			return nil, fmt.Errorf("journal changed before publication")
		}
		if _, err := os.Lstat(backup); !os.IsNotExist(err) {
			return nil, fmt.Errorf("cannot establish unused journal backup path %s", backup)
		}
		if err := replaceWithBackup(name, path, backup); err != nil {
			// ReplaceFileW can fail after moving the old name. Never
			// overwrite a racing creator or discard an uncertain backup.
			if sameRegularFile(backup, old) {
				if _, statErr := os.Lstat(path); os.IsNotExist(statErr) {
					if restore := installNew(backup, path); restore == nil {
						return nil, err
					}
				}
				return nil, fmt.Errorf("preserving original journal at %s: %w", backup, err)
			}
			return nil, fmt.Errorf("replace journal %s: %w", path, err)
		}
		if !sameRegularFile(backup, old) {
			return nil, fmt.Errorf("cannot confirm original journal identity at %s", backup)
		}
	}
	if !sameRegularFile(path, info) {
		return nil, fmt.Errorf("published journal changed identity, preserving files near %s", name)
	}
	out, err = ops.attach()
	if err == nil {
		out.Metrics.Relocated = metrics.Relocated
		out.Metrics.RelocateNote = metrics.RelocateNote
		if old != nil {
			if !sameRegularFile(backup, old) {
				out.Metrics.RelocateNote += fmt.Sprintf(" preserved unrecognized backup %s", backup)
				return out, nil
			}
			ioctl.ClearSystemHiddenAttrs(backup)
			if remove := os.Remove(backup); remove != nil {
				out.Metrics.RelocateNote += fmt.Sprintf(" retained clean backup %s (%v)", backup, remove)
			}
		}
		return out, nil
	}
	// A registry flush can fail after the armed bit has become visible.
	// Never unlink the target while boot replay may still point into it.
	if errors.Is(err, errMapUncertain) || !sameRegularFile(path, info) {
		return nil, fmt.Errorf("preserving published journal and any backup at %s: %w", backup, err)
	}
	if old == nil {
		ioctl.ClearSystemHiddenAttrs(path)
		return nil, errors.Join(err, os.Remove(path))
	}
	if !sameRegularFile(backup, old) {
		return nil, errors.Join(err, fmt.Errorf("rollback journal changed at %s", backup))
	}
	if restore := os.Rename(backup, path); restore != nil {
		return nil, errors.Join(err, fmt.Errorf("preserving original journal at %s: %w", backup, restore))
	}
	return nil, err
}

// AttachLockedCowForDrive serializes publication across service and CLI
// sessions. Never create a file at the live pathname until it is formatted,
// pinned, proven contiguous and validated by the volume worker.
func AttachLockedCowForDrive(c *ioctl.Client, drive string, sizeMB uint32, forceFormat, autoDetachOnClose bool) (*ioctl.LockedClusterFile, error) {
	return attachLockedCowForDrive(c, drive, sizeMB, forceFormat, autoDetachOnClose, false)
}

func attachLockedCowForDrive(c *ioctl.Client, drive string, sizeMB uint32, forceFormat, autoDetachOnClose, forceOuter bool) (*ioctl.LockedClusterFile, error) {
	if err := requireSafeBootMaps(c); err != nil {
		return nil, err
	}
	vol, d, err := MatchNTFSVolumeForDrive(c, drive)
	if err != nil {
		return nil, err
	}
	if vol.Flags&ioctl.VolFlagCachingActive == 0 || !isSystemBootVolume(vol, d.DriveLetter) ||
		vol.Flags&(ioctl.VolFlagPaused|ioctl.VolFlagCowLogAttached) != 0 {
		return nil, fmt.Errorf("CoW requires an active, unpaused boot volume without an attached journal")
	}
	dir := DataDirForDrive(d.DriveLetter)
	if err := ioctl.EnsurePrivateStateDir(dir); err != nil {
		return nil, err
	}
	release, err := beginCowPublication(dir)
	if err != nil {
		return nil, err
	}
	defer release()
	path := filepath.Join(dir, CowFileName)
	st, statErr := os.Lstat(path)
	if statErr != nil && !os.IsNotExist(statErr) {
		return nil, statErr
	}
	if st != nil {
		if !st.Mode().IsRegular() {
			return nil, fmt.Errorf("CoW journal is not a regular file")
		}
		if err := ioctl.LockdownStateFile(path); err != nil {
			return nil, err
		}
		// Pin the original identity now. Windows path-based FileInfo can
		// otherwise defer its first file-ID lookup until after replacement.
		if !sameRegularFile(path, st) {
			return nil, fmt.Errorf("cannot confirm original journal identity")
		}
	}
	if sizeMB == 0 && st == nil {
		sizeMB = AutoCowSizeMB(c, drive)
	}
	sizeMB = max(sizeMB, MinBackingSizeMB)
	attach := func() (*ioctl.LockedClusterFile, error) {
		locked, err := ioctl.OpenAndLockFileClusters(d.DriveLetter, path)
		if err != nil {
			return nil, err
		}
		err = retireCleanCow(c, vol, d, locked)
		if err != nil {
			return nil, errors.Join(err, locked.Close())
		}
		e := locked.Metrics.Extents[0]
		if err = peinject.ArmBootPhase0Cow(vol.VolumeBytes, d.NtfsSerialNumber, e.StartByteOffset, e.LengthBytes); err != nil {
			// An uncertain armed registry flush must not leave a dangling LBA.
			if check := peinject.RequireUnarmedCow(); check != nil {
				err = errors.Join(err, check, errMapUncertain)
			}
			return nil, errors.Join(err, locked.Close())
		}
		req := ioctl.CowAttachRequest{VolumeID: vol.VolumeID, ExtentCount: 1, BackingFileHandle: uint64(locked.Handle)}
		req.Extents[0] = e
		if autoDetachOnClose {
			req.Flags = ioctl.CowAttachAutoDetachOnClose
		}
		if err = c.AttachCowLog(req); err != nil {
			if disarm := peinject.DisarmBootPhase0CowForVolume(vol.VolumeBytes, d.NtfsSerialNumber); disarm != nil {
				err = errors.Join(err, disarm, errMapUncertain)
			}
			return nil, errors.Join(err, locked.Close())
		}
		return locked, nil
	}
	// Check the boot mapping before allocating any temporary clusters.
	// Recheck under a fresh pin immediately before the actual replacement.
	checkOld := func() error {
		f, err := ioctl.OpenAndLockFileClusters(d.DriveLetter, path)
		if err != nil {
			return err
		}
		err = retireCleanCow(c, vol, d, f)
		return errors.Join(err, f.Close())
	}
	skip, _, preflight := prepareCowResizeOrPreserve(path, sizeMB, forceFormat || forceOuter, checkOld)
	if preflight == nil && skip && !forceFormat && !forceOuter {
		return attach()
	}
	if vol.Flags&ioctl.VolFlagEarlyCowUnavailable != 0 {
		return nil, fmt.Errorf("early CoW recovery unavailable on %s. Only an existing clean journal can be attached without resizing or formatting", drive)
	}
	authorize := peinject.RequireUnarmedCow
	if st != nil {
		switch {
		case preflight == nil:
			authorize = checkOld
		case forceFormat:
			authorize = func() error { return confirmBlankCow(path, peinject.RequireUnarmedCow) }
			if err := authorize(); err != nil {
				return nil, errors.Join(preflight, err)
			}
		default:
			return nil, preflight
		}
		// --format is a staged replacement even at the same size. Do not
		// silently shrink a larger existing file when --size-mb is omitted.
		mb := uint64((st.Size()-1)/(1<<20) + 1)
		if mb > 0xffffffff {
			return nil, fmt.Errorf("existing journal exceeds supported size")
		}
		sizeMB = max(sizeMB, uint32(mb))
	} else if preflight != nil {
		return nil, preflight
	} else if err := authorize(); err != nil {
		return nil, err
	}
	return publishCowStage(path, st, sizeMB, cowStageOps{
		prepare: func(name string) (ioctl.OuterTrackMetrics, error) {
			return prepareLockedStage(c, vol, d, name, forceOuter)
		},
		authorize: authorize, attach: attach,
	})
}
