//go:build windows

package ioctl

import (
	"fmt"
	"syscall"
	"unsafe"
)

// SystemAdminOnlySDDL protects Anertia state directories and Phase-0 CoW/HotPack backing files
// with an explicit Protected DACL granting Full Access ONLY to SYSTEM (SY) and Builtin Administrators (BA),
// blocking inheritance from C:\ProgramData so unprivileged local users cannot tamper with container files.
const SystemAdminOnlySDDL = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"

const (
	sddlRevision1                   = uint32(1)
	seFileObject                    = uint32(1)
	daclSecurityInformation         = uint32(0x00000004)
	protectedDaclSecurityInformation = uint32(0x80000000)
)

var (
	procConvertStringSDToSDW      = advapi32DLL.NewProc("ConvertStringSecurityDescriptorToSecurityDescriptorW")
	procGetSecurityDescriptorDacl = advapi32DLL.NewProc("GetSecurityDescriptorDacl")
	procSetNamedSecurityInfoW     = advapi32DLL.NewProc("SetNamedSecurityInfoW")
	procLocalFree                 = kernel32DLL.NewProc("LocalFree")
)

// LockdownPathSystemAdminOnly applies a protected SYSTEM+Administrators-only Windows DACL
// (`D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)`) to a directory or file path using pure-Go Win32 calls.
func LockdownPathSystemAdminOnly(targetPath string) error {
	if targetPath == "" {
		return nil
	}
	sddlPtr, err := syscall.UTF16PtrFromString(SystemAdminOnlySDDL)
	if err != nil {
		return err
	}
	pathPtr, err := syscall.UTF16PtrFromString(targetPath)
	if err != nil {
		return err
	}

	var pSD uintptr
	r1, _, e1 := procConvertStringSDToSDW.Call(
		uintptr(unsafe.Pointer(sddlPtr)),
		uintptr(sddlRevision1),
		uintptr(unsafe.Pointer(&pSD)),
		0,
	)
	if r1 == 0 || pSD == 0 {
		return fmt.Errorf("ConvertStringSecurityDescriptorToSecurityDescriptorW failed: %w", e1)
	}
	defer procLocalFree.Call(pSD)

	var daclPresent int32
	var pDacl uintptr
	var daclDefaulted int32
	r2, _, e2 := procGetSecurityDescriptorDacl.Call(
		pSD,
		uintptr(unsafe.Pointer(&daclPresent)),
		uintptr(unsafe.Pointer(&pDacl)),
		uintptr(unsafe.Pointer(&daclDefaulted)),
	)
	if r2 == 0 || daclPresent == 0 || pDacl == 0 {
		return fmt.Errorf("GetSecurityDescriptorDacl failed: %w", e2)
	}

	secInfo := daclSecurityInformation | protectedDaclSecurityInformation
	r3, _, _ := procSetNamedSecurityInfoW.Call(
		uintptr(unsafe.Pointer(pathPtr)),
		uintptr(seFileObject),
		uintptr(secInfo),
		0, // pOwner
		0, // pGroup
		pDacl,
		0, // pSacl
	)
	if r3 != 0 {
		return fmt.Errorf("SetNamedSecurityInfoW(%s) failed: %w", targetPath, syscall.Errno(r3))
	}
	return nil
}
