package peinject

import (
	"crypto/sha1"
	"crypto/x509"
	"encoding/binary"
	"encoding/hex"
	"encoding/pem"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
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
	ForceRemoval        bool   // Emergency: remove filter bindings and service keys only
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

// CleanAnertiaStateDir removes disposable state only. Never unlink the CoW
// journal, even if the recovery flag is absent or an older driver cleared it.
func CleanAnertiaStateDir(dataDir string, clearAttrs func(string)) {
	if dataDir == "" {
		return
	}
	removeOne := func(fp string) {
		if clearAttrs != nil {
			clearAttrs(fp)
		}
		_ = os.Remove(fp)
	}
	for _, name := range []string{
		"anertia_hotpack.bin",
		"ml_model.bin",
		".tuned_v1",
		".cow-publication.lock",
		"anertia-svc.log",
	} {
		removeOne(filepath.Join(dataDir, name))
	}
	for _, pat := range []string{
		"ml_model*.bin*",
		"boot_trace_v*.bin",
	} {
		if matches, err := filepath.Glob(filepath.Join(dataDir, pat)); err == nil {
			for _, fp := range matches {
				removeOne(fp)
			}
		}
	}
	if entries, err := os.ReadDir(dataDir); err == nil && len(entries) == 0 {
		if clearAttrs != nil {
			clearAttrs(dataDir)
		}
		_ = os.Remove(dataDir)
	}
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

var (
	oemInfPattern = regexp.MustCompile(`(?i)\boem[0-9]+\.inf\b`)
	blankLineRe   = regexp.MustCompile(`\n[ \t]*\n+`)
)

// NtfsDisableLastAccessValue selects the OS-appropriate DWORD for
// Control\FileSystem\NtfsDisableLastAccessUpdate: preserves Win10 1803+/Win11
// user/system-managed high-bit semantics (0x80000001) only when the hive already
// uses the 0x80000000 bitmask, and writes plain 1 on Win7 SP1 / Win8.1 / pre-1803 hives.
func NtfsDisableLastAccessValue(existing uint32, exists bool) uint32 {
	if exists && (existing&0x80000000) != 0 {
		return 0x80000001
	}
	return 1
}

// isAnertiaDriverText reports whether a pnputil / DISM driver block or line belongs to Anertia.
// Matches Win10/11 `pnputil /enum-drivers` & DISM (`anertia.inf`) as well as Win7/8.1 `pnputil -e`
// output (which omits Original Name and prints `Provider : Anertia Project` / `Signer : Anertia Test ...`
// across all localized Windows languages).
func isAnertiaDriverText(lower string) bool {
	return strings.Contains(lower, "anertia.inf") ||
		strings.Contains(lower, "anertia project") ||
		strings.Contains(lower, "anertia test")
}

// FindAnertiaOemInfs extracts all published `oemN.inf` names associated with Anertia from
// Win10/11 `pnputil /enum-drivers`, Win7/8.1 `pnputil -e`, or `dism /Get-Drivers` output
// (locale-independent across all Windows display languages).
func FindAnertiaOemInfs(pnputilOutput string) []string {
	var found []string
	seen := make(map[string]bool)

	addMatches := func(text string) {
		for _, m := range oemInfPattern.FindAllString(text, -1) {
			oem := strings.ToLower(m)
			if !seen[oem] {
				seen[oem] = true
				found = append(found, oem)
			}
		}
	}

	normalized := strings.ReplaceAll(pnputilOutput, "\r\n", "\n")
	blocks := blankLineRe.Split(normalized, -1)
	for _, blk := range blocks {
		lower := strings.ToLower(blk)
		if !isAnertiaDriverText(lower) {
			continue
		}
		// If a single block contains multiple oem*.inf lines (e.g. tabular DISM output),
		// filter line-by-line so unrelated OEM drivers are never captured.
		lines := strings.Split(blk, "\n")
		oemLines := 0
		for _, ln := range lines {
			if oemInfPattern.MatchString(ln) {
				oemLines++
			}
		}
		if oemLines > 1 {
			for _, ln := range lines {
				if isAnertiaDriverText(strings.ToLower(ln)) {
					addMatches(ln)
				}
			}
			continue
		}
		addMatches(blk)
	}
	return found
}

// isControlSetSubkey reports whether name is a Windows SYSTEM ControlSet* subkey (case-insensitive),
// e.g. ControlSet001, ControlSet002 (excluding CurrentControlSet symlink which is handled explicitly).
func isControlSetSubkey(name string) bool {
	trimmed := strings.TrimSpace(name)
	return len(trimmed) > len("controlset") && strings.HasPrefix(strings.ToLower(trimmed), "controlset")
}

// SelectOfflineControlSet resolves the active boot ControlSet for offline hive injection.
// Windows boots Select\Default first (falling back to Select\Current), and when existingSubkeys
// contains ControlSet* entries, prefers an actually-existing ControlSet before defaulting to ControlSet001.
func SelectOfflineControlSet(selectDefault uint32, hasDefault bool, selectCurrent uint32, hasCurrent bool, existingSubkeys []string) string {
	existingMap := make(map[string]string)
	var existingList []string
	for _, sub := range existingSubkeys {
		if !isControlSetSubkey(sub) {
			continue
		}
		trimmed := strings.TrimSpace(sub)
		low := strings.ToLower(trimmed)
		if _, dup := existingMap[low]; !dup {
			existingMap[low] = trimmed
			existingList = append(existingList, trimmed)
		}
	}
	sort.Slice(existingList, func(i, j int) bool {
		return strings.ToLower(existingList[i]) < strings.ToLower(existingList[j])
	})

	resolveNum := func(n uint32) (string, bool) {
		if n == 0 {
			return "", false
		}
		canon := fmt.Sprintf("ControlSet%03d", n)
		if len(existingMap) == 0 {
			return canon, true
		}
		if orig, ok := existingMap[strings.ToLower(canon)]; ok {
			return orig, true
		}
		return "", false
	}

	if hasDefault {
		if cs, ok := resolveNum(selectDefault); ok {
			return cs
		}
	}
	if hasCurrent {
		if cs, ok := resolveNum(selectCurrent); ok {
			return cs
		}
	}
	if len(existingList) > 0 {
		return existingList[0]
	}
	if hasDefault && selectDefault > 0 {
		return fmt.Sprintf("ControlSet%03d", selectDefault)
	}
	if hasCurrent && selectCurrent > 0 {
		return fmt.Sprintf("ControlSet%03d", selectCurrent)
	}
	return "ControlSet001"
}

// CollectControlSetsToScrub returns every ControlSet key name that uninstall/uninject must scrub,
// deduplicated case-insensitively in deterministic priority order:
// CurrentControlSet (when includeCurrentControlSet is true for live Windows), followed by
// Select\{Default,Current,LastKnownGood} numbers in order, followed by every enumerated ControlSet* subkey.
func CollectControlSetsToScrub(enumSubkeys []string, selectNums []uint32, includeCurrentControlSet bool) []string {
	existingMap := make(map[string]string)
	var existingList []string
	for _, sub := range enumSubkeys {
		if !isControlSetSubkey(sub) {
			continue
		}
		trimmed := strings.TrimSpace(sub)
		low := strings.ToLower(trimmed)
		if _, dup := existingMap[low]; !dup {
			existingMap[low] = trimmed
			existingList = append(existingList, trimmed)
		}
	}
	sort.Slice(existingList, func(i, j int) bool {
		return strings.ToLower(existingList[i]) < strings.ToLower(existingList[j])
	})

	var out []string
	seen := make(map[string]bool)
	add := func(name string) {
		trimmed := strings.TrimSpace(name)
		if trimmed == "" {
			return
		}
		low := strings.ToLower(trimmed)
		if seen[low] {
			return
		}
		seen[low] = true
		out = append(out, trimmed)
	}

	if includeCurrentControlSet {
		add("CurrentControlSet")
	}
	for _, n := range selectNums {
		if n == 0 {
			continue
		}
		canon := fmt.Sprintf("ControlSet%03d", n)
		if orig, ok := existingMap[strings.ToLower(canon)]; ok {
			add(orig)
		} else {
			add(canon)
		}
	}
	for _, cs := range existingList {
		add(cs)
	}
	return out
}

// ContainsFilterFold reports whether list contains filterName (case-insensitive, whitespace-trimmed).
func ContainsFilterFold(list []string, filterName string) bool {
	for _, item := range list {
		if strings.EqualFold(strings.TrimSpace(item), filterName) {
			return true
		}
	}
	return false
}

// ControlSetAuditSnapshot captures post-cleanup registry readback state for one ControlSet
// so uninstall/uninject can perform fail-closed verification before unloading offline hives.
type ControlSetAuditSnapshot struct {
	ControlSet          string
	ClassUpperFilters   []string
	DriverServiceExists bool
	UserServiceExists   bool
	VolumeUpperFilters  map[string][]string // Enum\STORAGE\Volume\<instance> -> UpperFilters values
}

// VerifyControlSetsClean validates post-cleanup snapshots across all scrubbed ControlSets and
// returns the exact surviving registry key paths (prefixed with rootLabel, e.g. `HKLM\AN_OFFLINE_SYS`
// or `HKLM\SYSTEM`) for any residual Anertia entry. An empty slice confirms clean removal.
func VerifyControlSetsClean(rootLabel string, snapshots []ControlSetAuditSnapshot) []string {
	var residuals []string
	for _, snap := range snapshots {
		csPrefix := rootLabel + `\` + snap.ControlSet
		if ContainsFilterFold(snap.ClassUpperFilters, DriverService) {
			residuals = append(residuals, csPrefix+`\Control\Class\`+VolumeClassGUID+`\UpperFilters`)
		}
		if snap.DriverServiceExists {
			residuals = append(residuals, csPrefix+`\Services\`+DriverService)
		}
		if snap.UserServiceExists {
			residuals = append(residuals, csPrefix+`\Services\`+UserService)
		}
		if len(snap.VolumeUpperFilters) > 0 {
			vols := make([]string, 0, len(snap.VolumeUpperFilters))
			for v := range snap.VolumeUpperFilters {
				vols = append(vols, v)
			}
			sort.Strings(vols)
			for _, vol := range vols {
				if ContainsFilterFold(snap.VolumeUpperFilters[vol], DriverService) {
					residuals = append(residuals, csPrefix+`\Enum\STORAGE\Volume\`+vol+`\UpperFilters`)
				}
			}
		}
	}
	return residuals
}
