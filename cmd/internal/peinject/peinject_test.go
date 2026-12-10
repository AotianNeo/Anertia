package peinject

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/binary"
	"math/big"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

func TestVolumeClassGUIDMatchesWindowsAndINF(t *testing.T) {
	const wantGUID = `{71A27CDD-812A-11D0-BEC7-08002BE2092F}`
	if VolumeClassGUID != wantGUID {
		t.Fatalf("VolumeClassGUID = %q, want %q (GUID_DEVCLASS_VOLUME)", VolumeClassGUID, wantGUID)
	}
	if DriverService != "Anertia" || UserService != "AnertiaSvc" || DriverFileName != "anertia.sys" {
		t.Fatalf("unexpected Anertia constants: %s / %s / %s", DriverService, UserService, DriverFileName)
	}
	infPath := filepath.Join("..", "..", "..", "driver", "anertia.inf")
	if raw, err := os.ReadFile(infPath); err == nil {
		if !strings.Contains(strings.ToUpper(string(raw)), strings.ToUpper(VolumeClassGUID)) {
			t.Fatalf("driver/anertia.inf does not contain ClassGuid %s", VolumeClassGUID)
		}
	}
}

func TestMergeUpperFilters(t *testing.T) {
	got := MergeUpperFilters([]string{"volsnap", "rdyboost"}, DriverService, true)
	want := []string{"volsnap", "rdyboost", "Anertia"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("add got %v, want %v", got, want)
	}

	// Idempotent dedup
	got2 := MergeUpperFilters([]string{"volsnap", "anertia", "fvevol"}, DriverService, true)
	want2 := []string{"volsnap", "fvevol", "Anertia"}
	if !reflect.DeepEqual(got2, want2) {
		t.Fatalf("dedup got %v, want %v", got2, want2)
	}

	// Clean remove preserves all stock Windows volume filters!
	got3 := MergeUpperFilters(want2, DriverService, false)
	want3 := []string{"volsnap", "fvevol"}
	if !reflect.DeepEqual(got3, want3) {
		t.Fatalf("remove got %v, want %v", got3, want3)
	}
}

func TestMultiSZRoundTrip(t *testing.T) {
	in := []string{"volsnap", "Anertia"}
	raw := EncodeMultiSZ(in)
	out := DecodeMultiSZ(raw)
	if !reflect.DeepEqual(out, in) {
		t.Fatalf("roundtrip got %v, want %v", out, in)
	}
}

func TestBuildWinCertBlob(t *testing.T) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "Anertia Test Root CA"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	blob, thumb, err := BuildWinCertBlob(der)
	if err != nil {
		t.Fatal(err)
	}
	if len(thumb) != 40 {
		t.Fatalf("thumbprint len = %d, want 40", len(thumb))
	}
	if gotProp := binary.LittleEndian.Uint32(blob[0:4]); gotProp != CertPropSHA1Hash {
		t.Fatalf("prop1 = %d, want %d", gotProp, CertPropSHA1Hash)
	}
	if gotLen := binary.LittleEndian.Uint32(blob[8:12]); gotLen != 20 {
		t.Fatalf("sha1 len = %d, want 20", gotLen)
	}
	if gotProp2 := binary.LittleEndian.Uint32(blob[32:36]); gotProp2 != CertPropCert {
		t.Fatalf("prop2 = %d, want %d", gotProp2, CertPropCert)
	}
	if gotDerLen := binary.LittleEndian.Uint32(blob[40:44]); int(gotDerLen) != len(der) {
		t.Fatalf("der len = %d, want %d", gotDerLen, len(der))
	}
}

func TestPowerPolicyAndSimTierParsers(t *testing.T) {
	if m, err := ParsePowerPolicyMode("auto"); err != nil || m != PowerPolicyAuto {
		t.Fatalf("ParsePowerPolicyMode(auto) = (%d, %v)", m, err)
	}
	if m, err := ParsePowerPolicyMode("aggressive"); err != nil || m != PowerPolicyForceAggressive {
		t.Fatalf("ParsePowerPolicyMode(aggressive) = (%d, %v)", m, err)
	}
	if m, err := ParsePowerPolicyMode("safe-desktop"); err != nil || m != PowerPolicyForceSafe3s {
		t.Fatalf("ParsePowerPolicyMode(safe-desktop) = (%d, %v)", m, err)
	}
	if _, err := ParsePowerPolicyMode("bogus"); err == nil {
		t.Fatal("expected error for invalid power mode")
	}

	cases := map[string]uint32{
		"real":         SimPowerTierReal,
		"battery-ok":   SimPowerTierBatteryOK,
		"safe-desktop": SimPowerTierSafeDesktop,
		"low-battery":  SimPowerTierLowBatteryWT,
	}
	for in, want := range cases {
		got, err := ParseSimulatePowerTier(in)
		if err != nil || got != want {
			t.Fatalf("ParseSimulatePowerTier(%q) = (%d, %v), want %d", in, got, err, want)
		}
	}
	if _, err := ParseSimulatePowerTier("invalid-tier"); err == nil {
		t.Fatal("expected error for invalid power-sim tier")
	}

	if got := NormalizeDriveRoot(`c:\FakeWinPEImage\`); got != `C:\FakeWinPEImage` {
		t.Fatalf("NormalizeDriveRoot(staging) = %q, want %q", got, `C:\FakeWinPEImage`)
	}
	if got := NormalizeDriveRoot(`c`); got != `C:` {
		t.Fatalf("NormalizeDriveRoot(c) = %q, want C:", got)
	}
}

func TestUninstallParsersAndVssEntries(t *testing.T) {
	// English & zh-CN bcdedit testsigning detection
	if en, ok := ParseBcdTestSigningEnabled("identifier {current}\ntestsigning             Yes\n"); !ok || !en {
		t.Fatalf("expected English Yes -> (true, true), got (%v, %v)", en, ok)
	}
	if en, ok := ParseBcdTestSigningEnabled("identifier {current}\ntestsigning             是\n"); !ok || !en {
		t.Fatalf("expected zh-CN 是 -> (true, true), got (%v, %v)", en, ok)
	}
	if en, ok := ParseBcdTestSigningEnabled("identifier {current}\ntestsigning             No\n"); !ok || en {
		t.Fatalf("expected No -> (false, true), got (%v, %v)", en, ok)
	}
	if en, ok := ParseBcdTestSigningEnabled("identifier {current}\nnointegritychecks       No\n"); ok || en {
		t.Fatalf("expected absent -> (false, false), got (%v, %v)", en, ok)
	}

	// Locale-independent pnputil /enum-drivers oem*.inf parsing
	samplePnp := "Published Name:     oem12.inf\r\nOriginal Name:      other.inf\r\n\r\n" +
		"发布名称:           oem27.inf\r\n原始名称:           anertia.inf\r\n提供程序名称:       Anertia\r\n\r\n" +
		"Published Name:     OEM31.INF\r\nOriginal Name:      ANERTIA.INF\r\n"
	oems := FindAnertiaOemInfs(samplePnp)
	if !reflect.DeepEqual(oems, []string{"oem27.inf", "oem31.inf"}) {
		t.Fatalf("FindAnertiaOemInfs = %v, want [oem27.inf oem31.inf]", oems)
	}

	vss := FilesNotToSnapshotEntries()
	if len(vss) < 2 || !strings.Contains(vss[0], "anertia_cow.bin") || !strings.Contains(vss[1], "anertia_hotpack.bin") {
		t.Fatalf("unexpected FilesNotToSnapshotEntries: %v", vss)
	}
}

func TestTG01_MultiInstanceVolumeScrubPriorTestSigningCertAndVSS(t *testing.T) {
	// 1. Multi-instance Enum\STORAGE\Volume\*\UpperFilters scrub preserving unrelated filters
	instances := map[string][]string{
		`Volume{1111-boot}`:   {"volsnap", "Anertia", "fvevol"},
		`Volume{2222-only}`:   {"anertia"},
		`Volume{3333-clean}`:  {"volsnap", "rdyboost"},
		`Volume{4444-multi}`:  {"PartMgr", "Anertia", "volsnap", "ANERTIA"},
	}
	u1, ch1, del1 := PlanDeviceUpperFiltersScrub(instances[`Volume{1111-boot}`], DriverService)
	if !ch1 || del1 || !reflect.DeepEqual(u1, []string{"volsnap", "fvevol"}) {
		t.Fatalf("boot instance scrub = (%v, changed=%v, del=%v), want ([volsnap fvevol], true, false)", u1, ch1, del1)
	}
	u2, ch2, del2 := PlanDeviceUpperFiltersScrub(instances[`Volume{2222-only}`], DriverService)
	if !ch2 || !del2 || len(u2) != 0 {
		t.Fatalf("sole-filter instance scrub = (%v, changed=%v, del=%v), want ([], true, true)", u2, ch2, del2)
	}
	u3, ch3, del3 := PlanDeviceUpperFiltersScrub(instances[`Volume{3333-clean}`], DriverService)
	if ch3 || del3 || !reflect.DeepEqual(u3, []string{"volsnap", "rdyboost"}) {
		t.Fatalf("clean instance must remain untouched: (%v, changed=%v, del=%v)", u3, ch3, del3)
	}
	u4, ch4, del4 := PlanDeviceUpperFiltersScrub(instances[`Volume{4444-multi}`], DriverService)
	if !ch4 || del4 || !reflect.DeepEqual(u4, []string{"PartMgr", "volsnap"}) {
		t.Fatalf("multi-filter dedup scrub = (%v, changed=%v, del=%v), want ([PartMgr volsnap], true, false)", u4, ch4, del4)
	}

	// 2. PriorTestSigning preserve vs restore matrix
	if dis, note := ShouldDisableTestSigningOnUninstall(1, true, true); dis || note == "" {
		t.Fatalf("PriorTestSigning=1 must NEVER turn testsigning off even with flag=true: (%v, %q)", dis, note)
	}
	if dis, note := ShouldDisableTestSigningOnUninstall(1, true, false); dis || note == "" {
		t.Fatalf("PriorTestSigning=1 must preserve testsigning=on: (%v, %q)", dis, note)
	}
	if dis, note := ShouldDisableTestSigningOnUninstall(0, true, false); !dis || note != "" {
		t.Fatalf("PriorTestSigning=0 must restore testsigning=off: (%v, %q)", dis, note)
	}
	if dis, _ := ShouldDisableTestSigningOnUninstall(0, false, false); dis {
		t.Fatal("unknown PriorTestSigning with disableFlag=false must not disable testsigning")
	}
	if dis, _ := ShouldDisableTestSigningOnUninstall(0, false, true); !dis {
		t.Fatal("unknown PriorTestSigning with disableFlag=true must honor explicit flag")
	}

	// 3. InstalledCertThumbprint-only cleanup (rejects empty, short, non-hex, traversal!)
	validThumb := "3bdb18b7acd8972697be9737f8cb965805aa2db0"
	keys := CertStoreSubkeysForThumbprint("SOFTWARE", validThumb)
	wantKeys := []string{
		`SOFTWARE\Microsoft\SystemCertificates\ROOT\Certificates\3BDB18B7ACD8972697BE9737F8CB965805AA2DB0`,
		`SOFTWARE\Microsoft\SystemCertificates\TrustedPublisher\Certificates\3BDB18B7ACD8972697BE9737F8CB965805AA2DB0`,
	}
	if !reflect.DeepEqual(keys, wantKeys) {
		t.Fatalf("CertStoreSubkeysForThumbprint = %v, want %v", keys, wantKeys)
	}
	for _, bad := range []string{"", "1234", strings.Repeat("G", 40), `..\ROOT\Certificates\AAAAAAAAAAAAAAAAAAAA`} {
		if got := CertStoreSubkeysForThumbprint("SOFTWARE", bad); len(got) != 0 {
			t.Fatalf("malformed thumbprint %q must return nil, got %v", bad, got)
		}
	}

	// 4. FilesNotToSnapshot add/remove preserves all stock Windows entries while toggling Anertia
	vssReg := map[string][]string{
		"Pagefile":    {`\pagefile.sys`},
		"Hibernation": {`\hiberfil.sys`},
	}
	vssReg[DriverService] = DecodeMultiSZ(EncodeMultiSZ(FilesNotToSnapshotEntries()))
	if len(vssReg[DriverService]) != 3 || vssReg[DriverService][0] != `C:\ProgramData\Anertia\anertia_cow.bin` {
		t.Fatalf("unexpected encoded/decoded FilesNotToSnapshot[Anertia]: %v", vssReg[DriverService])
	}
	delete(vssReg, DriverService)
	if _, exists := vssReg[DriverService]; exists {
		t.Fatal("Anertia entry was not removed from FilesNotToSnapshot")
	}
	if !reflect.DeepEqual(vssReg["Pagefile"], []string{`\pagefile.sys`}) ||
		!reflect.DeepEqual(vssReg["Hibernation"], []string{`\hiberfil.sys`}) {
		t.Fatalf("stock Windows FilesNotToSnapshot entries damaged: %v", vssReg)
	}
}

func TestU06_CleanAnertiaStateDirRemovesAllStateAndMarkerFiles(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "ProgramData", "Anertia")
	if err := os.MkdirAll(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	files := []string{
		"anertia_cow.bin",
		"anertia_hotpack.bin",
		"ml_model.bin",
		"ml_model_d0_p4.bin",
		"ml_model.bin.tmp.1234",
		"boot_trace_v0.bin",
		"boot_trace_v2.bin",
		".tuned_v1",
		"anertia-svc.log",
	}
	for _, f := range files {
		if err := os.WriteFile(filepath.Join(dir, f), []byte("x"), 0o600); err != nil {
			t.Fatal(err)
		}
	}

	CleanAnertiaStateDir(dir, nil)

	if _, err := os.Stat(dir); !os.IsNotExist(err) {
		entries, _ := os.ReadDir(dir)
		t.Fatalf("expected %s completely removed, still exists (entries=%v, err=%v)", dir, entries, err)
	}
}

func TestSelectOfflineControlSet(t *testing.T) {
	subkeys := []string{"MountedDevices", "Select", "ControlSet001", "ControlSet002", "Setup"}

	// 1. Select\Default wins over Select\Current (Windows boots Default)
	if got := SelectOfflineControlSet(2, true, 1, true, subkeys); got != "ControlSet002" {
		t.Fatalf("Default=2, Current=1 -> got %q, want ControlSet002", got)
	}
	// 2. Falls back to Select\Current when Select\Default is absent or 0
	if got := SelectOfflineControlSet(0, false, 2, true, subkeys); got != "ControlSet002" {
		t.Fatalf("Default missing, Current=2 -> got %q, want ControlSet002", got)
	}
	if got := SelectOfflineControlSet(0, true, 1, true, subkeys); got != "ControlSet001" {
		t.Fatalf("Default=0, Current=1 -> got %q, want ControlSet001", got)
	}
	// 3. Falls back to existing Select\Current when Select\Default points to non-existent ControlSet
	if got := SelectOfflineControlSet(3, true, 1, true, subkeys); got != "ControlSet001" {
		t.Fatalf("Default=3 (missing), Current=1 (exists) -> got %q, want ControlSet001", got)
	}
	// 4. Falls back to first sorted existing ControlSet* when Select values missing
	if got := SelectOfflineControlSet(0, false, 0, false, []string{"Select", "ControlSet004", "ControlSet002"}); got != "ControlSet002" {
		t.Fatalf("Select missing -> got %q, want ControlSet002", got)
	}
	// 5. Honors Select\Default directly when no subkey list supplied, or defaults to ControlSet001
	if got := SelectOfflineControlSet(2, true, 1, true, nil); got != "ControlSet002" {
		t.Fatalf("Default=2 with nil subkeys -> got %q, want ControlSet002", got)
	}
	if got := SelectOfflineControlSet(0, false, 0, false, nil); got != "ControlSet001" {
		t.Fatalf("empty fallback -> got %q, want ControlSet001", got)
	}
	// 6. Case-insensitive subkey match preserves existing hive casing
	if got := SelectOfflineControlSet(2, true, 1, true, []string{"controlset002", "ControlSet001"}); got != "controlset002" {
		t.Fatalf("case-insensitive match -> got %q, want controlset002", got)
	}
}

func TestCollectControlSetsToScrub(t *testing.T) {
	enum := []string{"RNG", "Select", "MountedDevices", "ControlSet", "ControlSet003", "ControlSet001", "controlset002", "Setup"}

	// Offline mode: Default=2, Current=1, LastKnownGood=2 -> deduplicated, prioritized, includes ControlSet003
	offline := CollectControlSetsToScrub(enum, []uint32{2, 1, 2}, false)
	wantOffline := []string{"controlset002", "ControlSet001", "ControlSet003"}
	if !reflect.DeepEqual(offline, wantOffline) {
		t.Fatalf("offline CollectControlSetsToScrub = %v, want %v", offline, wantOffline)
	}

	// Live mode: includes CurrentControlSet first, then Select + every enumerated ControlSet*
	live := CollectControlSetsToScrub([]string{"Select", "ControlSet001", "ControlSet002"}, []uint32{1, 1, 2}, true)
	wantLive := []string{"CurrentControlSet", "ControlSet001", "ControlSet002"}
	if !reflect.DeepEqual(live, wantLive) {
		t.Fatalf("live CollectControlSetsToScrub = %v, want %v", live, wantLive)
	}

	// Select number not present in enumSubkeys is still preserved if caller verified it
	extra := CollectControlSetsToScrub([]string{"ControlSet001"}, []uint32{2}, false)
	wantExtra := []string{"ControlSet002", "ControlSet001"}
	if !reflect.DeepEqual(extra, wantExtra) {
		t.Fatalf("extra select CollectControlSetsToScrub = %v, want %v", extra, wantExtra)
	}
}

func TestVerifyControlSetsCleanFailClosed(t *testing.T) {
	// 1. Clean multi-ControlSet hive passes with 0 residuals
	clean := []ControlSetAuditSnapshot{
		{
			ControlSet:        "ControlSet001",
			ClassUpperFilters: []string{"volsnap", "fvevol"},
			VolumeUpperFilters: map[string][]string{
				`Volume{aaaa}`: {"volsnap"},
			},
		},
		{
			ControlSet:        "ControlSet002",
			ClassUpperFilters: []string{"volsnap"},
		},
	}
	if res := VerifyControlSetsClean(`HKLM\AN_OFFLINE_SYS`, clean); len(res) != 0 {
		t.Fatalf("expected 0 residuals on clean hive, got %v", res)
	}

	// 2. Residual entries across ControlSet001 and ControlSet002 are ALL reported with exact key paths
	dirty := []ControlSetAuditSnapshot{
		{
			ControlSet:          "ControlSet001",
			ClassUpperFilters:   []string{"volsnap", "ANERTIA"},
			DriverServiceExists: true,
			UserServiceExists:   false,
			VolumeUpperFilters: map[string][]string{
				`Volume{2222}`: {" anertia "},
				`Volume{1111}`: {"volsnap", "Anertia"},
				`Volume{3333}`: {"volsnap"},
			},
		},
		{
			ControlSet:          "ControlSet002",
			ClassUpperFilters:   []string{"volsnap"},
			DriverServiceExists: false,
			UserServiceExists:   true,
		},
	}
	got := VerifyControlSetsClean(`HKLM\AN_OFFLINE_SYS`, dirty)
	want := []string{
		`HKLM\AN_OFFLINE_SYS\ControlSet001\Control\Class\` + VolumeClassGUID + `\UpperFilters`,
		`HKLM\AN_OFFLINE_SYS\ControlSet001\Services\Anertia`,
		`HKLM\AN_OFFLINE_SYS\ControlSet001\Enum\STORAGE\Volume\Volume{1111}\UpperFilters`,
		`HKLM\AN_OFFLINE_SYS\ControlSet001\Enum\STORAGE\Volume\Volume{2222}\UpperFilters`,
		`HKLM\AN_OFFLINE_SYS\ControlSet002\Services\AnertiaSvc`,
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("VerifyControlSetsClean residuals:\n got: %v\nwant: %v", got, want)
	}
}

func TestFindAnertiaOemInfsDismWhitespaceAndTableFormats(t *testing.T) {
	// Blank separator line containing spaces must still isolate blocks
	dismWithSpaces := "Published Name : oem4.inf\r\nOriginal File Name : other.inf\r\n   \r\n" +
		"Published Name : oem9.inf\r\nOriginal File Name : anertia.inf\r\n \t \r\n" +
		"Published Name : oem10.inf\r\nOriginal File Name : third.inf\r\n"
	if got := FindAnertiaOemInfs(dismWithSpaces); !reflect.DeepEqual(got, []string{"oem9.inf"}) {
		t.Fatalf("DISM space-blank-line parse = %v, want [oem9.inf]", got)
	}

	// Tabular output without blank lines between rows must only capture the anertia.inf row
	dismTable := "Published Name | Original File Name | Provider\r\n" +
		"oem1.inf       | other.inf          | Contoso\r\n" +
		"oem7.inf       | anertia.inf        | Anertia Project\r\n" +
		"oem8.inf       | storage.inf        | Vendor\r\n"
	if got := FindAnertiaOemInfs(dismTable); !reflect.DeepEqual(got, []string{"oem7.inf"}) {
		t.Fatalf("DISM table parse = %v, want [oem7.inf]", got)
	}

	// Windows 7 SP1 / Windows 8.1 English `pnputil -e` omits Original Name and prints Provider/Signer only
	win7En := "Microsoft PnP Utility\r\n\r\n" +
		"Published name :            oem3.inf\r\n" +
		"Driver package provider :   Intel Corporation\r\n" +
		"Class :                     IDE ATA/ATAPI controllers\r\n" +
		"Driver date and version :   06/21/2006 6.1.7601.17514\r\n" +
		"Signer name :               Microsoft Windows\r\n\r\n" +
		"Published name :            oem14.inf\r\n" +
		"Driver package provider :   Anertia Project\r\n" +
		"Class :                     Storage volume\r\n" +
		"Driver date and version :   12/10/2026 1.2.1.0\r\n" +
		"Signer name :               Anertia Test Signing\r\n\r\n" +
		"Published name :            oem15.inf\r\n" +
		"Driver package provider :   Realtek\r\n" +
		"Class :                     Network adapters\r\n"
	if got := FindAnertiaOemInfs(win7En); !reflect.DeepEqual(got, []string{"oem14.inf"}) {
		t.Fatalf("Win7 English pnputil -e parse = %v, want [oem14.inf]", got)
	}

	// Windows 7 SP1 / Windows 8.1 zh-CN `pnputil -e`
	win7Zh := "Microsoft PnP 工具\r\n\r\n" +
		"发布名称 :            oem2.inf\r\n" +
		"驱动程序包提供程序 :   Microsoft\r\n" +
		"类 :                  系统设备\r\n\r\n" +
		"发布名称 :            OEM19.INF\r\n" +
		"驱动程序包提供程序 :   Anertia Project\r\n" +
		"类 :                  存储卷\r\n" +
		"驱动程序日期和版本 :   12/10/2026 1.2.1.0\r\n" +
		"签名程序名称 :         Anertia Test Signing\r\n"
	if got := FindAnertiaOemInfs(win7Zh); !reflect.DeepEqual(got, []string{"oem19.inf"}) {
		t.Fatalf("Win7 zh-CN pnputil -e parse = %v, want [oem19.inf]", got)
	}
}

func TestNtfsDisableLastAccessValue(t *testing.T) {
	cases := []struct {
		existing uint32
		exists   bool
		want     uint32
	}{
		{0, false, 1},                 // Missing -> Win7/8.1-safe plain 1
		{0, true, 1},                  // Win7/8.1 enabled (0) -> 1
		{1, true, 1},                  // Win7/8.1 disabled (1) -> 1
		{0x80000000, true, 0x80000001}, // Win10 1803+ system-managed enabled -> 0x80000001
		{0x80000001, true, 0x80000001}, // Win10 1803+ user-managed disabled -> 0x80000001
		{0x80000002, true, 0x80000001}, // Win10 1803+ system-managed enabled -> 0x80000001
		{0x80000003, true, 0x80000001}, // Win10 1803+ system-managed disabled -> 0x80000001
	}
	for _, tc := range cases {
		if got := NtfsDisableLastAccessValue(tc.existing, tc.exists); got != tc.want {
			t.Errorf("NtfsDisableLastAccessValue(0x%08X, %v) = 0x%08X, want 0x%08X", tc.existing, tc.exists, got, tc.want)
		}
	}
}
