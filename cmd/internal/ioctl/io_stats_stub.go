//go:build !windows

package ioctl

func (c *Client) GetIOStats(uint32) (IOStats, error) {
	return IOStats{}, errNotWindows
}
