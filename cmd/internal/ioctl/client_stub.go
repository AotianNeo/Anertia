//go:build !windows

package ioctl

import "errors"

var errNotWindows = errors.New("Anertia kernel driver IOCTL is only available on Windows")

type Client struct{}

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

func Open() (*Client, error)                                       { return nil, errNotWindows }
func (c *Client) Close() error                                     { return nil }
func (c *Client) GetGlobalStatus() (GlobalStatus, error)           { return GlobalStatus{}, errNotWindows }
func (c *Client) ListVolumes() ([]VolumeInfo, error)               { return nil, errNotWindows }
func (c *Client) FlushVolume(uint32, bool) error                   { return errNotWindows }
func (c *Client) SetPolicy(PolicyRequest) error                    { return errNotWindows }
func (c *Client) GetBootTrace(uint32, uint32) ([]uint64, error)    { return nil, errNotWindows }
func (c *Client) PrefetchBlocks(uint32, []uint64) error            { return errNotWindows }
func (c *Client) AttachCowLog(CowAttachRequest) error              { return errNotWindows }
func (c *Client) DetachCowLog(uint32, bool) error                  { return errNotWindows }
func (c *Client) HotPackSave(HotPackRequest) (HotPackResponse, error) {
	return HotPackResponse{}, errNotWindows
}
func (c *Client) HotPackLoad(HotPackRequest) (HotPackResponse, error) {
	return HotPackResponse{}, errNotWindows
}
func QueryDriveDiskInfo(string) (VolumeDiskInfo, error) { return VolumeDiskInfo{}, errNotWindows }
func QueryFilePhysicalExtents(string, uint64) ([]CowExtent, error) {
	return nil, errNotWindows
}
func QueryHandlePhysicalExtents(uintptr, string, uint64) ([]CowExtent, error) {
	return nil, errNotWindows
}
