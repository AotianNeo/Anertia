//go:build windows

package tuner

import (
	"fmt"
	"syscall"
	"time"
	"unsafe"
)

var (
	advapi32SCM            = syscall.NewLazyDLL("advapi32.dll")
	procOpenSCManagerW     = advapi32SCM.NewProc("OpenSCManagerW")
	procOpenServiceW       = advapi32SCM.NewProc("OpenServiceW")
	procCloseServiceHandle = advapi32SCM.NewProc("CloseServiceHandle")
	procQueryServiceStatus = advapi32SCM.NewProc("QueryServiceStatus")
	procStartServiceW      = advapi32SCM.NewProc("StartServiceW")
	procControlService     = advapi32SCM.NewProc("ControlService")
)

const (
	scManagerConnect   = 0x0001
	serviceQueryStatus = 0x0004
	serviceStartAccess = 0x0010
	serviceStopAccess  = 0x0020

	svcStateStopped      = 0x00000001
	svcStateStartPending = 0x00000002
	svcStateStopPending  = 0x00000003
	svcStateRunning      = 0x00000004

	svcControlStop = 0x00000001

	errorServiceAlreadyRunning = syscall.Errno(1056)
	errorServiceNotActive      = syscall.Errno(1062)
)

type scmServiceStatus struct {
	ServiceType             uint32
	CurrentState            uint32
	ControlsAccepted        uint32
	Win32ExitCode           uint32
	ServiceSpecificExitCode uint32
	CheckPoint              uint32
	WaitHint                uint32
}

func openSCMService(name string, access uint32) (scm uintptr, svc uintptr, err error) {
	r1, _, e1 := procOpenSCManagerW.Call(0, 0, uintptr(scManagerConnect))
	if r1 == 0 {
		return 0, 0, fmt.Errorf("OpenSCManager failed: %w", e1)
	}
	namePtr, perr := syscall.UTF16PtrFromString(name)
	if perr != nil {
		procCloseServiceHandle.Call(r1)
		return 0, 0, perr
	}
	r2, _, e2 := procOpenServiceW.Call(r1, uintptr(unsafe.Pointer(namePtr)), uintptr(access))
	if r2 == 0 {
		procCloseServiceHandle.Call(r1)
		return 0, 0, e2
	}
	return r1, r2, nil
}

// IsServiceInstalled checks whether a Windows service is registered in SCM (100% locale-independent).
func IsServiceInstalled(name string) bool {
	scm, svc, err := openSCMService(name, serviceQueryStatus)
	if err != nil {
		return false
	}
	procCloseServiceHandle.Call(svc)
	procCloseServiceHandle.Call(scm)
	return true
}

// StopServiceAndWait sends SERVICE_CONTROL_STOP if running and waits until SERVICE_STOPPED.
func StopServiceAndWait(name string, timeout time.Duration) error {
	scm, svc, err := openSCMService(name, serviceQueryStatus|serviceStopAccess)
	if err != nil {
		return err
	}
	defer procCloseServiceHandle.Call(scm)
	defer procCloseServiceHandle.Call(svc)

	var st scmServiceStatus
	if r, _, qerr := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); r == 0 {
		return fmt.Errorf("QueryServiceStatus(%s) failed: %w", name, qerr)
	}
	if st.CurrentState == svcStateStopped {
		return nil
	}
	if st.CurrentState != svcStateStopPending {
		r, _, cerr := procControlService.Call(svc, uintptr(svcControlStop), uintptr(unsafe.Pointer(&st)))
		if r == 0 && cerr != errorServiceNotActive {
			return fmt.Errorf("ControlService(%s, STOP) failed: %w", name, cerr)
		}
	}

	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if r, _, _ := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); r != 0 {
			if st.CurrentState == svcStateStopped {
				return nil
			}
		}
		time.Sleep(150 * time.Millisecond)
	}
	return fmt.Errorf("timed out waiting for service %s to stop", name)
}

// StartServiceAndWait starts a Windows service via SCM and waits until SERVICE_RUNNING.
func StartServiceAndWait(name string, timeout time.Duration) error {
	scm, svc, err := openSCMService(name, serviceQueryStatus|serviceStartAccess)
	if err != nil {
		return err
	}
	defer procCloseServiceHandle.Call(scm)
	defer procCloseServiceHandle.Call(svc)

	var st scmServiceStatus
	if r, _, _ := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); r != 0 && st.CurrentState == svcStateRunning {
		return nil
	}
	r, _, serr := procStartServiceW.Call(svc, 0, 0)
	if r == 0 && serr != errorServiceAlreadyRunning {
		return fmt.Errorf("StartService(%s) failed: %w", name, serr)
	}

	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if qr, _, _ := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); qr != 0 {
			if st.CurrentState == svcStateRunning {
				return nil
			}
			if st.CurrentState == svcStateStopped && time.Now().Add(timeout-2*time.Second).Before(deadline) {
				// Give it a brief moment in case SCM hasn't transitioned yet
			}
		}
		time.Sleep(150 * time.Millisecond)
	}
	return fmt.Errorf("timed out waiting for service %s to reach RUNNING state", name)
}

func serviceRunning(name string) (bool, error) {
	scm, svc, err := openSCMService(name, serviceQueryStatus)
	if err != nil {
		return false, err
	}
	defer procCloseServiceHandle.Call(scm)
	defer procCloseServiceHandle.Call(svc)
	var st scmServiceStatus
	if r, _, e := procQueryServiceStatus.Call(svc, uintptr(unsafe.Pointer(&st))); r == 0 {
		return false, fmt.Errorf("QueryServiceStatus(%s): %w", name, e)
	}
	return st.CurrentState == svcStateRunning || st.CurrentState == svcStateStartPending, nil
}
