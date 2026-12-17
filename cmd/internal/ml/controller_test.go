package ml

import (
	"errors"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

type fakeDriverClient struct {
	mu             sync.Mutex
	mlEnabled      uint32
	modelVersion   uint32
	lastMaxEntries uint32
	setModelErr    error
	traceQueue     [][]ioctl.MLTraceEvent
	prefetches     [][]uint64
	uploadedModels []ioctl.MLModelBlob
	setMasks       []uint32
}

func (f *fakeDriverClient) GetMLStats(volID uint32) (ioctl.MLStats, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	return ioctl.MLStats{
		VolumeID:     volID,
		MLEnabled:    f.mlEnabled,
		ModelVersion: f.modelVersion,
	}, nil
}

func (f *fakeDriverClient) ReadMLTrace(volID uint32, maxEntries uint32) (ioctl.MLTraceResponseHeader, []ioctl.MLTraceEvent, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.lastMaxEntries = maxEntries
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
	if f.setModelErr != nil {
		return f.setModelErr
	}
	f.setMasks = append(f.setMasks, req.SetMask)
	if (req.SetMask & ioctl.MLSetModel) != 0 {
		f.uploadedModels = append(f.uploadedModels, req.Model)
		f.modelVersion = req.Model.Version
	}
	if (req.SetMask & ioctl.MLResetDefault) != 0 {
		f.modelVersion = 0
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

	ctrl.waitForCheckpoint()
	saved, meta, err := LoadState(storePath, nil)
	if err != nil || saved == nil || *saved != fake.uploadedModels[0] || !meta.HasMarkov {
		t.Fatalf("hot push did not persist the published model before shutdown: %v, %+v", err, meta)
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
	cfg.MaxDrainBatch = 256 // intentionally smaller than full ring to verify 0->1 drains full 4096!
	ctrl := NewController(fake, cfg)
	// Seed pre-disable transient Markov burst state to confirm 0->1 clears it cleanly.
	ctrl.markov.ObserveRead(9999, time.Date(2026, 12, 9, 13, 59, 0, 0, time.UTC))

	t0 := time.Date(2026, 12, 9, 14, 0, 0, 0, time.UTC)
	// Step 1: disabled -> must not drain
	ctrl.Step(t0)
	if len(fake.traceQueue) != 2 {
		t.Fatalf("disabled step should not drain trace queue")
	}

	// Transition 0 -> 1: must drain full 4096 ring & discard stale batch + clear Markov transient state!
	fake.mlEnabled = 1
	delay := ctrl.Step(t0.Add(2 * time.Second))
	if delay != cfg.BurstDrainPeriod {
		t.Fatalf("transition step delay = %v, want %v", delay, cfg.BurstDrainPeriod)
	}
	if fake.lastMaxEntries != ioctl.MLTraceRingCapacity {
		t.Fatalf("0->1 discard drain maxEntries = %d, want full ring %d", fake.lastMaxEntries, ioctl.MLTraceRingCapacity)
	}
	if len(fake.traceQueue) != 1 {
		t.Fatalf("expected stale batch drained & discarded, queue len = %d", len(fake.traceQueue))
	}
	if ctrl.markov.hasLastRead || len(ctrl.markov.burst) != 0 {
		t.Fatalf("0->1 transition left stale Markov transient state (hasLastRead=%v burst=%d)",
			ctrl.markov.hasLastRead, len(ctrl.markov.burst))
	}
	if ctrl.trainer.BufferedEvents() != 0 {
		t.Fatalf("stale disabled-mode batch polluted trainer (%d)", ctrl.trainer.BufferedEvents())
	}

	// Next step ingests fresh enabled-mode batch cleanly
	ctrl.Step(t0.Add(2100 * time.Millisecond))
	if ctrl.trainer.BufferedEvents() != 1 {
		t.Fatalf("fresh enabled-mode batch not ingested: trainer=%d", ctrl.trainer.BufferedEvents())
	}
}

func TestU08_ControllerSyncsResetDefaultToTrainerAndStore(t *testing.T) {
	dir := t.TempDir()
	storePath := filepath.Join(dir, ModelStoreFileName)
	fake := &fakeDriverClient{
		mlEnabled:  1,
		traceQueue: [][]ioctl.MLTraceEvent{generateScanPlusHotTrace(4096, 88)},
	}
	cfg := DefaultControllerConfig(0, storePath)
	cfg.BootQuietDelay = 0
	cfg.Logger = func(string, ...any) {}
	ctrl := NewController(fake, cfg)

	base := time.Date(2026, 12, 9, 15, 0, 0, 0, time.UTC)
	ctrl.Step(base)
	if len(fake.uploadedModels) != 1 || fake.modelVersion != 1 {
		t.Fatalf("expected initial trained v1 pushed: models=%d ver=%d", len(fake.uploadedModels), fake.modelVersion)
	}
	if err := ctrl.SaveCheckpoint("before-reset"); err != nil {
		t.Fatalf("SaveCheckpoint before-reset failed: %v", err)
	}

	// Simulate external `anertia-ctl ml-toggle --reset-default` resetting kernel model_version -> 0
	fake.mu.Lock()
	fake.modelVersion = 0
	fake.mu.Unlock()

	ctrl.Step(base.Add(2 * time.Second))
	if ctrl.trainer.CurrentModel() != nil {
		t.Fatalf("expected controller to clear trainer.CurrentModel() on kernel model_version==0")
	}
	if err := ctrl.SaveCheckpoint("after-reset"); err != nil {
		t.Fatalf("SaveCheckpoint after-reset failed: %v", err)
	}

	// Reload on next boot -> old v1 must NOT be resurrected!
	fake2 := &fakeDriverClient{mlEnabled: 1}
	ctrl2 := NewController(fake2, cfg)
	ctrl2.loadPersistedState()
	if len(fake2.uploadedModels) != 0 {
		t.Fatalf("reset-default was undone on reload: pushed %d models", len(fake2.uploadedModels))
	}
}

func TestU11_PersistedModelSurvivesDisabledLoadAndTransientPushFailure(t *testing.T) {
	dir := t.TempDir()
	storePath := filepath.Join(dir, ModelStoreFileName)

	// Persist a valid GBDT v2 model to ml_model.bin.
	cfgTrain := DefaultGBDTConfig()
	cfgTrain.ModelVersion = 2
	res, err := TrainGBDT(generateScanPlusHotTrace(4096, 99), cfgTrain, nil)
	if err != nil || !res.Accepted {
		t.Fatalf("TrainGBDT setup failed: accepted=%v err=%v", res.Accepted, err)
	}
	if err := SaveState(storePath, &res.Blob, nil); err != nil {
		t.Fatalf("SaveState setup failed: %v", err)
	}

	// 1. Load persisted v2 while MLEnabled == 0 (e.g. ml-toggle --disable during 30s boot quiet).
	fake := &fakeDriverClient{mlEnabled: 0, modelVersion: 0}
	cfg := DefaultControllerConfig(0, storePath)
	cfg.BootQuietDelay = 0
	cfg.Logger = func(string, ...any) {}
	ctrl := NewController(fake, cfg)
	ctrl.loadPersistedState()

	if len(fake.uploadedModels) != 0 {
		t.Fatalf("disabled load must not push model, got %d", len(fake.uploadedModels))
	}
	if m := ctrl.trainer.CurrentModel(); m == nil || m.Version != 2 {
		t.Fatalf("expected trainer holding persisted v2, got %+v", m)
	}

	// 2. Step() while disabled + SaveCheckpoint() MUST preserve v2 on disk (not wipe it!).
	t0 := time.Date(2026, 12, 10, 6, 0, 0, 0, time.UTC)
	ctrl.Step(t0)
	ctrl.Step(t0.Add(2 * time.Second))
	if m := ctrl.trainer.CurrentModel(); m == nil || m.Version != 2 {
		t.Fatalf("Step() while disabled falsely wiped persisted v2: %+v", m)
	}
	if err := ctrl.SaveCheckpoint("while-disabled"); err != nil {
		t.Fatalf("SaveCheckpoint failed: %v", err)
	}
	reloaded, _, err := LoadState(storePath, nil)
	if err != nil || reloaded == nil || reloaded.Version != 2 {
		t.Fatalf("ml_model.bin lost v2 while disabled: model=%+v err=%v", reloaded, err)
	}

	// 3. Toggle MLEnabled 0 -> 1 with a transient SetMLModel failure on first attempt:
	//    v2 must NOT be wiped, and next Step() must retry and succeed!
	fake.mu.Lock()
	fake.mlEnabled = 1
	fake.setModelErr = errors.New("transient IOCTL failure")
	fake.mu.Unlock()

	ctrl.Step(t0.Add(4 * time.Second))
	if m := ctrl.trainer.CurrentModel(); m == nil || m.Version != 2 {
		t.Fatalf("transient SetMLModel failure falsely wiped v2: %+v", m)
	}
	if fake.modelVersion != 0 {
		t.Fatalf("expected kernel modelVersion still 0 after failed push, got %d", fake.modelVersion)
	}

	fake.mu.Lock()
	fake.setModelErr = nil
	fake.mu.Unlock()

	ctrl.Step(t0.Add(6 * time.Second))
	if fake.modelVersion != 2 || len(fake.uploadedModels) != 1 || fake.uploadedModels[0].Version != 2 {
		t.Fatalf("expected v2 synced to kernel after recovery/re-enable: ver=%d uploaded=%d",
			fake.modelVersion, len(fake.uploadedModels))
	}

	// 4. Subsequent external `--reset-default` (ModelVersion 2 -> 0) MUST now clear v2!
	fake.mu.Lock()
	fake.modelVersion = 0
	fake.mu.Unlock()

	ctrl.Step(t0.Add(8 * time.Second))
	if ctrl.trainer.CurrentModel() != nil {
		t.Fatalf("expected external --reset-default (2 -> 0) to clear trainer model")
	}
	if err := ctrl.SaveCheckpoint("after-reset-default"); err != nil {
		t.Fatalf("SaveCheckpoint after reset failed: %v", err)
	}
	reloadedAfter, _, err := LoadState(storePath, nil)
	if err != nil || reloadedAfter != nil {
		t.Fatalf("expected ml_model.bin GBDT cleared after --reset-default, got model=%+v err=%v", reloadedAfter, err)
	}
}
