//go:build windows

package peinject

import (
	"fmt"
	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// PersistPolicy never creates a missing service key. Flush and read each
// requested setting back before reporting its successful persistence.
func PersistPolicy(req ioctl.PolicyRequest) error {
	h, err := regOpenKey(hkeyLocalMachine, liveDriverParamsKey, keyRead|keyWrite)
	if err != nil {
		return fmt.Errorf("open %s: %w", liveDriverParamsKey, err)
	}
	defer regCloseKey(h)
	return savePolicyValues(req, func(name string, value uint32) error {
		if err := regSetDword(h, name, value); err != nil {
			return err
		}
		if err := regFlushKey(h); err != nil {
			return err
		}
		if got, ok := regQueryDwordChecked(h, name); !ok || got != value {
			return fmt.Errorf("%s readback failed (expected %d)", name, value)
		}
		return nil
	})
}
