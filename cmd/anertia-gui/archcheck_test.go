package main

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"reflect"
	"strings"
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

	for _, bad := range [][]byte{
		nil,
		[]byte("short"),
		[]byte("NOT_MZ_" + strings.Repeat("A", 128)),
		func() []byte {
			b := make([]byte, 128)
			b[0], b[1] = 'M', 'Z'
			binary.LittleEndian.PutUint32(b[0x3C:0x40], 0xFFFFFF00) // OOB e_lfanew
			return b
		}(),
		func() []byte {
			b := make([]byte, 256)
			b[0], b[1] = 'M', 'Z'
			binary.LittleEndian.PutUint32(b[0x3C:0x40], 0x80)
			copy(b[0x80:], "BAD!")
			return b
		}(),
	} {
		if _, err := DetectPEMachine(bad); err == nil {
			t.Fatalf("expected error on malformed PE buffer (len=%d)", len(bad))
		}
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
		{`C:  ·  Windows ARM64`, "C:", true},
		{`C:  [Windows 11 ARM64]`, "C:", true},
		{`C:\FakeWinPEImage\`, `C:\FakeWinPEImage`, false},
		{`D:\MountedWIM  ·  ARM64`, `D:\MountedWIM`, false},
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

// T-G05: Cross-architecture guard (x64 vs ARM64 vs x86), hive-only staging, and malformed ntoskrnl handling.
func TestTG05OfflineTargetArchGuardMatrix(t *testing.T) {
	tmp := t.TempDir()

	// 1. Empty directory -> rejected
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

	ntosPath := filepath.Join(tmp, "Windows", "System32", "ntoskrnl.exe")

	// 3. Full cross-architecture matrix
	matrix := []struct {
		targetMach    uint16
		installerMach uint16
		wantBlocked   bool
	}{
		{PEMachineARM64, PEMachineARM64, false},
		{PEMachineAMD64, PEMachineAMD64, false},
		{PEMachineARM64, PEMachineAMD64, true},
		{PEMachineAMD64, PEMachineARM64, true},
		{PEMachineI386, PEMachineAMD64, true},
		{PEMachineI386, PEMachineARM64, true},
	}
	for _, tc := range matrix {
		if err := os.WriteFile(ntosPath, makeMinimalPE(tc.targetMach), 0o644); err != nil {
			t.Fatal(err)
		}
		info := InspectOfflineTarget(tmp, tc.installerMach)
		if info.ArchMismatch != tc.wantBlocked {
			t.Fatalf("target=%s installer=%s: ArchMismatch=%v, want %v",
				FormatPEMachine(tc.targetMach), FormatPEMachine(tc.installerMach), info.ArchMismatch, tc.wantBlocked)
		}
		for _, entry := range SupportedLangs {
			err := info.ValidateForInjectLocalized(getStrings(entry.Code))
			if tc.wantBlocked && err == nil {
				t.Fatalf("lang=%s target=%s installer=%s: expected mismatch error",
					entry.Code, FormatPEMachine(tc.targetMach), FormatPEMachine(tc.installerMach))
			}
			if !tc.wantBlocked && err != nil {
				t.Fatalf("lang=%s target=%s installer=%s: unexpected error: %v",
					entry.Code, FormatPEMachine(tc.targetMach), FormatPEMachine(tc.installerMach), err)
			}
		}
	}

	// 4. Truncated/corrupt ntoskrnl.exe must record ProbeErr without crashing
	if err := os.WriteFile(ntosPath, []byte("corrupt-kernel"), 0o644); err != nil {
		t.Fatal(err)
	}
	corruptInfo := InspectOfflineTarget(tmp, PEMachineARM64)
	if !corruptInfo.HasNtoskrnl || corruptInfo.ProbeErr == nil {
		t.Fatalf("expected ProbeErr on corrupt ntoskrnl.exe, got %+v", corruptInfo)
	}
}

func countFormatVerbs(s string) int {
	n := 0
	for i := 0; i < len(s); i++ {
		if s[i] == '%' {
			if i+1 < len(s) && s[i+1] == '%' {
				i++
				continue
			}
			n++
		}
	}
	return n
}

// T-G04: Exhaustive 5-locale i18n verification:
//   - 0 empty strings across all 5 locales (en, zh-CN, zh-TW, ja, ko)
//   - 0 legacy brand strings
//   - 0 raw internal kernel/registry jargon leaked into user-facing UI strings
//   - identical format-verb arity across all 5 locales
//   - accurate Windows LANGID auto-detection and CLI tag normalization
func TestTG04I18nFiveLocalesCompletenessAndHygiene(t *testing.T) {
	langCases := []struct {
		winID uint16
		want  string
	}{
		{0x0409, LangEN},   // en-US
		{0x0809, LangEN},   // en-GB
		{0x0804, LangZhCN}, // zh-CN
		{0x1004, LangZhCN}, // zh-SG
		{0x0404, LangZhTW}, // zh-TW
		{0x0C04, LangZhTW}, // zh-HK
		{0x1404, LangZhTW}, // zh-MO
		{0x0411, LangJA},   // ja-JP
		{0x0412, LangKO},   // ko-KR
		{0x0407, LangEN},   // de-DE -> English fallback
		{0x040C, LangEN},   // fr-FR -> English fallback
	}
	for _, tc := range langCases {
		if got := DetectLangFromWinLangID(tc.winID); got != tc.want {
			t.Errorf("DetectLangFromWinLangID(0x%04X) = %q, want %q", tc.winID, got, tc.want)
		}
	}

	normCases := map[string]string{
		"en":      LangEN,
		"en_US":   LangEN,
		"zh":      LangZhCN,
		"zh-Hans": LangZhCN,
		"zh-CN":   LangZhCN,
		"zh-TW":   LangZhTW,
		"zh-HK":   LangZhTW,
		"ja":      LangJA,
		"ja-JP":   LangJA,
		"ko":      LangKO,
		"ko_KR":   LangKO,
	}
	for raw, want := range normCases {
		got, ok := NormalizeLangCode(raw)
		if !ok || got != want {
			t.Errorf("NormalizeLangCode(%q) = (%q, %v), want (%q, true)", raw, got, ok, want)
		}
	}
	if _, ok := NormalizeLangCode("xx-INVALID"); ok {
		t.Error("expected NormalizeLangCode to reject invalid code")
	}

	// Banned legacy & raw internal kernel/registry strings that must never appear in UI copy
	bannedTokens := []string{
		"iron" + "cache",
		"powerpolicymode",
		"forceenableonalldisks",
		"cachenonsystemdisks",
		"honorappflush",
		"0xaa64",
		"0x8664",
		"0x014c",
		"irp_mn_",
		"fsctl_",
		"ioctl_",
		"mark_handle_",
		"hklm\\",
		"upperfilters",
		"anercow1",
		"anerhot1",
		"deployment topology",
	}

	enVal := reflect.ValueOf(getStrings(LangEN))
	typ := enVal.Type()

	if len(SupportedLangs) != 5 {
		t.Fatalf("expected 5 supported languages, got %d", len(SupportedLangs))
	}

	for _, entry := range SupportedLangs {
		if UIFontForLang(entry.Code) == "" {
			t.Fatalf("empty UI font for %s", entry.Code)
		}
		s := getStrings(entry.Code)
		v := reflect.ValueOf(s)
		for i := 0; i < v.NumField(); i++ {
			fieldName := typ.Field(i).Name
			text := v.Field(i).String()
			if strings.TrimSpace(text) == "" {
				t.Errorf("locale %s has empty uiStrings.%s", entry.Code, fieldName)
			}
			lower := strings.ToLower(text)
			for _, bad := range bannedTokens {
				if strings.Contains(lower, bad) {
					t.Errorf("locale %s uiStrings.%s contains forbidden jargon/legacy token %q: %q",
						entry.Code, fieldName, bad, text)
				}
			}
			enVerbs := countFormatVerbs(enVal.Field(i).String())
			gotVerbs := countFormatVerbs(text)
			if enVerbs != gotVerbs {
				t.Errorf("locale %s uiStrings.%s format verb count=%d != English count=%d (%q)",
					entry.Code, fieldName, gotVerbs, enVerbs, text)
			}
		}
	}

	// Ensure FormatPEMachine never leaks raw hex for known architectures
	for _, mach := range []uint16{PEMachineAMD64, PEMachineARM64, PEMachineI386} {
		if strings.Contains(strings.ToLower(FormatPEMachine(mach)), "0x") {
			t.Errorf("FormatPEMachine(0x%04X) leaked raw hex: %q", mach, FormatPEMachine(mach))
		}
	}
}

func TestEmbeddedSysoResourcesPresent(t *testing.T) {
	for _, tc := range []struct {
		file    string
		machine uint16
	}{
		{"rsrc_windows_amd64.syso", PEMachineAMD64},
		{"rsrc_windows_arm64.syso", PEMachineARM64},
	} {
		raw, err := os.ReadFile(tc.file)
		if err != nil {
			t.Fatalf("missing generated PE resource file %s: %v", tc.file, err)
		}
		if len(raw) < 2048 {
			t.Fatalf("%s unexpectedly small (%d bytes)", tc.file, len(raw))
		}
		gotMach := binary.LittleEndian.Uint16(raw[0:2])
		if gotMach != tc.machine {
			t.Fatalf("%s COFF machine 0x%04X != 0x%04X", tc.file, gotMach, tc.machine)
		}
		if !strings.Contains(string(raw), `<assemblyIdentity version="`+appVersion+`.0"`) {
			t.Fatalf("%s is stale, regenerate both resources with go run ./anertia-gui/genrsrc -out ./anertia-gui", tc.file)
		}
		if !strings.Contains(string(raw), "Microsoft.Windows.Common-Controls") {
			t.Fatalf("%s missing Common-Controls v6 manifest", tc.file)
		}
		if !strings.Contains(string(raw), "PerMonitorV2") {
			t.Fatalf("%s missing PerMonitorV2 DPI awareness manifest", tc.file)
		}
		if !strings.Contains(string(raw), "{35138b9a-5d96-4fbd-8e2d-a2440225f93a}") {
			t.Fatalf("%s missing Windows 7 supportedOS compatibility GUID", tc.file)
		}
	}
}

func TestParseCLIOptionsAndStubPayload(t *testing.T) {
	opts, err := ParseCLIOptions([]string{
		"--mode=offline",
		`--target=C:\FakeWinPEImage`,
		"--lang=zh-CN",
		"--theme=light",
		"--power-mode=safe-desktop",
		"--force-all-disks",
		"--auto-install",
		"--auto-close-ms=1200",
	})
	if err != nil {
		t.Fatalf("ParseCLIOptions failed: %v", err)
	}
	if opts.Mode != "offline" || opts.Target != `C:\FakeWinPEImage` || opts.Lang != LangZhCN || opts.Theme != "light" {
		t.Fatalf("unexpected parsed options: %+v", opts)
	}
	if !opts.HasPowerMode || opts.PowerMode != PowerModeSafeDesktop || !opts.ForceAllDisks || !opts.AutoInstall || opts.AutoCloseMs != 1200 {
		t.Fatalf("unexpected parsed options: %+v", opts)
	}

	ok, sz := HasEmbeddedPayload()
	if ok && sz < MinEmbeddedSysSize {
		t.Fatalf("inconsistent HasEmbeddedPayload: ok=%v sz=%d", ok, sz)
	}
	if !ok {
		_, _, cleanup, rerr := ResolveOrUnpackPayload(PEMachineAMD64)
		cleanup()
		if rerr == nil {
			t.Fatal("expected error when no embedded or sibling driver payload exists")
		}
		for _, r := range rerr.Error() {
			if r > 127 {
				t.Fatalf("ResolveOrUnpackPayload fallback error must be ASCII English, got %q", rerr.Error())
			}
		}
	}
}
