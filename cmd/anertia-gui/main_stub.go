//go:build !windows

package main

import (
	"fmt"
	"os"
)

func main() {
	fmt.Fprintln(os.Stderr, "Anertia-Setup GUI installer targets Windows 10/11 and WinPE (x64 / ARM64).")
	os.Exit(1)
}
