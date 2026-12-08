//go:build windows

package main

import (
	"sync"
	"syscall"
	"unsafe"
)

var (
	advapi32                        = syscall.NewLazyDLL("advapi32.dll")
	procStartServiceCtrlDispatcherW = advapi32.NewProc("StartServiceCtrlDispatcherW")
	procRegisterServiceCtrlHandlerE = advapi32.NewProc("RegisterServiceCtrlHandlerExW")
	procSetServiceStatus            = advapi32.NewProc("SetServiceStatus")
)

const (
	serviceWin32OwnProcess     = 0x00000010
	serviceStartPending        = 0x00000002
	serviceStopPending         = 0x00000003
	serviceRunning             = 0x00000004
	serviceStopped             = 0x00000001
	serviceAcceptStop          = 0x00000001
	serviceAcceptShutdown      = 0x00000004
	serviceAcceptPreshutdown   = 0x00000100
	serviceControlStop         = 0x00000001
	serviceControlShutdown     = 0x00000005
	serviceControlPreshutdown  = 0x0000000F
)

type serviceTableEntry struct {
	ServiceName *uint16
	ServiceProc uintptr
}

type serviceStatus struct {
	ServiceType             uint32
	CurrentState            uint32
	ControlsAccepted        uint32
	Win32ExitCode           uint32
	ServiceSpecificExitCode uint32
	CheckPoint              uint32
	WaitHint                uint32
}

var (
	gSvcName    string
	gSvcRunner  func(<-chan struct{})
	gSvcHandle  uintptr
	gStopCh     chan struct{}
	gStopOnce   sync.Once
)

func setSvcState(state, accepted, waitHint uint32) {
	if gSvcHandle == 0 {
		return
	}
	st := serviceStatus{
		ServiceType:      serviceWin32OwnProcess,
		CurrentState:     state,
		ControlsAccepted: accepted,
		WaitHint:         waitHint,
	}
	procSetServiceStatus.Call(gSvcHandle, uintptr(unsafe.Pointer(&st)))
}

func ctrlHandlerEx(control, eventType uint32, eventData, ctx uintptr) uintptr {
	switch control {
	case serviceControlStop, serviceControlShutdown, serviceControlPreshutdown:
		setSvcState(serviceStopPending, 0, 15000)
		gStopOnce.Do(func() { close(gStopCh) })
		return 0
	default:
		return 0
	}
}

func svcMain(argc uint32, argv **uint16) uintptr {
	namePtr, _ := syscall.UTF16PtrFromString(gSvcName)
	h, _, _ := procRegisterServiceCtrlHandlerE.Call(
		uintptr(unsafe.Pointer(namePtr)),
		syscall.NewCallback(ctrlHandlerEx),
		0,
	)
	gSvcHandle = h
	setSvcState(serviceStartPending, 0, 5000)

	gStopCh = make(chan struct{})
	setSvcState(serviceRunning, serviceAcceptStop|serviceAcceptShutdown|serviceAcceptPreshutdown, 0)
	if gSvcRunner != nil {
		gSvcRunner(gStopCh)
	}
	setSvcState(serviceStopped, 0, 0)
	return 0
}

func runAsWindowsService(name string, runner func(<-chan struct{})) error {
	gSvcName = name
	gSvcRunner = runner
	namePtr, err := syscall.UTF16PtrFromString(name)
	if err != nil {
		return err
	}
	table := [2]serviceTableEntry{
		{ServiceName: namePtr, ServiceProc: syscall.NewCallback(svcMain)},
		{},
	}
	r, _, callErr := procStartServiceCtrlDispatcherW.Call(uintptr(unsafe.Pointer(&table[0])))
	if r == 0 {
		return callErr
	}
	return nil
}
