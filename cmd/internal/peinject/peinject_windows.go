//go:build windows

package peinject

import (
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

var (
	advapi32            = syscall.NewLazyDLL("advapi32.dll")
	procRegCreateKeyExW = advapi32.NewProc("RegCreateKeyExW")
	procRegOpenKeyExW   = advapi32.NewProc("RegOpenKeyExW")
	procRegQueryValueEx = advapi32.NewProc("RegQueryValueExW")
	procRegSetValueExW  = advapi32.NewProc("RegSetValueExW")
	procRegEnumKeyExW   = advapi32.NewProc("RegEnumKeyExW")
	procRegDeleteValueW = advapi32.NewProc("RegDeleteValueW")
	procRegDeleteTreeW  = advapi32.NewProc("RegDeleteTreeW")
	procRegFlushKey     = advapi32.NewProc("RegFlushKey")
	procRegCloseKey     = advapi32.NewProc("RegCloseKey")

	procOpenSCManagerW     = advapi32.NewProc("OpenSCManagerW")
	procOpenServiceW       = advapi32.NewProc("OpenServiceW")
	procCloseServiceHandle = advapi32.NewProc("CloseServiceHandle")
	procQueryServiceStatus = advapi32.NewProc("QueryServiceStatus")
	procControlService     = advapi32.NewProc("ControlService")
	procDeleteService      = advapi32.NewProc("DeleteService")

	procOpenProcessToken      = advapi32.NewProc("OpenProcessToken")
	procLookupPrivilegeValueW = advapi32.NewProc("LookupPrivilegeValueW")
	procAdjustTokenPrivileges = advapi32.NewProc("AdjustTokenPrivileges")

	kernel32        = syscall.NewLazyDLL("kernel32.dll")
	procMoveFileExW = kernel32.NewProc("MoveFileExW")
)

const (
	movefileDelayUntilReboot = 0x00000004

	scManagerConnect    = 0x0001
	serviceQueryStatus  = 0x0004
	serviceStopAccess   = 0x0020
	serviceDeleteAccess = 0x00010000

	svcStateStopped      = 0x00000001
	svcStateStartPending = 0x00000002
	svcStateStopPending  = 0x00000003
	svcStateRunning      = 0x00000004

	svcControlStop = 0x00000001

	tokenQuery            = 0x0008
	tokenAdjustPrivileges = 0x0020
	sePrivilegeEnabled    = 0x00000002

	errFileNotFound            = syscall.Errno(2)
	errPathNotFound            = syscall.Errno(3)
	errAccessDenied            = syscall.Errno(5)
	errNoMoreItems             = syscall.Errno(259)
	errKeyDeleted              = syscall.Errno(1018)
	errServiceDoesNotExist     = syscall.Errno(1060)
	errServiceCannotAcceptCtrl = syscall.Errno(1061)
	errServiceNotActive        = syscall.Errno(1062)
	errServiceMarkedForDelete  = syscall.Errno(1072)

	regOptionBackupRestore = 0x00000004
	regCreatedNewKey       = 1

	offlineSysMount = "AN_OFFLINE_SYS"
	offlineSwMount  = "AN_OFFLINE_SW"
)

type winLUID struct {
	LowPart  uint32
	HighPart int32
}

type winLUIDAndAttributes struct {
	Luid       winLUID
	Attributes uint32
}

type winTokenPrivileges struct {
	PrivilegeCount uint32
	Privileges     [1]winLUIDAndAttributes
}

type scmServiceStatus struct {
	ServiceType             uint32
	CurrentState            uint32
	ControlsAccepted        uint32
	Win32ExitCode           uint32
	ServiceSpecificExitCode uint32
	CheckPoint              uint32
	WaitHint                uint32
}

const (
	hkeyLocalMachine = syscall.Handle(0x80000002)
	keyRead          = 0x20019
	keyWrite         = 0x20006
	keyAllAccess     = 0xF003F

	regSZ       = 1
	regExpandSZ = 2
	regBinary   = 3
	regDword    = 4
	regMultiSZ  = 7
	regQword    = 11

	liveDriverParamsKey = `SYSTEM\CurrentControlSet\Services\` + DriverService + `\Parameters`
)

func enableProcessPrivilege(token syscall.Handle, privName string) error {
	namePtr, err := syscall.UTF16PtrFromString(privName)
	if err != nil {
		return err
	}
	var luid winLUID
	r, _, e1 := procLookupPrivilegeValueW.Call(0, uintptr(unsafe.Pointer(namePtr)), uintptr(unsafe.Pointer(&luid)))
	if r == 0 {
		return e1
	}
	tp := winTokenPrivileges{
		PrivilegeCount: 1,
		Privileges: [1]winLUIDAndAttributes{
			{
				Luid:       luid,
				Attributes: sePrivilegeEnabled,
			},
		},
	}
	r2, _, e2 := procAdjustTokenPrivileges.Call(
		uintptr(token),
		0,
		uintptr(unsafe.Pointer(&tp)),
		0,
		0,
		0,
	)
	if r2 == 0 {
		return e2
	}
	if errno, ok := e2.(syscall.Errno); ok && errno != 0 {
		return errno
	}
	return nil
}

// enableBackupRestorePrivileges enables SeBackupPrivilege and SeRestorePrivilege on the current
// process token (best-effort, matching reg.exe) so offline hive operations and protected system
// registry keys (e.g. Enum\STORAGE\Volume\*) can be read, modified, deleted, and flushed cleanly.
func enableBackupRestorePrivileges() {
	proc, err := syscall.GetCurrentProcess()
	if err != nil {
		return
	}
	var token syscall.Handle
	r, _, _ := procOpenProcessToken.Call(
		uintptr(proc),
		uintptr(tokenAdjustPrivileges|tokenQuery),
		uintptr(unsafe.Pointer(&token)),
	)
	if r == 0 || token == 0 {
		return
	}
	defer syscall.CloseHandle(token)
	_ = enableProcessPrivilege(token, "SeBackupPrivilege")
	_ = enableProcessPrivilege(token, "SeRestorePrivilege")
}

func isRegNotFound(err error) bool {
	return err == errFileNotFound || err == errPathNotFound
}

func regOpenKey(root syscall.Handle, subkey string, access uint32) (syscall.Handle, error) {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return 0, err
	}
	var h syscall.Handle
	r, _, _ := procRegOpenKeyExW.Call(uintptr(root), uintptr(unsafe.Pointer(p)), 0, uintptr(access), uintptr(unsafe.Pointer(&h)))
	if r != 0 {
		return 0, syscall.Errno(r)
	}
	return h, nil
}

// regOpenExistingBackupRestore opens an already-existing key using REG_OPTION_BACKUP_RESTORE
// when standard ACL-checked RegOpenKeyExW returns ERROR_ACCESS_DENIED (requires SeBackup/SeRestore).
func regOpenExistingBackupRestore(root syscall.Handle, subkey string) (syscall.Handle, error) {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return 0, err
	}
	var h syscall.Handle
	var disp uint32
	r, _, _ := procRegCreateKeyExW.Call(
		uintptr(root), uintptr(unsafe.Pointer(p)), 0, 0, uintptr(regOptionBackupRestore),
		uintptr(keyRead|keyWrite), 0, uintptr(unsafe.Pointer(&h)), uintptr(unsafe.Pointer(&disp)),
	)
	if r != 0 {
		return 0, syscall.Errno(r)
	}
	if disp == regCreatedNewKey {
		regCloseKey(h)
		_, _, _ = procRegDeleteTreeW.Call(uintptr(root), uintptr(unsafe.Pointer(p)))
		return 0, errFileNotFound
	}
	return h, nil
}

func regOpenKeyForRead(root syscall.Handle, subkey string) (syscall.Handle, error) {
	h, err := regOpenKey(root, subkey, keyRead)
	if err == errAccessDenied {
		return regOpenExistingBackupRestore(root, subkey)
	}
	return h, err
}

func regOpenKeyForWrite(root syscall.Handle, subkey string) (syscall.Handle, error) {
	h, err := regOpenKey(root, subkey, keyRead|keyWrite)
	if err == errAccessDenied {
		return regOpenExistingBackupRestore(root, subkey)
	}
	return h, err
}

func regKeyExists(root syscall.Handle, subkey string) bool {
	h, err := regOpenKey(root, subkey, keyRead)
	if err == nil {
		regCloseKey(h)
		return true
	}
	if isRegNotFound(err) {
		return false
	}
	return err == errAccessDenied
}

func verifyKeyAbsent(subkey string, allowKeyDeleted bool) (exists bool, err error) {
	h, oerr := regOpenKey(hkeyLocalMachine, subkey, keyRead)
	if oerr == nil {
		regCloseKey(h)
		return true, nil
	}
	if isRegNotFound(oerr) {
		return false, nil
	}
	if allowKeyDeleted && oerr == errKeyDeleted {
		return false, nil
	}
	if oerr == errAccessDenied {
		// Key exists (or ACL blocks read): fail closed as surviving key.
		return true, nil
	}
	return false, fmt.Errorf("verify key absent HKLM\\%s: %w", subkey, oerr)
}

func regCreateKey(root syscall.Handle, subkey string) (syscall.Handle, error) {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return 0, err
	}
	var h syscall.Handle
	var disp uint32
	r, _, _ := procRegCreateKeyExW.Call(
		uintptr(root), uintptr(unsafe.Pointer(p)), 0, 0, 0,
		uintptr(keyAllAccess), 0, uintptr(unsafe.Pointer(&h)), uintptr(unsafe.Pointer(&disp)),
	)
	if r != 0 {
		return 0, syscall.Errno(r)
	}
	return h, nil
}

func regCloseKey(h syscall.Handle) {
	if h != 0 {
		procRegCloseKey.Call(uintptr(h))
	}
}

func regDeleteTree(root syscall.Handle, subkey string) error {
	return regDeleteTreeEx(root, subkey, false)
}

func regDeleteTreeEx(root syscall.Handle, subkey string, allowKeyDeleted bool) error {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return err
	}
	r, _, _ := procRegDeleteTreeW.Call(uintptr(root), uintptr(unsafe.Pointer(p)))
	if r == 0 {
		return nil
	}
	firstErr := syscall.Errno(r)
	if isRegNotFound(firstErr) || (allowKeyDeleted && firstErr == errKeyDeleted) {
		return nil
	}
	if root == hkeyLocalMachine {
		out, cmdErr := runCmd("reg.exe", "delete", `HKLM\`+subkey, "/f")
		if cmdErr == nil {
			return nil
		}
		if exists, verr := verifyKeyAbsent(subkey, allowKeyDeleted); verr == nil && !exists {
			return nil
		}
		return fmt.Errorf("delete registry tree HKLM\\%s failed (RegDeleteTreeW: %w; reg.exe delete: %s (%v))", subkey, firstErr, out, cmdErr)
	}
	return fmt.Errorf("delete registry tree %s failed: %w", subkey, firstErr)
}

func regDeleteValue(h syscall.Handle, name string) error {
	np, err := syscall.UTF16PtrFromString(name)
	if err != nil {
		return err
	}
	r, _, _ := procRegDeleteValueW.Call(uintptr(h), uintptr(unsafe.Pointer(np)))
	if r == 0 {
		return nil
	}
	if isRegNotFound(syscall.Errno(r)) {
		return nil
	}
	return syscall.Errno(r)
}

func regEnumSubkeysChecked(root syscall.Handle, subkey string) ([]string, error) {
	h, err := regOpenKeyForRead(root, subkey)
	if err != nil {
		if isRegNotFound(err) {
			return nil, nil
		}
		return nil, err
	}
	defer regCloseKey(h)

	var out []string
	var nameBuf [260]uint16
	for idx := uint32(0); ; idx++ {
		nameLen := uint32(len(nameBuf))
		r, _, _ := procRegEnumKeyExW.Call(
			uintptr(h),
			uintptr(idx),
			uintptr(unsafe.Pointer(&nameBuf[0])),
			uintptr(unsafe.Pointer(&nameLen)),
			0, 0, 0, 0,
		)
		if r == uintptr(errNoMoreItems) {
			break
		}
		if r != 0 {
			return out, fmt.Errorf("RegEnumKeyExW(%s, idx=%d): %w", subkey, idx, syscall.Errno(r))
		}
		out = append(out, syscall.UTF16ToString(nameBuf[:nameLen]))
	}
	return out, nil
}

func regQueryDwordChecked(h syscall.Handle, name string) (uint32, bool) {
	raw, vtype, err := regQueryBytes(h, name)
	if err != nil || vtype != regDword || len(raw) < 4 {
		return 0, false
	}
	return uint32(raw[0]) | (uint32(raw[1]) << 8) | (uint32(raw[2]) << 16) | (uint32(raw[3]) << 24), true
}

func regQueryString(h syscall.Handle, name string) string {
	raw, vtype, err := regQueryBytes(h, name)
	if err != nil || (vtype != regSZ && vtype != regExpandSZ) || len(raw) < 2 {
		return ""
	}
	u16 := make([]uint16, len(raw)/2)
	for i := range u16 {
		u16[i] = uint16(raw[i*2]) | (uint16(raw[i*2+1]) << 8)
	}
	return strings.TrimRight(syscall.UTF16ToString(u16), "\x00")
}

// stripDeviceVolumeUpperFilters enumerates Enum\STORAGE\Volume\* subkeys and strips any residual
// device-level UpperFilters entry matching filterName to prevent 0x7B INACCESSIBLE_BOOT_DEVICE on uninstall.
func stripDeviceVolumeUpperFilters(csBase string, filterName string) (int, error) {
	enumBase := csBase + `\Enum\STORAGE\Volume`
	subkeys, err := regEnumSubkeysChecked(hkeyLocalMachine, enumBase)
	if err != nil {
		return 0, fmt.Errorf("enumerate HKLM\\%s: %w", enumBase, err)
	}
	cleanedCount := 0
	var errs []string
	for _, sub := range subkeys {
		devPath := enumBase + `\` + sub
		hRead, rerr := regOpenKeyForRead(hkeyLocalMachine, devPath)
		if rerr != nil {
			if !isRegNotFound(rerr) {
				errs = append(errs, fmt.Sprintf("open HKLM\\%s: %v", devPath, rerr))
			}
			continue
		}
		raw, vtype, qerr := regQueryBytes(hRead, "UpperFilters")
		regCloseKey(hRead)
		if qerr != nil {
			if !isRegNotFound(qerr) {
				errs = append(errs, fmt.Sprintf("query HKLM\\%s\\UpperFilters: %v", devPath, qerr))
			}
			continue
		}
		if vtype != regMultiSZ && vtype != regSZ && vtype != regExpandSZ {
			continue
		}
		existing := DecodeMultiSZ(raw)
		updated, changed, deleteVal := PlanDeviceUpperFiltersScrub(existing, filterName)
		if !changed {
			continue
		}

		var writeErr error
		hWrite, werr := regOpenKeyForWrite(hkeyLocalMachine, devPath)
		if werr != nil {
			writeErr = werr
		} else {
			if deleteVal {
				writeErr = regDeleteValue(hWrite, "UpperFilters")
			} else {
				writeErr = regSetBytes(hWrite, "UpperFilters", regMultiSZ, EncodeMultiSZ(updated))
			}
			_ = regFlushKey(hWrite)
			regCloseKey(hWrite)
		}

		if writeErr != nil {
			var cmdOut string
			var cmdErr error
			if deleteVal {
				cmdOut, cmdErr = runCmd("reg.exe", "delete", `HKLM\`+devPath, "/v", "UpperFilters", "/f")
			} else {
				cmdOut, cmdErr = runCmd("reg.exe", "add", `HKLM\`+devPath, "/v", "UpperFilters", "/t", "REG_MULTI_SZ", "/d", strings.Join(updated, `\0`), "/f")
			}
			if cmdErr != nil {
				errs = append(errs, fmt.Sprintf("scrub HKLM\\%s\\UpperFilters failed (%v; reg.exe fallback: %s (%v))", devPath, writeErr, cmdOut, cmdErr))
				continue
			}
		}
		cleanedCount++
	}
	if len(errs) > 0 {
		return cleanedCount, fmt.Errorf("%s", strings.Join(errs, "; "))
	}
	return cleanedCount, nil
}

func regSetDword(h syscall.Handle, name string, val uint32) error {
	np, _ := syscall.UTF16PtrFromString(name)
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, regDword, uintptr(unsafe.Pointer(&val)), 4)
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regSetQword(h syscall.Handle, name string, val uint64) error {
	np, _ := syscall.UTF16PtrFromString(name)
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, regQword, uintptr(unsafe.Pointer(&val)), 8)
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regFlushKey(h syscall.Handle) error {
	if h == 0 {
		return nil
	}
	r, _, _ := procRegFlushKey.Call(uintptr(h))
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regSetString(h syscall.Handle, name string, val string, expand bool) error {
	np, _ := syscall.UTF16PtrFromString(name)
	u16, _ := syscall.UTF16FromString(val)
	vtype := uintptr(regSZ)
	if expand {
		vtype = regExpandSZ
	}
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, vtype, uintptr(unsafe.Pointer(&u16[0])), uintptr(len(u16)*2))
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regSetBytes(h syscall.Handle, name string, vtype uint32, data []byte) error {
	np, _ := syscall.UTF16PtrFromString(name)
	var ptr uintptr
	if len(data) > 0 {
		ptr = uintptr(unsafe.Pointer(&data[0]))
	}
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, uintptr(vtype), ptr, uintptr(len(data)))
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regQueryBytes(h syscall.Handle, name string) ([]byte, uint32, error) {
	np, _ := syscall.UTF16PtrFromString(name)
	var vtype, size uint32
	r, _, _ := procRegQueryValueEx.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, uintptr(unsafe.Pointer(&vtype)), 0, uintptr(unsafe.Pointer(&size)))
	if r != 0 {
		return nil, 0, syscall.Errno(r)
	}
	if size == 0 {
		return nil, vtype, nil
	}
	buf := make([]byte, size)
	r, _, _ = procRegQueryValueEx.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, uintptr(unsafe.Pointer(&vtype)), uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&size)))
	if r != 0 {
		return nil, 0, syscall.Errno(r)
	}
	return buf[:size], vtype, nil
}

func regQueryDword(h syscall.Handle, name string, def uint32) uint32 {
	raw, vtype, err := regQueryBytes(h, name)
	if err != nil || vtype != regDword || len(raw) < 4 {
		return def
	}
	return uint32(raw[0]) | (uint32(raw[1]) << 8) | (uint32(raw[2]) << 16) | (uint32(raw[3]) << 24)
}

func copyFile(src, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.Create(dst)
	if err != nil {
		return err
	}
	defer out.Close()
	if _, err := io.Copy(out, in); err != nil {
		return err
	}
	return out.Sync()
}

func scheduleDeleteOnReboot(path string) {
	if path == "" {
		return
	}
	p, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return
	}
	_, _, _ = procMoveFileExW.Call(uintptr(unsafe.Pointer(p)), 0, uintptr(movefileDelayUntilReboot))
}

func removeOrScheduleDelete(path string) {
	if path == "" {
		return
	}
	err := os.Remove(path)
	if err != nil && !os.IsNotExist(err) {
		scheduleDeleteOnReboot(path)
	}
}

// copyFileReplaceLocked copies src -> dst, falling back to renaming an in-use destination
// (e.g. self-invoked System32\anertia-ctl.exe or a mapped image) to dst+".old" with
// MOVEFILE_DELAY_UNTIL_REBOOT cleanup so live upgrades never silently leave stale binaries.
func copyFileReplaceLocked(src, dst string) error {
	if sfi, err1 := os.Stat(src); err1 == nil {
		if dfi, err2 := os.Stat(dst); err2 == nil && os.SameFile(sfi, dfi) {
			return nil
		}
	}
	firstErr := copyFile(src, dst)
	if firstErr == nil {
		return nil
	}
	if _, statErr := os.Stat(dst); statErr != nil {
		return firstErr
	}
	oldPath := dst + ".old"
	_ = os.Remove(oldPath)
	if _, exists := os.Stat(oldPath); exists == nil {
		oldPath = fmt.Sprintf("%s.old.%d", dst, time.Now().UnixNano())
	}
	if rerr := os.Rename(dst, oldPath); rerr != nil {
		return fmt.Errorf("replace locked %s failed (copy: %v; rename: %w)", dst, firstErr, rerr)
	}
	scheduleDeleteOnReboot(oldPath)
	if retryErr := copyFile(src, dst); retryErr != nil {
		_ = os.Rename(oldPath, dst)
		return fmt.Errorf("stage %s after rotating locked target failed: %w", dst, retryErr)
	}
	return nil
}

// stopUserServiceAndWait synchronously stops AnertiaSvc via direct Win32 SCM APIs
// (locale-independent, zero conhost.exe flashes over the Direct2D GUI) and polls
// QueryServiceStatus until SERVICE_STOPPED before HotPack disarm or binary staging.
func stopUserServiceAndWait(timeout time.Duration) error {
	scm, _, e1 := procOpenSCManagerW.Call(0, 0, uintptr(scManagerConnect))
	if scm == 0 {
		return fmt.Errorf("OpenSCManagerW failed: %w", e1)
	}
	defer procCloseServiceHandle.Call(scm)

	namePtr, err := syscall.UTF16PtrFromString(UserService)
	if err != nil {
		return err
	}
	svc, _, e2 := procOpenServiceW.Call(scm, uintptr(unsafe.Pointer(namePtr)), uintptr(serviceQueryStatus|serviceStopAccess))
	if svc == 0 {
		if e2 == errServiceDoesNotExist {
			return nil
		}
		return fmt.Errorf("OpenServiceW(%s) failed: %w", UserService, e2)
	}
	defer procCloseServiceHandle.Call(svc)

	var st scmServiceStatus
	deadline := time.Now().Add(timeout)
	for {
		if r, _, qerr := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); r == 0 {
			return fmt.Errorf("QueryServiceStatus(%s) failed: %w", UserService, qerr)
		}
		switch st.CurrentState {
		case svcStateStopped:
			return nil
		case svcStateStartPending, svcStateStopPending:
			// Wait for pending transition to settle before sending/re-checking stop.
		default:
			cr, _, cerr := procControlService.Call(svc, uintptr(svcControlStop), uintptr(unsafe.Pointer(&st)))
			if cr == 0 {
				if cerr == errServiceNotActive {
					return nil
				}
				if cerr != errServiceCannotAcceptCtrl {
					return fmt.Errorf("ControlService(%s, STOP) failed: %w", UserService, cerr)
				}
			} else if st.CurrentState == svcStateStopped {
				return nil
			}
		}
		if !time.Now().Before(deadline) {
			break
		}
		time.Sleep(150 * time.Millisecond)
	}

	if r, _, qerr := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); r == 0 {
		return fmt.Errorf("QueryServiceStatus(%s) failed: %w", UserService, qerr)
	}
	if st.CurrentState == svcStateStopped {
		return nil
	}
	return fmt.Errorf("timed out after %v waiting for %s to stop (state=%d)", timeout, UserService, st.CurrentState)
}

// deleteUserService cleanly unregisters AnertiaSvc from the live Windows SCM so services.exe
// releases its registry handle on Services\AnertiaSvc immediately upon live uninstall.
func deleteUserService() error {
	scm, _, e1 := procOpenSCManagerW.Call(0, 0, uintptr(scManagerConnect))
	if scm == 0 {
		return fmt.Errorf("OpenSCManagerW failed: %w", e1)
	}
	defer procCloseServiceHandle.Call(scm)

	namePtr, err := syscall.UTF16PtrFromString(UserService)
	if err != nil {
		return err
	}
	svc, _, e2 := procOpenServiceW.Call(scm, uintptr(unsafe.Pointer(namePtr)), uintptr(serviceDeleteAccess))
	if svc == 0 {
		if e2 == errServiceDoesNotExist {
			return nil
		}
		return fmt.Errorf("OpenServiceW(%s, DELETE) failed: %w", UserService, e2)
	}
	defer procCloseServiceHandle.Call(svc)

	if r, _, derr := procDeleteService.Call(svc); r == 0 && derr != errServiceMarkedForDelete {
		return fmt.Errorf("DeleteService(%s) failed: %w", UserService, derr)
	}
	return nil
}

// loadOfflineHive enables SeBackup/SeRestore privileges, proactively clears any stale mount
// at HKLM\<mountName> left by an earlier crashed run, and loads hivePath at HKLM\<mountName>.
func loadOfflineHive(mountName, hivePath string) error {
	enableBackupRestorePrivileges()
	_, _ = runCmd("reg.exe", "unload", `HKLM\`+mountName)
	out, err := runCmd("reg.exe", "load", `HKLM\`+mountName, hivePath)
	if err != nil {
		return fmt.Errorf("reg load HKLM\\%s (%s) failed: %s (%w)", mountName, hivePath, out, err)
	}
	return nil
}

// flushAndUnloadOfflineHive explicitly flushes HKLM\<mountName>, closes its root handle, and
// retries `reg.exe unload` up to 5 times (150ms backoff) so offline hive modifications are
// committed back to disk and unlocked before DISM or reboot. Returns an error on failure.
func flushAndUnloadOfflineHive(mountName string) error {
	var flushErr error
	if hRoot, err := regOpenKeyForRead(hkeyLocalMachine, mountName); err == nil {
		flushErr = regFlushKey(hRoot)
		regCloseKey(hRoot)
	}

	var lastOut string
	var lastErr error
	for attempt := 0; attempt < 5; attempt++ {
		out, err := runCmd("reg.exe", "unload", `HKLM\`+mountName)
		if err == nil {
			if flushErr != nil {
				return fmt.Errorf("RegFlushKey(HKLM\\%s) failed prior to unload: %w", mountName, flushErr)
			}
			return nil
		}
		lastOut, lastErr = out, err
		if attempt < 4 {
			time.Sleep(150 * time.Millisecond)
		}
	}
	if flushErr != nil {
		return fmt.Errorf("flush (err=%v) and reg unload HKLM\\%s failed after 5 attempts: %s (%w)", flushErr, mountName, lastOut, lastErr)
	}
	return fmt.Errorf("reg unload HKLM\\%s failed after 5 attempts: %s (%w)", mountName, lastOut, lastErr)
}

func readSelectControlSetNumbers(hivePrefix string) (defNum uint32, hasDef bool, curNum uint32, hasCur bool, lkgNum uint32, hasLkg bool) {
	hSel, err := regOpenKeyForRead(hkeyLocalMachine, hivePrefix+`\Select`)
	if err != nil {
		return 0, false, 0, false, 0, false
	}
	defer regCloseKey(hSel)
	defNum, hasDef = regQueryDwordChecked(hSel, "Default")
	curNum, hasCur = regQueryDwordChecked(hSel, "Current")
	lkgNum, hasLkg = regQueryDwordChecked(hSel, "LastKnownGood")
	return defNum, hasDef, curNum, hasCur, lkgNum, hasLkg
}

// discoverControlSetsToScrub enumerates every ControlSet* subkey under HKLM\<hivePrefix> plus
// existing ControlSets referenced by Select\{Default,Current,LastKnownGood} (and CurrentControlSet on live Windows).
func discoverControlSetsToScrub(hivePrefix string, includeCurrentControlSet bool) ([]string, error) {
	subkeys, err := regEnumSubkeysChecked(hkeyLocalMachine, hivePrefix)
	if err != nil {
		return nil, fmt.Errorf("enumerate ControlSets under HKLM\\%s: %w", hivePrefix, err)
	}
	defNum, hasDef, curNum, hasCur, lkgNum, hasLkg := readSelectControlSetNumbers(hivePrefix)
	var selectNums []uint32
	for _, cand := range []struct {
		num uint32
		ok  bool
	}{
		{defNum, hasDef},
		{curNum, hasCur},
		{lkgNum, hasLkg},
	} {
		if !cand.ok || cand.num == 0 {
			continue
		}
		csPath := fmt.Sprintf("%s\\ControlSet%03d", hivePrefix, cand.num)
		if regKeyExists(hkeyLocalMachine, csPath) {
			selectNums = append(selectNums, cand.num)
		}
	}
	controlSets := CollectControlSetsToScrub(subkeys, selectNums, includeCurrentControlSet)
	if len(controlSets) == 0 {
		return nil, fmt.Errorf("no ControlSet* subkeys found under HKLM\\%s", hivePrefix)
	}
	return controlSets, nil
}

func readControlSetAuditSnapshot(hivePrefix string, cs string, allowKeyDeleted bool) (ControlSetAuditSnapshot, error) {
	snap := ControlSetAuditSnapshot{ControlSet: cs}
	csBase := hivePrefix + `\` + cs

	// 1. Volume class UpperFilters
	classPath := csBase + `\Control\Class\` + VolumeClassGUID
	if hClass, err := regOpenKeyForRead(hkeyLocalMachine, classPath); err == nil {
		raw, vtype, qerr := regQueryBytes(hClass, "UpperFilters")
		regCloseKey(hClass)
		if qerr == nil {
			if vtype == regMultiSZ || vtype == regSZ || vtype == regExpandSZ {
				snap.ClassUpperFilters = DecodeMultiSZ(raw)
			}
		} else if !isRegNotFound(qerr) {
			return snap, fmt.Errorf("verify HKLM\\%s\\UpperFilters: %w", classPath, qerr)
		}
	} else if !isRegNotFound(err) {
		return snap, fmt.Errorf("verify open HKLM\\%s: %w", classPath, err)
	}

	// 2. Services\Anertia
	drvExists, derr := verifyKeyAbsent(csBase+`\Services\`+DriverService, allowKeyDeleted)
	if derr != nil {
		return snap, derr
	}
	snap.DriverServiceExists = drvExists

	// 3. Services\AnertiaSvc
	svcExists, serr := verifyKeyAbsent(csBase+`\Services\`+UserService, allowKeyDeleted)
	if serr != nil {
		return snap, serr
	}
	snap.UserServiceExists = svcExists

	// 4. Enum\STORAGE\Volume\*\UpperFilters
	enumBase := csBase + `\Enum\STORAGE\Volume`
	vols, eerr := regEnumSubkeysChecked(hkeyLocalMachine, enumBase)
	if eerr != nil {
		return snap, fmt.Errorf("verify enumerate HKLM\\%s: %w", enumBase, eerr)
	}
	for _, vol := range vols {
		devPath := enumBase + `\` + vol
		hDev, oerr := regOpenKeyForRead(hkeyLocalMachine, devPath)
		if oerr != nil {
			if isRegNotFound(oerr) {
				continue
			}
			return snap, fmt.Errorf("verify open HKLM\\%s: %w", devPath, oerr)
		}
		raw, vtype, qerr := regQueryBytes(hDev, "UpperFilters")
		regCloseKey(hDev)
		if qerr != nil {
			if isRegNotFound(qerr) {
				continue
			}
			return snap, fmt.Errorf("verify query HKLM\\%s\\UpperFilters: %w", devPath, qerr)
		}
		if vtype == regMultiSZ || vtype == regSZ || vtype == regExpandSZ {
			if snap.VolumeUpperFilters == nil {
				snap.VolumeUpperFilters = make(map[string][]string)
			}
			snap.VolumeUpperFilters[vol] = DecodeMultiSZ(raw)
		}
	}
	return snap, nil
}

// verifyControlSetsCleaned performs fail-closed readback verification across every ControlSet
// BEFORE unloading offline hives (or completing live uninstall). Any residual key/filter entry
// fails with an explicit error listing every surviving registry path.
func verifyControlSetsCleaned(hivePrefix string, controlSets []string, allowKeyDeleted bool) error {
	if len(controlSets) == 0 {
		return fmt.Errorf("post-cleanup verification failed: no ControlSets to verify under HKLM\\%s", hivePrefix)
	}
	snapshots := make([]ControlSetAuditSnapshot, 0, len(controlSets))
	for _, cs := range controlSets {
		snap, err := readControlSetAuditSnapshot(hivePrefix, cs, allowKeyDeleted)
		if err != nil {
			return fmt.Errorf("post-cleanup verification readback failed on %s: %w", cs, err)
		}
		snapshots = append(snapshots, snap)
	}
	residuals := VerifyControlSetsClean(`HKLM\`+hivePrefix, snapshots)
	if len(residuals) > 0 {
		return fmt.Errorf("post-cleanup verification failed; residual Anertia registry entries remain: %s", strings.Join(residuals, ", "))
	}
	return nil
}

// AutoDetectWindowsTargets scans C:..Z: (skipping WinPE RAM drive X:) for offline Windows installations.
func AutoDetectWindowsTargets() []string {
	var found []string
	winDir := strings.ToUpper(os.Getenv("SystemRoot"))
	inWinPE := strings.HasPrefix(winDir, "X:")
	for ch := 'C'; ch <= 'Z'; ch++ {
		drive := fmt.Sprintf("%c:", ch)
		if inWinPE && drive == "X:" {
			continue
		}
		sysHive := filepath.Join(drive+`\`, "Windows", "System32", "config", "SYSTEM")
		ntos := filepath.Join(drive+`\`, "Windows", "System32", "ntoskrnl.exe")
		if _, err1 := os.Stat(sysHive); err1 == nil {
			if _, err2 := os.Stat(ntos); err2 == nil {
				found = append(found, drive)
			}
		}
	}
	return found
}

func resolvePackageDir(pkgDir string) string {
	if strings.TrimSpace(pkgDir) != "" {
		return pkgDir
	}
	exe, err := os.Executable()
	if err == nil {
		return filepath.Dir(exe)
	}
	return "."
}

func runCmd(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

func configureSystemHive(hivePrefix string, controlSet string, opts InjectOptions, add bool, allowKeyDeleted bool) ([]string, error) {
	csBase := hivePrefix + `\` + controlSet

	// Clean up any stale typo class key if present
	if err := regDeleteTreeEx(hkeyLocalMachine, csBase+`\Control\Class\{71A27CDD-812A-11D0-BEC7-08002B2EF92F}`, allowKeyDeleted); err != nil {
		return nil, err
	}

	classPath := csBase + `\Control\Class\` + VolumeClassGUID

	if !add {
		// 1. Scrub Volume Class UpperFilters safely without creating missing keys
		var updated []string
		hClass, err := regOpenKeyForWrite(hkeyLocalMachine, classPath)
		if err != nil {
			if !isRegNotFound(err) {
				return nil, fmt.Errorf("open Volume class key HKLM\\%s: %w", classPath, err)
			}
		} else {
			raw, vtype, qerr := regQueryBytes(hClass, "UpperFilters")
			if qerr != nil {
				_ = regFlushKey(hClass)
				regCloseKey(hClass)
				if !isRegNotFound(qerr) {
					return nil, fmt.Errorf("query UpperFilters in HKLM\\%s: %w", classPath, qerr)
				}
			} else if vtype == regMultiSZ || vtype == regSZ || vtype == regExpandSZ {
				existing := DecodeMultiSZ(raw)
				var changed, deleteVal bool
				updated, changed, deleteVal = PlanDeviceUpperFiltersScrub(existing, DriverService)
				if changed {
					var werr error
					if deleteVal {
						werr = regDeleteValue(hClass, "UpperFilters")
					} else {
						werr = regSetBytes(hClass, "UpperFilters", regMultiSZ, EncodeMultiSZ(updated))
					}
					_ = regFlushKey(hClass)
					regCloseKey(hClass)
					if werr != nil {
						var cmdOut string
						var cmdErr error
						if deleteVal {
							cmdOut, cmdErr = runCmd("reg.exe", "delete", `HKLM\`+classPath, "/v", "UpperFilters", "/f")
						} else {
							cmdOut, cmdErr = runCmd("reg.exe", "add", `HKLM\`+classPath, "/v", "UpperFilters", "/t", "REG_MULTI_SZ", "/d", strings.Join(updated, `\0`), "/f")
						}
						if cmdErr != nil {
							return nil, fmt.Errorf("update UpperFilters in HKLM\\%s failed (%w; reg.exe fallback: %s (%v))", classPath, werr, cmdOut, cmdErr)
						}
					}
				} else {
					_ = regFlushKey(hClass)
					regCloseKey(hClass)
				}
			} else {
				_ = regFlushKey(hClass)
				regCloseKey(hClass)
			}
		}

		// 2. Scrub any residual device-level Enum\STORAGE\Volume\* UpperFilters entries (P0-4 0x7B guard)
		if _, serr := stripDeviceVolumeUpperFilters(csBase, DriverService); serr != nil {
			return nil, serr
		}

		// 3. Remove VSS FilesNotToSnapshot exclusion entry
		vssPath := csBase + `\Control\BackupRestore\FilesNotToSnapshot`
		if hVss, verr := regOpenKeyForWrite(hkeyLocalMachine, vssPath); verr == nil {
			derr := regDeleteValue(hVss, DriverService)
			_ = regFlushKey(hVss)
			regCloseKey(hVss)
			if derr != nil {
				if out, cmdErr := runCmd("reg.exe", "delete", `HKLM\`+vssPath, "/v", DriverService, "/f"); cmdErr != nil {
					return nil, fmt.Errorf("delete FilesNotToSnapshot\\%s in HKLM\\%s failed (%w; reg.exe fallback: %s (%v))", DriverService, vssPath, derr, out, cmdErr)
				}
			}
		} else if !isRegNotFound(verr) {
			return nil, fmt.Errorf("open HKLM\\%s: %w", vssPath, verr)
		}

		// 4. Restore Windows SysMain (SuperFetch) service back to Automatic (Start = 2)
		if hSysMain, serr := regOpenKeyForWrite(hkeyLocalMachine, csBase+`\Services\SysMain`); serr == nil {
			_ = regSetDword(hSysMain, "Start", 2)
			_ = regFlushKey(hSysMain)
			regCloseKey(hSysMain)
		}

		// 5. Delete driver & companion service keys — never swallow deletion errors
		if err := regDeleteTreeEx(hkeyLocalMachine, csBase+`\Services\`+DriverService, allowKeyDeleted); err != nil {
			return nil, err
		}
		if err := regDeleteTreeEx(hkeyLocalMachine, csBase+`\Services\`+UserService, allowKeyDeleted); err != nil {
			return nil, err
		}
		if hSvcs, serr := regOpenKeyForRead(hkeyLocalMachine, csBase+`\Services`); serr == nil {
			_ = regFlushKey(hSvcs)
			regCloseKey(hSvcs)
		}
		return updated, nil
	}

	// 1. Update Volume Class UpperFilters safely preserving volsnap, fvevol, rdyboost, etc.
	hClass, err := regCreateKey(hkeyLocalMachine, classPath)
	if err != nil {
		return nil, fmt.Errorf("open Volume class key HKLM\\%s: %w", classPath, err)
	}
	var existing []string
	if raw, vtype, qerr := regQueryBytes(hClass, "UpperFilters"); qerr == nil && (vtype == regMultiSZ || vtype == regSZ || vtype == regExpandSZ) {
		existing = DecodeMultiSZ(raw)
	}
	updated := MergeUpperFilters(existing, DriverService, true)
	if err := regSetBytes(hClass, "UpperFilters", regMultiSZ, EncodeMultiSZ(updated)); err != nil {
		regCloseKey(hClass)
		return nil, fmt.Errorf("write UpperFilters: %w", err)
	}
	_ = regFlushKey(hClass)
	regCloseKey(hClass)

	// Always scrub any residual device-level Enum\STORAGE\Volume\* UpperFilters entries (P0-4 0x7B guard)
	if _, serr := stripDeviceVolumeUpperFilters(csBase, DriverService); serr != nil {
		return nil, serr
	}

	// 2. Register Boot-Start Kernel Volume Filter Service (Start=0, Type=1, Group="PnP Filter")
	svcPath := csBase + `\Services\` + DriverService
	hSvc, err := regCreateKey(hkeyLocalMachine, svcPath)
	if err != nil {
		return nil, fmt.Errorf("create service %s: %w", svcPath, err)
	}
	_ = regSetDword(hSvc, "Type", 1)         // SERVICE_KERNEL_DRIVER
	_ = regSetDword(hSvc, "Start", 0)        // SERVICE_BOOT_START (loads Phase 0 before C:\ NTFS mount!)
	_ = regSetDword(hSvc, "ErrorControl", 1) // SERVICE_ERROR_NORMAL
	_ = regSetString(hSvc, "Group", "PnP Filter", false)
	_ = regSetString(hSvc, "DisplayName", "Anertia Zero-Inertia Volume Accelerator Driver", false)
	_ = regSetString(hSvc, "ImagePath", `\SystemRoot\System32\drivers\`+DriverFileName, true)
	_ = regFlushKey(hSvc)
	regCloseKey(hSvc)

	hParam, err := regCreateKey(hkeyLocalMachine, svcPath+`\Parameters`)
	if err == nil {
		deferMs := opts.DeferWriteMs
		if deferMs == 0 {
			deferMs = 15000
		}
		_ = regSetDword(hParam, "DeferWriteMs", deferMs)
		_ = regSetDword(hParam, "MaxRamMB", 0) // Auto elastic sizing
		_ = regSetDword(hParam, "MinRamMB", 0)
		_ = regSetDword(hParam, "HonorAppFlush", 1) // Strict durability default (P0-A)
		if opts.PowerPolicyMode <= PowerPolicyForceSafe3s {
			_ = regSetDword(hParam, "PowerPolicyMode", opts.PowerPolicyMode)
		}
		if opts.ForceAllDisks {
			_ = regSetDword(hParam, "ForceEnableOnAllDisks", 1)
		} else {
			_ = regSetDword(hParam, "ForceEnableOnAllDisks", 0)
		}
		if opts.CacheNonSystemDisks {
			_ = regSetDword(hParam, "CacheNonSystemDisks", 1)
		} else {
			_ = regSetDword(hParam, "CacheNonSystemDisks", 0)
		}
		// Never leave Phase-0 HotPack armed across fresh install / live upgrade / offline inject!
		_ = regSetDword(hParam, "BootHotPackArmed", 0)
		_ = regFlushKey(hParam)
		regCloseKey(hParam)
	}

	// 3. Register Companion Auto-Start Windows Service (Boot HotPack / CoW Journal / Win10+11 HDD Auto-Tuner)
	if !opts.SkipService {
		uPath := csBase + `\Services\` + UserService
		hUSvc, uerr := regCreateKey(hkeyLocalMachine, uPath)
		if uerr == nil {
			_ = regSetDword(hUSvc, "Type", 16)       // SERVICE_WIN32_OWN_PROCESS
			_ = regSetDword(hUSvc, "Start", 2)       // SERVICE_AUTO_START
			_ = regSetDword(hUSvc, "ErrorControl", 1)
			_ = regSetString(hUSvc, "DisplayName", "Anertia Zero-Inertia Storage Engine", false)
			_ = regSetString(hUSvc, "Description", "Manages Phase-0 HotPack cold-boot cache, pinned Sequential CoW write journal, and power-aware HDD optimizations.", false)
			_ = regSetString(hUSvc, "ImagePath", `%SystemRoot%\System32\`+SvcExeName, true)
			_ = regSetString(hUSvc, "ObjectName", "LocalSystem", false)
			_ = regFlushKey(hUSvc)
			regCloseKey(hUSvc)
		}
	}

	// 4. Register Anertia CoW/HotPack backing containers in VSS FilesNotToSnapshot (prevents volsnap.sys double write amp)
	if hVss, verr := regCreateKey(hkeyLocalMachine, csBase+`\Control\BackupRestore\FilesNotToSnapshot`); verr == nil {
		_ = regSetBytes(hVss, DriverService, regMultiSZ, EncodeMultiSZ(FilesNotToSnapshotEntries()))
		_ = regFlushKey(hVss)
		regCloseKey(hVss)
	}

	// 5. Safe NTFS HDD optimization: suppress unnecessary LastAccess timestamp writes
	//    while preserving Win7/Win8.1 (1) vs Win10 1803+/Win11 (0x80000001) format.
	if hFs, ferr := regCreateKey(hkeyLocalMachine, csBase+`\Control\FileSystem`); ferr == nil {
		cur, hasCur := regQueryDwordChecked(hFs, "NtfsDisableLastAccessUpdate")
		_ = regSetDword(hFs, "NtfsDisableLastAccessUpdate", NtfsDisableLastAccessValue(cur, hasCur))
		_ = regFlushKey(hFs)
		regCloseKey(hFs)
	}

	return updated, nil
}

func injectCertIntoSoftwareHive(hivePrefix string, certPath string) (string, error) {
	raw, err := os.ReadFile(certPath)
	if err != nil {
		return "", err
	}
	blob, thumb, err := BuildWinCertBlob(raw)
	if err != nil {
		return "", err
	}
	stores := []string{
		hivePrefix + `\Microsoft\SystemCertificates\ROOT\Certificates\` + thumb,
		hivePrefix + `\Microsoft\SystemCertificates\TrustedPublisher\Certificates\` + thumb,
	}
	for _, sp := range stores {
		h, cerr := regCreateKey(hkeyLocalMachine, sp)
		if cerr != nil {
			return thumb, fmt.Errorf("create cert key %s: %w", sp, cerr)
		}
		if err := regSetBytes(h, "Blob", regBinary, blob); err != nil {
			regCloseKey(h)
			return thumb, fmt.Errorf("write cert blob %s: %w", sp, err)
		}
		_ = regFlushKey(h)
		regCloseKey(h)
	}
	return thumb, nil
}

func removeCertFromSoftwareHive(hivePrefix string, thumb string) error {
	var errs []string
	for _, key := range CertStoreSubkeysForThumbprint(hivePrefix, thumb) {
		if err := regDeleteTree(hkeyLocalMachine, key); err != nil {
			errs = append(errs, err.Error())
		}
	}
	if len(errs) > 0 {
		return fmt.Errorf("%s", strings.Join(errs, "; "))
	}
	return nil
}

func saveInstallAuditMetadata(csBase string, certThumb string, priorTestSigningKnown bool, priorTestSigningOn bool) {
	hParam, err := regCreateKey(hkeyLocalMachine, csBase+`\Services\`+DriverService+`\Parameters`)
	if err != nil {
		return
	}
	defer regCloseKey(hParam)
	if len(certThumb) == 40 {
		_ = regSetString(hParam, "InstalledCertThumbprint", strings.ToUpper(certThumb), false)
	}
	if priorTestSigningKnown {
		// Preserve original PriorTestSigning if already captured on an earlier install!
		if _, exists := regQueryDwordChecked(hParam, "PriorTestSigning"); !exists {
			val := uint32(0)
			if priorTestSigningOn {
				val = 1
			}
			_ = regSetDword(hParam, "PriorTestSigning", val)
		}
	}
	_ = regFlushKey(hParam)
}

func readInstallAuditMetadataAcrossControlSets(hivePrefix string, controlSets []string, fallbackCertFile string) (certThumb string, priorTS uint32, priorTSKnown bool) {
	for _, cs := range controlSets {
		paramPath := hivePrefix + `\` + cs + `\Services\` + DriverService + `\Parameters`
		if hParam, err := regOpenKeyForRead(hkeyLocalMachine, paramPath); err == nil {
			if certThumb == "" {
				if t := strings.TrimSpace(regQueryString(hParam, "InstalledCertThumbprint")); IsValidSHA1Thumbprint(t) {
					certThumb = strings.ToUpper(t)
				}
			}
			if ts, ok := regQueryDwordChecked(hParam, "PriorTestSigning"); ok {
				if !priorTSKnown || ts != 0 {
					priorTS = ts
					priorTSKnown = true
				}
			}
			regCloseKey(hParam)
		}
	}
	if certThumb == "" && fallbackCertFile != "" {
		if raw, err := os.ReadFile(fallbackCertFile); err == nil {
			if _, thumb, berr := BuildWinCertBlob(raw); berr == nil {
				certThumb = thumb
			}
		}
	}
	return certThumb, priorTS, priorTSKnown
}

func removeAnertiaBackingFiles(rootPrefix string) {
	dataDir := filepath.Join(rootPrefix, "ProgramData", "Anertia")
	CleanAnertiaStateDir(dataDir, ioctl.ClearSystemHiddenAttrs)
}

func queryOfflineBcdTestSigning(targetDrive string) (enabled bool, found bool) {
	checkStore := func(bcdPath string) (bool, bool) {
		if _, err := os.Stat(bcdPath); err != nil {
			return false, false
		}
		out, err := runCmd("bcdedit.exe", "/store", bcdPath, "/enum", "{default}")
		if err != nil {
			return false, false
		}
		return ParseBcdTestSigningEnabled(out)
	}
	if len(targetDrive) > 2 {
		if en, ok := checkStore(filepath.Join(targetDrive, "EFI", "Microsoft", "Boot", "BCD")); ok {
			return en, true
		}
		return checkStore(filepath.Join(targetDrive, "Boot", "BCD"))
	}
	for ch := 'C'; ch <= 'Z'; ch++ {
		d := fmt.Sprintf("%c:", ch)
		if en, ok := checkStore(filepath.Join(d+`\`, "EFI", "Microsoft", "Boot", "BCD")); ok {
			return en, true
		}
		if en, ok := checkStore(filepath.Join(d+`\`, "Boot", "BCD")); ok {
			return en, true
		}
	}
	return false, false
}

func patchOfflineBCDTestSigning(targetDrive string, enable bool) ([]string, []string) {
	var patched, warns []string
	val := "on"
	if !enable {
		val = "off"
	}

	findAndPatch := func(bcdPath string) {
		if _, err := os.Stat(bcdPath); err != nil {
			return
		}
		// Patch {default} (and {current} as fallback if live)
		out, err := runCmd("bcdedit.exe", "/store", bcdPath, "/set", "{default}", "testsigning", val)
		if err == nil {
			patched = append(patched, bcdPath)
		} else {
			warns = append(warns, fmt.Sprintf("bcdedit %s: %s (%v)", bcdPath, out, err))
		}
	}

	// When targetDrive is an offline staging folder (e.g. C:\FakeWinPEImage) rather than a volume root ("C:"),
	// only inspect BCD stores inside that staging folder so we never alter the live host's real ESP!
	if len(targetDrive) > 2 {
		findAndPatch(filepath.Join(targetDrive, "EFI", "Microsoft", "Boot", "BCD"))
		findAndPatch(filepath.Join(targetDrive, "Boot", "BCD"))
		return patched, warns
	}

	// 1. Check all currently mounted drive letters for UEFI & Legacy BCD stores
	for ch := 'C'; ch <= 'Z'; ch++ {
		d := fmt.Sprintf("%c:", ch)
		findAndPatch(filepath.Join(d+`\`, "EFI", "Microsoft", "Boot", "BCD"))
		findAndPatch(filepath.Join(d+`\`, "Boot", "BCD"))
	}

	// 2. If no UEFI ESP was mounted in WinPE, temporarily mount the ESP via mountvol S: /S!
	if len(patched) == 0 {
		tempDrive := ""
		for _, cand := range []string{"S:", "W:", "Y:", "Z:"} {
			if _, err := os.Stat(cand + `\`); os.IsNotExist(err) {
				tempDrive = cand
				break
			}
		}
		if tempDrive != "" {
			if _, err := runCmd("mountvol.exe", tempDrive, "/S"); err == nil {
				defer runCmd("mountvol.exe", tempDrive, "/D")
				findAndPatch(filepath.Join(tempDrive+`\`, "EFI", "Microsoft", "Boot", "BCD"))
			}
		}
	}

	// 3. Fallback: try target drive directly
	if len(patched) == 0 && targetDrive != "" {
		findAndPatch(filepath.Join(targetDrive+`\`, "Boot", "BCD"))
	}
	return patched, warns
}

// InjectOffline injects Anertia (Boot-Start driver + service + cert + BCD testsigning)
// directly into an offline Windows 10/11 image right after WinPE applies a WIM!
func InjectOffline(opts InjectOptions) (InjectReport, error) {
	var rep InjectReport
	enableBackupRestorePrivileges()
	target := NormalizeDriveRoot(opts.TargetRoot)
	if target == "" {
		found := AutoDetectWindowsTargets()
		if len(found) == 0 {
			return rep, fmt.Errorf("no offline Windows installation detected on C:..Z:; pass --target C:")
		}
		target = found[0]
	}
	rep.TargetRoot = target

	sysHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SYSTEM")
	swHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SOFTWARE")
	if _, err := os.Stat(sysHivePath); err != nil {
		return rep, fmt.Errorf("target %s does not look like a Windows installation (missing %s)", target, sysHivePath)
	}

	pkgDir := resolvePackageDir(opts.PackageDir)
	sysSrc := filepath.Join(pkgDir, DriverFileName)
	if _, err := os.Stat(sysSrc); err != nil {
		return rep, fmt.Errorf("missing %s in package directory %s", DriverFileName, pkgDir)
	}

	// 1. Copy binaries & driver package into target Windows image
	if err := copyFile(sysSrc, filepath.Join(target+`\`, "Windows", "System32", "drivers", DriverFileName)); err != nil {
		return rep, fmt.Errorf("copy %s: %w", DriverFileName, err)
	}
	stageDir := filepath.Join(target+`\`, "Windows", "System32", "Anertia")
	_ = copyFile(sysSrc, filepath.Join(stageDir, DriverFileName))
	for _, extra := range []string{InfFileName, CatFileName, CertFileName} {
		p := filepath.Join(pkgDir, extra)
		if _, err := os.Stat(p); err == nil {
			_ = copyFile(p, filepath.Join(stageDir, extra))
		}
	}
	for _, bin := range []string{CtlExeName, SvcExeName} {
		p := filepath.Join(pkgDir, bin)
		if _, err := os.Stat(p); err == nil {
			if err := copyFile(p, filepath.Join(target+`\`, "Windows", "System32", bin)); err != nil {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("copy %s: %v", bin, err))
			}
		}
	}

	// 2. Also stage via official DISM /Add-Driver when dism.exe is present in WinPE
	infPath := filepath.Join(pkgDir, InfFileName)
	if !opts.SkipDism {
		if _, err := os.Stat(infPath); err == nil {
			if out, derr := runCmd("dism.exe", "/Image:"+target+`\`, "/Add-Driver", "/Driver:"+infPath, "/ForceUnsigned"); derr == nil {
				rep.DismApplied = true
			} else {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("DISM staging note (direct hive injection still active): %s", out))
			}
		}
	}

	// 3. Load offline SYSTEM hive -> register Boot-Start driver + Volume UpperFilters + Companion Service
	if err := loadOfflineHive(offlineSysMount, sysHivePath); err != nil {
		return rep, err
	}
	sysLoaded := true
	defer func() {
		if sysLoaded {
			_ = flushAndUnloadOfflineHive(offlineSysMount)
		}
	}()

	subkeys, _ := regEnumSubkeysChecked(hkeyLocalMachine, offlineSysMount)
	defNum, hasDef, curNum, hasCur, _, _ := readSelectControlSetNumbers(offlineSysMount)
	csName := SelectOfflineControlSet(defNum, hasDef, curNum, hasCur, subkeys)
	rep.ControlSet = csName

	filters, err := configureSystemHive(offlineSysMount, csName, opts, true, false)
	if err != nil {
		return rep, err
	}
	rep.UpperFiltersNow = filters

	// 4. Load offline SOFTWARE hive -> install test-signing certificate into ROOT & TrustedPublisher
	certPath := filepath.Join(pkgDir, CertFileName)
	if _, err := os.Stat(certPath); err == nil {
		if _, serr := os.Stat(swHivePath); serr == nil {
			if lerr := loadOfflineHive(offlineSwMount, swHivePath); lerr == nil {
				thumb, cerr := injectCertIntoSoftwareHive(offlineSwMount, certPath)
				uerr := flushAndUnloadOfflineHive(offlineSwMount)
				if cerr != nil {
					rep.Warnings = append(rep.Warnings, fmt.Sprintf("cert inject warning: %v", cerr))
				} else {
					rep.CertThumbprint = thumb
				}
				if uerr != nil {
					return rep, uerr
				}
			} else {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("reg load SOFTWARE skipped: %v", lerr))
			}
		}
	}

	// 5. Enable testsigning on UEFI/MBR BCD store (recording original PriorTestSigning state first!)
	priorTSOn, priorTSKnown := false, false
	if !opts.SkipBCD {
		if en, ok := queryOfflineBcdTestSigning(target); ok {
			priorTSOn, priorTSKnown = en, true
		} else {
			priorTSOn, priorTSKnown = false, true
		}
		patched, bwarns := patchOfflineBCDTestSigning(target, true)
		rep.BCDPathsPatched = patched
		rep.Warnings = append(rep.Warnings, bwarns...)
		if len(patched) == 0 {
			rep.Warnings = append(rep.Warnings, "BCD not auto-located; run 'bcdedit /store <ESP>\\EFI\\Microsoft\\Boot\\BCD /set {default} testsigning on' if using test-signed build")
		}
	}
	saveInstallAuditMetadata(offlineSysMount+`\`+csName, rep.CertThumbprint, priorTSKnown, priorTSOn)

	// Explicitly flush & unload offline SYSTEM hive and propagate any unload error!
	sysLoaded = false
	if uerr := flushAndUnloadOfflineHive(offlineSysMount); uerr != nil {
		return rep, uerr
	}

	// Pre-create & lock down offline C:\ProgramData\Anertia directory with SYSTEM+Admin-only DACL
	anertiaDataDir := filepath.Join(target+`\`, "ProgramData", "Anertia")
	if os.MkdirAll(anertiaDataDir, 0o700) == nil {
		_ = ioctl.LockdownPathSystemAdminOnly(anertiaDataDir)
	}

	return rep, nil
}

// UninjectOffline cleanly removes Anertia from an offline Windows 10/11 image in WinPE.
func UninjectOffline(opts InjectOptions) (InjectReport, error) {
	var rep InjectReport
	enableBackupRestorePrivileges()

	target := NormalizeDriveRoot(opts.TargetRoot)
	if target == "" {
		found := AutoDetectWindowsTargets()
		if len(found) == 0 {
			return rep, fmt.Errorf("no offline Windows installation detected on C:..Z:")
		}
		target = found[0]
	}
	rep.TargetRoot = target

	sysHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SYSTEM")
	swHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SOFTWARE")
	if _, err := os.Stat(sysHivePath); err != nil {
		return rep, fmt.Errorf("target %s does not look like a Windows installation (missing %s)", target, sysHivePath)
	}

	// 1. Load offline SYSTEM hive (with proactive stale-mount cleanup)
	if err := loadOfflineHive(offlineSysMount, sysHivePath); err != nil {
		return rep, err
	}
	sysLoaded := true
	defer func() {
		if sysLoaded {
			_ = flushAndUnloadOfflineHive(offlineSysMount)
		}
	}()

	// 2. Discover EVERY ControlSet* subkey (plus Select\Default, Current, LastKnownGood)
	controlSets, err := discoverControlSetsToScrub(offlineSysMount, false)
	if err != nil {
		return rep, err
	}
	rep.ControlSet = strings.Join(controlSets, ", ")

	// 3. Read install audit metadata across ALL ControlSets BEFORE deleting Services\Anertia
	fallbackCert := filepath.Join(target+`\`, "Windows", "System32", "Anertia", CertFileName)
	certThumb, priorTS, priorTSKnown := readInstallAuditMetadataAcrossControlSets(offlineSysMount, controlSets, fallbackCert)
	rep.CertThumbprint = certThumb

	// 4. Scrub EVERY ControlSet* (UpperFilters, Enum\STORAGE\Volume\*, FilesNotToSnapshot, SysMain, Services\Anertia*)
	for i, cs := range controlSets {
		filters, cerr := configureSystemHive(offlineSysMount, cs, opts, false, false)
		if cerr != nil {
			return rep, fmt.Errorf("clean %s: %w", cs, cerr)
		}
		if i == 0 {
			rep.UpperFiltersNow = filters
		}
	}

	// 5. Fail-closed post-cleanup verification BEFORE unloading offline SYSTEM hive
	if verr := verifyControlSetsCleaned(offlineSysMount, controlSets, false); verr != nil {
		return rep, verr
	}

	// 6. Explicitly flush & unload offline SYSTEM hive BEFORE touching SOFTWARE or running DISM!
	sysLoaded = false
	if uerr := flushAndUnloadOfflineHive(offlineSysMount); uerr != nil {
		return rep, uerr
	}

	// 7. Remove ONLY our own AnertiaTest certificate thumbprint from offline SOFTWARE hive,
	// then explicitly flush & unload offline SOFTWARE hive BEFORE running DISM!
	if certThumb != "" {
		if _, serr := os.Stat(swHivePath); serr == nil {
			if lerr := loadOfflineHive(offlineSwMount, swHivePath); lerr != nil {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("reg load SOFTWARE skipped: %v", lerr))
			} else {
				cerr := removeCertFromSoftwareHive(offlineSwMount, certThumb)
				uerr := flushAndUnloadOfflineHive(offlineSwMount)
				if cerr != nil {
					return rep, fmt.Errorf("remove Anertia cert from offline SOFTWARE hive: %w", cerr)
				}
				if uerr != nil {
					return rep, uerr
				}
			}
		}
	}

	// 8. Offline DISM driver store cleanup (runs ONLY AFTER both SYSTEM and SOFTWARE hives are unloaded!)
	if len(target) == 2 && !opts.SkipDism {
		if out, derr := runCmd("dism.exe", "/Image:"+target+`\`, "/Get-Drivers"); derr == nil {
			for _, oem := range FindAnertiaOemInfs(out) {
				if rout, rerr := runCmd("dism.exe", "/Image:"+target+`\`, "/Remove-Driver", "/Driver:"+oem); rerr != nil {
					rep.Warnings = append(rep.Warnings, fmt.Sprintf("DISM /Remove-Driver %s warning: %s (%v)", oem, rout, rerr))
				}
			}
		} else {
			rep.Warnings = append(rep.Warnings, fmt.Sprintf("DISM /Get-Drivers warning: %s (%v)", out, derr))
		}
	}

	_ = os.Remove(filepath.Join(target+`\`, "Windows", "System32", "drivers", DriverFileName))
	_ = os.Remove(filepath.Join(target+`\`, "Windows", "System32", SvcExeName))
	_ = os.Remove(filepath.Join(target+`\`, "Windows", "System32", CtlExeName))
	_ = os.RemoveAll(filepath.Join(target+`\`, "Windows", "System32", "Anertia"))
	removeAnertiaBackingFiles(target + `\`)

	disableTS, preserveNote := ShouldDisableTestSigningOnUninstall(priorTS, priorTSKnown, opts.DisableTestSign)
	if preserveNote != "" {
		rep.Warnings = append(rep.Warnings, preserveNote)
	} else if disableTS {
		patched, bwarns := patchOfflineBCDTestSigning(target, false)
		rep.BCDPathsPatched = patched
		rep.Warnings = append(rep.Warnings, bwarns...)
	}
	return rep, nil
}

// InstallLive installs Anertia into the currently running Windows 10/11 system (Administrator required).
func InstallLive(opts InjectOptions) (InjectReport, error) {
	var rep InjectReport
	enableBackupRestorePrivileges()
	sysRoot := os.Getenv("SystemRoot")
	if sysRoot == "" {
		sysRoot = `C:\Windows`
	}
	rep.TargetRoot = filepath.VolumeName(sysRoot)
	rep.ControlSet = "CurrentControlSet"

	pkgDir := resolvePackageDir(opts.PackageDir)
	sysSrc := filepath.Join(pkgDir, DriverFileName)
	if _, err := os.Stat(sysSrc); err != nil {
		return rep, fmt.Errorf("missing %s in %s", DriverFileName, pkgDir)
	}

	// Snapshot original live BCD testsigning state BEFORE turning testsigning on!
	priorTSOn, priorTSKnown := false, false
	if !opts.SkipBCD {
		if out, err := runCmd("bcdedit.exe", "/enum", "{current}"); err == nil {
			en, _ := ParseBcdTestSigningEnabled(out)
			priorTSOn, priorTSKnown = en, true
		}
	}

	// 1. Synchronously stop any running AnertiaSvc BEFORE disarming HotPack or overwriting binaries
	// so shutdown checkpoint/SaveHotPackLocked cannot race to re-arm BootHotPackArmed=1 or hold
	// sharing locks on System32\anertia-svc.exe across an in-place live upgrade!
	if serr := stopUserServiceAndWait(30 * time.Second); serr != nil {
		return rep, fmt.Errorf("cannot safely upgrade while %s is still running: %w", UserService, serr)
	}

	// Disarm any previously armed Phase-0 HotPack AFTER AnertiaSvc has stopped and BEFORE overwriting
	// driver/service binaries so an in-place live upgrade can never replay pre-upgrade MFT blocks!
	_ = DisarmBootPhase0HotPack()

	if err := copyFileReplaceLocked(sysSrc, filepath.Join(sysRoot, "System32", "drivers", DriverFileName)); err != nil {
		return rep, fmt.Errorf("stage %s failed: %w", DriverFileName, err)
	}
	stageDir := filepath.Join(sysRoot, "System32", "Anertia")
	for _, extra := range []string{InfFileName, CatFileName, CertFileName} {
		p := filepath.Join(pkgDir, extra)
		if _, err := os.Stat(p); err == nil {
			if cerr := copyFile(p, filepath.Join(stageDir, extra)); cerr != nil {
				return rep, fmt.Errorf("stage %s failed: %w", extra, cerr)
			}
		}
	}
	for _, bin := range []string{CtlExeName, SvcExeName} {
		p := filepath.Join(pkgDir, bin)
		if _, err := os.Stat(p); err == nil {
			if cerr := copyFileReplaceLocked(p, filepath.Join(sysRoot, "System32", bin)); cerr != nil {
				return rep, fmt.Errorf("stage %s failed: %w", bin, cerr)
			}
		}
	}

	filters, err := configureSystemHive("SYSTEM", "CurrentControlSet", opts, true, true)
	if err != nil {
		return rep, err
	}
	rep.UpperFiltersNow = filters

	certPath := filepath.Join(pkgDir, CertFileName)
	if _, err := os.Stat(certPath); err == nil {
		if thumb, cerr := injectCertIntoSoftwareHive("SOFTWARE", certPath); cerr == nil {
			rep.CertThumbprint = thumb
		}
	}
	saveInstallAuditMetadata(`SYSTEM\CurrentControlSet`, rep.CertThumbprint, priorTSKnown, priorTSOn)

	// Pre-create & lock down C:\ProgramData\Anertia with explicit SYSTEM+Admin-only Protected DACL!
	dataDir := filepath.Join(rep.TargetRoot+`\`, "ProgramData", "Anertia")
	if os.MkdirAll(dataDir, 0o700) == nil {
		_ = ioctl.LockdownPathSystemAdminOnly(dataDir)
	}

	if !opts.SkipBCD {
		if out, berr := runCmd("bcdedit.exe", "/set", "testsigning", "on"); berr == nil {
			rep.BCDPathsPatched = []string{"LIVE_BCD"}
		} else {
			rep.Warnings = append(rep.Warnings, fmt.Sprintf("bcdedit testsigning on failed (disable Secure Boot if enabled): %s", out))
		}
	}
	return rep, nil
}

// UninstallLive removes Anertia from the currently running Windows 10/11 system (reboot to finish unload).
// Performs complete P0-4 cleanup across CurrentControlSet and every ControlSet*: stops and unregisters
// AnertiaSvc, strips both Class and device-level Enum\STORAGE\Volume\* UpperFilters, verifies zero
// residual registry entries, deletes published OEM INF packages via pnputil, restores SysMain=auto,
// removes ONLY our own test cert thumbprint, deletes CoW/HotPack backing files, and restores PriorTestSigning.
func UninstallLive(disableTestSign bool) (InjectReport, error) {
	var rep InjectReport
	enableBackupRestorePrivileges()

	sysRoot := os.Getenv("SystemRoot")
	if sysRoot == "" {
		sysRoot = `C:\Windows`
	}
	rep.TargetRoot = filepath.VolumeName(sysRoot)

	// 1. Stop AnertiaSvc cleanly and wait so backing-file locks & CoW detach finish cleanly
	if serr := stopUserServiceAndWait(25 * time.Second); serr != nil {
		rep.Warnings = append(rep.Warnings, fmt.Sprintf("stop %s warning: %v", UserService, serr))
	}

	// 2. Discover CurrentControlSet plus every ControlSet* under live HKLM\SYSTEM
	controlSets, err := discoverControlSetsToScrub("SYSTEM", true)
	if err != nil {
		return rep, err
	}
	rep.ControlSet = strings.Join(controlSets, ", ")

	// 3. Capture our own cert thumbprint and original PriorTestSigning state across all ControlSets BEFORE deletion
	fallbackCert := filepath.Join(sysRoot, "System32", "Anertia", CertFileName)
	certThumb, priorTS, priorTSKnown := readInstallAuditMetadataAcrossControlSets("SYSTEM", controlSets, fallbackCert)
	rep.CertThumbprint = certThumb

	// 4. Unregister AnertiaSvc from SCM so services.exe releases its Services\AnertiaSvc handle immediately
	if derr := deleteUserService(); derr != nil {
		rep.Warnings = append(rep.Warnings, fmt.Sprintf("delete SCM service %s warning: %v", UserService, derr))
	}

	// 5. Remove Class & Enum\STORAGE\Volume\* UpperFilters, VSS FilesNotToSnapshot, restore SysMain=2,
	//    and delete service keys across EVERY ControlSet*
	for i, cs := range controlSets {
		filters, cerr := configureSystemHive("SYSTEM", cs, InjectOptions{}, false, true)
		if cerr != nil {
			return rep, fmt.Errorf("clean %s: %w", cs, cerr)
		}
		if i == 0 {
			rep.UpperFiltersNow = filters
		}
	}

	// 6. Fail-closed post-cleanup verification across EVERY ControlSet*
	if verr := verifyControlSetsCleaned("SYSTEM", controlSets, true); verr != nil {
		return rep, verr
	}

	// 7. Remove any published Anertia oem*.inf packages from Windows Driver Store via pnputil.
	//    Win10/11 uses `/enum-drivers` + `/delete-driver <oem> /uninstall /force`;
	//    Win7 SP1 / Win8.1 pnputil.exe only supports `-e` + `-f -d <oem>`.
	enumOut, enumErr := runCmd("pnputil.exe", "/enum-drivers")
	if enumErr != nil {
		if legacyOut, legacyErr := runCmd("pnputil.exe", "-e"); legacyErr == nil {
			enumOut, enumErr = legacyOut, nil
		}
	}
	if enumErr == nil {
		for _, oem := range FindAnertiaOemInfs(enumOut) {
			if dout, derr := runCmd("pnputil.exe", "/delete-driver", oem, "/uninstall", "/force"); derr != nil {
				if lout, lerr := runCmd("pnputil.exe", "-f", "-d", oem); lerr != nil {
					rep.Warnings = append(rep.Warnings, fmt.Sprintf("pnputil delete %s warning: %s (%v); legacy -f -d: %s (%v)", oem, dout, derr, lout, lerr))
				}
			}
		}
	} else {
		rep.Warnings = append(rep.Warnings, fmt.Sprintf("pnputil enumerate drivers warning: %s (%v)", enumOut, enumErr))
	}

	// 8. Restore SysMain service cleanly on live Windows
	_, _ = runCmd("sc.exe", "config", "SysMain", "start=", "auto")
	_, _ = runCmd("sc.exe", "start", "SysMain")

	// 9. Remove ONLY our own AnertiaTest certificate thumbprint from ROOT & TrustedPublisher
	if certThumb != "" {
		if cerr := removeCertFromSoftwareHive("SOFTWARE", certThumb); cerr != nil {
			return rep, fmt.Errorf("remove Anertia cert from SOFTWARE hive: %w", cerr)
		}
	}

	// 10. Delete Anertia backing containers, ML models, relief markers, staged metadata, and System32 binaries
	removeAnertiaBackingFiles(rep.TargetRoot + `\`)
	_ = os.RemoveAll(filepath.Join(sysRoot, "System32", "Anertia"))
	removeOrScheduleDelete(filepath.Join(sysRoot, "System32", SvcExeName))
	removeOrScheduleDelete(filepath.Join(sysRoot, "System32", CtlExeName))
	removeOrScheduleDelete(filepath.Join(sysRoot, "System32", "drivers", DriverFileName))
	for _, oldPat := range []string{
		filepath.Join(sysRoot, "System32", SvcExeName+".old*"),
		filepath.Join(sysRoot, "System32", CtlExeName+".old*"),
		filepath.Join(sysRoot, "System32", "drivers", DriverFileName+".old*"),
	} {
		if matches, gerr := filepath.Glob(oldPat); gerr == nil {
			for _, fp := range matches {
				removeOrScheduleDelete(fp)
			}
		}
	}

	// 11. Restore machine's original testsigning state rather than blindly flipping testsigning off!
	disableTS, preserveNote := ShouldDisableTestSigningOnUninstall(priorTS, priorTSKnown, disableTestSign)
	if preserveNote != "" {
		rep.Warnings = append(rep.Warnings, preserveNote)
	} else if disableTS {
		if _, berr := runCmd("bcdedit.exe", "/set", "testsigning", "off"); berr == nil {
			rep.BCDPathsPatched = []string{"LIVE_BCD"}
		}
	}
	return rep, nil
}

// SetPowerPolicyMode persists PowerPolicyMode (0=Auto, 1=ForceAggressive15s, 2=ForceSafeDesktop3s)
// under HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters and flushes the SYSTEM hive.
func SetPowerPolicyMode(mode uint32) error {
	if mode > PowerPolicyForceSafe3s {
		return fmt.Errorf("invalid PowerPolicyMode %d (want 0..2)", mode)
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return fmt.Errorf("open %s: %w", liveDriverParamsKey, err)
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "PowerPolicyMode", mode); err != nil {
		return err
	}
	_ = regFlushKey(h)
	return nil
}

// GetPowerPolicyMode reads the configured PowerPolicyMode DWORD (default PowerPolicyAuto = 0).
func GetPowerPolicyMode() (uint32, error) {
	h, err := regOpenKey(hkeyLocalMachine, liveDriverParamsKey, keyRead)
	if err != nil {
		return PowerPolicyAuto, err
	}
	defer regCloseKey(h)
	mode := regQueryDword(h, "PowerPolicyMode", PowerPolicyAuto)
	if mode > PowerPolicyForceSafe3s {
		mode = PowerPolicyAuto
	}
	return mode, nil
}

// SetSimulatePowerTier writes SimulatePowerTier (0=Real, 1=BatteryOK, 2=SafeDesktop, 3=LowBatteryWT)
// under HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters for live kernel power-tier testing.
func SetSimulatePowerTier(tier uint32) error {
	if tier > SimPowerTierLowBatteryWT {
		return fmt.Errorf("invalid SimulatePowerTier %d (want 0..3)", tier)
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return fmt.Errorf("open %s: %w", liveDriverParamsKey, err)
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "SimulatePowerTier", tier); err != nil {
		return err
	}
	_ = regFlushKey(h)
	return nil
}

// ArmBootPhase0Cow persists the contiguous physical byte extent of anertia_cow.bin and volume identity
// (BootVolumeBytes + BootNtfsSerial) under Services\Anertia\Parameters and flushes the SYSTEM hive
// so Boot-Start Phase-0 can replay any uncommitted pre-crash CoW journal BEFORE ntfs.sys mounts C:!
func ArmBootPhase0Cow(volumeBytes, ntfsSerial, offset, length uint64) error {
	if volumeBytes == 0 || ntfsSerial == 0 || length < 8*1024*1024 || (length%4096) != 0 {
		return DisarmBootPhase0Cow()
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	_ = regSetQword(h, "BootVolumeBytes", volumeBytes)
	_ = regSetQword(h, "BootNtfsSerial", ntfsSerial)
	_ = regSetQword(h, "BootCowOffset", offset)
	_ = regSetQword(h, "BootCowLength", length)
	if err := regSetDword(h, "BootCowArmed", 1); err != nil {
		return err
	}
	_ = regFlushKey(h)
	return nil
}

// DisarmBootPhase0Cow sets BootCowArmed = 0 and flushes the SYSTEM hive upon clean CoW detach/shutdown.
func DisarmBootPhase0Cow() error {
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "BootCowArmed", 0); err != nil {
		return err
	}
	_ = regFlushKey(h)
	return nil
}

// ArmBootPhase0HotPack persists the contiguous physical byte extent of anertia_hotpack.bin and volume
// identity under Services\Anertia\Parameters and flushes the SYSTEM hive so Boot-Start Phase-0
// streams the HotPack into L1 RAM T2 ~10 seconds before services.exe starts!
func ArmBootPhase0HotPack(volumeBytes, ntfsSerial, offset, length uint64) error {
	if volumeBytes == 0 || ntfsSerial == 0 || length < 8*1024*1024 || (length%4096) != 0 {
		return DisarmBootPhase0HotPack()
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	_ = regSetQword(h, "BootVolumeBytes", volumeBytes)
	_ = regSetQword(h, "BootNtfsSerial", ntfsSerial)
	_ = regSetQword(h, "BootHotPackOffset", offset)
	_ = regSetQword(h, "BootHotPackLength", length)
	if err := regSetDword(h, "BootHotPackArmed", 1); err != nil {
		return err
	}
	_ = regFlushKey(h)
	return nil
}

// DisarmBootPhase0HotPack clears BootHotPackArmed = 0 and flushes the SYSTEM hive.
func DisarmBootPhase0HotPack() error {
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "BootHotPackArmed", 0); err != nil {
		return err
	}
	_ = regFlushKey(h)
	return nil
}
