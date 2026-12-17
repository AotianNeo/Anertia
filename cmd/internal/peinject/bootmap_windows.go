//go:build windows

package peinject

import (
	"encoding/binary"
	"fmt"
	"runtime"
	"syscall"
	"unsafe"
)

type bootKey syscall.Handle

func (k bootKey) number(name string, width int) (uint64, error) {
	raw, typ, err := regQueryBytes(syscall.Handle(k), name)
	if err == errFileNotFound {
		return 0, nil
	}
	if err != nil {
		return 0, fmt.Errorf("read %s: %w", name, err)
	}
	if len(raw) == width {
		if width == 4 && typ == regDword {
			return uint64(binary.LittleEndian.Uint32(raw)), nil
		}
		if width == 8 && typ == regQword {
			return binary.LittleEndian.Uint64(raw), nil
		}
	}
	return 0, fmt.Errorf("invalid registry type or length for %s", name)
}

func (k bootKey) putFlag(name string, value uint32) error {
	return regSetDword(syscall.Handle(k), name, value)
}
func (k bootKey) putQword(name string, value uint64) error {
	return regSetQword(syscall.Handle(k), name, value)
}
func (k bootKey) putBinary(name string, value []byte) error {
	return regSetBytes(syscall.Handle(k), name, regBinary, value)
}
func (k bootKey) flush() error { return regFlushKey(syscall.Handle(k)) }

// The service and CLI can run in separate sessions. A Windows mutex is
// owned by a thread, so keep the goroutine on that thread until release.
func lockBootPublication() (func(), error) {
	name, err := syscall.UTF16PtrFromString(`Global\AnertiaBootMapPublish`)
	if err != nil {
		return nil, err
	}
	handle, _, callErr := kernel32.NewProc("CreateMutexW").Call(0, 0, uintptr(unsafe.Pointer(name)))
	if handle == 0 {
		return nil, fmt.Errorf("create boot map mutex: %w", callErr)
	}
	runtime.LockOSThread()
	rc, err := syscall.WaitForSingleObject(syscall.Handle(handle), 15000)
	if err != nil || (rc != syscall.WAIT_OBJECT_0 && rc != syscall.WAIT_ABANDONED) {
		runtime.UnlockOSThread()
		syscall.CloseHandle(syscall.Handle(handle))
		if err != nil {
			return nil, err
		}
		return nil, fmt.Errorf("boot map mutex wait returned %#x", rc)
	}
	return func() {
		kernel32.NewProc("ReleaseMutex").Call(handle)
		runtime.UnlockOSThread()
		syscall.CloseHandle(syscall.Handle(handle))
	}, nil
}

func withBootParameters(fn func(bootParameters) error) error {
	release, err := lockBootPublication()
	if err != nil {
		return err
	}
	defer release()
	h, err := regOpenKey(hkeyLocalMachine, liveDriverParamsKey, keyRead|keyWrite)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	return fn(bootKey(h))
}
