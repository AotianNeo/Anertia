package ml

import (
	"encoding/binary"
	"testing"
	"time"
)

func TestMarkovLearnsScatteredAppLaunchAndSortsElevator(t *testing.T) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	baseTime := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)

	// Scattered 40-block app launch (deliberately unsorted LBAs across 80 GiB HDD)
	launch := make([]uint64, 40)
	for i := range launch {
		// Alternate high and low platter zones to verify elevator sorting
		if i%2 == 0 {
			launch[i] = uint64(5000000 - i*137)
		} else {
			launch[i] = uint64(10000 + i*251)
		}
	}

	// 3 training runs separated by > 500ms burst window
	for run := 0; run < 3; run++ {
		ts := baseTime.Add(time.Duration(run) * 10 * time.Second)
		for i, blk := range launch {
			preds := m.ObserveRead(blk, ts.Add(time.Duration(i)*5*time.Millisecond))
			if run < 2 && len(preds) != 0 {
				t.Fatalf("run %d step %d emitted %d premature predictions (min support is 3)", run, i, len(preds))
			}
		}
	}

	// 4th run: first block triggers up to 32 predicted successors in strictly ascending LBA order!
	ts4 := baseTime.Add(60 * time.Second)
	preds := m.ObserveRead(launch[0], ts4)
	if len(preds) != 32 {
		t.Fatalf("4th run trigger emitted %d predictions, want 32", len(preds))
	}
	for i := 1; i < len(preds); i++ {
		if preds[i] <= preds[i-1] {
			t.Fatalf("predictions not strictly ascending LBA order at idx %d: %d <= %d", i, preds[i], preds[i-1])
		}
	}

	// Verify all 32 predictions belong to launch[1..39]
	inLaunch := make(map[uint64]bool, len(launch))
	for _, b := range launch[1:] {
		inLaunch[b] = true
	}
	for _, p := range preds {
		if !inLaunch[p] {
			t.Fatalf("unexpected predicted block %d not in launch sequence", p)
		}
	}

	// Cooldown prevents immediate redundant prefetch on launch[1], while allowing
	// 1-hop chaining to prefetch the remaining tail blocks launch[33..39]!
	allPrefetched := make(map[uint64]bool, len(launch))
	for _, p := range preds {
		allPrefetched[p] = true
	}
	dup := m.ObserveRead(launch[1], ts4.Add(5*time.Millisecond))
	for _, d := range dup {
		if allPrefetched[d] {
			t.Fatalf("cooldown violated: block %d emitted again immediately", d)
		}
		allPrefetched[d] = true
	}

	// Observe remaining launch[2..39] and verify 100% of launch[1..39] were prefetched without duplicates!
	for i := 2; i < len(launch); i++ {
		more := m.ObserveRead(launch[i], ts4.Add(time.Duration(i*5)*time.Millisecond))
		for _, p := range more {
			if allPrefetched[p] {
				t.Fatalf("cooldown violated at step %d: block %d emitted twice", i, p)
			}
			allPrefetched[p] = true
		}
	}
	for _, b := range launch[1:] {
		if !allPrefetched[b] {
			t.Fatalf("launch block %d was never prefetched on 4th run", b)
		}
	}
}

func TestMarkovOrder2DisambiguatesSharedDLL(t *testing.T) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)

	const sharedDLL = uint64(424242)
	appA := []uint64{1000, sharedDLL, 1001, 1002, 1003}
	appB := []uint64{2000, sharedDLL, 2001, 2002, 2003}

	// Train both App A and App B 4 times alternating -> 1st-order sharedDLL has 50% conf (<0.65),
	// whereas 2nd-order (1000, sharedDLL) and (2000, sharedDLL) each have 100% conf!
	for run := 0; run < 4; run++ {
		tsA := base.Add(time.Duration(run*20) * time.Second)
		for i, b := range appA {
			m.ObserveRead(b, tsA.Add(time.Duration(i)*2*time.Millisecond))
		}
		tsB := tsA.Add(10 * time.Second)
		for i, b := range appB {
			m.ObserveRead(b, tsB.Add(time.Duration(i)*2*time.Millisecond))
		}
	}

	m.ResetCooldown()
	// After 1000 -> sharedDLL, Predict should emit App A blocks (1001..1003), NOT App B!
	tsTest := base.Add(200 * time.Second)
	m.ObserveRead(1000, tsTest)
	m.ResetCooldown() // isolate sharedDLL 2nd-order prediction
	predsA := m.Predict(sharedDLL, tsTest.Add(5*time.Millisecond))
	if len(predsA) != 3 || predsA[0] != 1001 || predsA[1] != 1002 || predsA[2] != 1003 {
		t.Fatalf("2nd-order prediction for (1000, sharedDLL) = %v, want [1001 1002 1003]", predsA)
	}

	// After 2000 -> sharedDLL, Predict should emit App B blocks (2001..2003)!
	tsTestB := tsTest.Add(10 * time.Second)
	m.ObserveRead(2000, tsTestB)
	m.ResetCooldown()
	predsB := m.Predict(sharedDLL, tsTestB.Add(5*time.Millisecond))
	if len(predsB) != 3 || predsB[0] != 2001 || predsB[1] != 2002 || predsB[2] != 2003 {
		t.Fatalf("2nd-order prediction for (2000, sharedDLL) = %v, want [2001 2002 2003]", predsB)
	}
}

func TestMarkovCoalescesConsecutiveSubBlockReads(t *testing.T) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)

	// Simulate 4x 4 KiB reads inside the same 16 KiB block 100 followed by 4x 4 KiB reads in block 200
	for run := 0; run < 3; run++ {
		ts := base.Add(time.Duration(run*5) * time.Second)
		for k := 0; k < 4; k++ {
			m.ObserveRead(100, ts.Add(time.Duration(k)*time.Millisecond))
		}
		for k := 0; k < 4; k++ {
			m.ObserveRead(200, ts.Add(time.Duration(10+k)*time.Millisecond))
		}
	}

	preds := m.ObserveRead(100, base.Add(30*time.Second))
	if len(preds) != 1 || preds[0] != 200 {
		t.Fatalf("sub-block coalescing failed: got %v, want [200]", preds)
	}
}

func TestMarkovMemoryBoundedAndNoFalseFiresOnColdScan(t *testing.T) {
	cfg := DefaultMarkovConfig()
	cfg.MaxOrder1States = 512
	cfg.MaxOrder2States = 256
	cfg.MaxTotalEdges = 4000
	m := NewMarkovPrefetcher(cfg)

	// Cold sequential 50,000-block one-shot scan: must emit ZERO predictions & stay bounded!
	for i := uint64(0); i < 50000; i++ {
		if preds := m.ObserveRead(i, time.Time{}); len(preds) != 0 {
			t.Fatalf("cold one-shot scan at block %d emitted false predictions %v", i, preds)
		}
	}

	st := m.Stats()
	if st.Order1States > cfg.MaxOrder1States {
		t.Fatalf("Order1States %d exceeded cap %d", st.Order1States, cfg.MaxOrder1States)
	}
	if st.Order2States > cfg.MaxOrder2States {
		t.Fatalf("Order2States %d exceeded cap %d", st.Order2States, cfg.MaxOrder2States)
	}
	if st.TotalEdges > cfg.MaxTotalEdges {
		t.Fatalf("TotalEdges %d exceeded cap %d", st.TotalEdges, cfg.MaxTotalEdges)
	}
	if st.ApproxMemoryBytes > 8*1024*1024 {
		t.Fatalf("ApproxMemoryBytes %d exceeded 8 MiB budget", st.ApproxMemoryBytes)
	}
}

func TestMarkovNeverPrefetchesOneShotScanInterleavedWithHotLoop(t *testing.T) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	scanLBA := uint64(10_000_000)

	// Hot 10-block loop heavily interleaved with unique one-shot scan blocks inside the 64-op burst window.
	// No one-shot scan block (>= 10_000_000) may EVER be predicted!
	for i := 0; i < 4000; i++ {
		var blk uint64
		if i%2 == 0 {
			blk = uint64(100 + (i/2)%10)
		} else {
			blk = scanLBA
			scanLBA++
		}
		preds := m.ObserveRead(blk, time.Time{})
		for _, p := range preds {
			if p >= 10_000_000 {
				t.Fatalf("step %d falsely predicted one-shot cold scan block %d", i, p)
			}
		}
	}
}

func TestMarkovBinaryRoundTrip(t *testing.T) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)

	chain := []uint64{900, 300, 700, 100, 500}
	for run := 0; run < 3; run++ {
		ts := base.Add(time.Duration(run*5) * time.Second)
		for i, b := range chain {
			m.ObserveRead(b, ts.Add(time.Duration(i)*time.Millisecond))
		}
	}

	raw, err := m.MarshalBinary()
	if err != nil {
		t.Fatalf("MarshalBinary failed: %v", err)
	}

	m2 := NewMarkovPrefetcher(DefaultMarkovConfig())
	if err := m2.UnmarshalBinary(raw); err != nil {
		t.Fatalf("UnmarshalBinary failed: %v", err)
	}

	preds := m2.ObserveRead(900, base.Add(30*time.Second))
	want := []uint64{100, 300, 500, 700}
	if len(preds) != len(want) {
		t.Fatalf("reloaded predictions = %v, want %v", preds, want)
	}
	for i := range want {
		if preds[i] != want[i] {
			t.Fatalf("reloaded predictions[%d] = %d, want %d", i, preds[i], want[i])
		}
	}
}

func TestMarkovSeqStreamFilterAndGlobalDecayProtectsFreshAppLaunch(t *testing.T) {
	cfg := DefaultMarkovConfig()
	cfg.MaxOrder1States = 1024
	cfg.MaxOrder2States = 512
	cfg.MaxTotalEdges = 4000
	m := NewMarkovPrefetcher(cfg)
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)

	// 1. Simulate heavy prior-boot stale noise filling the table near edge cap
	for i := uint64(0); i < 600; i++ {
		ts := base.Add(time.Duration(i) * time.Millisecond)
		m.ObserveRead(1_000_000+i*17, ts)
	}
	// Advance opSeq past markovRecentProtectOps via unrelated scattered churn so old states become stale
	for i := uint64(0); i < 20000; i++ {
		m.ObserveRead(2_000_000+(i*13)%900, time.Time{})
	}

	// 2. Train a fresh 35-block scattered app launch (3 runs -> support == 3)
	launch := make([]uint64, 35)
	for i := range launch {
		launch[i] = uint64(8_000_000 + i*257)
	}
	for run := 0; run < 3; run++ {
		ts := base.Add(time.Duration(100+run*20) * time.Second)
		for i, blk := range launch {
			m.ObserveRead(blk, ts.Add(time.Duration(i)*3*time.Millisecond))
		}
	}

	// 3. Inject a 10,000-block sequential streaming scan (+1 contiguous) AND scattered noise bursts
	//    to force globalDecayLocked() — sequential reads must be skipped & fresh 3-run app MUST survive!
	beforeEdges := m.Stats().TotalEdges
	seqStart := base.Add(200 * time.Second)
	for s := uint64(0); s < 10000; s++ {
		m.ObserveRead(50_000_000+s, seqStart.Add(time.Duration(s)*100*time.Microsecond))
	}
	afterSeqEdges := m.Stats().TotalEdges
	if afterSeqEdges-beforeEdges > 500 {
		t.Fatalf("sequential stream bloated Markov edges by %d (expected skip after 3 consecutive +1 steps)",
			afterSeqEdges-beforeEdges)
	}

	// 4. Trigger 4th run of launch -> MUST still fire 32 predicted blocks!
	m.ResetCooldown()
	preds := m.ObserveRead(launch[0], base.Add(300*time.Second))
	if len(preds) != 32 {
		t.Fatalf("fresh app launch wiped after seq stream + decay: emitted %d preds, want 32", len(preds))
	}
}

func TestU08_MarkovUnmarshalBinaryRejectsCorruptPayloads(t *testing.T) {
	mkO1Payload := func(states []struct {
		key    uint64
		visits uint16
		edges  []struct {
			blk uint64
			cnt uint16
		}
	}, trailing int) []byte {
		sz := 16 + trailing
		for _, s := range states {
			sz += 12 + len(s.edges)*10
		}
		buf := make([]byte, sz)
		binary.LittleEndian.PutUint32(buf[0:4], markovBinaryVersion)
		binary.LittleEndian.PutUint32(buf[4:8], uint32(len(states)))
		off := 16
		for _, s := range states {
			binary.LittleEndian.PutUint64(buf[off:off+8], s.key)
			binary.LittleEndian.PutUint16(buf[off+8:off+10], s.visits)
			binary.LittleEndian.PutUint16(buf[off+10:off+12], uint16(len(s.edges)))
			off += 12
			for _, e := range s.edges {
				binary.LittleEndian.PutUint64(buf[off:off+8], e.blk)
				binary.LittleEndian.PutUint16(buf[off+8:off+10], e.cnt)
				off += 10
			}
		}
		return buf
	}

	type edgeSpec struct {
		blk uint64
		cnt uint16
	}
	type stateSpec struct {
		key    uint64
		visits uint16
		edges  []struct {
			blk uint64
			cnt uint16
		}
	}
	_ = edgeSpec{}

	cases := []struct {
		name string
		data []byte
	}{
		{
			name: "duplicate_o1_key",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{
				{key: 100, visits: 3, edges: []struct {
					blk uint64
					cnt uint16
				}{{200, 3}}},
				{key: 100, visits: 3, edges: []struct {
					blk uint64
					cnt uint16
				}{{300, 3}}},
			}, 0),
		},
		{
			name: "visits_zero",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 0}}, 0),
		},
		{
			name: "visits_65535_wrap_risk",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 65535, edges: []struct {
				blk uint64
				cnt uint16
			}{{200, 3}}}}, 0),
		},
		{
			name: "edge_count_exceeds_visits",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 3, edges: []struct {
				blk uint64
				cnt uint16
			}{{200, 4}}}}, 0),
		},
		{
			name: "edge_count_zero",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 3, edges: []struct {
				blk uint64
				cnt uint16
			}{{200, 0}}}}, 0),
		},
		{
			name: "self_edge",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 3, edges: []struct {
				blk uint64
				cnt uint16
			}{{100, 3}}}}, 0),
		},
		{
			name: "duplicate_edge_target",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 3, edges: []struct {
				blk uint64
				cnt uint16
			}{{200, 3}, {200, 3}}}}, 0),
		},
		{
			name: "trailing_bytes",
			data: mkO1Payload([]struct {
				key    uint64
				visits uint16
				edges  []struct {
					blk uint64
					cnt uint16
				}
			}{{key: 100, visits: 3, edges: []struct {
				blk uint64
				cnt uint16
			}{{200, 3}}}}, 4),
		},
	}

	_ = stateSpec{}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			m := NewMarkovPrefetcher(DefaultMarkovConfig())
			if err := m.UnmarshalBinary(tc.data); err == nil {
				t.Fatalf("expected UnmarshalBinary to reject %s", tc.name)
			}
		})
	}

	// Verify MaxTotalEdges cap enforcement
	cfg := DefaultMarkovConfig()
	cfg.MaxTotalEdges = 2
	mCap := NewMarkovPrefetcher(cfg)
	overCap := mkO1Payload([]struct {
		key    uint64
		visits uint16
		edges  []struct {
			blk uint64
			cnt uint16
		}
	}{{key: 100, visits: 3, edges: []struct {
		blk uint64
		cnt uint16
	}{{200, 3}, {201, 3}, {202, 3}}}}, 0)
	if err := mCap.UnmarshalBinary(overCap); err == nil {
		t.Fatalf("expected UnmarshalBinary to reject payload exceeding MaxTotalEdges")
	}
}
