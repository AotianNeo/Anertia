//go:build !windows

package tuner

import (
	"errors"
	"os"
)

func beginCowPublication(string) (func(), error)         { return func() {}, nil }
func openCowForBlankCheck(path string) (*os.File, error) { return os.Open(path) }

// Portable equivalents for exercising publication, rollback and races.
func installNew(name, path string) error {
	if err := os.Link(name, path); err != nil {
		return err
	}
	if err := os.Remove(name); err != nil {
		return errors.Join(err, os.Remove(path))
	}
	return nil
}
func replaceWithBackup(name, path, backup string) error {
	if err := os.Link(path, backup); err != nil {
		return err
	}
	if err := os.Rename(name, path); err != nil {
		return errors.Join(err, os.Remove(backup))
	}
	return nil
}
