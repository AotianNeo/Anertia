package main

import (
	"flag"
	"fmt"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

func parseRebind(args []string) (string, uint64, bool, error) {
	fs := flag.NewFlagSet("cow-rebind", flag.ContinueOnError)
	drive := fs.String("drive", "", "current system volume, e.g. C:")
	old := fs.Uint64("previous-serial", 0, "previous 64-bit NTFS serial, e.g. 0x1234")
	layout := fs.Bool("confirm-layout-change", false, "confirm the same journal was preserved after shrink or relocation. The previous sectors cannot be verified")
	if err := fs.Parse(args); err != nil {
		return "", 0, false, err
	}
	d := strings.ToUpper(strings.TrimSpace(*drive))
	if len(d) != 2 || d[0] < 'A' || d[0] > 'Z' || d[1] != ':' || *old == 0 || fs.NArg() != 0 {
		return "", 0, false, fmt.Errorf("supply --drive C: and --previous-serial 0x... from the mismatch message")
	}
	return d, *old, *layout, nil
}

func runCowRebind(args []string) error {
	drive, prev, layout, err := parseRebind(args)
	if err != nil {
		return err
	}
	c, err := ioctl.Open()
	if err != nil {
		return err
	}
	defer c.Close()
	if err := peinject.RebindCleanCowMap(c, drive, prev, layout); err != nil {
		return err
	}
	fmt.Printf("Retired the old mapping for %s after checking the clean journal. Restart AnertiaSvc to attach it.\n", drive)
	return nil
}
