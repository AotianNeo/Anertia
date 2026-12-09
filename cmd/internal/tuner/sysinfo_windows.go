//go:build windows

package tuner

import (
	"syscall"
	"unsafe"
)

var (
	kernel32Sys                = syscall.NewLazyDLL("kernel32.dll")
	procGetDiskFreeSpaceExW    = kernel32Sys.NewProc("GetDiskFreeSpaceExW")
	procGlobalMemoryStatusEx   = kernel32Sys.NewProc("GlobalMemoryStatusEx")
)

type memoryStatusEx struct {
	Length               uint32
	MemoryLoad           uint32
	TotalPhys            uint64
	AvailPhys            uint64
	TotalPageFile        uint64
	AvailPageFile        uint64
	TotalVirtual         uint64
	AvailVirtual         uint64
	AvailExtendedVirtual uint64
}

func queryDriveFreeBytes(drive string) (uint64, error) {
	dl := normalizeDrive(drive) + `\`
	p, err := syscall.UTF16PtrFromString(dl)
	if err != nil {
		return 0, err
	}
	var freeAvail, totalBytes, totalFree uint64
	r, _, callErr := procGetDiskFreeSpaceExW.Call(
		uintptr(unsafe.Pointer(p)),
		uintptr(unsafe.Pointer(&freeAvail)),
		uintptr(unsafe.Pointer(&totalBytes)),
		uintptr(unsafe.Pointer(&totalFree)),
	)
	if r == 0 {
		return 0, callErr
	}
	return totalFree, nil
}

func queryHostPhysicalRAMBytes() uint64 {
	var ms memoryStatusEx
	ms.Length = uint32(unsafe.Sizeof(ms))
	r, _, _ := procGlobalMemoryStatusEx.Call(uintptr(unsafe.Pointer(&ms)))
	if r == 0 {
		return 0
	}
	return ms.TotalPhys
}
