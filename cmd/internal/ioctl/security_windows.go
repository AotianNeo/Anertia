//go:build windows

package ioctl

import (
	"fmt"
	"path/filepath"
	"syscall"
	"unsafe"
)

const (
	seFileObject      = 1
	ownerInfo         = 1
	daclInfo          = 4
	protectedDaclInfo = 0x80000000
	fileTraverse      = 0x00000020
	readControl       = 0x00020000
	writeDAC          = 0x00040000
	writeOwner        = 0x00080000
	openStateFlags    = syscall.FILE_FLAG_OPEN_REPARSE_POINT | syscall.FILE_FLAG_BACKUP_SEMANTICS
	shareState        = syscall.FILE_SHARE_READ | syscall.FILE_SHARE_WRITE
)

var (
	procConvertStringSDToSDW         = advapi32DLL.NewProc("ConvertStringSecurityDescriptorToSecurityDescriptorW")
	procGetSecurityDescriptorDacl    = advapi32DLL.NewProc("GetSecurityDescriptorDacl")
	procGetSecurityDescriptorOwner   = advapi32DLL.NewProc("GetSecurityDescriptorOwner")
	procGetSecurityDescriptorControl = advapi32DLL.NewProc("GetSecurityDescriptorControl")
	procGetAce                       = advapi32DLL.NewProc("GetAce")
	procGetAclInformation            = advapi32DLL.NewProc("GetAclInformation")
	procGetSecurityInfo              = advapi32DLL.NewProc("GetSecurityInfo")
	procSetSecurityInfo              = advapi32DLL.NewProc("SetSecurityInfo")
	procSetKernelObjectSecurity      = advapi32DLL.NewProc("SetKernelObjectSecurity")
	procLocalFree                    = kernel32DLL.NewProc("LocalFree")
)

type privateDescriptor struct {
	caller          string
	sd, owner, dacl uintptr
}

// Use an assignable owner from this token, including when started from WinPE.
// A non-elevated token cannot authorize a legacy user-owned object.
func newPrivateDescriptor() (*privateDescriptor, error) {
	token, err := syscall.OpenCurrentProcessToken()
	if err != nil {
		return nil, err
	}
	defer token.Close()
	user, err := token.GetTokenUser()
	if err != nil {
		return nil, err
	}
	caller, err := user.User.Sid.String()
	if err != nil {
		return nil, err
	}
	owner := "O:SY"
	if caller != systemSID {
		var elevated, size uint32
		if err := syscall.GetTokenInformation(token, syscall.TokenElevation, (*byte)(unsafe.Pointer(&elevated)), 4, &size); err != nil {
			return nil, err
		}
		if elevated == 0 {
			return nil, fmt.Errorf("Anertia state requires elevation")
		}
		owner = "O:BA"
	}
	sddl, err := syscall.UTF16PtrFromString(owner + SystemAdminOnlySDDL)
	if err != nil {
		return nil, err
	}
	d := &privateDescriptor{caller: caller}
	ok, _, err := procConvertStringSDToSDW.Call(uintptr(unsafe.Pointer(sddl)), 1, uintptr(unsafe.Pointer(&d.sd)), 0)
	if ok == 0 || d.sd == 0 {
		return nil, fmt.Errorf("create state security descriptor: %w", err)
	}
	var present, defaulted int32
	ok, _, err = procGetSecurityDescriptorDacl.Call(d.sd, uintptr(unsafe.Pointer(&present)), uintptr(unsafe.Pointer(&d.dacl)), uintptr(unsafe.Pointer(&defaulted)))
	if ok == 0 || present == 0 || d.dacl == 0 {
		d.close()
		return nil, fmt.Errorf("get state DACL: %w", err)
	}
	ok, _, err = procGetSecurityDescriptorOwner.Call(d.sd, uintptr(unsafe.Pointer(&d.owner)), uintptr(unsafe.Pointer(&defaulted)))
	if ok == 0 || d.owner == 0 {
		d.close()
		return nil, fmt.Errorf("get state owner: %w", err)
	}
	return d, nil
}

func (d *privateDescriptor) close() { procLocalFree.Call(d.sd) }

// Check the effective ACEs rather than just trusting SE_DACL_PROTECTED.
// GetAce returns pointers into the descriptor allocated by GetSecurityInfo.
func privateDACL(acl uintptr, directory bool) bool {
	if acl == 0 {
		return false
	}
	const aclSizeInformation = 2
	var size struct{ Count, Used, Free uint32 }
	ok, _, _ := procGetAclInformation.Call(acl, uintptr(unsafe.Pointer(&size)), unsafe.Sizeof(size), aclSizeInformation)
	if ok == 0 || size.Count != 2 {
		return false
	}
	var sy, ba bool
	for i := uintptr(0); i < 2; i++ {
		var ace *struct {
			Type, Flags uint8
			Size        uint16
			Mask        uint32
			SID         syscall.SID
		}
		ok, _, _ := procGetAce.Call(acl, i, uintptr(unsafe.Pointer(&ace)))
		const inheritBoth = 3
		const fileAllAccess = 0x001f01ff
		if ok == 0 || ace == nil || ace.Type != 0 || ace.Size < 20 || ace.Mask != fileAllAccess ||
			(ace.Flags != inheritBoth && (directory || ace.Flags != 0)) {
			return false
		}
		sid, err := ace.SID.String()
		if err != nil {
			return false
		}
		sy = sy || sid == systemSID
		ba = ba || sid == adminsSID
	}
	return sy && ba
}

func readStateSecurity(h syscall.Handle, directory bool) (string, bool, error) {
	var owner *syscall.SID
	var sd, acl uintptr
	rc, _, _ := procGetSecurityInfo.Call(uintptr(h), seFileObject, ownerInfo|daclInfo,
		uintptr(unsafe.Pointer(&owner)), 0, uintptr(unsafe.Pointer(&acl)), 0, uintptr(unsafe.Pointer(&sd)))
	if rc != 0 {
		return "", false, syscall.Errno(rc)
	}
	defer procLocalFree.Call(sd)
	if owner == nil || sd == 0 {
		return "", false, fmt.Errorf("state object has no owner")
	}
	var control uint16
	var rev uint32
	ok, _, err := procGetSecurityDescriptorControl.Call(sd, uintptr(unsafe.Pointer(&control)), uintptr(unsafe.Pointer(&rev)))
	if ok == 0 {
		return "", false, err
	}
	sid, err := owner.String()
	const protectedAndPresent = 0x1000 | 4
	return sid, control&protectedAndPresent == protectedAndPresent && privateDACL(acl, directory), err
}

func checkStateHandle(h syscall.Handle, kind stateKind) error {
	var fi syscall.ByHandleFileInformation
	if err := syscall.GetFileInformationByHandle(h, &fi); err != nil {
		return err
	}
	return checkStateObject(kind, fi.FileAttributes&syscall.FILE_ATTRIBUTE_DIRECTORY != 0,
		fi.FileAttributes&syscall.FILE_ATTRIBUTE_REPARSE_POINT != 0, fi.NumberOfLinks)
}

// Set both owner and protected DACL on the very handle already checked, never
// by resolving the path a second time. Fail closed on filesystems without ACLs.
func (d *privateDescriptor) apply(h syscall.Handle, directory bool) error {
	before, ready, err := readStateSecurity(h, directory)
	if err != nil {
		return err
	}
	if ready && trustedStateOwner(before) {
		return nil
	}
	if !mayProtectState(before, d.caller) {
		return fmt.Errorf("untrusted state owner %s. Preserve the original for administrator review", before)
	}
	if directory {
		// Use SetKernelObjectSecurity on directories so the protected DACL
		// applies only to the directory object itself without propagating OICI
		// ACEs onto unchecked pre-existing children or hard-linked targets.
		// d.sd already carries SE_DACL_PROTECTED from the D:P(...) SDDL.
		ok, _, callErr := procSetKernelObjectSecurity.Call(uintptr(h), ownerInfo|daclInfo, d.sd)
		if ok == 0 {
			return fmt.Errorf("set state directory owner and DACL: %w", callErr)
		}
	} else {
		rc, _, _ := procSetSecurityInfo.Call(uintptr(h), seFileObject, ownerInfo|daclInfo|protectedDaclInfo, d.owner, 0, d.dacl, 0)
		if rc != 0 {
			return fmt.Errorf("set state owner and DACL: %w", syscall.Errno(rc))
		}
	}
	owner, protected, err := readStateSecurity(h, directory)
	if err != nil {
		return err
	}
	if !trustedStateOwner(owner) || !protected {
		return fmt.Errorf("could not verify protected state owner and DACL")
	}
	return nil
}

// Pin ancestors without delete sharing until the final handle is checked.
// OPEN_REPARSE_POINT applies only to the last component of each CreateFile.
func openPrivateState(path string, kind stateKind, createDir, data bool) (syscall.Handle, error) {
	path = filepath.FromSlash(path)
	parts, err := stateComponents(path)
	if err != nil {
		return syscall.InvalidHandle, err
	}
	d, err := newPrivateDescriptor()
	if err != nil {
		return syscall.InvalidHandle, err
	}
	defer d.close()
	curr := path[:2]
	for i, part := range parts {
		curr += "\\" + part
		name, err := syscall.UTF16PtrFromString(curr)
		if err != nil {
			return syscall.InvalidHandle, err
		}
		final := i == len(parts)-1
		if final && createDir {
			sa := syscall.SecurityAttributes{Length: uint32(unsafe.Sizeof(syscall.SecurityAttributes{})), SecurityDescriptor: d.sd}
			if err := syscall.CreateDirectory(name, &sa); err != nil && err != syscall.ERROR_ALREADY_EXISTS {
				return syscall.InvalidHandle, fmt.Errorf("create protected state directory %s: %w", curr, err)
			}
		}
		// Request FILE_TRAVERSE on directory opens so NTFS enforces shareState
		// (omitting FILE_SHARE_DELETE) rather than ignoring dwShareMode on a
		// metadata-only open.
		want, access, share := stateDirectory, uint32(fileReadAttributes|fileTraverse), uint32(shareState)
		if final {
			want = kind
			if want != stateDirectory {
				access = fileReadAttributes
			}
		}
		// Keep the protected parent pinned through the exclusive file open.
		protect := final || (data && i == len(parts)-2)
		if protect {
			access |= readControl | writeOwner | writeDAC
			if final && data {
				access |= syscall.GENERIC_READ | syscall.GENERIC_WRITE
				share = 0
			}
		}
		h, err := syscall.CreateFile(name, access, share, nil, syscall.OPEN_EXISTING, openStateFlags, 0)
		if err != nil {
			return syscall.InvalidHandle, fmt.Errorf("open private state %s: %w", curr, err)
		}
		if err = checkStateHandle(h, want); err == nil && protect {
			err = d.apply(h, want == stateDirectory)
		}
		if err != nil {
			_ = syscall.CloseHandle(h)
			return syscall.InvalidHandle, fmt.Errorf("verify private state %s: %w", curr, err)
		}
		if final {
			return h, nil
		}
		defer syscall.CloseHandle(h)
	}
	return syscall.InvalidHandle, fmt.Errorf("missing state path")
}

func protectState(path string, kind stateKind, createDir bool) error {
	h, err := openPrivateState(path, kind, createDir, false)
	if err != nil {
		return err
	}
	return syscall.CloseHandle(h)
}

func EnsurePrivateStateDir(dir string) error        { return protectState(dir, stateDirectory, true) }
func LockdownStateFile(path string) error           { return protectState(path, stateFile, false) }
func LockdownPathSystemAdminOnly(path string) error { return protectState(path, stateEither, false) }

func openPrivateBackingFile(path string) (syscall.Handle, error) {
	return openPrivateState(path, stateFile, false, true)
}
