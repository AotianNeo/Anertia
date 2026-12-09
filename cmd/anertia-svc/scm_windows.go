//go:build windows

package main

import (
	"sync"
	"syscall"
	"time"
	"unsafe"
)

var (
	advapi32                        = syscall.NewLazyDLL("advapi32.dll")
	procStartServiceCtrlDispatcherW = advapi32.NewProc("StartServiceCtrlDispatcherW")
	procRegisterServiceCtrlHandlerE = advapi32.NewProc("RegisterServiceCtrlHandlerExW")
	procSetServiceStatus            = advapi32.NewProc("SetServiceStatus")
)

const (
	serviceWin32OwnProcess    = 0x00000010
	serviceStartPending       = 0x00000002
	serviceStopPending        = 0x00000003
	serviceRunning            = 0x00000004
	serviceStopped            = 0x00000001
	serviceAcceptStop         = 0x00000001
	serviceAcceptShutdown     = 0x00000004
	serviceAcceptPreshutdown  = 0x00000100
	serviceControlStop        = 0x00000001
	serviceControlShutdown    = 0x00000005
	serviceControlPreshutdown = 0x0000000F

	stopPendingWaitHintMs = 30000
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
	gSvcName       string
	gSvcRunner     func(<-chan struct{})
	gSvcHandle     uintptr
	gStateMu       sync.Mutex
	gStopCh        chan struct{}
	gStoppedDone   chan struct{}
	gHeartbeatDone chan struct{}
	gStopOnce      sync.Once
)

func setSvcState(state, accepted, checkPoint, waitHint uint32) {
	gStateMu.Lock()
	defer gStateMu.Unlock()
	if gSvcHandle == 0 {
		return
	}
	st := serviceStatus{
		ServiceType:      serviceWin32OwnProcess,
		CurrentState:     state,
		ControlsAccepted: accepted,
		CheckPoint:       checkPoint,
		WaitHint:         waitHint,
	}
	procSetServiceStatus.Call(gSvcHandle, uintptr(unsafe.Pointer(&st)))
}

func ctrlHandlerEx(control, eventType uint32, eventData, ctx uintptr) uintptr {
	switch control {
	case serviceControlStop, serviceControlShutdown, serviceControlPreshutdown:
		gStopOnce.Do(func() {
			setSvcState(serviceStopPending, 0, 1, stopPendingWaitHintMs)
			hbDone := make(chan struct{})
			gHeartbeatDone = hbDone
			// Increment CheckPoint every 1s with WaitHint=30000ms while HotPack seal & CoW destage flush on slow HDDs!
			go func() {
				defer close(hbDone)
				ticker := time.NewTicker(time.Second)
				defer ticker.Stop()
				cp := uint32(1)
				for {
					select {
					case <-gStoppedDone:
						return
					case <-ticker.C:
						cp++
						setSvcState(serviceStopPending, 0, cp, stopPendingWaitHintMs)
					}
				}
			}()
			close(gStopCh)
		})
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
	setSvcState(serviceStartPending, 0, 1, 10000)

	gStopCh = make(chan struct{})
	gStoppedDone = make(chan struct{})
	gHeartbeatDone = nil
	setSvcState(serviceRunning, serviceAcceptStop|serviceAcceptShutdown|serviceAcceptPreshutdown, 0, 0)
	if gSvcRunner != nil {
		gSvcRunner(gStopCh)
	}
	close(gStoppedDone)
	if hbDone := gHeartbeatDone; hbDone != nil {
		<-hbDone
	}
	setSvcState(serviceStopped, 0, 0, 0)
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
