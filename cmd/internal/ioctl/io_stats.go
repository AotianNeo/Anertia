package ioctl

import "unsafe"

const GlobalIOStats = 1 << 1

var ioctlGetIOStats = ctlCode(DeviceType, 0x80E, MethodBuffered, FileReadAccess)

// IOStats reports requests and packet use since volume attachment.
type IOStats struct {
	InlineHits        uint64 `json:"inline_hits"`
	InlineBypasses    uint64 `json:"inline_bypasses"`
	WorkerReads       uint64 `json:"worker_reads"`
	PacketAllocations uint64 `json:"packet_allocations"`
	PacketReuses      uint64 `json:"packet_reuses"`
	ScanBypasses      uint64 `json:"scan_bypasses"`
	RangeWaits        uint64 `json:"range_waits"`
}

var (
	_ [56 - unsafe.Sizeof(IOStats{})]byte
	_ [unsafe.Sizeof(IOStats{}) - 56]byte
)
