package peinject

import (
	"crypto/sha1"
	"crypto/x509"
	"encoding/binary"
	"encoding/hex"
	"encoding/pem"
	"fmt"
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
