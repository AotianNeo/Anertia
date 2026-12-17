//go:build linux || darwin

package ml

import (
	"bytes"
	"encoding/binary"
	"os/exec"
	"path/filepath"
	"testing"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// Pass an actual saturated C FIFO through the production Go labeler and
// controller. No unsampled startup prefix survives 65,536 demand misses.
func TestPressureTraceTrains(t *testing.T) {
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("C compiler not available for cross-language test")
	}
	probe := filepath.Join(t.TempDir(), "trace-pressure")
	core := filepath.Join("..", "..", "..", "core")
	src := func(name string) string { return filepath.Join(core, name+".c") }
	cmd := exec.Command(cc, "-std=c11", "-I"+core, "testdata/trace_pressure.c",
		src("ml_cache"), src("cache_core"), src("cow_log"), "-o", probe)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("compile C probe: %v\n%s", err, out)
	}
	out, err := exec.Command(probe).Output()
	if err != nil {
		t.Fatal(err)
	}
	events := make([]ioctl.MLTraceEvent, ioctl.MLTraceRingCapacity)
	if len(out) != 8+binary.Size(events) {
		t.Fatalf("unexpected full FIFO size %d", len(out))
	}
	dropped := binary.LittleEndian.Uint64(out)
	if dropped < 65536-uint64(ioctl.MLTraceRingCapacity) || dropped >= 65536*2 {
		t.Fatalf("unexpected drop count %d", dropped)
	}
	if err := binary.Read(bytes.NewReader(out[8:]), binary.LittleEndian, events); err != nil {
		t.Fatal(err)
	}

	// Count eligible labels independently by closing each interrupted run.
	result, err := TrainGBDT(events, DefaultGBDTConfig(), nil)
	if err != nil || !result.Accepted || result.HorizonOps < 64 {
		t.Fatalf("saturated trace did not train: %v, labels=%d, H=%d, %s", err, result.LabeledSamples, result.HorizonOps, result.RejectReason)
	}
	count, expected, gaps := 0, 0, 0
	for _, ev := range events {
		if ev.Flags&ioctl.MLEvtGapBefore != 0 {
			count = 0
			gaps++
		}
		if ev.Flags&ioctl.MLEvtEvict != 0 {
			continue
		}
		count++
		if count > result.HorizonOps {
			expected++
		}
	}
	if gaps == 0 || expected != result.LabeledSamples {
		t.Fatalf("gaps=%d, labels=%d, expected %d", gaps, result.LabeledSamples, expected)
	}
	f := &lossClient{fakeDriverClient: &fakeDriverClient{mlEnabled: 1, traceQueue: [][]ioctl.MLTraceEvent{events}}, drops: dropped}
	c := NewController(f, DefaultControllerConfig(0, ""))
	c.Step(time.Unix(1000, 0))
	if len(f.uploadedModels) != 1 {
		t.Fatal("controller failed to publish a model from the saturated ring")
	}
	t.Logf("ring=%d dropped=%d gaps=%d H=%d usable labels=%d models=%d", len(events), dropped, gaps, result.HorizonOps, expected, len(f.uploadedModels))
}
