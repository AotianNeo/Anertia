package main

import (
	"encoding/binary"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
)

const (
	PEMachineUnknown = uint16(0)
	PEMachineI386    = uint16(0x014C)
	PEMachineAMD64   = uint16(0x8664)
	PEMachineARM64   = uint16(0xAA64)
)

const (
	PowerModeAuto        = uint32(0)
	PowerModeAggressive  = uint32(1)
	PowerModeSafeDesktop = uint32(2)
)

// FormatPEMachine returns a clean user-facing architecture label (no raw hex codes).
func FormatPEMachine(m uint16) string {
	switch m {
	case PEMachineAMD64:
		return "x64"
	case PEMachineARM64:
		return "ARM64"
	case PEMachineI386:
		return "x86"
	default:
		return "Unknown"
	}
}

// ArchMachineForGOARCH maps a Go GOARCH value to the corresponding Windows PE COFF Machine ID.
func ArchMachineForGOARCH(goarch string) uint16 {
	switch strings.ToLower(strings.TrimSpace(goarch)) {
	case "amd64":
		return PEMachineAMD64
	case "arm64":
		return PEMachineARM64
	case "386":
		return PEMachineI386
	default:
		return PEMachineUnknown
	}
}

// InstallerArchMachine returns the Windows PE COFF Machine ID of this Setup binary.
func InstallerArchMachine() uint16 {
	return ArchMachineForGOARCH(runtime.GOARCH)
}

// DetectPEMachine parses the DOS + PE COFF header of an image and returns its 16-bit Machine field.
func DetectPEMachine(raw []byte) (uint16, error) {
	if len(raw) < 0x40 {
		return 0, fmt.Errorf("file too short for DOS header (%d bytes)", len(raw))
	}
	if raw[0] != 'M' || raw[1] != 'Z' {
		return 0, fmt.Errorf("missing MZ signature")
	}
	peOff := binary.LittleEndian.Uint32(raw[0x3C:0x40])
	if peOff > uint32(len(raw))-6 {
		return 0, fmt.Errorf("PE header offset 0x%X beyond buffer (%d bytes)", peOff, len(raw))
	}
	if raw[peOff] != 'P' || raw[peOff+1] != 'E' || raw[peOff+2] != 0 || raw[peOff+3] != 0 {
		return 0, fmt.Errorf("missing PE\\0\\0 signature at 0x%X", peOff)
	}
	mach := binary.LittleEndian.Uint16(raw[peOff+4 : peOff+6])
	return mach, nil
}

// DetectFilePEMachine reads the first 4 KiB of path and returns its PE COFF Machine ID.
func DetectFilePEMachine(path string) (uint16, error) {
	f, err := os.Open(path)
	if err != nil {
		return 0, err
	}
	defer f.Close()
	buf := make([]byte, 4096)
	n, rerr := io.ReadFull(f, buf)
	if rerr != nil && rerr != io.ErrUnexpectedEOF && rerr != io.EOF {
		return 0, rerr
	}
	return DetectPEMachine(buf[:n])
}

// ExtractTargetPath strips UI display annotations like "C:  ·  Windows ARM64"
// and trailing slashes on bare drive roots ("C:\" -> "C:") while preserving directory roots
// such as "C:\FakeWinPEImage".
func ExtractTargetPath(comboText string) string {
	s := strings.TrimSpace(comboText)
	if idx := strings.Index(s, "  ["); idx > 0 {
		s = strings.TrimSpace(s[:idx])
	}
	if idx := strings.Index(s, "  ·"); idx > 0 {
		s = strings.TrimSpace(s[:idx])
	}
	s = strings.TrimRight(s, `\/`)
	if len(s) == 1 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) {
		s += ":"
	}
	if len(s) == 2 && s[1] == ':' {
		return strings.ToUpper(s)
	}
	return s
}

// IsDriveRootPath reports whether cleanPath is a 2-character Windows drive root ("C:".."Z:").
func IsDriveRootPath(cleanPath string) bool {
	if len(cleanPath) != 2 || cleanPath[1] != ':' {
		return false
	}
	c := cleanPath[0]
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
}

// OfflineTargetInfo summarizes an offline Windows root (drive root or mounted/staged folder).
type OfflineTargetInfo struct {
	CleanRoot         string
	IsDriveRoot       bool
	HasSystemHive     bool
	HasSoftwareHive   bool
	HasNtoskrnl       bool
	IsHiveOnlyStaging bool
	TargetMachine     uint16
	InstallerMachine  uint16
	ArchMismatch      bool
	ProbeErr          error
}

// InspectOfflineTarget checks <root>\Windows\System32\config\SYSTEM and ntoskrnl.exe PE Machine.
func InspectOfflineTarget(rawTarget string, installerMachine uint16) OfflineTargetInfo {
	clean := ExtractTargetPath(rawTarget)
	info := OfflineTargetInfo{
		CleanRoot:        clean,
		IsDriveRoot:      IsDriveRootPath(clean),
		InstallerMachine: installerMachine,
	}
	if clean == "" {
		return info
	}

	rootFS := clean
	if info.IsDriveRoot {
		rootFS = clean + string(filepath.Separator)
	}

	sysHive := filepath.Join(rootFS, "Windows", "System32", "config", "SYSTEM")
	swHive := filepath.Join(rootFS, "Windows", "System32", "config", "SOFTWARE")
	ntosPath := filepath.Join(rootFS, "Windows", "System32", "ntoskrnl.exe")

	if st, err := os.Stat(sysHive); err == nil && !st.IsDir() {
		info.HasSystemHive = true
	}
	if st, err := os.Stat(swHive); err == nil && !st.IsDir() {
		info.HasSoftwareHive = true
	}
	if st, err := os.Stat(ntosPath); err == nil && !st.IsDir() {
		info.HasNtoskrnl = true
		mach, merr := DetectFilePEMachine(ntosPath)
		if merr != nil {
			info.ProbeErr = merr
		} else {
			info.TargetMachine = mach
			if installerMachine != 0 && mach != 0 && mach != installerMachine {
				info.ArchMismatch = true
			}
		}
	}

	if info.HasSystemHive && !info.HasNtoskrnl {
		info.IsHiveOnlyStaging = true
	}
	return info
}

// ValidateForInjectLocalized returns a localized actionable error if the target is missing a
// Windows SYSTEM hive or has a cross-architecture ntoskrnl.exe mismatch.
func (t OfflineTargetInfo) ValidateForInjectLocalized(str uiStrings) error {
	if t.CleanRoot == "" {
		return fmt.Errorf("%s", str.errMissingTarget)
	}
	if !t.HasSystemHive {
		return fmt.Errorf(str.errMissingHive, t.CleanRoot)
	}
	if t.ArchMismatch {
		return fmt.Errorf(str.errArchMismatchFmt, FormatPEMachine(t.TargetMachine), FormatPEMachine(t.InstallerMachine))
	}
	return nil
}

// ValidateForInject validates using the default English strings.
func (t OfflineTargetInfo) ValidateForInject() error {
	return t.ValidateForInjectLocalized(getStrings(LangEN))
}

// CLIOptions allows optional pre-selection or automated GUI test execution while still
// rendering the real native Win32 installer window.
type CLIOptions struct {
	Mode               string // "", "live", "offline"
	Target             string // Offline target root, e.g. "C:" or "C:\FakeWinPEImage"
	Lang               string // "", "en", "zh-CN", "zh-TW", "ja", "ko"
	Theme              string // "", "light", "dark"
	PowerMode          uint32 // 0=auto, 1=aggressive, 2=safe-desktop
	HasPowerMode       bool
	ForceAllDisks      bool
	CacheNonSystem     bool
	SkipBCD            bool
	DisableTestSigning bool
	AutoInstall        bool
	AutoUninstall      bool
	AutoCloseMs        int
	LogFile            string
	NoElevate          bool
}

// ParsePowerModeFlag parses "auto" (0), "aggressive" (1), or "safe-desktop" (2).
func ParsePowerModeFlag(val string) (uint32, error) {
	switch strings.ToLower(strings.TrimSpace(val)) {
	case "0", "auto":
		return PowerModeAuto, nil
	case "1", "aggressive", "perf", "performance":
		return PowerModeAggressive, nil
	case "2", "safe", "safe-desktop", "safedesktop":
		return PowerModeSafeDesktop, nil
	default:
		return 0, fmt.Errorf("unknown power mode %q (expected auto|aggressive|safe-desktop)", val)
	}
}

// ParseCLIOptions parses optional command-line arguments without failing on unknown Windows shell flags.
func ParseCLIOptions(args []string) (CLIOptions, error) {
	var opts CLIOptions
	for i := 0; i < len(args); i++ {
		arg := strings.TrimSpace(args[i])
		if arg == "" {
			continue
		}
		key, val, hasEq := strings.Cut(arg, "=")
		nextVal := func() (string, error) {
			if hasEq {
				return val, nil
			}
			if i+1 < len(args) {
				i++
				return args[i], nil
			}
			return "", fmt.Errorf("missing value for %s", key)
		}

		switch key {
		case "--mode", "-mode":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			v = strings.ToLower(strings.TrimSpace(v))
			if v != "live" && v != "offline" {
				return opts, fmt.Errorf("invalid --mode %q (expected live or offline)", v)
			}
			opts.Mode = v
		case "--target", "-target":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			opts.Target = v
		case "--lang", "-lang":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			norm, ok := NormalizeLangCode(v)
			if !ok {
				return opts, fmt.Errorf("invalid --lang %q (expected en|zh-CN|zh-TW|ja|ko)", v)
			}
			opts.Lang = norm
		case "--theme", "-theme":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			v = strings.ToLower(strings.TrimSpace(v))
			if v != "light" && v != "dark" {
				return opts, fmt.Errorf("invalid --theme %q (expected light or dark)", v)
			}
			opts.Theme = v
		case "--power-mode", "-power-mode":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			pm, err := ParsePowerModeFlag(v)
			if err != nil {
				return opts, err
			}
			opts.PowerMode = pm
			opts.HasPowerMode = true
		case "--force-all-disks", "-force-all-disks":
			opts.ForceAllDisks = true
		case "--cache-non-system-disks", "--cache-non-system":
			opts.CacheNonSystem = true
		case "--skip-bcd", "-skip-bcd":
			opts.SkipBCD = true
		case "--disable-testsigning":
			opts.DisableTestSigning = true
		case "--auto-install":
			opts.AutoInstall = true
		case "--auto-uninstall":
			opts.AutoUninstall = true
		case "--auto-close-ms":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			ms, err := strconv.Atoi(v)
			if err != nil || ms < 0 {
				return opts, fmt.Errorf("invalid --auto-close-ms %q", v)
			}
			opts.AutoCloseMs = ms
		case "--log-file":
			v, err := nextVal()
			if err != nil {
				return opts, err
			}
			opts.LogFile = v
		case "--no-elevate":
			opts.NoElevate = true
		}
	}
	return opts, nil
}
