package peinject

import (
	"crypto/sha1"
	"crypto/x509"
	"encoding/binary"
	"encoding/hex"
	"encoding/pem"
	"fmt"
	"regexp"
	"strings"
)

const (
	VolumeClassGUID     = `{71A27CDD-812A-11D0-BEC7-08002BE2092F}`
	DriverService    = "Anertia"
	UserService      = "AnertiaSvc"
	DriverFileName   = "anertia.sys"
	InfFileName         = "anertia.inf"
	CatFileName         = "anertia.cat"
	CertFileName        = "AnertiaTest.cer"
	CtlExeName          = "anertia-ctl.exe"
	SvcExeName          = "anertia-svc.exe"
	CertPropSHA1Hash    = uint32(3)
	CertPropCert        = uint32(32)

	// PowerPolicyMode registry values (HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters\PowerPolicyMode)
	PowerPolicyAuto            = uint32(0) // Auto: Battery/UPS >=25% -> 15s, No-battery Desktop -> 3s, Low-Bat <25% -> 0ms WT
	PowerPolicyForceAggressive = uint32(1) // Force 15s aggressive defer-write (except low-battery emergency)
	PowerPolicyForceSafe3s     = uint32(2) // Force 3s safe desktop defer-write

	// SimulatePowerTier live test overrides (Parameters\SimulatePowerTier)
	SimPowerTierReal         = uint32(0) // Use real hardware battery/AC telemetry
	SimPowerTierBatteryOK    = uint32(1) // Simulate AC / UPS / Battery >= 25% (15000 ms)
	SimPowerTierSafeDesktop  = uint32(2) // Simulate Desktop without UPS/Battery (3000 ms)
	SimPowerTierLowBatteryWT = uint32(3) // Simulate Low Battery < 25% on DC (instant flush + 0 ms Write-Through)
)

type InjectOptions struct {
	TargetRoot          string // e.g. "C:" or staging directory (empty = auto-detect applied Windows image!)
	PackageDir          string // Directory containing anertia.sys, .inf, .cat, .cer, .exe
	SkipBCD             bool   // Skip bcdedit testsigning enable (set true if commercially EV/WHQL signed)
	SkipService         bool   // Only inject boot-start kernel driver without companion HotPack/CoW service
	SkipDism            bool   // Skip DISM /Add-Driver step and use direct offline hive registration only
	DeferWriteMs        uint32 // Default 15000 ms
	PowerPolicyMode     uint32 // 0 = Auto (default), 1 = ForceAggressive15s, 2 = ForceSafeDesktop3s
	ForceAllDisks       bool   // Debug/VM flag: accelerate even non-rotational virtual disks on the system disk
	CacheNonSystemDisks bool   // Default false (0): strictly cache only partitions on SystemDiskNumber
	DisableTestSign     bool   // Used by Uninject: also turn off testsigning in BCD
}

type InjectReport struct {
	TargetRoot       string
	ControlSet       string
	DismApplied      bool
	CertThumbprint   string
	BCDPathsPatched  []string
	UpperFiltersNow  []string
	Warnings         []string
}

// MergeUpperFilters safely adds or removes filterName from a Windows REG_MULTI_SZ UpperFilters list,
// preserving all existing system volume filters (e.g. volsnap, fvevol, rdyboost) without duplication.
func MergeUpperFilters(existing []string, filterName string, add bool) []string {
	out := make([]string, 0, len(existing)+1)
	for _, s := range existing {
		trimmed := strings.TrimSpace(s)
		if trimmed == "" {
			continue
		}
		if strings.EqualFold(trimmed, filterName) {
			continue
		}
		out = append(out, trimmed)
	}
	if add {
		out = append(out, filterName)
	}
	return out
}

// ParseCertDER accepts either raw DER bytes or PEM-encoded certificate bytes and returns validated DER bytes.
func ParseCertDER(raw []byte) ([]byte, error) {
	if len(raw) == 0 {
		return nil, fmt.Errorf("empty certificate data")
	}
	der := raw
	if block, _ := pem.Decode(raw); block != nil {
		der = block.Bytes
	}
	if _, err := x509.ParseCertificate(der); err != nil {
		return nil, fmt.Errorf("invalid X.509 certificate: %w", err)
	}
	return der, nil
}

// BuildWinCertBlob encodes an X.509 certificate into Microsoft's serialized registry store Blob format
// used under HKLM\SOFTWARE\Microsoft\SystemCertificates\{ROOT,TrustedPublisher}\Certificates\<SHA1>\Blob.
func BuildWinCertBlob(rawCert []byte) (blob []byte, thumbprint string, err error) {
	der, err := ParseCertDER(rawCert)
	if err != nil {
		return nil, "", err
	}
	sum := sha1.Sum(der)
	thumbprint = strings.ToUpper(hex.EncodeToString(sum[:]))

	// Each serialized CryptoAPI property record is:
	//   uint32 PropID | uint32 Reserved(1) | uint32 DataLen | byte[DataLen]
	totalLen := (12 + len(sum)) + (12 + len(der))
	blob = make([]byte, 0, totalLen)

	var hdr [12]byte
	// Property 1: CERT_SHA1_HASH_PROP_ID (3)
	binary.LittleEndian.PutUint32(hdr[0:4], CertPropSHA1Hash)
	binary.LittleEndian.PutUint32(hdr[4:8], 1)
	binary.LittleEndian.PutUint32(hdr[8:12], uint32(len(sum)))
	blob = append(blob, hdr[:]...)
	blob = append(blob, sum[:]...)

	// Property 2: CERT_CERT_PROP_ID (32)
	binary.LittleEndian.PutUint32(hdr[0:4], CertPropCert)
	binary.LittleEndian.PutUint32(hdr[4:8], 1)
	binary.LittleEndian.PutUint32(hdr[8:12], uint32(len(der)))
	blob = append(blob, hdr[:]...)
	blob = append(blob, der...)

	return blob, thumbprint, nil
}

// EncodeMultiSZ encodes strings into Windows UTF-16LE REG_MULTI_SZ raw bytes (double NUL terminated).
func EncodeMultiSZ(items []string) []byte {
	var u16 []uint16
	for _, s := range items {
		if s == "" {
			continue
		}
		for _, r := range s {
			if r <= 0xFFFF {
				u16 = append(u16, uint16(r))
			}
		}
		u16 = append(u16, 0)
	}
	if len(u16) == 0 {
		u16 = append(u16, 0)
	}
	u16 = append(u16, 0)
	out := make([]byte, len(u16)*2)
	for i, v := range u16 {
		binary.LittleEndian.PutUint16(out[i*2:i*2+2], v)
	}
	return out
}

// DecodeMultiSZ decodes Windows UTF-16LE REG_MULTI_SZ raw bytes into Go strings.
func DecodeMultiSZ(raw []byte) []string {
	if len(raw) < 2 {
		return nil
	}
	var out []string
	var cur []rune
	for i := 0; i+1 < len(raw); i += 2 {
		ch := binary.LittleEndian.Uint16(raw[i : i+2])
		if ch == 0 {
			if len(cur) > 0 {
				out = append(out, string(cur))
				cur = cur[:0]
			}
		} else {
			cur = append(cur, rune(ch))
		}
	}
	if len(cur) > 0 {
		out = append(out, string(cur))
	}
	return out
}

// NormalizeDriveRoot cleans inputs like "c", "C:", "C:\", or staging directories like "c:\FakeWinPEImage\".
func NormalizeDriveRoot(raw string) string {
	s := strings.TrimSpace(raw)
	s = strings.TrimRight(s, `\/`)
	if len(s) == 0 {
		return ""
	}
	if len(s) == 1 {
		return strings.ToUpper(s) + ":"
	}
	if len(s) >= 2 && s[1] == ':' {
		return strings.ToUpper(s[:1]) + s[1:]
	}
	return s
}

// ParsePowerPolicyMode parses CLI/GUI power policy names ("auto", "aggressive", "safe-desktop") into 0..2.
func ParsePowerPolicyMode(raw string) (uint32, error) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "", "auto", "0":
		return PowerPolicyAuto, nil
	case "aggressive", "force-aggressive", "15s", "1":
		return PowerPolicyForceAggressive, nil
	case "safe-desktop", "safe", "desktop", "3s", "2":
		return PowerPolicyForceSafe3s, nil
	default:
		return 0, fmt.Errorf("invalid power mode %q (valid: auto, aggressive, safe-desktop)", raw)
	}
}

func FormatPowerPolicyMode(mode uint32) string {
	switch mode {
	case PowerPolicyAuto:
		return "auto (Battery/UPS 15s | No-Battery Desktop 3s | Low-Bat <25% 0ms WT)"
	case PowerPolicyForceAggressive:
		return "aggressive (15000 ms defer-write)"
	case PowerPolicyForceSafe3s:
		return "safe-desktop (3000 ms defer-write)"
	default:
		return fmt.Sprintf("mode(%d)", mode)
	}
}

// ParseSimulatePowerTier parses power-sim tier names ("real", "battery-ok", "safe-desktop", "low-battery") into 0..3.
func ParseSimulatePowerTier(raw string) (uint32, error) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "real", "hardware", "off", "none", "0":
		return SimPowerTierReal, nil
	case "battery-ok", "battery", "ac", "ups", "1":
		return SimPowerTierBatteryOK, nil
	case "safe-desktop", "desktop", "no-battery", "2":
		return SimPowerTierSafeDesktop, nil
	case "low-battery", "low", "emergency", "wt", "write-through", "3":
		return SimPowerTierLowBatteryWT, nil
	default:
		return 0, fmt.Errorf("invalid power-sim tier %q (valid: real, battery-ok, safe-desktop, low-battery)", raw)
	}
}

func FormatSimulatePowerTier(tier uint32) string {
	switch tier {
	case SimPowerTierReal:
		return "real (live ZwPowerInformation hardware telemetry)"
	case SimPowerTierBatteryOK:
		return "battery-ok (simulated AC/UPS/Battery >= 25% -> 15000 ms POWER_BATTERY_OK)"
	case SimPowerTierSafeDesktop:
		return "safe-desktop (simulated no-battery desktop -> 3000 ms POWER_SAFE_DESKTOP)"
	case SimPowerTierLowBatteryWT:
		return "low-battery (simulated DC < 25% -> emergency flush + 0 ms POWER_LOW_BATTERY_WT)"
	default:
		return fmt.Sprintf("tier(%d)", tier)
	}
}

// FilesNotToSnapshotEntries returns the REG_MULTI_SZ exclusion rules registered under
// HKLM\SYSTEM\CurrentControlSet\Control\BackupRestore\FilesNotToSnapshot to prevent volsnap.sys
// shadow-copy double write amplification on Anertia backing containers.
func FilesNotToSnapshotEntries() []string {
	return []string{
		`C:\ProgramData\Anertia\anertia_cow.bin`,
		`C:\ProgramData\Anertia\anertia_hotpack.bin`,
		`$AllVolumes$\.Anertia\*.bin`,
	}
}

// PlanDeviceUpperFiltersScrub computes the post-uninstall UpperFilters list for a single
// Enum\STORAGE\Volume\<instance> subkey while preserving all unrelated storage filters.
// If removing filterName empties the list, deleteVal=true signals deleting the UpperFilters value.
func PlanDeviceUpperFiltersScrub(existing []string, filterName string) (updated []string, changed bool, deleteVal bool) {
	hasTarget := false
	for _, item := range existing {
		if strings.EqualFold(strings.TrimSpace(item), filterName) {
			hasTarget = true
			break
		}
	}
	if !hasTarget {
		return existing, false, false
	}
	updated = MergeUpperFilters(existing, filterName, false)
	return updated, true, len(updated) == 0
}

// ShouldDisableTestSigningOnUninstall decides whether uninstall should turn testsigning off,
// strictly honoring saved PriorTestSigning so pre-existing developer/VM testsigning=on is never broken.
func ShouldDisableTestSigningOnUninstall(priorTS uint32, priorKnown bool, disableTestSignFlag bool) (disable bool, preserveNote string) {
	if priorKnown && priorTS != 0 {
		return false, "Preserved pre-existing testsigning=on (PriorTestSigning=1)"
	}
	if (priorKnown && priorTS == 0) || (!priorKnown && disableTestSignFlag) {
		return true, ""
	}
	return false, ""
}

// IsValidSHA1Thumbprint validates a 40-character hexadecimal SHA-1 certificate thumbprint
// so uninstall can NEVER construct a malformed or parent-deleting registry path.
func IsValidSHA1Thumbprint(thumb string) bool {
	if len(thumb) != 40 {
		return false
	}
	for i := 0; i < len(thumb); i++ {
		c := thumb[i]
		isHex := (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')
		if !isHex {
			return false
		}
	}
	return true
}

// CertStoreSubkeysForThumbprint returns ONLY the exact ROOT and TrustedPublisher registry subkeys
// for our validated 40-hex-char AnertiaTest SHA-1 thumbprint (returns nil for any invalid input).
func CertStoreSubkeysForThumbprint(hivePrefix string, thumb string) []string {
	t := strings.ToUpper(strings.TrimSpace(thumb))
	if !IsValidSHA1Thumbprint(t) {
		return nil
	}
	return []string{
		hivePrefix + `\Microsoft\SystemCertificates\ROOT\Certificates\` + t,
		hivePrefix + `\Microsoft\SystemCertificates\TrustedPublisher\Certificates\` + t,
	}
}

// ParseBcdTestSigningEnabled inspects `bcdedit /enum` output (English or localized Windows)
// and reports whether `testsigning` is currently enabled.
func ParseBcdTestSigningEnabled(bcdOutput string) (enabled bool, found bool) {
	for _, line := range strings.Split(bcdOutput, "\n") {
		fields := strings.Fields(strings.TrimSpace(line))
		if len(fields) < 2 {
			continue
		}
		if !strings.EqualFold(fields[0], "testsigning") {
			continue
		}
		val := strings.ToLower(fields[1])
		switch val {
		case "yes", "on", "true", "1", "是":
			return true, true
		case "no", "off", "false", "0", "否":
			return false, true
		default:
			return false, true
		}
	}
	return false, false
}

var oemInfPattern = regexp.MustCompile(`(?i)\boem[0-9]+\.inf\b`)

// FindAnertiaOemInfs extracts all published `oemN.inf` names associated with `anertia.inf`
// from `pnputil /enum-drivers` output (locale-independent across all Windows display languages).
func FindAnertiaOemInfs(pnputilOutput string) []string {
	var found []string
	seen := make(map[string]bool)

	normalized := strings.ReplaceAll(pnputilOutput, "\r\n", "\n")
	blocks := strings.Split(normalized, "\n\n")
	for _, blk := range blocks {
		lower := strings.ToLower(blk)
		if !strings.Contains(lower, "anertia.inf") {
			continue
		}
		for _, m := range oemInfPattern.FindAllString(blk, -1) {
			oem := strings.ToLower(m)
			if !seen[oem] {
				seen[oem] = true
				found = append(found, oem)
			}
		}
	}
	return found
}
