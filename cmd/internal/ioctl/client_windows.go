//go:build windows

package ioctl

import (
	"encoding/binary"
	"fmt"
	"os"
	"strings"
	"syscall"
	"unsafe"
)

const (
	fsctlGetRetrievalPointers = 0x00090073
	fsctlGetNtfsVolumeData    = 0x00090064
	ioctlStorageGetDevNumber  = 0x002D1080
	ioctlDiskGetLengthInfo    = 0x0007405C

	fileReadAttributes     = 0x00000080
	fileFlagBackupSemantic = 0x02000000
)

type Client struct {
	h syscall.Handle
}

func Open() (*Client, error) {
	pathPtr, err := syscall.UTF16PtrFromString(Win32DeviceName)
	if err != nil {
		return nil, err
	}
	h, err := syscall.CreateFile(
		pathPtr,
		syscall.GENERIC_READ|syscall.GENERIC_WRITE,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE,
		nil,
		syscall.OPEN_EXISTING,
		syscall.FILE_ATTRIBUTE_NORMAL,
		0,
	)
	if err != nil {
		return nil, fmt.Errorf("failed to open %s (is anertia.sys loaded and running as Administrator?): %w", Win32DeviceName, err)
	}
	return &Client{h: h}, nil
}

func (c *Client) Close() error {
	if c == nil || c.h == 0 || c.h == syscall.InvalidHandle {
		return nil
	}
	err := syscall.CloseHandle(c.h)
	c.h = syscall.InvalidHandle
	return err
}

func (c *Client) call(code uint32, inPtr *byte, inLen uint32, outPtr *byte, outLen uint32) (uint32, error) {
	var returned uint32
	err := syscall.DeviceIoControl(c.h, code, inPtr, inLen, outPtr, outLen, &returned, nil)
	return returned, err
}

func (c *Client) GetGlobalStatus() (GlobalStatus, error) {
	var out GlobalStatus
	_, err := c.call(IoctlGetGlobalStatus, nil, 0, (*byte)(unsafe.Pointer(&out)), uint32(unsafe.Sizeof(out)))
	return out, err
}

func (c *Client) ListVolumes() ([]VolumeInfo, error) {
	var list VolumeList
	_, err := c.call(IoctlListVolumes, nil, 0, (*byte)(unsafe.Pointer(&list)), uint32(unsafe.Sizeof(list)))
	if err != nil {
		return nil, err
	}
	n := list.Count
	if n > MaxVolumes {
		n = MaxVolumes
	}
	res := make([]VolumeInfo, n)
	copy(res, list.Volumes[:n])
	return res, nil
}

func (c *Client) FlushVolume(volumeID uint32, destageCow bool) error {
	req := FlushRequest{VolumeID: volumeID}
	if destageCow {
		req.DestageCow = 1
	}
	_, err := c.call(IoctlFlushVolume, (*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)), nil, 0)
	return err
}

func (c *Client) SetPolicy(req PolicyRequest) error {
	_, err := c.call(IoctlSetPolicy, (*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)), nil, 0)
	return err
}

func (c *Client) GetBootTrace(volumeID uint32, maxEntries uint32) ([]uint64, error) {
	if maxEntries == 0 || maxEntries > MaxPrefetchBlocks {
		maxEntries = MaxPrefetchBlocks
	}
	req := BootTraceRequest{VolumeID: volumeID, MaxEntries: maxEntries}
	hdrSize := int(unsafe.Sizeof(BootTraceResponseHeader{}))
	outBuf := make([]byte, hdrSize+int(maxEntries)*8)
	n, err := c.call(IoctlGetBootTrace, (*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)), &outBuf[0], uint32(len(outBuf)))
	if err != nil {
		return nil, err
	}
	if int(n) < hdrSize {
		return nil, nil
	}
	hdr := (*BootTraceResponseHeader)(unsafe.Pointer(&outBuf[0]))
	count := hdr.Count
	maxAvail := uint32((int(n) - hdrSize) / 8)
	if count > maxAvail {
		count = maxAvail
	}
	out := make([]uint64, count)
	for i := uint32(0); i < count; i++ {
		off := hdrSize + int(i)*8
		out[i] = binary.LittleEndian.Uint64(outBuf[off : off+8])
	}
	return out, nil
}

func (c *Client) PrefetchBlocks(volumeID uint32, blocks []uint64) error {
	if len(blocks) == 0 {
		return nil
	}
	if len(blocks) > MaxPrefetchBlocks {
		blocks = blocks[:MaxPrefetchBlocks]
	}
	hdrSize := int(unsafe.Sizeof(PrefetchRequestHeader{}))
	inBuf := make([]byte, hdrSize+len(blocks)*8)
	binary.LittleEndian.PutUint32(inBuf[0:4], volumeID)
	binary.LittleEndian.PutUint32(inBuf[4:8], uint32(len(blocks)))
	for i, b := range blocks {
		off := hdrSize + i*8
		binary.LittleEndian.PutUint64(inBuf[off:off+8], b)
	}
	_, err := c.call(IoctlPrefetchBlocks, &inBuf[0], uint32(len(inBuf)), nil, 0)
	return err
}

func (c *Client) AttachCowLog(req CowAttachRequest) error {
	_, err := c.call(IoctlAttachCowLog, (*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)), nil, 0)
	return err
}

func (c *Client) DetachCowLog(volumeID uint32, flushFirst bool) error {
	req := CowDetachRequest{VolumeID: volumeID}
	if flushFirst {
		req.FlushBeforeDetach = 1
	}
	_, err := c.call(IoctlDetachCowLog, (*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)), nil, 0)
	return err
}

func (c *Client) HotPackSave(req HotPackRequest) (HotPackResponse, error) {
	var resp HotPackResponse
	_, err := c.call(
		IoctlHotPackSave,
		(*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)),
		(*byte)(unsafe.Pointer(&resp)), uint32(unsafe.Sizeof(resp)),
	)
	return resp, err
}

func (c *Client) HotPackLoad(req HotPackRequest) (HotPackResponse, error) {
	var resp HotPackResponse
	_, err := c.call(
		IoctlHotPackLoad,
		(*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)),
		(*byte)(unsafe.Pointer(&resp)), uint32(unsafe.Sizeof(resp)),
	)
	return resp, err
}

// VolumeDiskInfo maps a drive letter (e.g. "C:") to its DiskNumber, PartitionNumber,
// NTFS BytesPerCluster, and live NTFS $Mft byte offset (for HotPack offline-modification anchor).
type VolumeDiskInfo struct {
	DriveLetter      string
	DiskNumber       uint32
	PartitionNumber  uint32
	BytesPerSector   uint32
	BytesPerCluster  uint64
	TotalClusters    uint64
	VolumeBytes      uint64
	MftByteOffset    uint64
	NtfsSerialNumber uint64
}

func normalizeDriveLetter(driveLetter string) string {
	dl := strings.TrimRight(strings.TrimSpace(driveLetter), `\/`)
	if len(dl) == 1 {
		dl += ":"
	}
	return strings.ToUpper(dl)
}

func QueryDriveDiskInfo(driveLetter string) (VolumeDiskInfo, error) {
	dl := normalizeDriveLetter(driveLetter)
	volPath := `\\.\` + dl
	p, err := syscall.UTF16PtrFromString(volPath)
	if err != nil {
		return VolumeDiskInfo{}, err
	}
	h, err := syscall.CreateFile(
		p,
		syscall.GENERIC_READ,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		0,
		0,
	)
	if err != nil {
		return VolumeDiskInfo{}, err
	}
	defer syscall.CloseHandle(h)

	info := VolumeDiskInfo{
		DriveLetter:     dl,
		BytesPerSector:  512,
		BytesPerCluster: 4096,
	}

	// 1. IOCTL_STORAGE_GET_DEVICE_NUMBER -> { DeviceType(u32), DeviceNumber(u32), PartitionNumber(u32) }
	var devNum [12]byte
	var ret uint32
	if err := syscall.DeviceIoControl(h, ioctlStorageGetDevNumber, nil, 0, &devNum[0], uint32(len(devNum)), &ret, nil); err == nil && ret >= 12 {
		info.DiskNumber = binary.LittleEndian.Uint32(devNum[4:8])
		info.PartitionNumber = binary.LittleEndian.Uint32(devNum[8:12])
	}

	// 2. IOCTL_DISK_GET_LENGTH_INFO -> exact raw partition byte length matching kernel Ext->VolumeBytes
	var lenBuf [8]byte
	if err := syscall.DeviceIoControl(h, ioctlDiskGetLengthInfo, nil, 0, &lenBuf[0], 8, &ret, nil); err == nil && ret >= 8 {
		info.VolumeBytes = binary.LittleEndian.Uint64(lenBuf[0:8])
	}

	// 3. FSCTL_GET_NTFS_VOLUME_DATA -> VolumeSerialNumber @ 0 (i64), TotalClusters @ 16 (i64),
	//    BytesPerSector @ 40 (u32), BytesPerCluster @ 44 (u32), MftStartLcn @ 64 (i64)
	var ntfsBuf [128]byte
	if err := syscall.DeviceIoControl(h, fsctlGetNtfsVolumeData, nil, 0, &ntfsBuf[0], uint32(len(ntfsBuf)), &ret, nil); err == nil && ret >= 72 {
		info.NtfsSerialNumber = binary.LittleEndian.Uint64(ntfsBuf[0:8])
		totClust := int64(binary.LittleEndian.Uint64(ntfsBuf[16:24]))
		bps := binary.LittleEndian.Uint32(ntfsBuf[40:44])
		if bps >= 512 && bps <= 4096 {
			info.BytesPerSector = bps
		}
		bpc := uint64(binary.LittleEndian.Uint32(ntfsBuf[44:48]))
		if bpc >= 512 && bpc <= 65536 {
			info.BytesPerCluster = bpc
		}
		if totClust > 0 {
			info.TotalClusters = uint64(totClust)
			if info.VolumeBytes == 0 {
				info.VolumeBytes = uint64(totClust) * info.BytesPerCluster
			}
		}
		mftLcn := binary.LittleEndian.Uint64(ntfsBuf[64:72])
		if mftLcn > 0 {
			info.MftByteOffset = mftLcn * info.BytesPerCluster
		}
	}

	// 4. Read raw VBR sector 0 (512B @ offset 0) to extract exact 64-bit LE VolumeSerialNumber @ 0x48
	//    matching kernel Phase-0 sector-0 identity verification byte-for-byte!
	var sec0 [512]byte
	var nRead uint32
	var ov0 syscall.Overlapped
	if rerr := syscall.ReadFile(h, sec0[:], &nRead, &ov0); rerr == nil && nRead == 512 {
		if string(sec0[0x03:0x0B]) == "NTFS    " {
			vbrSerial := binary.LittleEndian.Uint64(sec0[0x48:0x50])
			if vbrSerial != 0 {
				info.NtfsSerialNumber = vbrSerial
			}
		}
	}

	return info, nil
}

// QueryHandlePhysicalExtents extracts physical byte extents on the volume directly from an already-open
// file handle using FSCTL_GET_RETRIEVAL_POINTERS (TOC-TOU-safe when called after FSCTL_MARK_HANDLE!).
func QueryHandlePhysicalExtents(handle uintptr, label string, bytesPerCluster uint64) ([]CowExtent, error) {
	return queryHandlePhysicalExtents(syscall.Handle(handle), label, bytesPerCluster)
}

func queryHandlePhysicalExtents(h syscall.Handle, label string, bytesPerCluster uint64) ([]CowExtent, error) {
	if bytesPerCluster == 0 {
		bytesPerCluster = 4096
	}
	var extents []CowExtent
	var startVcn int64 = 0
	outBuf := make([]byte, 64*1024)

	for {
		var inBuf [8]byte
		binary.LittleEndian.PutUint64(inBuf[:], uint64(startVcn))
		var ret uint32
		err := syscall.DeviceIoControl(
			h,
			fsctlGetRetrievalPointers,
			&inBuf[0], 8,
			&outBuf[0], uint32(len(outBuf)),
			&ret,
			nil,
		)
		more := false
		if err != nil {
			if errno, ok := err.(syscall.Errno); ok && errno == syscall.ERROR_MORE_DATA {
				more = true
			} else {
				return nil, fmt.Errorf("FSCTL_GET_RETRIEVAL_POINTERS failed on %s: %w", label, err)
			}
		}
		if ret < 16 {
			break
		}
		extentCount := binary.LittleEndian.Uint32(outBuf[0:4])
		prevVcn := int64(binary.LittleEndian.Uint64(outBuf[8:16]))
		for i := uint32(0); i < extentCount; i++ {
			off := 16 + int(i)*16
			if off+16 > int(ret) {
				break
			}
			nextVcn := int64(binary.LittleEndian.Uint64(outBuf[off : off+8]))
			lcn := int64(binary.LittleEndian.Uint64(outBuf[off+8 : off+16]))
			clusters := nextVcn - prevVcn
			if lcn < 0 {
				return nil, fmt.Errorf("file %s contains sparse/unallocated hole; must be fully allocated", label)
			}
			if clusters > 0 {
				ext := CowExtent{
					StartByteOffset: uint64(lcn) * bytesPerCluster,
					LengthBytes:     uint64(clusters) * bytesPerCluster,
				}
				// Merge contiguous adjacent extents automatically
				if len(extents) > 0 {
					last := &extents[len(extents)-1]
					if last.StartByteOffset+last.LengthBytes == ext.StartByteOffset {
						last.LengthBytes += ext.LengthBytes
						prevVcn = nextVcn
						continue
					}
				}
				extents = append(extents, ext)
			}
			prevVcn = nextVcn
		}
		startVcn = prevVcn
		if !more || len(extents) > MaxCowExtents {
			break
		}
	}

	if len(extents) == 0 {
		return nil, fmt.Errorf("no physical extents returned for %s", label)
	}
	if len(extents) > MaxCowExtents {
		return nil, fmt.Errorf("file %s is too fragmented (%d extents > %d); defragment or recreate on free space", label, len(extents), MaxCowExtents)
	}
	return extents, nil
}

// QueryFilePhysicalExtents extracts physical byte extents on the volume for a pre-allocated file
// using FILE_READ_ATTRIBUTES + FSCTL_GET_RETRIEVAL_POINTERS (succeeds even when AnertiaSvc holds
// an exclusive dwShareMode=0 data lock on the file!).
func QueryFilePhysicalExtents(filePath string, bytesPerCluster uint64) ([]CowExtent, error) {
	p, err := syscall.UTF16PtrFromString(filePath)
	if err != nil {
		return nil, err
	}
	h, err := syscall.CreateFile(
		p,
		fileReadAttributes,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		fileFlagBackupSemantic,
		0,
	)
	if err != nil {
		f, ferr := os.Open(filePath)
		if ferr != nil {
			return nil, err
		}
		defer f.Close()
		return queryHandlePhysicalExtents(syscall.Handle(f.Fd()), filePath, bytesPerCluster)
	}
	defer syscall.CloseHandle(h)
	return queryHandlePhysicalExtents(h, filePath, bytesPerCluster)
}
