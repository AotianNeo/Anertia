//go:build !windows

package tuner

import (
	"errors"
	"time"
)

func IsServiceInstalled(string) bool                  { return false }
func StopServiceAndWait(string, time.Duration) error  { return errors.New("Windows SCM not available") }
func StartServiceAndWait(string, time.Duration) error { return errors.New("Windows SCM not available") }
func serviceRunning(string) (bool, error)             { return false, errors.New("Windows SCM not available") }
