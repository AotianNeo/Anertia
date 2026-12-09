package tuner

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"
)

func TestEnsurePreallocatedAndSuperblockZero(t *testing.T) {
	tmp := t.TempDir()
	fp := filepath.Join(tmp, CowFileName)

	created, err := EnsurePreallocatedFile(fp, 8)
	if err != nil || !created {
		t.Fatalf("EnsurePreallocatedFile(8) = (%v, %v), want (true, nil)", created, err)
	}
	st, err := os.Stat(fp)
	if err != nil || st.Size() != 8*1024*1024 {
		t.Fatalf("size = %v, err = %v", st, err)
	}

	// sizeMB=0 preserves existing valid >= 8 MiB file without recreating
	created, err = EnsurePreallocatedFile(fp, 0)
	if err != nil || created {
		t.Fatalf("EnsurePreallocatedFile(0) on existing 8 MiB = (%v, %v), want (false, nil)", created, err)
	}

	// EnsurePreallocatedFileAtLeast preserves larger file without truncating
	created, err = EnsurePreallocatedFileAtLeast(fp, 8)
	if err != nil || created {
		t.Fatalf("EnsurePreallocatedFileAtLeast(8) = (%v, %v), want (false, nil)", created, err)
	}

	// Write non-zero header, then ZeroCowSuperblock must wipe first 16 KiB while preserving file size
	if err := os.WriteFile(fp, bytes.Repeat([]byte{0xAA}, 8*1024*1024), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := ZeroCowSuperblock(fp); err != nil {
		t.Fatalf("ZeroCowSuperblock failed: %v", err)
	}
	raw, err := os.ReadFile(fp)
	if err != nil {
		t.Fatal(err)
	}
	if len(raw) != 8*1024*1024 {
		t.Fatalf("len(raw) = %d, want %d", len(raw), 8*1024*1024)
	}
	for i := 0; i < 16*1024; i++ {
		if raw[i] != 0 {
			t.Fatalf("byte %d not zeroed: 0x%02x", i, raw[i])
		}
	}
	if raw[16*1024] != 0xAA {
		t.Fatalf("byte beyond 16 KiB altered: 0x%02x", raw[16*1024])
	}
}

func TestComputeAdaptiveBackingSizes(t *testing.T) {
	const gib = uint64(1024 * 1024 * 1024)

	// 16 GiB RAM + 100 GiB free -> 1024 MiB HotPack, 512 MiB CoW
	if hp, cow := ComputeAdaptiveBackingSizes(16*gib, 100*gib); hp != 1024 || cow != 512 {
		t.Fatalf("16GiB/100GiB got (%d, %d), want (1024, 512)", hp, cow)
	}
	// 15.8 GiB usable RAM (typical BIOS/iGPU carve-out on 16 GB PC) + 30 GiB free -> still >= 14 GiB -> (1024, 512)
	if hp, cow := ComputeAdaptiveBackingSizes(15*gib, 30*gib); hp != 1024 || cow != 512 {
		t.Fatalf("15GiB/30GiB got (%d, %d), want (1024, 512)", hp, cow)
	}
	// 16 GiB RAM but low disk space (18 GiB free < 25 GiB, >= 15 GiB) -> steps down cleanly to (512, 256)
	if hp, cow := ComputeAdaptiveBackingSizes(16*gib, 18*gib); hp != 512 || cow != 256 {
		t.Fatalf("16GiB/18GiB got (%d, %d), want (512, 256)", hp, cow)
	}
	// 12 GiB RAM (Parallels Win11 VM!) + 180 GiB free -> (512, 256)
	if hp, cow := ComputeAdaptiveBackingSizes(12*gib, 180*gib); hp != 512 || cow != 256 {
		t.Fatalf("12GiB/180GiB got (%d, %d), want (512, 256)", hp, cow)
	}
	// 8 GiB RAM + 20 GiB free -> (512, 256)
	if hp, cow := ComputeAdaptiveBackingSizes(8*gib, 20*gib); hp != 512 || cow != 256 {
		t.Fatalf("8GiB/20GiB got (%d, %d), want (512, 256)", hp, cow)
	}
	// 4 GiB RAM or tight disk (8 GiB free) -> conservative (256, 256)
	if hp, cow := ComputeAdaptiveBackingSizes(4*gib, 100*gib); hp != 256 || cow != 256 {
		t.Fatalf("4GiB/100GiB got (%d, %d), want (256, 256)", hp, cow)
	}
	if hp, cow := ComputeAdaptiveBackingSizes(16*gib, 8*gib); hp != 256 || cow != 256 {
		t.Fatalf("16GiB/8GiB got (%d, %d), want (256, 256)", hp, cow)
	}
}

func TestBootTraceRoundTrip(t *testing.T) {
	tmp := t.TempDir()
	tp := filepath.Join(tmp, "boot_trace_v0.bin")
	want := []uint64{12, 99, 1024, 65535}
	if err := SaveBootTraceFile(tp, want); err != nil {
		t.Fatal(err)
	}
	got, err := LoadBootTraceFile(tp)
	if err != nil || len(got) != len(want) {
		t.Fatalf("LoadBootTraceFile = (%v, %v)", got, err)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("got[%d] = %d, want %d", i, got[i], want[i])
		}
	}
}
