//go:build windows

package tuner

import (
	"fmt"
	"os"
	"path/filepath"
	"syscall"
	"unsafe"
)

// The open, non-shared handle is the lock. The file is deliberately
// persistent so a previous crash or power loss cannot block the next boot.
// Never delete or truncate the lock path, including on validation failure.
func beginCowPublication(dir string) (func(), error) {
	name, err := syscall.UTF16PtrFromString(filepath.Join(dir, ".cow-publication.lock"))
	if err != nil {
		return nil, err
	}
	h, err := syscall.CreateFile(name, syscall.GENERIC_READ|syscall.GENERIC_WRITE, 0, nil,
		syscall.OPEN_ALWAYS, syscall.FILE_FLAG_OPEN_REPARSE_POINT|syscall.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		return nil, fmt.Errorf("acquire CoW publication lock: %w", err)
	}
	var fi syscall.ByHandleFileInformation
	if err = syscall.GetFileInformationByHandle(h, &fi); err == nil {
		if fi.NumberOfLinks != 1 || fi.FileAttributes&(syscall.FILE_ATTRIBUTE_REPARSE_POINT|syscall.FILE_ATTRIBUTE_DIRECTORY) != 0 {
			err = fmt.Errorf("invalid CoW publication lock")
		}
	}
	if err != nil {
		_ = syscall.CloseHandle(h)
		return nil, err
	}
	return func() { _ = syscall.CloseHandle(h) }, nil
}

// Publish a fresh file only if the name is free. Do not leave a two-link
// intermediate state which would fail single-link checks after power loss.
func installNew(name, path string) error {
	src, err := syscall.UTF16PtrFromString(name)
	if err != nil {
		return err
	}
	dst, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return err
	}
	return syscall.MoveFile(src, dst)
}

// Keep the old journal under a separate name without creating an extra
// hard link to the live journal. The caller checks both identities.
func replaceWithBackup(name, path, backup string) error {
	dst, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return err
	}
	src, err := syscall.UTF16PtrFromString(name)
	if err != nil {
		return err
	}
	old, err := syscall.UTF16PtrFromString(backup)
	if err != nil {
		return err
	}
	ok, _, callErr := kernel32Sys.NewProc("ReplaceFileW").Call(
		uintptr(unsafe.Pointer(dst)), uintptr(unsafe.Pointer(src)), uintptr(unsafe.Pointer(old)), 0, 0, 0)
	if ok == 0 {
		return callErr
	}
	return nil
}

// Direct, exclusive reads prevent a stale file-cache copy of the initial
// zeroes from authorizing replacement after raw-volume journal writes.
func openCowForBlankCheck(path string) (*os.File, error) {
	p, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	const noBuffering = 0x20000000
	h, err := syscall.CreateFile(p, syscall.GENERIC_READ, 0, nil, syscall.OPEN_EXISTING, noBuffering|syscall.FILE_FLAG_OPEN_REPARSE_POINT, 0)
	if err != nil {
		return nil, err
	}
	var fi syscall.ByHandleFileInformation
	if err = syscall.GetFileInformationByHandle(h, &fi); err == nil {
		const incompatible = 0x200 | 0x800 | 0x4000 | syscall.FILE_ATTRIBUTE_REPARSE_POINT
		if fi.NumberOfLinks != 1 || fi.FileAttributes&incompatible != 0 {
			err = fmt.Errorf("cannot establish an unambiguous blank CoW file")
		}
	}
	if err != nil {
		_ = syscall.CloseHandle(h)
		return nil, err
	}
	return os.NewFile(uintptr(h), path), nil
}
