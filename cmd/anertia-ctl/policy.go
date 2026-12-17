package main

import (
	"flag"
	"fmt"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
	"github.com/AotianNeo/Anertia/internal/tuner"
)

type policyOptions struct {
	req       ioctl.PolicyRequest
	drive     string
	persist   bool
	powerMode uint32
	setPower  bool
}

func parsePolicy(sub string, args []string) (policyOptions, error) {
	var p policyOptions
	p.req.VolumeID = ioctl.AllVolumesID
	fs := flag.NewFlagSet(sub, flag.ContinueOnError)
	fs.StringVar(&p.drive, "drive", "", "target cached drive (default: all cached volumes)")
	var mb, deferMs, strict uint
	var power string
	switch sub {
	case "pause", "resume":
		p.req.SetMask = ioctl.PolicySetPaused
		if sub == "pause" {
			p.req.Paused = 1
		}
	case "policy", "budget":
		fs.UintVar(&mb, "max-mb", 0, "RAM budget in MiB (0=auto)")
		fs.UintVar(&deferMs, "defer-ms", 0, "defer-write latency 0..60000 ms")
		fs.UintVar(&strict, "strict-flush", 0, "1=strict flush, 0=coalesce")
		fs.StringVar(&power, "power-mode", "", "global power policy: auto | aggressive | safe-desktop")
		fs.BoolVar(&p.persist, "persist", false, "save --max-mb or --strict-flush globally for future boots")
	default:
		return p, fmt.Errorf("unknown policy command %q", sub)
	}
	if err := fs.Parse(args); err != nil {
		return p, err
	}
	if fs.NArg() != 0 {
		return p, fmt.Errorf("unexpected argument %q", fs.Arg(0))
	}
	// Distinguish an omitted option from an explicit zero (auto / write-through).
	specified := make(map[string]bool)
	fs.Visit(func(f *flag.Flag) { specified[f.Name] = true })
	if specified["drive"] {
		d := strings.ToUpper(strings.TrimSpace(p.drive))
		if len(d) == 1 {
			d += ":"
		}
		if len(d) != 2 || d[0] < 'A' || d[0] > 'Z' || d[1] != ':' {
			return p, fmt.Errorf("--drive requires a drive letter such as D:")
		}
		p.drive = d
		if p.persist || specified["power-mode"] {
			return p, fmt.Errorf("--persist and --power-mode are global and cannot be combined with --drive")
		}
	}
	if p.persist && (!specified["max-mb"] && !specified["strict-flush"] || specified["defer-ms"]) {
		return p, fmt.Errorf("--persist supports global --max-mb and --strict-flush. Set --defer-ms separately for runtime use")
	}
	if mb > 0x00ffffff/(1024*1024/ioctl.BlockSize) {
		return p, fmt.Errorf("--max-mb out of range (0..262143)")
	}
	if deferMs > 60000 || strict > 1 {
		return p, fmt.Errorf("--defer-ms must be 0..60000 and --strict-flush must be 0 or 1")
	}
	if specified["max-mb"] {
		p.req.SetMask |= ioctl.PolicySetMaxRam
		p.req.MaxRamMB = uint32(mb)
	}
	if specified["defer-ms"] {
		p.req.SetMask |= ioctl.PolicySetDeferMs
		p.req.DeferWriteMs = uint32(deferMs)
	}
	if specified["strict-flush"] {
		p.req.SetMask |= ioctl.PolicySetHonorAppFlush
		p.req.HonorAppFlush = uint32(strict)
	}
	if specified["power-mode"] {
		mode, err := peinject.ParsePowerPolicyMode(power)
		if err != nil {
			return p, err
		}
		p.powerMode, p.setPower = mode, true
	}
	if p.req.SetMask == 0 && !p.setPower {
		return p, fmt.Errorf("specify --max-mb, --defer-ms, --strict-flush or --power-mode")
	}
	return p, nil
}

func (p policyOptions) apply(set func(ioctl.PolicyRequest) error, save func(ioctl.PolicyRequest) error) error {
	if p.drive != "" && p.req.VolumeID == ioctl.AllVolumesID {
		return fmt.Errorf("unresolved drive %s", p.drive)
	}
	if err := set(p.req); err != nil {
		return err
	}
	if p.persist {
		if err := save(p.req); err != nil {
			return fmt.Errorf("live policy applied but persistence failed: %w", err)
		}
	}
	return nil
}

const globalSharedBudget = uint32(1 << 2) // IC_GLOBAL_SHARED_BUDGET

func (p policyOptions) checkDriver(st ioctl.GlobalStatus) error {
	if err := ioctl.CheckDriverABI(st); err != nil {
		return err
	}
	if p.drive == "" && p.req.SetMask&ioctl.PolicySetMaxRam != 0 && st.GlobalFlags&globalSharedBudget == 0 {
		return fmt.Errorf("this driver applies --max-mb to each volume separately. Upgrade and reboot for a shared or persistent budget, or target one volume with --drive")
	}
	return nil
}

func runPolicy(sub string, args []string) error {
	p, err := parsePolicy(sub, args)
	if err != nil {
		return err
	}
	var c *ioctl.Client
	if p.req.SetMask != 0 {
		c, err = ioctl.Open()
		if err != nil {
			return err
		}
		defer c.Close()
		st, err := c.GetGlobalStatus()
		if err != nil {
			return err
		}
		if err := p.checkDriver(st); err != nil {
			return err
		}
	}
	target := "all cached volumes"
	if p.drive != "" {
		v, _, err := tuner.MatchVolumeForDrive(c, p.drive)
		if err != nil {
			return err
		}
		if v.Flags&ioctl.VolFlagCachingActive == 0 {
			return fmt.Errorf("%s is not an active cached volume", p.drive)
		}
		p.req.VolumeID = v.VolumeID
		target = p.drive
	}
	if err := p.commit(c.SetPolicy, peinject.PersistPolicy, peinject.SetPowerPolicyMode); err != nil {
		return err
	}
	if p.setPower {
		fmt.Printf("Persisted PowerPolicyMode = %s.\n", peinject.FormatPowerPolicyMode(p.powerMode))
	}
	if p.req.SetMask == 0 {
		return nil
	}
	if p.persist {
		if p.req.SetMask&ioctl.PolicySetMaxRam != 0 {
			fmt.Printf("Persisted PoolMaxRamMB = %d for future boots.\n", p.req.MaxRamMB)
		}
		if p.req.SetMask&ioctl.PolicySetHonorAppFlush != 0 {
			fmt.Printf("Persisted CowStrictFlush = %d for pinned journals.\n", p.req.HonorAppFlush)
		}
	}
	if sub == "pause" || sub == "resume" {
		fmt.Printf("Anertia %sd on %s.\n", sub, target)
	} else {
		fmt.Printf("Updated Anertia policy for %s.\n", target)
	}
	return nil
}

// A power-only request also works with the driver stopped. Mixed requests
// must not change startup policy if the live command or its save failed.
func (p policyOptions) commit(set, save func(ioctl.PolicyRequest) error, setPower func(uint32) error) error {
	if p.req.SetMask != 0 {
		if err := p.apply(set, save); err != nil {
			return err
		}
	}
	if p.setPower {
		if err := setPower(p.powerMode); err != nil {
			if p.req.SetMask != 0 {
				return fmt.Errorf("live policy applied but saving PowerPolicyMode failed: %w", err)
			}
			return fmt.Errorf("saving PowerPolicyMode: %w", err)
		}
	}
	return nil
}
