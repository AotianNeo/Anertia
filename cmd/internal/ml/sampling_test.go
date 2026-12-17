package ml

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func sampledRead(b uint64) ioctl.MLTraceEvent {
	return ioctl.MLTraceEvent{BlockIdx: b, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss, Sectors: 32, DeltaOpsBucket: 0xffff}
}

type lossClient struct {
	*fakeDriverClient
	drops uint64
}

func (f *lossClient) ReadMLTrace(v, n uint32) (ioctl.MLTraceResponseHeader, []ioctl.MLTraceEvent, error) {
	h, ev, err := f.fakeDriverClient.ReadMLTrace(v, n)
	h.DroppedTotal = f.drops
	return h, ev, err
}

func TestSamplingAndOverwritesBreakAdjacency(t *testing.T) {
	f := &lossClient{fakeDriverClient: &fakeDriverClient{mlEnabled: 1, traceQueue: [][]ioctl.MLTraceEvent{
		{sampledRead(100), {Flags: ioctl.MLEvtGapBefore | ioctl.MLEvtEvict}},
		{sampledRead(200)},
		nil,
		{sampledRead(300), sampledRead(400)},
	}}}
	c := NewController(f, DefaultControllerConfig(0, ""))
	now := time.Unix(1000, 0)
	c.Step(now)
	c.Step(now)
	if c.markov.Stats().TotalEdges != 0 {
		t.Error("learned across filtered gap")
	}
	f.drops = 7
	c.Step(now)
	c.Step(now)
	if s := c.markov.Stats(); s.TotalEdges != 1 || s.Order2States != 1 {
		t.Fatalf("expected only 300 -> 400, got %+v", s)
	}
	if c.trainer.buf[1].Flags&ioctl.MLEvtGapBefore == 0 || c.trainer.buf[2].Flags&ioctl.MLEvtGapBefore == 0 {
		t.Fatal("GBDT lost discontinuity before a retained event")
	}
}

func TestReenableKeepsMarkedFreshTrace(t *testing.T) {
	first := sampledRead(42)
	first.Flags |= ioctl.MLEvtGapBefore
	f := &fakeDriverClient{traceQueue: [][]ioctl.MLTraceEvent{{first, sampledRead(81)}}}
	c := NewController(f, DefaultControllerConfig(0, ""))
	now := time.Unix(1000, 0)
	c.Step(now)
	f.mlEnabled = 1
	c.Step(now.Add(time.Second))
	if c.trainer.BufferedEvents() != 2 || c.markov.Stats().TotalEdges != 1 {
		t.Fatal("discarded fresh trace after re-enabling ML")
	}
}

func TestMarkovBudgetOnlyCoolsEmittedBlocks(t *testing.T) {
	cfg := DefaultMarkovConfig()
	cfg.MaxEmit = 1
	m := NewMarkovPrefetcher(cfg)
	now := time.Unix(1000, 0)
	for i := 0; i < 4; i++ {
		for _, b := range []uint64{100, 200, 300, 400} {
			m.ObserveRead(b, now)
			if b == 200 || b == 400 {
				now = now.Add(10 * time.Second)
			}
		}
	}
	m.ResetTransientState()
	p := m.ObserveTraceEvents([]ioctl.MLTraceEvent{sampledRead(100), sampledRead(300)}, now)
	if len(p) != 1 || p[0] != 200 || m.Stats().CooldownEntries != 1 {
		t.Fatalf("budget mismatch %v, cooldown %+v", p, m.cooldown)
	}
	if out := m.Predict(300, now); len(out) != 1 || out[0] != 400 {
		t.Fatalf("unissued prediction suppressed: %v", out)
	}
}

func TestTrainingSkipsIncompleteLookaheadAtGap(t *testing.T) {
	cfg := DefaultGBDTConfig()
	cfg.HorizonOps = 128
	ev := generateScanPlusHotTrace(4096, 55)
	ev[2048].Flags |= ioctl.MLEvtGapBefore
	r, err := trainGBDTWithSketch(ev, cfg, nil, nil)
	if err != nil || r.LabeledSamples != 4096-2*cfg.HorizonOps {
		t.Fatalf("incomplete horizons near a gap were labeled: %v, labels=%d", err, r.LabeledSamples)
	}
	for i := 0; i < len(ev); i += 16 {
		ev[i].Flags |= ioctl.MLEvtGapBefore
	}
	r, err = trainGBDTWithSketch(ev, cfg, nil, nil)
	if err != nil || r.LabeledSamples != 0 || r.Accepted {
		t.Fatalf("unexpected training from short fragments: %v, labels=%d", err, r.LabeledSamples)
	}
}

func TestAsyncCommitOnlyAfterSuccessfulPublish(t *testing.T) {
	path := filepath.Join(t.TempDir(), ModelStoreFileName)
	f := &fakeDriverClient{mlEnabled: 1, setModelErr: errors.New("temporary failure"), traceQueue: [][]ioctl.MLTraceEvent{generateScanPlusHotTrace(4096, 55)}}
	c := NewController(f, DefaultControllerConfig(0, path))
	defer c.waitForCheckpoint()
	now := time.Unix(1000, 0)
	c.Step(now)
	c.waitForCheckpoint()
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatalf("premature publish: %v", err)
	}
	f.setModelErr = nil
	c.Step(now.Add(time.Second))
	c.waitForCheckpoint()
	got, meta, err := LoadState(path, nil)
	if err != nil || got == nil || got.Version != 1 || !meta.HasMarkov {
		t.Fatalf("missing asynchronous save: %v, %+v", err, meta)
	}
	// Hold the file writer to model a slow disk. A later reset must win over
	// the queued push, and neither operation may wait for disk on Step.
	c.saveMu.Lock()
	c.mu.Lock()
	c.publishLocked(got)
	c.mu.Unlock()
	f.modelVersion = 0
	c.Step(now.Add(2 * time.Second))
	c.saveMu.Unlock()
	c.waitForCheckpoint()
	got, _, err = LoadState(path, nil)
	if err != nil || got != nil {
		t.Fatalf("stale model survived reset: %v", err)
	}
}
