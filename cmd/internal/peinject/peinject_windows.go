//go:build windows

package peinject

import (
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

var (
	advapi32            = syscall.NewLazyDLL("advapi32.dll")
	procRegCreateKeyExW = advapi32.NewProc("RegCreateKeyExW")
	procRegOpenKeyExW   = advapi32.NewProc("RegOpenKeyExW")
	procRegQueryValueEx = advapi32.NewProc("RegQueryValueExW")
	procRegSetValueExW  = advapi32.NewProc("RegSetValueExW")
	procRegEnumKeyExW   = advapi32.NewProc("RegEnumKeyExW")
	procRegDeleteValueW = advapi32.NewProc("RegDeleteValueW")
	procRegDeleteTreeW  = advapi32.NewProc("RegDeleteTreeW")
	procRegFlushKey     = advapi32.NewProc("RegFlushKey")
	procRegCloseKey     = advapi32.NewProc("RegCloseKey")
)

const (
	hkeyLocalMachine = syscall.Handle(0x80000002)
	keyRead          = 0x20019
	keyWrite         = 0x20006
	keyAllAccess     = 0xF003F

	regSZ       = 1
	regExpandSZ = 2
	regBinary   = 3
	regDword    = 4
	regMultiSZ  = 7
	regQword    = 11

	liveDriverParamsKey = `SYSTEM\CurrentControlSet\Services\` + DriverService + `\Parameters`
)

func regOpenKey(root syscall.Handle, subkey string, access uint32) (syscall.Handle, error) {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return 0, err
	}
	var h syscall.Handle
	r, _, _ := procRegOpenKeyExW.Call(uintptr(root), uintptr(unsafe.Pointer(p)), 0, uintptr(access), uintptr(unsafe.Pointer(&h)))
	if r != 0 {
		return 0, syscall.Errno(r)
	}
	return h, nil
}

func regCreateKey(root syscall.Handle, subkey string) (syscall.Handle, error) {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return 0, err
	}
	var h syscall.Handle
	var disp uint32
	r, _, _ := procRegCreateKeyExW.Call(
		uintptr(root), uintptr(unsafe.Pointer(p)), 0, 0, 0,
		uintptr(keyAllAccess), 0, uintptr(unsafe.Pointer(&h)), uintptr(unsafe.Pointer(&disp)),
	)
	if r != 0 {
		return 0, syscall.Errno(r)
	}
	return h, nil
}

func regCloseKey(h syscall.Handle) {
	if h != 0 {
		procRegCloseKey.Call(uintptr(h))
	}
}

func regDeleteTree(root syscall.Handle, subkey string) {
	p, err := syscall.UTF16PtrFromString(subkey)
	if err != nil {
		return
	}
	procRegDeleteTreeW.Call(uintptr(root), uintptr(unsafe.Pointer(p)))
}

func regDeleteValue(h syscall.Handle, name string) {
	np, err := syscall.UTF16PtrFromString(name)
	if err != nil {
		return
	}
	procRegDeleteValueW.Call(uintptr(h), uintptr(unsafe.Pointer(np)))
}

func regEnumSubkeys(root syscall.Handle, subkey string) []string {
	h, err := regOpenKey(root, subkey, keyRead)
	if err != nil {
		return nil
	}
	defer regCloseKey(h)

	var out []string
	var nameBuf [256]uint16
	for idx := uint32(0); ; idx++ {
		nameLen := uint32(len(nameBuf))
		r, _, _ := procRegEnumKeyExW.Call(
			uintptr(h),
			uintptr(idx),
			uintptr(unsafe.Pointer(&nameBuf[0])),
			uintptr(unsafe.Pointer(&nameLen)),
			0, 0, 0, 0,
		)
		if r != 0 {
			break
		}
		out = append(out, syscall.UTF16ToString(nameBuf[:nameLen]))
	}
	return out
}

func regQueryDwordChecked(h syscall.Handle, name string) (uint32, bool) {
	raw, vtype, err := regQueryBytes(h, name)
	if err != nil || vtype != regDword || len(raw) < 4 {
		return 0, false
	}
	return uint32(raw[0]) | (uint32(raw[1]) << 8) | (uint32(raw[2]) << 16) | (uint32(raw[3]) << 24), true
}

func regQueryString(h syscall.Handle, name string) string {
	raw, vtype, err := regQueryBytes(h, name)
	if err != nil || (vtype != regSZ && vtype != regExpandSZ) || len(raw) < 2 {
		return ""
	}
	u16 := make([]uint16, len(raw)/2)
	for i := range u16 {
		u16[i] = uint16(raw[i*2]) | (uint16(raw[i*2+1]) << 8)
	}
	return strings.TrimRight(syscall.UTF16ToString(u16), "\x00")
}

// stripDeviceVolumeUpperFilters enumerates Enum\STORAGE\Volume\* subkeys and strips any residual
// device-level UpperFilters entry matching filterName to prevent 0x7B INACCESSIBLE_BOOT_DEVICE on uninstall.
func stripDeviceVolumeUpperFilters(csBase string, filterName string) int {
	enumBase := csBase + `\Enum\STORAGE\Volume`
	subkeys := regEnumSubkeys(hkeyLocalMachine, enumBase)
	cleanedCount := 0
	for _, sub := range subkeys {
		devPath := enumBase + `\` + sub
		hRead, rerr := regOpenKey(hkeyLocalMachine, devPath, keyRead)
		if rerr != nil {
			continue
		}
		raw, vtype, qerr := regQueryBytes(hRead, "UpperFilters")
		regCloseKey(hRead)
		if qerr != nil || vtype != regMultiSZ {
			continue
		}
		existing := DecodeMultiSZ(raw)
		updated, changed, deleteVal := PlanDeviceUpperFiltersScrub(existing, filterName)
		if !changed {
			continue
		}
		hWrite, werr := regOpenKey(hkeyLocalMachine, devPath, keyRead|keyWrite)
		if werr != nil {
			continue
		}
		if deleteVal {
			regDeleteValue(hWrite, "UpperFilters")
		} else {
			_ = regSetBytes(hWrite, "UpperFilters", regMultiSZ, EncodeMultiSZ(updated))
		}
		regFlushKey(hWrite)
		regCloseKey(hWrite)
		cleanedCount++
	}
	return cleanedCount
}

func regSetDword(h syscall.Handle, name string, val uint32) error {
	np, _ := syscall.UTF16PtrFromString(name)
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, regDword, uintptr(unsafe.Pointer(&val)), 4)
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regSetQword(h syscall.Handle, name string, val uint64) error {
	np, _ := syscall.UTF16PtrFromString(name)
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, regQword, uintptr(unsafe.Pointer(&val)), 8)
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regFlushKey(h syscall.Handle) {
	if h != 0 {
		procRegFlushKey.Call(uintptr(h))
	}
}

func regSetString(h syscall.Handle, name string, val string, expand bool) error {
	np, _ := syscall.UTF16PtrFromString(name)
	u16, _ := syscall.UTF16FromString(val)
	vtype := uintptr(regSZ)
	if expand {
		vtype = regExpandSZ
	}
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, vtype, uintptr(unsafe.Pointer(&u16[0])), uintptr(len(u16)*2))
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regSetBytes(h syscall.Handle, name string, vtype uint32, data []byte) error {
	np, _ := syscall.UTF16PtrFromString(name)
	var ptr uintptr
	if len(data) > 0 {
		ptr = uintptr(unsafe.Pointer(&data[0]))
	}
	r, _, _ := procRegSetValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, uintptr(vtype), ptr, uintptr(len(data)))
	if r != 0 {
		return syscall.Errno(r)
	}
	return nil
}

func regQueryBytes(h syscall.Handle, name string) ([]byte, uint32, error) {
	np, _ := syscall.UTF16PtrFromString(name)
	var vtype, size uint32
	r, _, _ := procRegQueryValueEx.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, uintptr(unsafe.Pointer(&vtype)), 0, uintptr(unsafe.Pointer(&size)))
	if r != 0 {
		return nil, 0, syscall.Errno(r)
	}
	if size == 0 {
		return nil, vtype, nil
	}
	buf := make([]byte, size)
	r, _, _ = procRegQueryValueEx.Call(uintptr(h), uintptr(unsafe.Pointer(np)), 0, uintptr(unsafe.Pointer(&vtype)), uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&size)))
	if r != 0 {
		return nil, 0, syscall.Errno(r)
	}
	return buf[:size], vtype, nil
}

func regQueryDword(h syscall.Handle, name string, def uint32) uint32 {
	raw, vtype, err := regQueryBytes(h, name)
	if err != nil || vtype != regDword || len(raw) < 4 {
		return def
	}
	return uint32(raw[0]) | (uint32(raw[1]) << 8) | (uint32(raw[2]) << 16) | (uint32(raw[3]) << 24)
}

func copyFile(src, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.Create(dst)
	if err != nil {
		return err
	}
	defer out.Close()
	if _, err := io.Copy(out, in); err != nil {
		return err
	}
	return out.Sync()
}

// AutoDetectWindowsTargets scans C:..Z: (skipping WinPE RAM drive X:) for offline Windows installations.
func AutoDetectWindowsTargets() []string {
	var found []string
	winDir := strings.ToUpper(os.Getenv("SystemRoot"))
	inWinPE := strings.HasPrefix(winDir, "X:")
	for ch := 'C'; ch <= 'Z'; ch++ {
		drive := fmt.Sprintf("%c:", ch)
		if inWinPE && drive == "X:" {
			continue
		}
		sysHive := filepath.Join(drive+`\`, "Windows", "System32", "config", "SYSTEM")
		ntos := filepath.Join(drive+`\`, "Windows", "System32", "ntoskrnl.exe")
		if _, err1 := os.Stat(sysHive); err1 == nil {
			if _, err2 := os.Stat(ntos); err2 == nil {
				found = append(found, drive)
			}
		}
	}
	return found
}

func resolvePackageDir(pkgDir string) string {
	if strings.TrimSpace(pkgDir) != "" {
		return pkgDir
	}
	exe, err := os.Executable()
	if err == nil {
		return filepath.Dir(exe)
	}
	return "."
}

func runCmd(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

func configureSystemHive(hivePrefix string, controlSet string, opts InjectOptions, add bool) ([]string, error) {
	csBase := hivePrefix + `\` + controlSet

	// Clean up any stale typo class key if present
	regDeleteTree(hkeyLocalMachine, csBase+`\Control\Class\{71A27CDD-812A-11D0-BEC7-08002B2EF92F}`)

	// 1. Update Volume Class UpperFilters safely preserving volsnap, fvevol, rdyboost, etc.
	classPath := csBase + `\Control\Class\` + VolumeClassGUID
	hClass, err := regCreateKey(hkeyLocalMachine, classPath)
	if err != nil {
		return nil, fmt.Errorf("open Volume class key %s: %w", classPath, err)
	}
	var existing []string
	if raw, vtype, qerr := regQueryBytes(hClass, "UpperFilters"); qerr == nil && vtype == regMultiSZ {
		existing = DecodeMultiSZ(raw)
	}
	updated := MergeUpperFilters(existing, DriverService, add)
	if err := regSetBytes(hClass, "UpperFilters", regMultiSZ, EncodeMultiSZ(updated)); err != nil {
		regCloseKey(hClass)
		return nil, fmt.Errorf("write UpperFilters: %w", err)
	}
	regCloseKey(hClass)

	// Always scrub any residual device-level Enum\STORAGE\Volume\* UpperFilters entries (P0-4 0x7B guard)
	stripDeviceVolumeUpperFilters(csBase, DriverService)

	if !add {
		// Remove VSS FilesNotToSnapshot exclusion entry
		if hVss, verr := regOpenKey(hkeyLocalMachine, csBase+`\Control\BackupRestore\FilesNotToSnapshot`, keyWrite); verr == nil {
			regDeleteValue(hVss, DriverService)
			regFlushKey(hVss)
			regCloseKey(hVss)
		}
		// Restore Windows SysMain (SuperFetch) service back to Automatic (Start = 2)
		if hSysMain, serr := regOpenKey(hkeyLocalMachine, csBase+`\Services\SysMain`, keyWrite); serr == nil {
			_ = regSetDword(hSysMain, "Start", 2)
			regFlushKey(hSysMain)
			regCloseKey(hSysMain)
		}
		regDeleteTree(hkeyLocalMachine, csBase+`\Services\`+DriverService)
		regDeleteTree(hkeyLocalMachine, csBase+`\Services\`+UserService)
		return updated, nil
	}

	// 2. Register Boot-Start Kernel Volume Filter Service (Start=0, Type=1, Group="PnP Filter")
	svcPath := csBase + `\Services\` + DriverService
	hSvc, err := regCreateKey(hkeyLocalMachine, svcPath)
	if err != nil {
		return nil, fmt.Errorf("create service %s: %w", svcPath, err)
	}
	_ = regSetDword(hSvc, "Type", 1)         // SERVICE_KERNEL_DRIVER
	_ = regSetDword(hSvc, "Start", 0)        // SERVICE_BOOT_START (loads Phase 0 before C:\ NTFS mount!)
	_ = regSetDword(hSvc, "ErrorControl", 1) // SERVICE_ERROR_NORMAL
	_ = regSetString(hSvc, "Group", "PnP Filter", false)
	_ = regSetString(hSvc, "DisplayName", "Anertia Zero-Inertia Volume Accelerator Driver", false)
	_ = regSetString(hSvc, "ImagePath", `\SystemRoot\System32\drivers\`+DriverFileName, true)
	regCloseKey(hSvc)

	hParam, err := regCreateKey(hkeyLocalMachine, svcPath+`\Parameters`)
	if err == nil {
		deferMs := opts.DeferWriteMs
		if deferMs == 0 {
			deferMs = 15000
		}
		_ = regSetDword(hParam, "DeferWriteMs", deferMs)
		_ = regSetDword(hParam, "MaxRamMB", 0) // Auto elastic sizing
		_ = regSetDword(hParam, "MinRamMB", 0)
		_ = regSetDword(hParam, "HonorAppFlush", 1) // Strict durability default (P0-A)
		if opts.PowerPolicyMode <= PowerPolicyForceSafe3s {
			_ = regSetDword(hParam, "PowerPolicyMode", opts.PowerPolicyMode)
		}
		if opts.ForceAllDisks {
			_ = regSetDword(hParam, "ForceEnableOnAllDisks", 1)
		} else {
			_ = regSetDword(hParam, "ForceEnableOnAllDisks", 0)
		}
		if opts.CacheNonSystemDisks {
			_ = regSetDword(hParam, "CacheNonSystemDisks", 1)
		} else {
			_ = regSetDword(hParam, "CacheNonSystemDisks", 0)
		}
		// Never leave Phase-0 HotPack armed across fresh install / live upgrade / offline inject!
		_ = regSetDword(hParam, "BootHotPackArmed", 0)
		regFlushKey(hParam)
		regCloseKey(hParam)
	}

	// 3. Register Companion Auto-Start Windows Service (Boot HotPack / CoW Journal / Win10+11 HDD Auto-Tuner)
	if !opts.SkipService {
		uPath := csBase + `\Services\` + UserService
		hUSvc, uerr := regCreateKey(hkeyLocalMachine, uPath)
		if uerr == nil {
			_ = regSetDword(hUSvc, "Type", 16)       // SERVICE_WIN32_OWN_PROCESS
			_ = regSetDword(hUSvc, "Start", 2)       // SERVICE_AUTO_START
			_ = regSetDword(hUSvc, "ErrorControl", 1)
			_ = regSetString(hUSvc, "DisplayName", "Anertia Zero-Inertia Storage Engine", false)
			_ = regSetString(hUSvc, "Description", "Manages Phase-0 HotPack cold-boot cache, pinned Sequential CoW write journal, and power-aware HDD optimizations.", false)
			_ = regSetString(hUSvc, "ImagePath", `%SystemRoot%\System32\`+SvcExeName, true)
			_ = regSetString(hUSvc, "ObjectName", "LocalSystem", false)
			regCloseKey(hUSvc)
		}
	}

	// 4. Register Anertia CoW/HotPack backing containers in VSS FilesNotToSnapshot (prevents volsnap.sys double write amp)
	if hVss, verr := regCreateKey(hkeyLocalMachine, csBase+`\Control\BackupRestore\FilesNotToSnapshot`); verr == nil {
		_ = regSetBytes(hVss, DriverService, regMultiSZ, EncodeMultiSZ(FilesNotToSnapshotEntries()))
		regFlushKey(hVss)
		regCloseKey(hVss)
	}

	// 5. Safe offline NTFS HDD optimization: suppress unnecessary LastAccess timestamp writes (Windows system-managed)
	if hFs, ferr := regCreateKey(hkeyLocalMachine, csBase+`\Control\FileSystem`); ferr == nil {
		_ = regSetDword(hFs, "NtfsDisableLastAccessUpdate", 0x80000001)
		regCloseKey(hFs)
	}

	return updated, nil
}

func injectCertIntoSoftwareHive(hivePrefix string, certPath string) (string, error) {
	raw, err := os.ReadFile(certPath)
	if err != nil {
		return "", err
	}
	blob, thumb, err := BuildWinCertBlob(raw)
	if err != nil {
		return "", err
	}
	stores := []string{
		hivePrefix + `\Microsoft\SystemCertificates\ROOT\Certificates\` + thumb,
		hivePrefix + `\Microsoft\SystemCertificates\TrustedPublisher\Certificates\` + thumb,
	}
	for _, sp := range stores {
		h, cerr := regCreateKey(hkeyLocalMachine, sp)
		if cerr != nil {
			return thumb, fmt.Errorf("create cert key %s: %w", sp, cerr)
		}
		if err := regSetBytes(h, "Blob", regBinary, blob); err != nil {
			regCloseKey(h)
			return thumb, fmt.Errorf("write cert blob %s: %w", sp, err)
		}
		regCloseKey(h)
	}
	return thumb, nil
}

func removeCertFromSoftwareHive(hivePrefix string, thumb string) {
	for _, key := range CertStoreSubkeysForThumbprint(hivePrefix, thumb) {
		regDeleteTree(hkeyLocalMachine, key)
	}
}

func saveInstallAuditMetadata(csBase string, certThumb string, priorTestSigningKnown bool, priorTestSigningOn bool) {
	hParam, err := regCreateKey(hkeyLocalMachine, csBase+`\Services\`+DriverService+`\Parameters`)
	if err != nil {
		return
	}
	defer regCloseKey(hParam)
	if len(certThumb) == 40 {
		_ = regSetString(hParam, "InstalledCertThumbprint", strings.ToUpper(certThumb), false)
	}
	if priorTestSigningKnown {
		// Preserve original PriorTestSigning if already captured on an earlier install!
		if _, exists := regQueryDwordChecked(hParam, "PriorTestSigning"); !exists {
			val := uint32(0)
			if priorTestSigningOn {
				val = 1
			}
			_ = regSetDword(hParam, "PriorTestSigning", val)
		}
	}
	regFlushKey(hParam)
}

func readInstallAuditMetadata(csBase string, fallbackCertFile string) (certThumb string, priorTS uint32, priorTSKnown bool) {
	if hParam, err := regOpenKey(hkeyLocalMachine, csBase+`\Services\`+DriverService+`\Parameters`, keyRead); err == nil {
		certThumb = regQueryString(hParam, "InstalledCertThumbprint")
		priorTS, priorTSKnown = regQueryDwordChecked(hParam, "PriorTestSigning")
		regCloseKey(hParam)
	}
	if certThumb == "" && fallbackCertFile != "" {
		if raw, err := os.ReadFile(fallbackCertFile); err == nil {
			if _, thumb, berr := BuildWinCertBlob(raw); berr == nil {
				certThumb = thumb
			}
		}
	}
	return certThumb, priorTS, priorTSKnown
}

func removeAnertiaBackingFiles(rootPrefix string) {
	dataDir := filepath.Join(rootPrefix, "ProgramData", "Anertia")
	for _, name := range []string{"anertia_cow.bin", "anertia_hotpack.bin"} {
		fp := filepath.Join(dataDir, name)
		ioctl.ClearSystemHiddenAttrs(fp)
		_ = os.Remove(fp)
	}
}

func queryOfflineBcdTestSigning(targetDrive string) (enabled bool, found bool) {
	checkStore := func(bcdPath string) (bool, bool) {
		if _, err := os.Stat(bcdPath); err != nil {
			return false, false
		}
		out, err := runCmd("bcdedit.exe", "/store", bcdPath, "/enum", "{default}")
		if err != nil {
			return false, false
		}
		return ParseBcdTestSigningEnabled(out)
	}
	if len(targetDrive) > 2 {
		if en, ok := checkStore(filepath.Join(targetDrive, "EFI", "Microsoft", "Boot", "BCD")); ok {
			return en, true
		}
		return checkStore(filepath.Join(targetDrive, "Boot", "BCD"))
	}
	for ch := 'C'; ch <= 'Z'; ch++ {
		d := fmt.Sprintf("%c:", ch)
		if en, ok := checkStore(filepath.Join(d+`\`, "EFI", "Microsoft", "Boot", "BCD")); ok {
			return en, true
		}
		if en, ok := checkStore(filepath.Join(d+`\`, "Boot", "BCD")); ok {
			return en, true
		}
	}
	return false, false
}

func patchOfflineBCDTestSigning(targetDrive string, enable bool) ([]string, []string) {
	var patched, warns []string
	val := "on"
	if !enable {
		val = "off"
	}

	findAndPatch := func(bcdPath string) {
		if _, err := os.Stat(bcdPath); err != nil {
			return
		}
		// Patch {default} (and {current} as fallback if live)
		out, err := runCmd("bcdedit.exe", "/store", bcdPath, "/set", "{default}", "testsigning", val)
		if err == nil {
			patched = append(patched, bcdPath)
		} else {
			warns = append(warns, fmt.Sprintf("bcdedit %s: %s (%v)", bcdPath, out, err))
		}
	}

	// When targetDrive is an offline staging folder (e.g. C:\FakeWinPEImage) rather than a volume root ("C:"),
	// only inspect BCD stores inside that staging folder so we never alter the live host's real ESP!
	if len(targetDrive) > 2 {
		findAndPatch(filepath.Join(targetDrive, "EFI", "Microsoft", "Boot", "BCD"))
		findAndPatch(filepath.Join(targetDrive, "Boot", "BCD"))
		return patched, warns
	}

	// 1. Check all currently mounted drive letters for UEFI & Legacy BCD stores
	for ch := 'C'; ch <= 'Z'; ch++ {
		d := fmt.Sprintf("%c:", ch)
		findAndPatch(filepath.Join(d+`\`, "EFI", "Microsoft", "Boot", "BCD"))
		findAndPatch(filepath.Join(d+`\`, "Boot", "BCD"))
	}

	// 2. If no UEFI ESP was mounted in WinPE, temporarily mount the ESP via mountvol S: /S!
	if len(patched) == 0 {
		tempDrive := ""
		for _, cand := range []string{"S:", "W:", "Y:", "Z:"} {
			if _, err := os.Stat(cand + `\`); os.IsNotExist(err) {
				tempDrive = cand
				break
			}
		}
		if tempDrive != "" {
			if _, err := runCmd("mountvol.exe", tempDrive, "/S"); err == nil {
				defer runCmd("mountvol.exe", tempDrive, "/D")
				findAndPatch(filepath.Join(tempDrive+`\`, "EFI", "Microsoft", "Boot", "BCD"))
			}
		}
	}

	// 3. Fallback: try target drive directly
	if len(patched) == 0 && targetDrive != "" {
		findAndPatch(filepath.Join(targetDrive+`\`, "Boot", "BCD"))
	}
	return patched, warns
}

// InjectOffline injects Anertia (Boot-Start driver + service + cert + BCD testsigning)
// directly into an offline Windows 10/11 image right after WinPE applies a WIM!
func InjectOffline(opts InjectOptions) (InjectReport, error) {
	var rep InjectReport
	target := NormalizeDriveRoot(opts.TargetRoot)
	if target == "" {
		found := AutoDetectWindowsTargets()
		if len(found) == 0 {
			return rep, fmt.Errorf("no offline Windows installation detected on C:..Z:; pass --target C:")
		}
		target = found[0]
	}
	rep.TargetRoot = target

	sysHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SYSTEM")
	swHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SOFTWARE")
	if _, err := os.Stat(sysHivePath); err != nil {
		return rep, fmt.Errorf("target %s does not look like a Windows installation (missing %s)", target, sysHivePath)
	}

	pkgDir := resolvePackageDir(opts.PackageDir)
	sysSrc := filepath.Join(pkgDir, DriverFileName)
	if _, err := os.Stat(sysSrc); err != nil {
		return rep, fmt.Errorf("missing %s in package directory %s", DriverFileName, pkgDir)
	}

	// 1. Copy binaries & driver package into target Windows image
	if err := copyFile(sysSrc, filepath.Join(target+`\`, "Windows", "System32", "drivers", DriverFileName)); err != nil {
		return rep, fmt.Errorf("copy %s: %w", DriverFileName, err)
	}
	stageDir := filepath.Join(target+`\`, "Windows", "System32", "Anertia")
	_ = copyFile(sysSrc, filepath.Join(stageDir, DriverFileName))
	for _, extra := range []string{InfFileName, CatFileName, CertFileName} {
		p := filepath.Join(pkgDir, extra)
		if _, err := os.Stat(p); err == nil {
			_ = copyFile(p, filepath.Join(stageDir, extra))
		}
	}
	for _, bin := range []string{CtlExeName, SvcExeName} {
		p := filepath.Join(pkgDir, bin)
		if _, err := os.Stat(p); err == nil {
			if err := copyFile(p, filepath.Join(target+`\`, "Windows", "System32", bin)); err != nil {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("copy %s: %v", bin, err))
			}
		}
	}

	// 2. Also stage via official DISM /Add-Driver when dism.exe is present in WinPE
	infPath := filepath.Join(pkgDir, InfFileName)
	if !opts.SkipDism {
		if _, err := os.Stat(infPath); err == nil {
			if out, derr := runCmd("dism.exe", "/Image:"+target+`\`, "/Add-Driver", "/Driver:"+infPath, "/ForceUnsigned"); derr == nil {
				rep.DismApplied = true
			} else {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("DISM staging note (direct hive injection still active): %s", out))
			}
		}
	}

	// 3. Load offline SYSTEM hive -> register Boot-Start driver + Volume UpperFilters + Companion Service
	const sysMount = "AN_OFFLINE_SYS"
	if out, err := runCmd("reg.exe", "load", `HKLM\`+sysMount, sysHivePath); err != nil {
		return rep, fmt.Errorf("reg load offline SYSTEM hive failed: %s (%w)", out, err)
	}
	defer runCmd("reg.exe", "unload", `HKLM\`+sysMount)

	csNum := uint32(1)
	if hSel, err := regOpenKey(hkeyLocalMachine, sysMount+`\Select`, keyRead); err == nil {
		csNum = regQueryDword(hSel, "Current", 1)
		regCloseKey(hSel)
	}
	csName := fmt.Sprintf("ControlSet%03d", csNum)
	rep.ControlSet = csName

	filters, err := configureSystemHive(sysMount, csName, opts, true)
	if err != nil {
		return rep, err
	}
	rep.UpperFiltersNow = filters

	// 4. Load offline SOFTWARE hive -> install test-signing certificate into ROOT & TrustedPublisher
	certPath := filepath.Join(pkgDir, CertFileName)
	if _, err := os.Stat(certPath); err == nil {
		if _, serr := os.Stat(swHivePath); serr == nil {
			const swMount = "AN_OFFLINE_SW"
			if out, lerr := runCmd("reg.exe", "load", `HKLM\`+swMount, swHivePath); lerr == nil {
				thumb, cerr := injectCertIntoSoftwareHive(swMount, certPath)
				_, _ = runCmd("reg.exe", "unload", `HKLM\`+swMount)
				if cerr != nil {
					rep.Warnings = append(rep.Warnings, fmt.Sprintf("cert inject warning: %v", cerr))
				} else {
					rep.CertThumbprint = thumb
				}
			} else {
				rep.Warnings = append(rep.Warnings, fmt.Sprintf("reg load SOFTWARE skipped: %s", out))
			}
		}
	}

	// 5. Enable testsigning on UEFI/MBR BCD store (recording original PriorTestSigning state first!)
	priorTSOn, priorTSKnown := false, false
	if !opts.SkipBCD {
		if en, ok := queryOfflineBcdTestSigning(target); ok {
			priorTSOn, priorTSKnown = en, true
		} else {
			priorTSOn, priorTSKnown = false, true
		}
		patched, bwarns := patchOfflineBCDTestSigning(target, true)
		rep.BCDPathsPatched = patched
		rep.Warnings = append(rep.Warnings, bwarns...)
		if len(patched) == 0 {
			rep.Warnings = append(rep.Warnings, "BCD not auto-located; run 'bcdedit /store <ESP>\\EFI\\Microsoft\\Boot\\BCD /set {default} testsigning on' if using test-signed build")
		}
	}
	saveInstallAuditMetadata(sysMount+`\`+csName, rep.CertThumbprint, priorTSKnown, priorTSOn)

	// Pre-create & lock down offline C:\ProgramData\Anertia directory with SYSTEM+Admin-only DACL
	anertiaDataDir := filepath.Join(target+`\`, "ProgramData", "Anertia")
	if os.MkdirAll(anertiaDataDir, 0o700) == nil {
		_ = ioctl.LockdownPathSystemAdminOnly(anertiaDataDir)
	}

	return rep, nil
}

// UninjectOffline cleanly removes Anertia from an offline Windows 10/11 image in WinPE.
func UninjectOffline(opts InjectOptions) (InjectReport, error) {
	var rep InjectReport
	target := NormalizeDriveRoot(opts.TargetRoot)
	if target == "" {
		found := AutoDetectWindowsTargets()
		if len(found) == 0 {
			return rep, fmt.Errorf("no offline Windows installation detected on C:..Z:")
		}
		target = found[0]
	}
	rep.TargetRoot = target

	sysHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SYSTEM")
	swHivePath := filepath.Join(target+`\`, "Windows", "System32", "config", "SOFTWARE")
	const sysMount = "AN_OFFLINE_SYS"
	if out, err := runCmd("reg.exe", "load", `HKLM\`+sysMount, sysHivePath); err != nil {
		return rep, fmt.Errorf("reg load offline SYSTEM hive failed: %s (%w)", out, err)
	}
	defer runCmd("reg.exe", "unload", `HKLM\`+sysMount)

	csNum := uint32(1)
	if hSel, err := regOpenKey(hkeyLocalMachine, sysMount+`\Select`, keyRead); err == nil {
		csNum = regQueryDword(hSel, "Current", 1)
		regCloseKey(hSel)
	}
	csName := fmt.Sprintf("ControlSet%03d", csNum)
	rep.ControlSet = csName

	// Read our saved cert thumbprint & original testsigning state BEFORE configureSystemHive deletes Services\Anertia
	fallbackCert := filepath.Join(target+`\`, "Windows", "System32", "Anertia", CertFileName)
	certThumb, priorTS, priorTSKnown := readInstallAuditMetadata(sysMount+`\`+csName, fallbackCert)

	filters, err := configureSystemHive(sysMount, csName, opts, false)
	if err != nil {
		return rep, err
	}
	rep.UpperFiltersNow = filters

	// Remove ONLY our own AnertiaTest certificate thumbprint from offline SOFTWARE hive
	if certThumb != "" {
		if _, serr := os.Stat(swHivePath); serr == nil {
			const swMount = "AN_OFFLINE_SW"
			if _, lerr := runCmd("reg.exe", "load", `HKLM\`+swMount, swHivePath); lerr == nil {
				removeCertFromSoftwareHive(swMount, certThumb)
				_, _ = runCmd("reg.exe", "unload", `HKLM\`+swMount)
			}
		}
	}

	// Best-effort offline DISM driver store cleanup when targeting a volume root
	if len(target) == 2 {
		if out, derr := runCmd("dism.exe", "/Image:"+target+`\`, "/Get-Drivers"); derr == nil {
			for _, oem := range FindAnertiaOemInfs(out) {
				_, _ = runCmd("dism.exe", "/Image:"+target+`\`, "/Remove-Driver", "/Driver:"+oem)
			}
		}
	}

	_ = os.Remove(filepath.Join(target+`\`, "Windows", "System32", "drivers", DriverFileName))
	_ = os.Remove(filepath.Join(target+`\`, "Windows", "System32", SvcExeName))
	_ = os.Remove(filepath.Join(target+`\`, "Windows", "System32", CtlExeName))
	_ = os.RemoveAll(filepath.Join(target+`\`, "Windows", "System32", "Anertia"))
	removeAnertiaBackingFiles(target + `\`)

	disableTS, preserveNote := ShouldDisableTestSigningOnUninstall(priorTS, priorTSKnown, opts.DisableTestSign)
	if preserveNote != "" {
		rep.Warnings = append(rep.Warnings, preserveNote)
	} else if disableTS {
		patched, bwarns := patchOfflineBCDTestSigning(target, false)
		rep.BCDPathsPatched = patched
		rep.Warnings = append(rep.Warnings, bwarns...)
	}
	return rep, nil
}

// InstallLive installs Anertia into the currently running Windows 10/11 system (Administrator required).
func InstallLive(opts InjectOptions) (InjectReport, error) {
	var rep InjectReport
	sysRoot := os.Getenv("SystemRoot")
	if sysRoot == "" {
		sysRoot = `C:\Windows`
	}
	rep.TargetRoot = filepath.VolumeName(sysRoot)
	rep.ControlSet = "CurrentControlSet"

	pkgDir := resolvePackageDir(opts.PackageDir)
	sysSrc := filepath.Join(pkgDir, DriverFileName)
	if _, err := os.Stat(sysSrc); err != nil {
		return rep, fmt.Errorf("missing %s in %s", DriverFileName, pkgDir)
	}

	// Snapshot original live BCD testsigning state BEFORE turning testsigning on!
	priorTSOn, priorTSKnown := false, false
	if !opts.SkipBCD {
		if out, err := runCmd("bcdedit.exe", "/enum", "{current}"); err == nil {
			en, _ := ParseBcdTestSigningEnabled(out)
			priorTSOn, priorTSKnown = en, true
		}
	}

	// Disarm any previously armed Phase-0 HotPack BEFORE overwriting driver/service binaries so
	// an in-place live upgrade can never replay pre-upgrade NTFS MFT/binary blocks on reboot!
	_ = DisarmBootPhase0HotPack()

	if err := copyFile(sysSrc, filepath.Join(sysRoot, "System32", "drivers", DriverFileName)); err != nil {
		return rep, err
	}
	stageDir := filepath.Join(sysRoot, "System32", "Anertia")
	for _, extra := range []string{InfFileName, CatFileName, CertFileName} {
		p := filepath.Join(pkgDir, extra)
		if _, err := os.Stat(p); err == nil {
			_ = copyFile(p, filepath.Join(stageDir, extra))
		}
	}
	for _, bin := range []string{CtlExeName, SvcExeName} {
		p := filepath.Join(pkgDir, bin)
		if _, err := os.Stat(p); err == nil {
			_ = copyFile(p, filepath.Join(sysRoot, "System32", bin))
		}
	}

	filters, err := configureSystemHive("SYSTEM", "CurrentControlSet", opts, true)
	if err != nil {
		return rep, err
	}
	rep.UpperFiltersNow = filters

	certPath := filepath.Join(pkgDir, CertFileName)
	if _, err := os.Stat(certPath); err == nil {
		if thumb, cerr := injectCertIntoSoftwareHive("SOFTWARE", certPath); cerr == nil {
			rep.CertThumbprint = thumb
		}
	}
	saveInstallAuditMetadata(`SYSTEM\CurrentControlSet`, rep.CertThumbprint, priorTSKnown, priorTSOn)

	// Pre-create & lock down C:\ProgramData\Anertia with explicit SYSTEM+Admin-only Protected DACL!
	dataDir := filepath.Join(rep.TargetRoot+`\`, "ProgramData", "Anertia")
	if os.MkdirAll(dataDir, 0o700) == nil {
		_ = ioctl.LockdownPathSystemAdminOnly(dataDir)
	}

	if !opts.SkipBCD {
		if out, berr := runCmd("bcdedit.exe", "/set", "testsigning", "on"); berr == nil {
			rep.BCDPathsPatched = []string{"LIVE_BCD"}
		} else {
			rep.Warnings = append(rep.Warnings, fmt.Sprintf("bcdedit testsigning on failed (disable Secure Boot if enabled): %s", out))
		}
	}
	return rep, nil
}

// UninstallLive removes Anertia from the currently running Windows 10/11 system (reboot to finish unload).
// Performs complete P0-4 cleanup: stops AnertiaSvc, strips both Class and device-level Enum\STORAGE\Volume\*
// UpperFilters, deletes published OEM INF packages via pnputil, restores SysMain=auto, removes ONLY our own
// test cert thumbprint, deletes CoW/HotPack backing files, and restores original PriorTestSigning state.
func UninstallLive(disableTestSign bool) (InjectReport, error) {
	var rep InjectReport
	sysRoot := os.Getenv("SystemRoot")
	if sysRoot == "" {
		sysRoot = `C:\Windows`
	}
	rep.TargetRoot = filepath.VolumeName(sysRoot)
	rep.ControlSet = "CurrentControlSet"

	// 1. Stop AnertiaSvc cleanly and wait briefly so backing-file locks & CoW detach finish cleanly
	_, _ = runCmd("sc.exe", "stop", UserService)
	deadline := time.Now().Add(15 * time.Second)
	for time.Now().Before(deadline) {
		out, err := runCmd("sc.exe", "query", UserService)
		if err != nil || strings.Contains(out, ": 1 ") {
			break
		}
		time.Sleep(200 * time.Millisecond)
	}

	// 2. Capture our own cert thumbprint and original PriorTestSigning state BEFORE deleting Services\Anertia
	fallbackCert := filepath.Join(sysRoot, "System32", "Anertia", CertFileName)
	certThumb, priorTS, priorTSKnown := readInstallAuditMetadata(`SYSTEM\CurrentControlSet`, fallbackCert)

	// 3. Remove Class & Enum\STORAGE\Volume\* UpperFilters, VSS FilesNotToSnapshot, restore SysMain=2, delete service keys
	filters, err := configureSystemHive("SYSTEM", "CurrentControlSet", InjectOptions{}, false)
	if err != nil {
		return rep, err
	}
	rep.UpperFiltersNow = filters

	// 4. Remove any published Anertia oem*.inf packages from Windows Driver Store via pnputil
	if out, perr := runCmd("pnputil.exe", "/enum-drivers"); perr == nil {
		for _, oem := range FindAnertiaOemInfs(out) {
			_, _ = runCmd("pnputil.exe", "/delete-driver", oem, "/uninstall", "/force")
		}
	}

	// 5. Restore SysMain service cleanly on live Windows
	_, _ = runCmd("sc.exe", "config", "SysMain", "start=", "auto")
	_, _ = runCmd("sc.exe", "start", "SysMain")

	// 6. Remove ONLY our own AnertiaTest certificate thumbprint from ROOT & TrustedPublisher
	if certThumb != "" {
		removeCertFromSoftwareHive("SOFTWARE", certThumb)
	}

	// 7. Delete Anertia CoW/HotPack backing containers and staged metadata
	removeAnertiaBackingFiles(rep.TargetRoot + `\`)
	_ = os.RemoveAll(filepath.Join(sysRoot, "System32", "Anertia"))

	// 8. Restore machine's original testsigning state rather than blindly flipping testsigning off!
	disableTS, preserveNote := ShouldDisableTestSigningOnUninstall(priorTS, priorTSKnown, disableTestSign)
	if preserveNote != "" {
		rep.Warnings = append(rep.Warnings, preserveNote)
	} else if disableTS {
		if _, berr := runCmd("bcdedit.exe", "/set", "testsigning", "off"); berr == nil {
			rep.BCDPathsPatched = []string{"LIVE_BCD"}
		}
	}
	return rep, nil
}

// SetPowerPolicyMode persists PowerPolicyMode (0=Auto, 1=ForceAggressive15s, 2=ForceSafeDesktop3s)
// under HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters and flushes the SYSTEM hive.
func SetPowerPolicyMode(mode uint32) error {
	if mode > PowerPolicyForceSafe3s {
		return fmt.Errorf("invalid PowerPolicyMode %d (want 0..2)", mode)
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return fmt.Errorf("open %s: %w", liveDriverParamsKey, err)
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "PowerPolicyMode", mode); err != nil {
		return err
	}
	regFlushKey(h)
	return nil
}

// GetPowerPolicyMode reads the configured PowerPolicyMode DWORD (default PowerPolicyAuto = 0).
func GetPowerPolicyMode() (uint32, error) {
	h, err := regOpenKey(hkeyLocalMachine, liveDriverParamsKey, keyRead)
	if err != nil {
		return PowerPolicyAuto, err
	}
	defer regCloseKey(h)
	mode := regQueryDword(h, "PowerPolicyMode", PowerPolicyAuto)
	if mode > PowerPolicyForceSafe3s {
		mode = PowerPolicyAuto
	}
	return mode, nil
}

// SetSimulatePowerTier writes SimulatePowerTier (0=Real, 1=BatteryOK, 2=SafeDesktop, 3=LowBatteryWT)
// under HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters for live kernel power-tier testing.
func SetSimulatePowerTier(tier uint32) error {
	if tier > SimPowerTierLowBatteryWT {
		return fmt.Errorf("invalid SimulatePowerTier %d (want 0..3)", tier)
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return fmt.Errorf("open %s: %w", liveDriverParamsKey, err)
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "SimulatePowerTier", tier); err != nil {
		return err
	}
	regFlushKey(h)
	return nil
}

// ArmBootPhase0Cow persists the contiguous physical byte extent of anertia_cow.bin and volume identity
// (BootVolumeBytes + BootNtfsSerial) under Services\Anertia\Parameters and flushes the SYSTEM hive
// so Boot-Start Phase-0 can replay any uncommitted pre-crash CoW journal BEFORE ntfs.sys mounts C:!
func ArmBootPhase0Cow(volumeBytes, ntfsSerial, offset, length uint64) error {
	if volumeBytes == 0 || ntfsSerial == 0 || length < 8*1024*1024 || (length%4096) != 0 {
		return DisarmBootPhase0Cow()
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	_ = regSetQword(h, "BootVolumeBytes", volumeBytes)
	_ = regSetQword(h, "BootNtfsSerial", ntfsSerial)
	_ = regSetQword(h, "BootCowOffset", offset)
	_ = regSetQword(h, "BootCowLength", length)
	if err := regSetDword(h, "BootCowArmed", 1); err != nil {
		return err
	}
	regFlushKey(h)
	return nil
}

// DisarmBootPhase0Cow sets BootCowArmed = 0 and flushes the SYSTEM hive upon clean CoW detach/shutdown.
func DisarmBootPhase0Cow() error {
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "BootCowArmed", 0); err != nil {
		return err
	}
	regFlushKey(h)
	return nil
}

// ArmBootPhase0HotPack persists the contiguous physical byte extent of anertia_hotpack.bin and volume
// identity under Services\Anertia\Parameters and flushes the SYSTEM hive so Boot-Start Phase-0
// streams the HotPack into L1 RAM T2 ~10 seconds before services.exe starts!
func ArmBootPhase0HotPack(volumeBytes, ntfsSerial, offset, length uint64) error {
	if volumeBytes == 0 || ntfsSerial == 0 || length < 8*1024*1024 || (length%4096) != 0 {
		return DisarmBootPhase0HotPack()
	}
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	_ = regSetQword(h, "BootVolumeBytes", volumeBytes)
	_ = regSetQword(h, "BootNtfsSerial", ntfsSerial)
	_ = regSetQword(h, "BootHotPackOffset", offset)
	_ = regSetQword(h, "BootHotPackLength", length)
	if err := regSetDword(h, "BootHotPackArmed", 1); err != nil {
		return err
	}
	regFlushKey(h)
	return nil
}

// DisarmBootPhase0HotPack clears BootHotPackArmed = 0 and flushes the SYSTEM hive.
func DisarmBootPhase0HotPack() error {
	h, err := regCreateKey(hkeyLocalMachine, liveDriverParamsKey)
	if err != nil {
		return err
	}
	defer regCloseKey(h)
	if err := regSetDword(h, "BootHotPackArmed", 0); err != nil {
		return err
	}
	regFlushKey(h)
	return nil
}
