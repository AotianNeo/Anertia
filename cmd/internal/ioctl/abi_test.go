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
	if got := unsafe.Sizeof(CowAttachRequest{}); got != 1040 {
		t.Fatalf("sizeof(CowAttachRequest) = %d, want 1040", got)
	}
	if got := unsafe.Sizeof(HotPackRequest{}); got != 1072 {
		t.Fatalf("sizeof(HotPackRequest) = %d, want 1072", got)
	}
}
