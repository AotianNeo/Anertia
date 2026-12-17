package peinject

import (
	"errors"
	"github.com/AotianNeo/Anertia/internal/ioctl"
	"strings"
	"testing"
)

func TestPolicyPersistsOnlySelectedValues(t *testing.T) {
	for _, mask := range []uint32{ioctl.PolicySetHonorAppFlush, ioctl.PolicySetMaxRam, ioctl.PolicySetHonorAppFlush | ioctl.PolicySetMaxRam} {
		for _, v := range []uint32{0, 1} {
			r := ioctl.PolicyRequest{VolumeID: ioctl.AllVolumesID, SetMask: mask, MaxRamMB: 1536, HonorAppFlush: v}
			m := map[string]uint32{"MaxRamMB": 256, "HonorAppFlush": 1}
			if err := savePolicyValues(r, func(k string, v uint32) error { m[k] = v; return nil }); err != nil {
				t.Fatal(err)
			}
			if m["MaxRamMB"] != 256 || m["HonorAppFlush"] != 1 {
				t.Fatal("legacy keys changed")
			}
			if got, ok := m["CowStrictFlush"]; ok != (mask&ioctl.PolicySetHonorAppFlush != 0) || ok && got != v {
				t.Fatal(m)
			}
			if got, ok := m["PoolMaxRamMB"]; ok != (mask&ioctl.PolicySetMaxRam != 0) || ok && got != 1536 {
				t.Fatal(m)
			}
		}
	}
	errDisk := errors.New("disk full")
	err := savePolicyValues(ioctl.PolicyRequest{VolumeID: ioctl.AllVolumesID, SetMask: ioctl.PolicySetMaxRam | ioctl.PolicySetHonorAppFlush},
		func(k string, _ uint32) error {
			if k == "CowStrictFlush" {
				return errDisk
			}
			return nil
		})
	if !errors.Is(err, errDisk) || !strings.Contains(err.Error(), "PoolMaxRamMB saved") {
		t.Fatal(err)
	}
	if savePolicyValues(ioctl.PolicyRequest{VolumeID: 7, SetMask: ioctl.PolicySetMaxRam}, nil) == nil {
		t.Fatal("persisted per-volume setting")
	}
}
