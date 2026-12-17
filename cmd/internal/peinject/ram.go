package peinject

import (
	"fmt"
	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// ABI 1 wrote a per-volume limit to MaxRamMB and always seeded
// HonorAppFlush=1. Never reinterpret either as an explicit ABI 2 choice.
const poolMaxName = "PoolMaxRamMB"
const cowStrictName = "CowStrictFlush"

func savePolicyValues(req ioctl.PolicyRequest, write func(string, uint32) error) error {
	const allowed = ioctl.PolicySetMaxRam | ioctl.PolicySetHonorAppFlush
	if req.VolumeID != ioctl.AllVolumesID || req.SetMask & ^allowed != 0 || req.SetMask == 0 ||
		req.MaxRamMB > 0x00ffffff/(1024*1024/ioctl.BlockSize) || req.HonorAppFlush > 1 {
		return fmt.Errorf("invalid global persistence request")
	}
	if req.SetMask&ioctl.PolicySetMaxRam != 0 {
		if err := write(poolMaxName, req.MaxRamMB); err != nil {
			return fmt.Errorf("saving %s: %w", poolMaxName, err)
		}
	}
	if req.SetMask&ioctl.PolicySetHonorAppFlush != 0 {
		if err := write(cowStrictName, req.HonorAppFlush); err != nil {
			if req.SetMask&ioctl.PolicySetMaxRam != 0 {
				return fmt.Errorf("%s saved, saving %s failed: %w", poolMaxName, cowStrictName, err)
			}
			return fmt.Errorf("saving %s: %w", cowStrictName, err)
		}
	}
	return nil
}
