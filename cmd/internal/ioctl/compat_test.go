package ioctl

import (
	"strings"
	"testing"
)

func TestDriverABICompatibility(t *testing.T) {
	for _, abi := range []uint32{0, 1, ABIVersion, ABIVersion + 1} {
		err := CheckDriverABI(GlobalStatus{ABIVersion: abi})
		if (err == nil) != (abi == ABIVersion) || (err != nil && !strings.Contains(err.Error(), "ABI")) {
			t.Fatalf("ABI %d: %v", abi, err)
		}
	}
}
