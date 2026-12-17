package ml

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestStoreAtomicSaveLoadAndTamperRejection(t *testing.T) {
	dir := t.TempDir()
	storePath := filepath.Join(dir, ModelStoreFileName)

	// Train a real GBDT model
	events := generateScanPlusHotTrace(4096, 77)
	cfg := DefaultGBDTConfig()
	cfg.ModelVersion = 3
	res, err := TrainGBDT(events, cfg, nil)
	if err != nil || !res.Accepted {
		t.Fatalf("TrainGBDT failed: accepted=%v reason=%q err=%v", res.Accepted, res.RejectReason, err)
	}

	// Train a real Markov graph
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)
	chain := []uint64{4000, 1500, 3500, 2500}
	for run := 0; run < 3; run++ {
		ts := base.Add(time.Duration(run*10) * time.Second)
		for i, b := range chain {
			m.ObserveRead(b, ts.Add(time.Duration(i)*time.Millisecond))
		}
	}

	if err := SaveState(storePath, &res.Blob, m); err != nil {
		t.Fatalf("SaveState failed: %v", err)
	}

	// Ensure no stray .tmp files left behind
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatalf("ReadDir failed: %v", err)
	}
	if len(entries) != 1 || entries[0].Name() != ModelStoreFileName {
		t.Fatalf("unexpected files after atomic save: %v", entries)
	}

	// Reload into fresh Markov prefetcher & verify both GBDT and Markov
	m2 := NewMarkovPrefetcher(DefaultMarkovConfig())
	loadedModel, meta, err := LoadState(storePath, m2)
	if err != nil {
		t.Fatalf("LoadState failed: %v", err)
	}
	if !meta.HasGBDT || !meta.HasMarkov || loadedModel == nil {
		t.Fatalf("unexpected metadata: %+v", meta)
	}
	if loadedModel.Version != 3 || loadedModel.CRC32C != res.Blob.CRC32C {
		t.Fatalf("reloaded model mismatch: got ver=%d crc=0x%x, want ver=3 crc=0x%x",
			loadedModel.Version, loadedModel.CRC32C, res.Blob.CRC32C)
	}

	preds := m2.ObserveRead(4000, base.Add(60*time.Second))
	want := []uint64{1500, 2500, 3500}
	if len(preds) != len(want) {
		t.Fatalf("reloaded Markov preds = %v, want %v", preds, want)
	}
	for i := range want {
		if preds[i] != want[i] {
			t.Fatalf("reloaded Markov preds[%d] = %d, want %d", i, preds[i], want[i])
		}
	}

	// Flip 1 bit on disk -> must reject cleanly via CRC32C
	raw, err := os.ReadFile(storePath)
	if err != nil {
		t.Fatalf("ReadFile failed: %v", err)
	}
	raw[len(raw)-5] ^= 0x80
	if err := os.WriteFile(storePath, raw, 0o600); err != nil {
		t.Fatalf("WriteFile tamper failed: %v", err)
	}
	if _, _, err := LoadState(storePath, NewMarkovPrefetcher(DefaultMarkovConfig())); err == nil {
		t.Fatalf("expected tampered ml_model.bin to be rejected")
	}
}

func TestStoreSaveMarkovOnly(t *testing.T) {
	dir := t.TempDir()
	storePath := filepath.Join(dir, ModelStoreFileName)

	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	for run := 0; run < 3; run++ {
		m.ObserveRead(10, time.Time{})
		m.ObserveRead(20, time.Time{})
		m.ObserveRead(30, time.Time{})
	}
	if err := SaveState(storePath, nil, m); err != nil {
		t.Fatalf("SaveState markov-only failed: %v", err)
	}
	m2 := NewMarkovPrefetcher(DefaultMarkovConfig())
	loadedModel, meta, err := LoadState(storePath, m2)
	if err != nil {
		t.Fatalf("LoadState markov-only failed: %v", err)
	}
	if loadedModel != nil || meta.HasGBDT || !meta.HasMarkov {
		t.Fatalf("unexpected markov-only reload: model=%v meta=%+v", loadedModel, meta)
	}
}

func TestRejectLinkedMLState(t *testing.T) {
	dir := t.TempDir()
	target := filepath.Join(dir, "original")
	if err := SaveState(target, nil, NewMarkovPrefetcher(DefaultMarkovConfig())); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, ModelStoreFileName)
	if err := os.Symlink(target, path); err != nil {
		t.Skip(err)
	}
	if _, _, err := LoadState(path, nil); err == nil {
		t.Fatal("followed a link to ML state")
	}
}
