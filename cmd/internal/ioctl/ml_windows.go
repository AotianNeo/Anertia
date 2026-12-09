//go:build windows

package ioctl

import (
	"encoding/binary"
	"fmt"
	"unsafe"
)

// SetMLModel sends IOCTL_ANERTIA_SET_ML_MODEL to toggle ML, hot-swap a validated GBDT model blob,
// or reset to the built-in kernel default model.
func (c *Client) SetMLModel(req MLSetModelRequest) error {
	if (req.SetMask & MLSetModel) != 0 {
		if err := ValidateMLModelBlob(&req.Model); err != nil {
			return fmt.Errorf("refusing to upload invalid MLModelBlob: %w", err)
		}
	}
	_, err := c.call(IoctlSetMLModel, (*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)), nil, 0)
	return err
}

// ToggleML enables or disables the kernel ML integer data-plane cleanly for live A/B tests.
func (c *Client) ToggleML(volumeID uint32, enabled bool) error {
	req := MLSetModelRequest{
		VolumeID: volumeID,
		SetMask:  MLSetEnabled,
	}
	if enabled {
		req.MLEnabled = 1
	}
	_, err := c.call(IoctlSetMLModel, (*byte)(unsafe.Pointer(&req)), MLSetModelReqMinSize, nil, 0)
	return err
}

// ResetMLModel restores the kernel's built-in default integer GBDT model on volumeID.
func (c *Client) ResetMLModel(volumeID uint32) error {
	req := MLSetModelRequest{
		VolumeID: volumeID,
		SetMask:  MLResetDefault,
	}
	_, err := c.call(IoctlSetMLModel, (*byte)(unsafe.Pointer(&req)), MLSetModelReqMinSize, nil, 0)
	return err
}

// ReadMLTrace drains up to maxEntries (clamped to MLTraceRingCapacity=4096) compact 16-byte
// IC_ML_TRACE_EVENT records from the target volume's lock-free trace ring buffer.
func (c *Client) ReadMLTrace(volumeID uint32, maxEntries uint32) (MLTraceResponseHeader, []MLTraceEvent, error) {
	if maxEntries == 0 || maxEntries > MLTraceRingCapacity {
		maxEntries = MLTraceRingCapacity
	}
	req := MLTraceRequest{
		VolumeID:   volumeID,
		MaxEntries: maxEntries,
	}
	outBuf := make([]byte, MLTraceRespHdrSize+int(maxEntries)*MLTraceEventSize)
	n, err := c.call(
		IoctlReadMLTrace,
		(*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)),
		&outBuf[0], uint32(len(outBuf)),
	)
	if err != nil {
		return MLTraceResponseHeader{}, nil, err
	}
	if int(n) < MLTraceRespHdrSize {
		return MLTraceResponseHeader{}, nil, nil
	}

	hdr := MLTraceResponseHeader{
		VolumeID:     binary.LittleEndian.Uint32(outBuf[0:4]),
		Count:        binary.LittleEndian.Uint32(outBuf[4:8]),
		DroppedTotal: binary.LittleEndian.Uint64(outBuf[8:16]),
		TotalOps:     binary.LittleEndian.Uint64(outBuf[16:24]),
		TimestampMs:  binary.LittleEndian.Uint64(outBuf[24:32]),
		FillPct:      binary.LittleEndian.Uint32(outBuf[32:36]),
		InBootWindow: binary.LittleEndian.Uint32(outBuf[36:40]),
	}

	maxAvail := uint32((int(n) - MLTraceRespHdrSize) / MLTraceEventSize)
	count := hdr.Count
	if count > maxAvail {
		count = maxAvail
	}
	events := make([]MLTraceEvent, count)
	for i := uint32(0); i < count; i++ {
		off := MLTraceRespHdrSize + int(i)*MLTraceEventSize
		events[i] = MLTraceEvent{
			BlockIdx:       binary.LittleEndian.Uint64(outBuf[off : off+8]),
			Sectors:        binary.LittleEndian.Uint16(outBuf[off+8 : off+10]),
			Flags:          binary.LittleEndian.Uint16(outBuf[off+10 : off+12]),
			DeltaOpsBucket: binary.LittleEndian.Uint16(outBuf[off+12 : off+14]),
			ZonePct:        outBuf[off+14],
			FillPct:        outBuf[off+15],
		}
	}
	hdr.Count = count
	return hdr, events, nil
}

// GetMLStats queries live kernel ML inference, admission/bypass, eviction rescue,
// circuit-breaker, and prefetch hit statistics for volumeID.
func (c *Client) GetMLStats(volumeID uint32) (MLStats, error) {
	req := MLStatsRequest{VolumeID: volumeID}
	var out MLStats
	_, err := c.call(
		IoctlGetMLStats,
		(*byte)(unsafe.Pointer(&req)), uint32(unsafe.Sizeof(req)),
		(*byte)(unsafe.Pointer(&out)), uint32(unsafe.Sizeof(out)),
	)
	return out, err
}
