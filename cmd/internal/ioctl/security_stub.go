//go:build !windows

package ioctl

// SystemAdminOnlySDDL is the Windows SDDL applied to Anertia backing directories and containers.
const SystemAdminOnlySDDL = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"

// LockdownPathSystemAdminOnly is a no-op on non-Windows hosts.
func LockdownPathSystemAdminOnly(string) error {
	return nil
}
