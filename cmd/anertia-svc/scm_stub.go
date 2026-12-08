//go:build !windows

package main

import "errors"

func runAsWindowsService(string, func(<-chan struct{})) error {
	return errors.New("Windows SCM service is only available on Windows")
}
