package tuner

import (
	"bytes"
	"errors"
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

func TestU05_PrepareCowResizeOrPreserveProtectsPreCrashJournal(t *testing.T) {
	dir := t.TempDir()

	// 1. Existing 4 KiB-aligned container >= autoMB (8 MiB + 4 KiB, NOT an exact 1 MiB multiple!)
	//    MUST skip EnsurePreallocatedFile so O_TRUNC never wipes an unrecovered pre-crash CoW journal!
	cow1 := filepath.Join(dir, "cow_non_mib.bin")
	if err := os.WriteFile(cow1, make([]byte, 8*1024*1024+4096), 0o600); err != nil {
		t.Fatal(err)
	}
	skip, targetMB, err := prepareCowResizeOrPreserve(cow1, 8, false, func() error {
		t.Fatal("recoverBeforeResize should not be called when container >= autoMB")
		return nil
	})
	if err != nil || !skip || targetMB != 0 {
		t.Fatalf("non-1MiB 4KiB-aligned >= autoMB got (skip=%v, targetMB=%d, err=%v), want (true, 0, nil)", skip, targetMB, err)
	}

	// 2. Smaller existing container (< autoMB) where recovery fails MUST return error and NEVER O_TRUNC!
	cow2 := filepath.Join(dir, "cow_small.bin")
	if err := os.WriteFile(cow2, make([]byte, 8*1024*1024), 0o600); err != nil {
		t.Fatal(err)
	}
	wantErr := errors.New("destage failed")
	skip, targetMB, err = prepareCowResizeOrPreserve(cow2, 16, false, func() error {
		return wantErr
	})
	if !errors.Is(err, wantErr) || skip {
		t.Fatalf("failed recovery must abort resize: got (skip=%v, targetMB=%d, err=%v)", skip, targetMB, err)
	}

	// 3. Smaller existing container (< autoMB) where recovery succeeds cleanly upgrades to autoMB.
	recovered := false
	skip, targetMB, err = prepareCowResizeOrPreserve(cow2, 16, false, func() error {
		recovered = true
		return nil
	})
	if err != nil || skip || targetMB != 16 || !recovered {
		t.Fatalf("successful recovery upgrade got (skip=%v, targetMB=%d, recovered=%v, err=%v)", skip, targetMB, recovered, err)
	}
}
