package ioctl

import (
	"testing"
	"unsafe"
)

func TestIoctlCodesAndABISizes(t *testing.T) {
	if IoctlGetGlobalStatus != 0x80556000 {
		t.Fatalf("IoctlGetGlobalStatus = 0x%08x, want 0x80556000", IoctlGetGlobalStatus)
	}
	if IoctlHotPackLoad != 0x8055A024 {
		t.Fatalf("IoctlHotPackLoad = 0x%08x, want 0x8055A024", IoctlHotPackLoad)
	}
	if got := unsafe.Sizeof(GlobalStatus{}); got != 64 {
		t.Fatalf("sizeof(GlobalStatus) = %d, want 64", got)
	}
	if got := unsafe.Sizeof(VolumeInfo{}); got != 176 {
		t.Fatalf("sizeof(VolumeInfo) = %d, want 176", got)
	}
	if got := unsafe.Sizeof(VolumeList{}); got != 8+16*176 {
		t.Fatalf("sizeof(VolumeList) = %d, want %d", got, 8+16*176)
	}
	if got := unsafe.Sizeof(CowAttachRequest{}); got != 1048 {
		t.Fatalf("sizeof(CowAttachRequest) = %d, want 1048", got)
	}
	if off := unsafe.Offsetof(CowAttachRequest{}.Flags); off != 12 {
		t.Fatalf("offsetof(CowAttachRequest.Flags) = %d, want 12", off)
	}
	if off := unsafe.Offsetof(CowAttachRequest{}.BackingFileHandle); off != 16 {
		t.Fatalf("offsetof(CowAttachRequest.BackingFileHandle) = %d, want 16", off)
	}
	if off := unsafe.Offsetof(CowAttachRequest{}.Extents); off != 24 {
		t.Fatalf("offsetof(CowAttachRequest.Extents) = %d, want 24", off)
	}
	if VolFlagCowPinned != (1 << 9) {
		t.Fatalf("VolFlagCowPinned = 0x%x, want 0x%x", VolFlagCowPinned, 1<<9)
	}
	if VolFlagSystemBoot != (1 << 10) {
		t.Fatalf("VolFlagSystemBoot = 0x%x, want 0x%x", VolFlagSystemBoot, 1<<10)
	}
	if VolFlagSystemDisk != (1 << 11) {
		t.Fatalf("VolFlagSystemDisk = 0x%x, want 0x%x", VolFlagSystemDisk, 1<<11)
	}
	if VolFlagEarlyCowReplayed != (1 << 12) ||
		VolFlagEarlyHotPackLoaded != (1 << 13) ||
		VolFlagPowerBatteryOK != (1 << 14) ||
		VolFlagPowerSafeDesktop != (1 << 15) ||
		VolFlagPowerLowBatteryWT != (1 << 16) {
		t.Fatalf("Phase-0 / Power VolFlags mismatch")
	}
	if CowAttachAutoDetachOnClose != (1 << 0) {
		t.Fatalf("CowAttachAutoDetachOnClose = 0x%x, want 0x1", CowAttachAutoDetachOnClose)
	}
	if got := unsafe.Sizeof(HotPackRequest{}); got != 1072 {
		t.Fatalf("sizeof(HotPackRequest) = %d, want 1072", got)
	}
}
