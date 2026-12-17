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
	want := uint32(unsafe.Sizeof(out))
	n, err := c.call(IoctlGetGlobalStatus, nil, 0, (*byte)(unsafe.Pointer(&out)), want)
	if err != nil {
		return GlobalStatus{}, err
	}
	if n != want {
		return GlobalStatus{}, fmt.Errorf("invalid global status size %d (want %d)", n, want)
	}
	return out, nil
}

func (c *Client) ListVolumes() ([]VolumeInfo, error) {
	var list VolumeList
	want := uint32(unsafe.Sizeof(list))
	got, err := c.call(IoctlListVolumes, nil, 0, (*byte)(unsafe.Pointer(&list)), want)
	if err != nil {
		return nil, err
	}
	n := list.Count
	if got != want || n > MaxVolumes {
		return nil, fmt.Errorf("invalid volume list (%d bytes, %d volumes)", got, n)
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
	return c.hotPack(IoctlHotPackSave, &req)
}

func (c *Client) HotPackLoad(req HotPackRequest) (HotPackResponse, error) {
	return c.hotPack(IoctlHotPackLoad, &req)
}

func (c *Client) hotPack(code uint32, req *HotPackRequest) (HotPackResponse, error) {
	var resp HotPackResponse
	want := uint32(unsafe.Sizeof(resp))
	n, err := c.call(
		code, (*byte)(unsafe.Pointer(req)), uint32(unsafe.Sizeof(*req)),
		(*byte)(unsafe.Pointer(&resp)), want,
	)
	if err != nil {
		return HotPackResponse{}, err
	}
	if n != want {
		return HotPackResponse{}, fmt.Errorf("HotPack IOCTL %#x returned %d bytes, expected %d", code, n, want)
	}
	return resp, nil
}

func normalizeDriveLetter(driveLetter string) string {
	dl := strings.TrimRight(strings.TrimSpace(driveLetter), `\/`)
	if len(dl) == 1 {
		dl += ":"
	}
	return strings.ToUpper(dl)
}

func queryDrive(driveLetter string, requireNTFS bool) (VolumeDiskInfo, error) {
	dl := normalizeDriveLetter(driveLetter)
	if len(dl) != 2 || dl[1] != ':' || dl[0] < 'A' || dl[0] > 'Z' {
		return VolumeDiskInfo{}, fmt.Errorf("expected a drive letter, got %q", driveLetter)
	}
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

	return readDriveInfo(dl, requireNTFS, func(code uint32, out []byte) (uint32, error) {
		var ret uint32
		err := syscall.DeviceIoControl(h, code, nil, 0, &out[0], uint32(len(out)), &ret, nil)
		return ret, err
	})
}

// QueryHandlePhysicalExtents extracts physical byte extents on the volume directly from an already-open
// file handle using FSCTL_GET_RETRIEVAL_POINTERS (TOC-TOU-safe when called after FSCTL_MARK_HANDLE!).
func QueryHandlePhysicalExtents(handle uintptr, label string, bytesPerCluster uint64) ([]CowExtent, error) {
	return queryHandlePhysicalExtents(syscall.Handle(handle), label, bytesPerCluster)
}

func queryHandlePhysicalExtents(h syscall.Handle, label string, bytesPerCluster uint64) ([]CowExtent, error) {
	if !validClusterBytes(bytesPerCluster) {
		return nil, fmt.Errorf("%s: invalid NTFS cluster size %d", label, bytesPerCluster)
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
		if ret < 16 || ret > uint32(len(outBuf)) {
			return nil, fmt.Errorf("%s: invalid retrieval pointer length", label)
		}
		extentCount := binary.LittleEndian.Uint32(outBuf[0:4])
		prevVcn := int64(binary.LittleEndian.Uint64(outBuf[8:16]))
		if extentCount == 0 || extentCount > (ret-16)/16 || prevVcn != startVcn {
			return nil, fmt.Errorf("%s: incomplete NTFS extent map", label)
		}
		for i := uint32(0); i < extentCount; i++ {
			off := 16 + int(i)*16
			nextVcn := int64(binary.LittleEndian.Uint64(outBuf[off : off+8]))
			lcn := int64(binary.LittleEndian.Uint64(outBuf[off+8 : off+16]))
			clusters := nextVcn - prevVcn
			if lcn < 0 {
				return nil, fmt.Errorf("file %s contains sparse/unallocated hole; must be fully allocated", label)
			}
			if nextVcn <= prevVcn {
				return nil, fmt.Errorf("%s: non-increasing VCN", label)
			}
			{
				ext, xerr := physicalExtent(uint64(lcn), uint64(clusters), bytesPerCluster)
				if xerr != nil {
					return nil, xerr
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
