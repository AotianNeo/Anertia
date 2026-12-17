//go:build windows

package ioctl

import (
	"fmt"
	"unsafe"
)

func (c *Client) GetIOStats(volumeID uint32) (IOStats, error) {
	var stats IOStats
	n, err := c.call(ioctlGetIOStats, (*byte)(unsafe.Pointer(&volumeID)), uint32(unsafe.Sizeof(volumeID)),
		(*byte)(unsafe.Pointer(&stats)), uint32(unsafe.Sizeof(stats)))
	if err != nil {
		return IOStats{}, err
	}
	if n != uint32(unsafe.Sizeof(stats)) {
		return IOStats{}, fmt.Errorf("I/O statistics returned %d bytes", n)
	}
	return stats, nil
}
