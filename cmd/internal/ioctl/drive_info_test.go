package ioctl

import (
	"encoding/binary"
	"errors"
	"testing"
)

func mockVolume(code uint32, buf []byte) (uint32, error) {
	switch code {
	case ioctlStorageGetDevNumber:
		binary.LittleEndian.PutUint32(buf[4:], 7)
		binary.LittleEndian.PutUint32(buf[8:], 3)
	case ioctlDiskGetLengthInfo:
		binary.LittleEndian.PutUint64(buf, 1<<36)
	case fsctlGetNtfsVolumeData:
		binary.LittleEndian.PutUint64(buf, 123)
		binary.LittleEndian.PutUint64(buf[16:], 1<<19)
		binary.LittleEndian.PutUint32(buf[40:], 4096)
		binary.LittleEndian.PutUint32(buf[44:], 128<<10)
		binary.LittleEndian.PutUint64(buf[64:], 23)
	default:
		return 0, errors.New("unexpected query")
	}
	return uint32(len(buf)), nil
}

func TestIdentityDoesNotQueryNTFS(t *testing.T) {
	calls := 0
	generic := func(code uint32, out []byte) (uint32, error) {
		if code == fsctlGetNtfsVolumeData {
			calls++
			return 0, errors.New("NTFS control unsupported")
		}
		return mockVolume(code, out)
	}
	d, err := readDriveInfo("D:", false, generic)
	want := VolumeDiskInfo{DriveLetter: "D:", DiskNumber: 7, PartitionNumber: 3, VolumeBytes: 1 << 36}
	if err != nil || calls != 0 || d != want {
		t.Fatalf("ordinary lookup got %+v (%v), NTFS calls %d", d, err, calls)
	}
	if info, err := readDriveInfo("D:", true, generic); err == nil || info != (VolumeDiskInfo{}) || calls != 1 {
		t.Fatalf("unverified backing metadata %+v (%v), NTFS calls %d", info, err, calls)
	}
}

func TestDriveMetadataIsVerified(t *testing.T) {
	info, err := readDriveInfo("D:", true, mockVolume)
	if err != nil || info.BytesPerCluster != 128<<10 || info.MftByteOffset != 23*128<<10 || info.NtfsSerialNumber != 123 {
		t.Fatalf("incorrect 128 KiB NTFS geometry %+v (%v)", info, err)
	}
	for _, tc := range []struct {
		name    string
		code, n uint32
		zero    bool
	}{
		{"truncated disk number", ioctlStorageGetDevNumber, 11, false},
		{"truncated length", ioctlDiskGetLengthInfo, 7, false},
		{"zero length", ioctlDiskGetLengthInfo, 8, true},
		{"truncated NTFS", fsctlGetNtfsVolumeData, 71, false},
		{"zero NTFS", fsctlGetNtfsVolumeData, 96, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			malformed := func(code uint32, out []byte) (uint32, error) {
				n, err := mockVolume(code, out)
				if code == tc.code {
					if tc.zero {
						clear(out)
					}
					n = tc.n
				}
				return n, err
			}
			if _, err := readDriveInfo("D:", true, malformed); err == nil {
				t.Fatal("accepted unverifiable backing geometry")
			}
			if _, err := readDriveInfo("D:", false, malformed); (err == nil) != (tc.code == fsctlGetNtfsVolumeData) {
				t.Fatalf("generic query: %v", err)
			}
		})
	}
}
