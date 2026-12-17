package ioctl

import "fmt"

// CheckDriverABI is called before interpreting per-volume data or issuing
// state changes. Matching struct sizes do not imply matching control codes.
func CheckDriverABI(st GlobalStatus) error {
	if st.ABIVersion != ABIVersion {
		return fmt.Errorf("Anertia driver ABI %d is incompatible with tool ABI %d. Update the driver and tools together and restart Windows", st.ABIVersion, ABIVersion)
	}
	return nil
}
