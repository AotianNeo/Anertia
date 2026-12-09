package main

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

func makeMinimalPE(machine uint16) []byte {
	buf := make([]byte, 256)
	buf[0] = 'M'
	buf[1] = 'Z'
	binary.LittleEndian.PutUint32(buf[0x3C:0x40], 0x80)
	buf[0x80] = 'P'
	buf[0x81] = 'E'
	buf[0x82] = 0
	buf[0x83] = 0
	binary.LittleEndian.PutUint16(buf[0x84:0x86], machine)
	return buf
}

func TestDetectPEMachine(t *testing.T) {
	for _, tc := range []struct {
		name string
		mach uint16
	}{
		{"x64", PEMachineAMD64},
		{"arm64", PEMachineARM64},
		{"x86", PEMachineI386},
	} {
		got, err := DetectPEMachine(makeMinimalPE(tc.mach))
		if err != nil {
			t.Fatalf("%s: unexpected error: %v", tc.name, err)
		}
		if got != tc.mach {
			t.Fatalf("%s: got 0x%04X, want 0x%04X", tc.name, got, tc.mach)
		}
	}

	if _, err := DetectPEMachine([]byte("not-a-pe")); err == nil {
		t.Fatal("expected error on invalid PE buffer")
	}
}

func TestExtractTargetPathAndDriveRoot(t *testing.T) {
	cases := []struct {
		in        string
		wantClean string
		wantDrive bool
	}{
		{"c", "C:", true},
		{"C:", "C:", true},
		{`d:\`, "D:", true},
		{`C:  [Windows 11 ARM64 (0xAA64)]`, "C:", true},
		{`C:\FakeWinPEImage\`, `C:\FakeWinPEImage`, false},
		{`D:\MountedWIM  [ARM64]`, `D:\MountedWIM`, false},
	}
	for _, tc := range cases {
		got := ExtractTargetPath(tc.in)
		if got != tc.wantClean {
			t.Errorf("ExtractTargetPath(%q) = %q, want %q", tc.in, got, tc.wantClean)
		}
		if IsDriveRootPath(got) != tc.wantDrive {
			t.Errorf("IsDriveRootPath(%q) = %v, want %v", got, IsDriveRootPath(got), tc.wantDrive)
		}
	}
}

func TestInspectOfflineTargetArchGuardAndStaging(t *testing.T) {
	tmp := t.TempDir()

	// 1. Empty folder -> invalid
	emptyInfo := InspectOfflineTarget(tmp, PEMachineARM64)
	if err := emptyInfo.ValidateForInject(); err == nil {
		t.Fatal("expected error for directory missing SYSTEM hive")
	}

	// 2. Hive-only staging folder (e.g. C:\FakeWinPEImage\Windows\System32\config\SYSTEM) -> valid staging
	cfgDir := filepath.Join(tmp, "Windows", "System32", "config")
	if err := os.MkdirAll(cfgDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(cfgDir, "SYSTEM"), []byte("regf-stub"), 0o644); err != nil {
		t.Fatal(err)
	}
	stageInfo := InspectOfflineTarget(tmp, PEMachineARM64)
	if !stageInfo.HasSystemHive || !stageInfo.IsHiveOnlyStaging {
		t.Fatalf("expected hive-only staging detection, got %+v", stageInfo)
	}
	if err := stageInfo.ValidateForInject(); err != nil {
		t.Fatalf("expected hive-only staging to pass validation: %v", err)
	}

	// 3. Matching ARM64 ntoskrnl.exe -> valid
	ntosPath := filepath.Join(tmp, "Windows", "System32", "ntoskrnl.exe")
	if err := os.WriteFile(ntosPath, makeMinimalPE(PEMachineARM64), 0o644); err != nil {
		t.Fatal(err)
	}
	matchInfo := InspectOfflineTarget(tmp, PEMachineARM64)
	if matchInfo.ArchMismatch || matchInfo.TargetMachine != PEMachineARM64 {
		t.Fatalf("expected matching ARM64 ntoskrnl, got %+v", matchInfo)
	}
	if err := matchInfo.ValidateForInject(); err != nil {
		t.Fatalf("expected matching arch to pass: %v", err)
	}

	// 4. Cross-arch mismatch (x64 Setup vs ARM64 ntoskrnl.exe) -> blocked!
	mismatchInfo := InspectOfflineTarget(tmp, PEMachineAMD64)
	if !mismatchInfo.ArchMismatch {
		t.Fatalf("expected ArchMismatch=true when installer=x64 and target=ARM64")
	}
	if err := mismatchInfo.ValidateForInject(); err == nil {
		t.Fatal("expected ValidateForInject to block cross-architecture injection")
	}
}

func TestParseCLIOptionsAndStubPayload(t *testing.T) {
	opts, err := ParseCLIOptions([]string{
		"--mode=offline",
		`--target=C:\FakeWinPEImage`,
		"--power-mode=safe-desktop",
		"--force-all-disks",
		"--auto-install",
		"--auto-close-ms=1200",
	})
	if err != nil {
		t.Fatalf("ParseCLIOptions failed: %v", err)
	}
	if opts.Mode != "offline" || opts.Target != `C:\FakeWinPEImage` || !opts.HasPowerMode || opts.PowerMode != PowerModeSafeDesktop {
		t.Fatalf("unexpected parsed options: %+v", opts)
	}
	if !opts.ForceAllDisks || !opts.AutoInstall || opts.AutoCloseMs != 1200 {
		t.Fatalf("unexpected boolean/int flags: %+v", opts)
	}

	// On clean git checkout (only stub.txt in payload/), HasEmbeddedPayload returns false without compile failure.
	ok, sz := HasEmbeddedPayload()
	if ok && sz < MinEmbeddedSysSize {
		t.Fatalf("inconsistent HasEmbeddedPayload: ok=%v sz=%d", ok, sz)
	}
}
