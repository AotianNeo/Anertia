package ioctl

import (
	"bytes"
	"encoding/hex"
	"errors"
	"math"
	"reflect"
	"testing"
)

func bootBitmap(total uint64, free ...ClusterRun) []byte {
	bm := bytes.Repeat([]byte{0xff}, int((total+7)/8))
	for _, r := range free {
		setClusterRangeFree(bm, r.StartLCN, r.ClusterCount)
	}
	return bm
}

func TestHotPackFrontZonePreference(t *testing.T) {
	const total, need = 10000, 160
	// Every case has a single contiguous option at 98% of the volume.
	late := ClusterRun{9800, need}
	cases := []struct {
		name        string
		splits      int
		front, want []ClusterRun
	}{
		{"one beats earlier fragments", 4, []ClusterRun{{20, 80}, {140, 80}, {2400, 240}}, []ClusterRun{{2400, 160}}},
		{"two beat three", 4, []ClusterRun{{20, 60}, {140, 60}, {240, 60}, {600, 100}}, []ClusterRun{{20, 60}, {600, 100}}},
		{"three beat four", 4, []ClusterRun{{20, 40}, {140, 40}, {240, 40}, {600, 40}, {900, 88}}, []ClusterRun{{20, 40}, {140, 40}, {900, 80}}},
		{"four beat inner run", 4, []ClusterRun{{20, 40}, {140, 40}, {240, 40}, {600, 40}}, []ClusterRun{{20, 40}, {140, 40}, {240, 40}, {600, 40}}},
		{"budget limited to two", 2, []ClusterRun{{20, 60}, {140, 60}, {240, 60}}, []ClusterRun{late}},
		{"journal requires one", 1, []ClusterRun{{20, 80}, {140, 80}}, []ClusterRun{late}},
		{"no fifth fragment", 8, []ClusterRun{{20, 32}, {140, 32}, {240, 32}, {600, 32}, {700, 32}}, []ClusterRun{late}},
		{"reserve final eighth", 4, []ClusterRun{{20, 159}, {230, 40}}, []ClusterRun{{20, 140}, {230, 20}}},
		{"ignore tiny fragment", 4, []ClusterRun{{20, 141}, {230, 19}}, []ClusterRun{late}},
		{"clip at thirty percent", 4, []ClusterRun{{20, 140}, {2980, 68}}, []ClusterRun{{20, 140}, {2980, 20}}},
		{"last cluster outside", 4, []ClusterRun{{20, 140}, {2981, 68}}, []ClusterRun{late}},
		{"exact zone end", 4, []ClusterRun{{2840, 160}}, []ClusterRun{{2840, 160}}},
		{"contiguous fallback crossing boundary", 4, []ClusterRun{{2890, 160}}, []ClusterRun{{2890, 160}}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			bitmap := bootBitmap(total, append(tc.front, late)...)
			if got := FindHotPackRuns(bitmap, total, need, tc.splits); !reflect.DeepEqual(got, tc.want) {
				t.Fatalf("got %v, want %v", got, tc.want)
			}
		})
	}
}

func TestHotPackBoundaries(t *testing.T) {
	for total, want := range map[uint64]uint64{0: 0, 1: 0, 9: 2, 10: 3, 333: 99, 334: 100, math.MaxUint64: 5534023222112865484} {
		if got := HotPackZoneEnd(total); got != want {
			t.Errorf("zone end for %d = %d, want %d", total, got, want)
		}
	}
	if got := FindHotPackRuns([]byte{0}, 8, 7, 4); !reflect.DeepEqual(got, []ClusterRun{{1, 7}}) {
		t.Fatalf("LCN 0 is reserved, got %v", got)
	}
	// 81 clusters require each split to be at least ceil(81/8) = 11.
	bm := bootBitmap(1000, ClusterRun{16, 71}, ClusterRun{144, 10})
	if got := FindHotPackRuns(bm, 1000, 81, 4); got != nil {
		t.Fatalf("tiny split %v", got)
	}
	for _, tc := range []struct {
		bm          []byte
		total, need uint64
	}{
		{nil, 1000, 1}, {bm, 1000, 0}, {bm, 1000, math.MaxUint64},
		{[]byte{0xff, 0}, 10, 3}, {[]byte{0}, 1000, 8},
	} {
		if got := FindHotPackRuns(tc.bm, tc.total, tc.need, 4); got != nil {
			t.Fatalf("unexpected placement %v for %v", got, tc)
		}
	}
	// On NTFS with 512-byte clusters, both start and length must be
	// multiples of 8 clusters for a raw 4 KiB transfer.
	bm = bootBitmap(1000, ClusterRun{1, 95}, ClusterRun{101, 76})
	if got := findBootRuns(bm, 1000, 160, 4, 8); !reflect.DeepEqual(got, []ClusterRun{{8, 88}, {104, 72}}) {
		t.Fatalf("unaligned NTFS placement %v", got)
	}
	if got := findBootRuns(bm, 1000, 159, 4, 8); got != nil {
		t.Fatalf("misaligned file accepted %v", got)
	}
}

func TestHotPackMoveCollision(t *testing.T) {
	conflict := errors.New("claimed by another file")
	initial := []ClusterRun{{8, 80}, {104, 80}}
	var calls []ClusterRun
	move := func(vcn, lcn int64, n uint32) error {
		calls = append(calls, ClusterRun{uint64(lcn), uint64(n)})
		if lcn == 104 {
			return conflict
		}
		if vcn != 0 && vcn != 80 && vcn != 120 {
			t.Fatalf("unexpected VCN %d", vcn)
		}
		return nil
	}
	ok, pos, err := executeAlignedMove(initial, 300, 160, 4, 3, 8, move, func() ([]byte, error) {
		return bootBitmap(10000, ClusterRun{186, 46}, ClusterRun{242, 52}, ClusterRun{9800, 160}), nil
	})
	if !ok || pos != 160 || err != nil || !reflect.DeepEqual(calls, []ClusterRun{{8, 80}, {104, 80}, {192, 40}, {248, 40}}) {
		t.Fatalf("retry got ok=%v position=%d err=%v calls=%v", ok, pos, err, calls)
	}
	calls = nil
	ok, pos, err = ExecuteMoveRunsWithRetry(initial, 300, 160, 4, 3, move, func() ([]byte, error) {
		return bootBitmap(10000, ClusterRun{188, 61}, ClusterRun{270, 19}, ClusterRun{9800, 160}), nil
	})
	if ok || pos != 80 || err != conflict || len(calls) != 2 {
		t.Fatalf("invalid fallback ok=%v position=%d err=%v calls=%v", ok, pos, err, calls)
	}
	for _, bad := range [][]ClusterRun{
		{{8, 60}}, {{8, 80}, {72, 80}}, {{8, 80}, {221, 80}}, {{8, 32}, {56, 32}, {96, 32}, {144, 32}, {192, 32}},
	} {
		calls = nil
		ok, pos, err = ExecuteMoveRunsWithRetry(bad, 300, 160, 4, 3, move, nil)
		if ok || pos != 0 || err == nil || len(calls) != 0 {
			t.Fatalf("bad plan %v applied: %v", bad, calls)
		}
	}
}

func TestBootHotPackMapWireFormat(t *testing.T) {
	// Exact 92-byte C fixture using core/cache_core.c ic_crc32c over bytes
	// [0,88). LCN order differs from file order. Slot four must stay zero.
	const want = "41485032030000000000000010000000efcdab8967452301" +
		"00100040010000000000200000000000" +
		"00000002000000000000500000000000" +
		"00000040020000000000100000000000" +
		"000000000000000000000000000000009cf0c3f0"
	e := []CowExtent{{(5 << 30) + 4096, 2 << 20}, {32 << 20, 5 << 20}, {9 << 30, 1 << 20}}
	got, err := EncodeBootHotPackMap(64<<30, 0x0123456789abcdef, e)
	if err != nil || hex.EncodeToString(got) != want {
		t.Fatalf("wire bytes %x, err=%v, want %s", got, err, want)
	}
	for n := 1; n <= 4; n++ {
		exts := []CowExtent{{4096, 8 << 20}}
		for i := 1; i < n; i++ {
			exts = append(exts, CowExtent{uint64(i*16) << 20, 2 << 20})
		}
		b, err := EncodeBootHotPackMap(64<<20, 1, exts)
		if err != nil || len(b) != 92 || int(b[4]) != n {
			t.Fatalf("count=%d got %x, %v", n, b, err)
		}
	}
}

func TestBootExtentValidation(t *testing.T) {
	const volume = 64 << 20
	valid := []CowExtent{{volume - (8 << 20), 8 << 20}}
	if _, err := EncodeBootHotPackMap(volume, 7, valid); err != nil {
		t.Fatalf("exact volume boundary: %v", err)
	}
	if _, err := EncodeBootHotPackMap(volume, 0, valid); err == nil {
		t.Fatal("missing serial accepted")
	}
	for _, exts := range [][]CowExtent{
		nil, {{0, 8 << 20}}, {{4097, 8 << 20}}, {{4096, (8 << 20) + 1}}, {{4096, (8 << 20) - 4096}},
		{{4096, 0}}, {{volume, 8 << 20}}, {{volume - (8 << 20) + 4096, 8 << 20}}, {{4096, math.MaxUint64 - 4095}},
		{{16 << 20, 8 << 20}, {12 << 20, 8 << 20}}, {{4096, 8 << 20}, {4096, 8 << 20}},
		{{1 << 20, 8 << 20}, {10 << 20, 2 << 20}, {16 << 20, 2 << 20}, {24 << 20, 2 << 20}, {32 << 20, 2 << 20}},
	} {
		if b, err := EncodeBootHotPackMap(volume, 7, exts); err == nil || b != nil {
			t.Fatalf("invalid extents accepted: %v", exts)
		}
	}
	for _, s := range []uint64{512, 1024, 2048, 4096, 65536, 2 << 20} {
		e, err := physicalExtent(5, 7, s)
		if err != nil || e != (CowExtent{5 * s, 7 * s}) {
			t.Fatalf("cluster=%d extent=%v error=%v", s, e, err)
		}
	}
	for _, args := range [][3]uint64{{5, 7, 0}, {5, 7, 511}, {5, 7, 3072}, {5, 7, 4 << 20}, {5, 0, 4096}, {math.MaxUint64, 1, 512}, {math.MaxUint64 / 4096, 1, 4096}} {
		if _, err := physicalExtent(args[0], args[1], args[2]); err == nil {
			t.Fatalf("invalid conversion accepted: %v", args)
		}
	}
}

func TestKeepExistingHotPackWhenFreeRunIsWorse(t *testing.T) {
	const cluster = 4096
	exts := []CowExtent{{4000 * cluster, 1024 * cluster}, {9000 * cluster, 1024 * cluster}}
	front := ComputeOuterTrackMetrics("", exts, cluster, 200000*cluster, 512)
	end := HotPackZoneEnd(200000)
	late := []ClusterRun{{196000, 2048}}
	if !keepBootPlacement(front, late, end) {
		t.Fatal("forced search would trade a usable front layout for a 98% extent")
	}
	if keepBootPlacement(front, []ClusterRun{{33000, 2048}}, end) {
		t.Fatal("front-zone single extent should win")
	}
	back := ComputeOuterTrackMetrics("", []CowExtent{{196000 * cluster, 2048 * cluster}}, cluster, 200000*cluster, 512)
	if keepBootPlacement(back, []ClusterRun{{4000, 1024}, {9000, 1024}}, end) {
		t.Fatal("front-zone split should win over current 98% extent")
	}
}
