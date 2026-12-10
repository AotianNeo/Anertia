package main

import (
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"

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

func TestU03_BuildActiveMLVolumePlansMultiPartitionAndSecondaryHDD(t *testing.T) {
	dataDir := filepath.Join("C:", "ProgramData", "Anertia")

	// Case 1: Split OS HDD (C: + D:) plus an inactive SSD volume
	vols := []ioctl.VolumeInfo{
		{VolumeID: 1, DiskNumber: 0, PartitionNumber: 3, Flags: ioctl.VolFlagCachingActive | ioctl.VolFlagSystemBoot},
		{VolumeID: 2, DiskNumber: 0, PartitionNumber: 4, Flags: ioctl.VolFlagCachingActive},
		{VolumeID: 3, DiskNumber: 1, PartitionNumber: 1, Flags: 0}, // inactive SSD -> skipped
	}
	plans := buildActiveMLVolumePlans(vols, dataDir, 1, true)
	if len(plans) != 2 {
		t.Fatalf("split HDD plans = %d, want 2 (%+v)", len(plans), plans)
	}
	if plans[0].VolumeID != 1 || filepath.Base(plans[0].StorePath) != "ml_model.bin" {
		t.Fatalf("primary OS plan = %+v, want vol 1 -> ml_model.bin", plans[0])
	}
	if plans[1].VolumeID != 2 || filepath.Base(plans[1].StorePath) != "ml_model_d0_p4.bin" {
		t.Fatalf("secondary partition plan = %+v, want vol 2 -> ml_model_d0_p4.bin", plans[1])
	}
	if plans[0].StorePath == plans[1].StorePath {
		t.Fatalf("multi-volume store paths must be distinct: %s", plans[0].StorePath)
	}

	// Case 2: SSD C: (inactive) + Secondary HDD D: (active via CacheNonSystemDisks)
	volsSSDPlusHDD := []ioctl.VolumeInfo{
		{VolumeID: 0, DiskNumber: 0, PartitionNumber: 3, Flags: ioctl.VolFlagSystemBoot}, // SSD C: not active
		{VolumeID: 4, DiskNumber: 1, PartitionNumber: 1, Flags: ioctl.VolFlagCachingActive},
	}
	plans2 := buildActiveMLVolumePlans(volsSSDPlusHDD, dataDir, 0, false)
	if len(plans2) != 1 || plans2[0].VolumeID != 4 || filepath.Base(plans2[0].StorePath) != "ml_model_d1_p1.bin" {
		t.Fatalf("SSD-C: + HDD-D: plans = %+v, want vol 4 -> ml_model_d1_p1.bin", plans2)
	}
}

func TestU04_DeferredHotPackRunnerStopsCleanlyAndShutdownOnlySeal(t *testing.T) {
	if shouldSealHotPackOnCheckpoint("periodic") {
		t.Fatal("periodic checkpoint must NOT seal/arm Phase-0 HotPack")
	}
	if !shouldSealHotPackOnCheckpoint("shutdown") {
		t.Fatal("shutdown checkpoint must seal/arm Phase-0 HotPack")
	}

	// Verify StopAndWait cancels a pending delayed goroutine immediately without firing callback.
	var called atomic.Int32
	var r deferredHotPackRunner
	stopCh := make(chan struct{})
	r.Start(5*time.Second, stopCh, func() {
		called.Add(1)
	})
	start := time.Now()
	r.StopAndWait()
	if elapsed := time.Since(start); elapsed > time.Second {
		t.Fatalf("StopAndWait blocked for %v instead of cancelling immediately", elapsed)
	}
	if called.Load() != 0 {
		t.Fatalf("cancelled deferred HotPack runner still invoked callback")
	}
	if !r.IsStopping() {
		t.Fatal("expected IsStopping() == true after StopAndWait")
	}

	// Verify StopAndWait waits for an already-running callback to finish before returning.
	var r2 deferredHotPackRunner
	entered := make(chan struct{})
	release := make(chan struct{})
	var finished atomic.Bool
	r2.Start(time.Millisecond, make(chan struct{}), func() {
		close(entered)
		<-release
		finished.Store(true)
	})
	<-entered
	waitDone := make(chan struct{})
	go func() {
		r2.StopAndWait()
		close(waitDone)
	}()
	select {
	case <-waitDone:
		t.Fatal("StopAndWait returned while deferred HotPack callback was still running!")
	case <-time.After(20 * time.Millisecond):
	}
	close(release)
	<-waitDone
	if !finished.Load() {
		t.Fatal("StopAndWait returned before callback finished")
	}
}
