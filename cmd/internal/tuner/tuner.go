package tuner

import (
	"encoding/binary"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

const (
	DefaultCowSizeMB     = 256
	DefaultHotPackSizeMB = 256
	StateSubDir          = `ProgramData\Anertia`
	CowFileName          = "anertia_cow.bin"
	HotPackFileName      = "anertia_hotpack.bin"
)

func DataDirForDrive(drive string) string {
	d := strings.TrimRight(strings.TrimSpace(drive), `\/`)
	if len(d) == 1 {
		d += ":"
	}
	if strings.EqualFold(d, "C:") {
		return filepath.Join(`C:\`, StateSubDir)
	}
	return filepath.Join(d+`\`, ".Anertia")
}

// EnsurePreallocatedFile creates or verifies a non-sparse, fully written backing file
// of exact sizeMB MiB so FSCTL_GET_RETRIEVAL_POINTERS returns real physical disk extents.
func EnsurePreallocatedFile(filePath string, sizeMB uint32) (created bool, err error) {
	if sizeMB < 8 {
		sizeMB = 8
	}
	wantBytes := int64(sizeMB) * 1024 * 1024
	if st, serr := os.Stat(filePath); serr == nil && st.Size() == wantBytes {
		return false, nil
	}
	if err := os.MkdirAll(filepath.Dir(filePath), 0o755); err != nil {
		return false, err
	}
	f, err := os.OpenFile(filePath, os.O_CREATE|os.O_RDWR|os.O_TRUNC, 0o600)
	if err != nil {
		return false, err
	}
	defer f.Close()

	// Write contiguous zero chunks (1 MiB each) so NTFS allocates real clusters (not sparse!)
	chunk := make([]byte, 1024*1024)
	for i := uint32(0); i < sizeMB; i++ {
		if _, err := f.Write(chunk); err != nil {
			_ = os.Remove(filePath)
			return false, fmt.Errorf("preallocate %s failed at %d MiB: %w", filePath, i, err)
		}
	}
	if err := f.Sync(); err != nil {
		return false, err
	}
	return true, nil
}

// MatchVolumeForDrive maps a drive letter (e.g. "C:") to its Anertia kernel VolumeID + NTFS anchor info.
func MatchVolumeForDrive(c *ioctl.Client, drive string) (ioctl.VolumeInfo, ioctl.VolumeDiskInfo, error) {
	dinfo, err := ioctl.QueryDriveDiskInfo(drive)
	if err != nil {
		return ioctl.VolumeInfo{}, dinfo, err
	}
	vols, err := c.ListVolumes()
	if err != nil {
		return ioctl.VolumeInfo{}, dinfo, err
	}
	for _, v := range vols {
		if v.DiskNumber == dinfo.DiskNumber && v.PartitionNumber == dinfo.PartitionNumber {
			return v, dinfo, nil
		}
	}
	return ioctl.VolumeInfo{}, dinfo, fmt.Errorf("drive %s (Disk %d Part %d) not found in Anertia volume table", dinfo.DriveLetter, dinfo.DiskNumber, dinfo.PartitionNumber)
}

func AttachCowForDrive(c *ioctl.Client, drive string, sizeMB uint32, forceFormat bool) (string, int, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return "", 0, err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return "", 0, fmt.Errorf("drive %s is not an active cached HDD volume (SSD pass-through)", dinfo.DriveLetter)
	}
	cowPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), CowFileName)
	created, err := EnsurePreallocatedFile(cowPath, sizeMB)
	if err != nil {
		return "", 0, err
	}
	extents, err := ioctl.QueryFilePhysicalExtents(cowPath, dinfo.BytesPerCluster)
	if err != nil {
		return "", 0, err
	}
	var req ioctl.CowAttachRequest
	req.VolumeID = vol.VolumeID
	req.ExtentCount = uint32(len(extents))
	if created || forceFormat {
		req.FormatFresh = 1
	}
	copy(req.Extents[:], extents)
	if err := c.AttachCowLog(req); err != nil {
		return "", len(extents), err
	}
	return cowPath, len(extents), nil
}

func buildHotPackRequest(vol ioctl.VolumeInfo, dinfo ioctl.VolumeDiskInfo, extents []ioctl.CowExtent) ioctl.HotPackRequest {
	var req ioctl.HotPackRequest
	req.VolumeID = vol.VolumeID
	req.ExtentCount = uint32(len(extents))
	copy(req.Extents[:], extents)

	// Offline-modification guard anchors:
	//   Anchor 0 = offset 0 (NTFS $Boot VBR)
	//   Anchor 1 = NTFS $Mft start byte offset (mutates on offline WinPE/Linux edits!)
	req.AnchorOffsets[0] = 0
	req.AnchorCount = 1
	if dinfo.MftByteOffset > 0 && dinfo.MftByteOffset+4096 <= vol.VolumeBytes {
		req.AnchorOffsets[1] = dinfo.MftByteOffset
		req.AnchorCount = 2
	}
	return req
}

func SaveHotPackForDrive(c *ioctl.Client, drive string, sizeMB uint32) (ioctl.HotPackResponse, string, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, "", err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return ioctl.HotPackResponse{}, "", fmt.Errorf("drive %s is not an active cached HDD volume", dinfo.DriveLetter)
	}
	hpPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), HotPackFileName)
	if _, err := EnsurePreallocatedFile(hpPath, sizeMB); err != nil {
		return ioctl.HotPackResponse{}, "", err
	}
	extents, err := ioctl.QueryFilePhysicalExtents(hpPath, dinfo.BytesPerCluster)
	if err != nil {
		return ioctl.HotPackResponse{}, "", err
	}
	req := buildHotPackRequest(vol, dinfo, extents)
	resp, err := c.HotPackSave(req)
	return resp, hpPath, err
}

func LoadHotPackForDrive(c *ioctl.Client, drive string) (ioctl.HotPackResponse, error) {
	vol, dinfo, err := MatchVolumeForDrive(c, drive)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	hpPath := filepath.Join(DataDirForDrive(dinfo.DriveLetter), HotPackFileName)
	if _, err := os.Stat(hpPath); err != nil {
		return ioctl.HotPackResponse{}, err
	}
	extents, err := ioctl.QueryFilePhysicalExtents(hpPath, dinfo.BytesPerCluster)
	if err != nil {
		return ioctl.HotPackResponse{}, err
	}
	req := buildHotPackRequest(vol, dinfo, extents)
	return c.HotPackLoad(req)
}

// SaveBootTraceFile persists the kernel's recorded boot hotset block list to disk.
func SaveBootTraceFile(path string, blocks []uint64) error {
	if len(blocks) == 0 {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	buf := make([]byte, 8+len(blocks)*8)
	copy(buf[0:4], "ICBT")
	binary.LittleEndian.PutUint32(buf[4:8], uint32(len(blocks)))
	for i, b := range blocks {
		binary.LittleEndian.PutUint64(buf[8+i*8:16+i*8], b)
	}
	return os.WriteFile(path, buf, 0o600)
}

// LoadBootTraceFile reads a previously saved boot hotset block list.
func LoadBootTraceFile(path string) ([]uint64, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(raw) < 8 || string(raw[0:4]) != "ICBT" {
		return nil, fmt.Errorf("invalid boot trace header")
	}
	n := binary.LittleEndian.Uint32(raw[4:8])
	if int(8+n*8) > len(raw) {
		n = uint32((len(raw) - 8) / 8)
	}
	out := make([]uint64, n)
	for i := uint32(0); i < n; i++ {
		out[i] = binary.LittleEndian.Uint64(raw[8+i*8 : 16+i*8])
	}
	return out, nil
}

// ApplyWinHddReliefTweaks applies non-destructive Windows 10 & Windows 11 HDD optimizations
// that eliminate background random-I/O thrashing when Anertia is actively accelerating the OS HDD.
func ApplyWinHddReliefTweaks() []string {
	if runtime.GOOS != "windows" {
		return []string{"skipped (non-Windows host)"}
	}
	var actions []string

	// 1. Disable unnecessary NTFS LastAccess timestamp writes (safe Microsoft official knob)
	if err := exec.Command("fsutil.exe", "behavior", "set", "disablelastaccess", "1").Run(); err == nil {
		actions = append(actions, "NTFS disablelastaccess=1")
	}

	// 2. Disable SysMain (SuperFetch) duplicate thrashing ONLY because Anertia now manages L1 ARC + HotPack!
	if err := exec.Command("sc.exe", "config", "SysMain", "start=", "disabled").Run(); err == nil {
		_ = exec.Command("sc.exe", "stop", "SysMain").Run()
		actions = append(actions, "SysMain disabled (replaced by Anertia ARC + HotPack)")
	}

	// 3. Keep Windows Search Indexer in low-impact backoff mode on HDD
	if err := exec.Command("reg.exe", "add",
		`HKLM\SOFTWARE\Microsoft\Windows Search\Gather\Windows\SystemIndex`,
		"/v", "RespectPowerModes", "/t", "REG_DWORD", "/d", "1", "/f").Run(); err == nil {
		actions = append(actions, "Windows Search backoff enabled")
	}

	return actions
}
