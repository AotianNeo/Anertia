//go:build !windows

package ioctl

func (c *Client) SetMLModel(MLSetModelRequest) error { return errNotWindows }
func (c *Client) ToggleML(uint32, bool) error        { return errNotWindows }
func (c *Client) ResetMLModel(uint32) error          { return errNotWindows }
func (c *Client) ReadMLTrace(uint32, uint32) (MLTraceResponseHeader, []MLTraceEvent, error) {
	return MLTraceResponseHeader{}, nil, errNotWindows
}
func (c *Client) GetMLStats(uint32) (MLStats, error) {
	return MLStats{}, errNotWindows
}
