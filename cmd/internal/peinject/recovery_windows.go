//go:build windows

package peinject

import (
	"bytes"
	"crypto/rand"
	"errors"
	"fmt"
	"os"
	"syscall"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// A missing DOS control link by itself is not proof that the boot filter
// has stopped. Never substitute forced removal for a live flush failure.
func requireFilterStopped() error {
	scm, _, err := procOpenSCManagerW.Call(0, 0, uintptr(scManagerConnect))
	if scm == 0 {
		return fmt.Errorf("check driver service state: %w", err)
	}
	defer procCloseServiceHandle.Call(scm)
	name, err := syscall.UTF16PtrFromString(DriverService)
	if err != nil {
		return err
	}
	svc, _, err := procOpenServiceW.Call(scm, uintptr(unsafe.Pointer(name)), uintptr(serviceQueryStatus))
	if svc == 0 {
		if err == errServiceDoesNotExist {
			return nil
		}
		return fmt.Errorf("open driver service: %w", err)
	}
	defer procCloseServiceHandle.Call(svc)
	var status scmServiceStatus
	if ok, _, err := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&status))); ok == 0 {
		return fmt.Errorf("query driver service: %w", err)
	}
	if status.CurrentState != svcStateStopped {
		return fmt.Errorf("Anertia driver state %d with no control device. Use WinPE to recover offline", status.CurrentState)
	}
	return nil
}

// Preserve each Parameters tree outside Services, where it cannot be
// interpreted as a live boot map. Flush and check the raw journal identity
// before allowing any service key to be removed. Retain older archives.
func archiveRemovalRecords(root syscall.Handle, hive string, records []removalRecord, rep *InjectReport) error {
	var id [16]byte
	if _, err := rand.Read(id[:]); err != nil {
		return err
	}
	base := fmt.Sprintf(`AnertiaRecovery\%x`, id)
	copyTree := advapi32.NewProc("RegCopyTreeW")
	if err := copyTree.Find(); err != nil {
		return err
	}
	for _, record := range records {
		key, ok := record.params.(bootKey)
		if !ok {
			return fmt.Errorf("invalid recovery key in %s", record.set)
		}
		src := syscall.Handle(key)
		dst, err := regCreateKey(root, hive+`\`+base+`\`+record.set)
		if err != nil {
			return err
		}
		defer regCloseKey(dst)
		if rc, _, _ := copyTree.Call(uintptr(src), 0, uintptr(dst)); rc != 0 {
			return fmt.Errorf("copy %s: %w", record.set, syscall.Errno(rc))
		}
		for _, name := range []string{bootCowArmed, "BootVolumeBytes", "BootNtfsSerial", "BootCowOffset", "BootCowLength"} {
			a, at, ae := regQueryBytes(src, name)
			b, bt, be := regQueryBytes(dst, name)
			if isRegNotFound(ae) && isRegNotFound(be) {
				continue
			}
			if ae != nil || be != nil || at != bt || !bytes.Equal(a, b) {
				return fmt.Errorf("cannot verify archived %s in %s", name, record.set)
			}
		}
		if err := regFlushKey(dst); err != nil {
			return err
		}
	}
	rep.Warnings = append(rep.Warnings, `Preserved recovery settings in the target SYSTEM hive under `+base+`. Do not re-arm old offsets automatically.`)
	return nil
}

// Live callers hold the publication mutex until services have been removed.
// A missing Parameters key is different from a failed registry read.
func guardCowRemoval(hive string, sets []string, liveDrive string, force bool, rep *InjectReport) error {
	next, _, current, _, _, _ := readSelectControlSetNumbers(hive)
	active := protectedControlSets(sets, liveDrive != "", current, next)
	var records []removalRecord
	for _, cs := range sets {
		path := hive + `\` + cs + `\Services\` + DriverService + `\Parameters`
		h, err := regOpenKeyForRead(hkeyLocalMachine, path)
		if isRegNotFound(err) {
			continue
		}
		if err != nil {
			return fmt.Errorf("check recovery settings in %s: %w", path, err)
		}
		defer regCloseKey(h)
		records = append(records, removalRecord{cs, active[cs], bootKey(h)})
	}
	archive := func(s []removalRecord) error { return archiveRemovalRecords(hkeyLocalMachine, hive, s, rep) }
	if liveDrive == "" {
		return checkRemoval(records, force, nil, nil, nil, archive)
	}
	c, err := ioctl.Open()
	if err != nil {
		if errors.Is(err, os.ErrNotExist) || errors.Is(err, syscall.ERROR_FILE_NOT_FOUND) || errors.Is(err, syscall.ERROR_PATH_NOT_FOUND) {
			if err := requireFilterStopped(); err != nil {
				return err
			}
			return checkRemoval(records, force, nil, nil, nil, archive)
		}
		return fmt.Errorf("cannot check live CoW state: %w", err)
	}
	defer c.Close()
	volumes, err := c.ListVolumes()
	if err != nil {
		return fmt.Errorf("cannot verify active journals: %w", err)
	}
	return checkRemoval(records, force, volumes, func(fn func(cleanCow) error) error {
		return withCleanSystemCow(c, liveDrive, fn)
	}, func() error {
		return c.FlushVolume(ioctl.AllVolumesID, true)
	}, archive)
}
