package peinject

import (
	"fmt"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// A rescue removes the filter bindings and service registrations only.
// It never runs BCD, certificate, driver-store, or file cleanup.
func (opts InjectOptions) validateRemoval() error {
	if opts.ForceRemoval && opts.DisableTestSign {
		return fmt.Errorf("--force preserves BCD and cannot be combined with --disable-testsigning")
	}
	return nil
}

// On live Windows CurrentControlSet is authoritative. A LastKnownGood
// copy can predate a disk move or resize. Offline, protect both the last
// running set and the proposed next boot set. Ambiguous Select metadata
// must never cause an armed map to be treated as stale.
func protectedControlSets(sets []string, live bool, current, next uint32) map[string]bool {
	protected := make(map[string]bool)
	mark := func(name string) bool {
		for _, s := range sets {
			if strings.EqualFold(s, name) {
				protected[s] = true
				return true
			}
		}
		return false
	}
	if live && mark("CurrentControlSet") {
		if current != 0 {
			mark(fmt.Sprintf("ControlSet%03d", current))
		}
		return protected
	}
	if !live && current != 0 && next != 0 && mark(fmt.Sprintf("ControlSet%03d", current)) &&
		mark(fmt.Sprintf("ControlSet%03d", next)) {
		return protected
	}
	for _, s := range sets {
		protected[s] = true
	}
	return protected
}

type removalRecord struct {
	set    string
	active bool
	params bootParameters
}

// A rescue can forgo a clean-journal proof ONLY with no driver present
// (WinPE, or verified stopped in Safe Mode). A live filter must still
// complete its normal preflight and a strict all-volume flush. Inactive
// armed records are archived instead of being used to validate this boot.
func checkRemoval(records []removalRecord, force bool, volumes []ioctl.VolumeInfo,
	verify func(func(cleanCow) error) error, flush func() error,
	archive func([]removalRecord) error) error {
	var active []bootParameters
	var save []removalRecord
	for _, r := range records {
		if r.active {
			active = append(active, r.params)
		}
		if force {
			save = append(save, r)
		} else if !r.active {
			if flag, err := r.params.number(bootCowArmed, 4); err != nil || flag != 0 {
				save = append(save, r)
			}
		}
	}
	online := verify != nil || flush != nil || len(volumes) != 0
	if online && (verify == nil || flush == nil) {
		return fmt.Errorf("cannot establish live driver recovery state")
	}
	if !force || online {
		if err := uninstallCowCheck(active, volumes, verify); err != nil {
			return err
		}
	}
	if online {
		if err := flush(); err != nil {
			return fmt.Errorf("driver flush before removing services: %w", err)
		}
	}
	if len(save) > 0 {
		if archive == nil {
			return fmt.Errorf("cannot archive recovery settings")
		}
		if err := archive(save); err != nil {
			return fmt.Errorf("archive recovery settings: %w", err)
		}
	}
	return nil
}
