//go:build windows

package tuner

import (
	"os"
	"path/filepath"
	"testing"
)

func TestCowPublicationLockSurvivesStalePathAndSerializes(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, ".cow-publication.lock")
	if err := os.WriteFile(path, []byte("old lock"), 0600); err != nil {
		t.Fatal(err)
	}
	first, err := beginCowPublication(dir)
	if err != nil {
		t.Fatal(err)
	}
	if second, err := beginCowPublication(dir); err == nil {
		second()
		first()
		t.Fatal("live publication lock was not exclusive")
	}
	first()
	reopened, err := beginCowPublication(dir)
	if err != nil {
		t.Fatal(err)
	}
	reopened()
	if b, err := os.ReadFile(path); err != nil || string(b) != "old lock" {
		t.Fatalf("lock contents changed: %q %v", b, err)
	}
	if err := os.Link(path, filepath.Join(dir, "alias")); err != nil {
		t.Fatal(err)
	}
	if release, err := beginCowPublication(dir); err == nil {
		release()
		t.Fatal("accepted aliased publication lock")
	}
}
