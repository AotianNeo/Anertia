package peinject

import (
	"encoding/binary"
	"errors"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

type testBootKey struct {
	values                     map[string]uint64
	blob                       []byte
	writes, flushes, failFlush int
	badRead                    string
}

func (p *testBootKey) number(name string, width int) (uint64, error) {
	if p.badRead == name {
		return 0, errors.New("unreadable registry value")
	}
	if (name == bootCowArmed || name == bootHotPackArmed) != (width == 4) {
		return 0, errors.New("wrong registry width")
	}
	return p.values[name], nil
}
func (p *testBootKey) putFlag(name string, value uint32) error {
	p.writes++
	p.values[name] = uint64(value)
	return nil
}
func (p *testBootKey) putQword(name string, value uint64) error {
	p.writes++
	p.values[name] = value
	return nil
}
func (p *testBootKey) putBinary(name string, value []byte) error {
	if name != "BootHotPackMap" || p.values[bootHotPackArmed] != 0 || p.flushes != 1 {
		return errors.New("map published out of order")
	}
	p.writes++
	p.blob = value
	return nil
}
func (p *testBootKey) flush() error {
	p.flushes++
	if p.flushes == p.failFlush {
		return errors.New("flush failure")
	}
	return nil
}

func TestBootMapPublishesIdentityWithOrWithoutCow(t *testing.T) {
	const size, serial = uint64(1) << 38, uint64(1)<<60 | 23
	extents := []ioctl.CowExtent{{StartByteOffset: 32 << 20, LengthBytes: 4 << 20}, {StartByteOffset: 8 << 20, LengthBytes: 4 << 20}}
	m, err := hotPackBootMap(size, serial, extents)
	if err != nil {
		t.Fatal(err)
	}
	for _, hasCow := range []uint64{0, 1} {
		p := &testBootKey{values: map[string]uint64{bootCowArmed: hasCow, "BootHotPackOffset": 20 << 20, "BootHotPackLength": 8 << 20}}
		if hasCow == 1 {
			p.values["BootVolumeBytes"], p.values["BootNtfsSerial"] = size, serial
		}
		if err := m.publish(p); err != nil {
			t.Fatal(err)
		}
		if p.flushes != 3 || p.values[bootHotPackArmed] != 1 || p.values[bootCowArmed] != hasCow || p.values["BootVolumeBytes"] != size || p.values["BootNtfsSerial"] != serial ||
			p.values["BootHotPackOffset"] != 0 || p.values["BootHotPackLength"] != 0 {
			t.Fatalf("incorrect boot registry publication: %+v", p)
		}
		if len(p.blob) != 92 || binary.LittleEndian.Uint64(p.blob[8:]) != size || binary.LittleEndian.Uint64(p.blob[16:]) != serial ||
			binary.LittleEndian.Uint64(p.blob[24:]) != extents[0].StartByteOffset || binary.LittleEndian.Uint64(p.blob[40:]) != extents[1].StartByteOffset {
			t.Fatal("boot map and registry identity disagree, or VCN order lost")
		}
	}
}

func TestBootMapConflictAndFailure(t *testing.T) {
	const size, serial = uint64(1024) << 20, uint64(0x1234567812345678)
	m, err := hotPackBootMap(size, serial, []ioctl.CowExtent{{StartByteOffset: 8 << 20, LengthBytes: 8 << 20}})
	if err != nil {
		t.Fatal(err)
	}
	for _, p := range []*testBootKey{
		{values: map[string]uint64{bootCowArmed: 1, "BootVolumeBytes": size, "BootNtfsSerial": serial + 1}},
		{values: map[string]uint64{bootCowArmed: 1, "BootVolumeBytes": size * 2, "BootNtfsSerial": serial}},
		{values: map[string]uint64{bootCowArmed: 1}},
		{values: map[string]uint64{bootHotPackArmed: 1, "BootVolumeBytes": size, "BootNtfsSerial": serial + 1}},
		{values: map[string]uint64{}, badRead: bootCowArmed},
	} {
		if err := m.publish(p); err == nil || p.writes != 0 {
			t.Fatalf("conflicting map modified: %+v, err=%v", p, err)
		}
	}
	for _, step := range []int{1, 2, 3} {
		p := &testBootKey{values: map[string]uint64{bootCowArmed: 1, "BootVolumeBytes": size, "BootNtfsSerial": serial}, failFlush: step}
		if err := m.publish(p); err == nil || p.values[bootHotPackArmed] != 0 || p.values[bootCowArmed] != 1 {
			t.Fatalf("failed flush %d left invalid map %+v", step, p)
		}
	}
}
