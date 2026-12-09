package main

import (
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestTG03_CowFailureWriteThroughFallbackPolicy(t *testing.T) {
	req := cowAttachFailurePolicyRequest(3)
	if req.VolumeID != 3 {
		t.Fatalf("VolumeID = %d, want 3", req.VolumeID)
	}
	if (req.SetMask&ioctl.PolicySetDeferMs) == 0 || (req.SetMask&ioctl.PolicySetHonorAppFlush) == 0 {
		t.Fatalf("fallback policy SetMask missing required bits: 0x%x", req.SetMask)
	}
	if req.DeferWriteMs != 0 || req.HonorAppFlush != 1 {
		t.Fatalf("fallback policy must enforce 0ms Write-Through + strict flush, got %+v", req)
	}
}
