package ml

import (
	"path/filepath"
	"sync"
	"testing"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

type fakeDriverClient struct {
	mu             sync.Mutex
	mlEnabled      uint32
	traceQueue     [][]ioctl.MLTraceEvent
	prefetches     [][]uint64
	uploadedModels []ioctl.MLModelBlob
	setMasks       []uint32
}

func (f *fakeDriverClient) GetMLStats(volID uint32) (ioctl.MLStats, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	return ioctl.MLStats{
		VolumeID:  volID,
		MLEnabled: f.mlEnabled,
	}, nil
}

func (f *fakeDriverClient) ReadMLTrace(volID uint32, maxEntries uint32) (ioctl.MLTraceResponseHeader, []ioctl.MLTraceEvent, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if len(f.traceQueue) == 0 {
		return ioctl.MLTraceResponseHeader{VolumeID: volID}, nil, nil
	}
	batch := f.traceQueue[0]
	f.traceQueue = f.traceQueue[1:]
	return ioctl.MLTraceResponseHeader{VolumeID: volID, Count: uint32(len(batch))}, batch, nil
}

func (f *fakeDriverClient) SetMLModel(req ioctl.MLSetModelRequest) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.setMasks = append(f.setMasks, req.SetMask)
	if (req.SetMask & ioctl.MLSetModel) != 0 {
		f.uploadedModels = append(f.uploadedModels, req.Model)
	}
	return nil
}

func (f *fakeDriverClient) PrefetchBlocks(volID uint32, blocks []uint64) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	cp := append([]uint64(nil), blocks...)
	f.prefetches = append(f.prefetches, cp)
	return nil
}

func TestControllerRespectsDisabledToggleForCleanAB(t *testing.T) {
	dir := t.TempDir()
	fake := &fakeDriverClient{
		mlEnabled:  0, // ML OFF -> Pure ARC A/B mode!
		traceQueue: [][]ioctl.MLTraceEvent{generateScanPlusHotTrace(4096, 11)},
	}
	cfg := DefaultControllerConfig(0, filepath.Join(dir, ModelStoreFileName))
	cfg.BootQuietDelay = 0
	ctrl := NewController(fake, cfg)

	delay := ctrl.Step(time.Now())
	if delay != cfg.DisabledPeriod {
		t.Fatalf("delay while disabled = %v, want %v", delay, cfg.DisabledPeriod)
	}
	if len(fake.prefetches) != 0 || len(fake.uploadedModels) != 0 {
		t.Fatalf("ML disabled must emit 0 prefetches and 0 model pushes, got prefetches=%d models=%d",
			len(fake.prefetches), len(fake.uploadedModels))
	}
	// Trace queue should not even be drained while disabled
	if len(fake.traceQueue) != 1 {
		t.Fatalf("expected traceQueue untouched while disabled")
	}
}

func TestControllerEndToEndMarkovPrefetchGBDTTrainAndPersistence(t *testing.T) {
	dir := t.TempDir()
	storePath := filepath.Join(dir, ModelStoreFileName)
	fake := &fakeDriverClient{mlEnabled: 1}

	// Build 3 training launches of a 5-block app followed by a 4th launch trigger
	launch := []uint64{9000, 3000, 7000, 1000, 5000}
	mkLaunchEvents := func() []ioctl.MLTraceEvent {
		ev := make([]ioctl.MLTraceEvent, len(launch))
		for i, b := range launch {
			ev[i] = ioctl.MLTraceEvent{BlockIdx: b, Sectors: 32, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss, ZonePct: 10, FillPct: 80}
		}
		return ev
	}
	fake.traceQueue = append(fake.traceQueue,
		mkLaunchEvents(),
		mkLaunchEvents(),
		mkLaunchEvents(),
		[]ioctl.MLTraceEvent{{BlockIdx: 9000, Sectors: 32, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss, ZonePct: 10, FillPct: 80}},
		generateScanPlusHotTrace(4096, 55),
	)

	cfg := DefaultControllerConfig(2, storePath)
	cfg.BootQuietDelay = 0
	cfg.Logger = func(string, ...any) {}
	ctrl := NewController(fake, cfg)

	base := time.Date(2026, 12, 9, 13, 0, 0, 0, time.UTC)
	for i := 0; i < 5; i++ {
		ctrl.Step(base.Add(time.Duration(i*10) * time.Second))
	}

	if len(fake.prefetches) != 1 {
		t.Fatalf("expected 1 coalesced Markov prefetch batch on 4th launch, got %d (%v)", len(fake.prefetches), fake.prefetches)
	}
	wantPrefetch := []uint64{1000, 3000, 5000, 7000}
	if len(fake.prefetches[0]) != len(wantPrefetch) {
		t.Fatalf("prefetch blocks = %v, want %v", fake.prefetches[0], wantPrefetch)
	}
	for i := range wantPrefetch {
		if fake.prefetches[0][i] != wantPrefetch[i] {
			t.Fatalf("prefetch[%d] = %d, want %d", i, fake.prefetches[0][i], wantPrefetch[i])
		}
	}

	if len(fake.uploadedModels) != 1 {
		t.Fatalf("expected 1 trained GBDT model pushed, got %d", len(fake.uploadedModels))
	}
	if fake.setMasks[0] != ioctl.MLSetModel {
		t.Fatalf("SetMask = 0x%x, want MLSetModel (must not override ml_enabled)", fake.setMasks[0])
	}
	if fake.uploadedModels[0].Version != 1 {
		t.Fatalf("uploaded model version = %d, want 1", fake.uploadedModels[0].Version)
	}

	// Save checkpoint and verify fresh controller reloads GBDT + Markov after reboot!
	if err := ctrl.SaveCheckpoint("shutdown"); err != nil {
		t.Fatalf("SaveCheckpoint failed: %v", err)
	}

	fake2 := &fakeDriverClient{
		mlEnabled: 1,
		traceQueue: [][]ioctl.MLTraceEvent{
			{{BlockIdx: 9000, Sectors: 32, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss, ZonePct: 10, FillPct: 80}},
		},
	}
	ctrl2 := NewController(fake2, cfg)
	ctrl2.loadPersistedState()
	if len(fake2.uploadedModels) != 1 || fake2.uploadedModels[0].Version != 1 {
		t.Fatalf("restarted controller did not push persisted GBDT v1: %+v", fake2.uploadedModels)
	}
	ctrl2.Step(base.Add(120 * time.Second))
	if len(fake2.prefetches) != 1 || len(fake2.prefetches[0]) != 4 {
		t.Fatalf("restarted controller did not emit persisted Markov prefetch: %v", fake2.prefetches)
	}
}

func TestControllerDiscardsStaleTraceOnReEnableTransition(t *testing.T) {
	dir := t.TempDir()
	fake := &fakeDriverClient{
		mlEnabled: 0,
		traceQueue: [][]ioctl.MLTraceEvent{
			// Stale batch accumulated during ml-toggle --disable
			{{BlockIdx: 1111, Sectors: 32, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss}},
			// Fresh batch after ml-toggle --enable
			{{BlockIdx: 2222, Sectors: 32, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss}},
		},
	}
	cfg := DefaultControllerConfig(0, filepath.Join(dir, ModelStoreFileName))
	cfg.BootQuietDelay = 0
	ctrl := NewController(fake, cfg)

	t0 := time.Date(2026, 12, 9, 14, 0, 0, 0, time.UTC)
	// Step 1: disabled -> must not drain
	ctrl.Step(t0)
	if len(fake.traceQueue) != 2 {
		t.Fatalf("disabled step should not drain trace queue")
	}

	// Transition 0 -> 1: must drain & discard the stale batch without feeding Markov/trainer!
	fake.mlEnabled = 1
	delay := ctrl.Step(t0.Add(2 * time.Second))
	if delay != cfg.BurstDrainPeriod {
		t.Fatalf("transition step delay = %v, want %v", delay, cfg.BurstDrainPeriod)
	}
	if len(fake.traceQueue) != 1 {
		t.Fatalf("expected stale batch drained & discarded, queue len = %d", len(fake.traceQueue))
	}
	if ctrl.markov.Stats().EventsObserved != 0 || ctrl.trainer.BufferedEvents() != 0 {
		t.Fatalf("stale disabled-mode batch polluted Markov (%d) or trainer (%d)",
			ctrl.markov.Stats().EventsObserved, ctrl.trainer.BufferedEvents())
	}

	// Next step ingests fresh enabled-mode batch cleanly
	ctrl.Step(t0.Add(2100 * time.Millisecond))
	if ctrl.markov.Stats().EventsObserved != 1 || ctrl.trainer.BufferedEvents() != 1 {
		t.Fatalf("fresh enabled-mode batch not ingested: markov=%d trainer=%d",
			ctrl.markov.Stats().EventsObserved, ctrl.trainer.BufferedEvents())
	}
}
