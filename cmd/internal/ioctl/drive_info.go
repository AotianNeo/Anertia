package ioctl

import (
	"encoding/binary"
	"fmt"
)

const (
	fsctlGetNtfsVolumeData   = 0x00090064
	ioctlStorageGetDevNumber = 0x002D1080
	ioctlDiskGetLengthInfo   = 0x0007405C
)

// VolumeDiskInfo always contains the disk, partition and size. Only the
// NTFS-specific query fills in geometry, the serial number and the MFT offset.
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

// QueryDriveIdentity resolves a drive for ordinary volume controls. Neither
// a filesystem query nor a guessed cluster size is necessary for this path.
func QueryDriveIdentity(drive string) (VolumeDiskInfo, error) {
	return queryDrive(drive, false)
}

// QueryDriveDiskInfo additionally requires valid NTFS geometry. Physical
// placement, boot mappings and journal operations must use this form.
func QueryDriveDiskInfo(drive string) (VolumeDiskInfo, error) {
	return queryDrive(drive, true)
}

// readDriveInfo issues every query against the same open volume handle.
// Non-NTFS filesystems can identify their volume without supporting FSCTLs.
func readDriveInfo(dl string, requireNTFS bool, query func(uint32, []byte) (uint32, error)) (VolumeDiskInfo, error) {
	info := VolumeDiskInfo{DriveLetter: dl}
	var devNum [12]byte
	if n, err := query(ioctlStorageGetDevNumber, devNum[:]); err != nil || n != uint32(len(devNum)) {
		return VolumeDiskInfo{}, fmt.Errorf("%s: cannot verify disk number (%d bytes, %v)", dl, n, err)
	}
	info.DiskNumber = binary.LittleEndian.Uint32(devNum[4:8])
	info.PartitionNumber = binary.LittleEndian.Uint32(devNum[8:12])
	if info.DiskNumber == ^uint32(0) || info.PartitionNumber == ^uint32(0) {
		return VolumeDiskInfo{}, fmt.Errorf("%s: disk or partition number unavailable", dl)
	}
	var size [8]byte
	if n, err := query(ioctlDiskGetLengthInfo, size[:]); err != nil || n != uint32(len(size)) {
		return VolumeDiskInfo{}, fmt.Errorf("%s: cannot verify partition length (%d bytes, %v)", dl, n, err)
	}
	info.VolumeBytes = binary.LittleEndian.Uint64(size[:])
	if int64(info.VolumeBytes) <= 0 {
		return VolumeDiskInfo{}, fmt.Errorf("%s: invalid partition length", dl)
	}
	if !requireNTFS {
		return info, nil
	}
	var ntfsBuf [128]byte
	if n, err := query(fsctlGetNtfsVolumeData, ntfsBuf[:]); err != nil || n < 72 || n > uint32(len(ntfsBuf)) {
		return VolumeDiskInfo{}, fmt.Errorf("%s: cannot verify NTFS geometry (%d bytes, %v)", dl, n, err)
	}
	info.NtfsSerialNumber = binary.LittleEndian.Uint64(ntfsBuf[0:8])
	info.TotalClusters = binary.LittleEndian.Uint64(ntfsBuf[16:24])
	info.BytesPerSector = binary.LittleEndian.Uint32(ntfsBuf[40:44])
	info.BytesPerCluster = uint64(binary.LittleEndian.Uint32(ntfsBuf[44:48]))
	mft := binary.LittleEndian.Uint64(ntfsBuf[64:72])
	if (info.BytesPerSector != 512 && info.BytesPerSector != 4096) ||
		!validClusterBytes(info.BytesPerCluster) || info.BytesPerCluster < uint64(info.BytesPerSector) ||
		info.TotalClusters == 0 || info.TotalClusters > 0xffffffff || info.TotalClusters > info.VolumeBytes/info.BytesPerCluster ||
		mft >= info.TotalClusters || info.NtfsSerialNumber == 0 {
		return VolumeDiskInfo{}, fmt.Errorf("%s: inconsistent NTFS volume geometry", dl)
	}
	info.MftByteOffset = mft * info.BytesPerCluster
	return info, nil
}
