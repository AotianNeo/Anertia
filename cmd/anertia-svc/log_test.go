package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestServiceLogPreservesPreviousOutput(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "anertia-svc.log")
	for _, s := range []string{"before", "after"} {
		f, err := openServiceLog(dir)
		if err != nil {
			t.Fatal(err)
		}
		if _, err = f.WriteString(s); err != nil {
			t.Fatal(err)
		}
		if err = f.Close(); err != nil {
			t.Fatal(err)
		}
	}
	if b, err := os.ReadFile(path); err != nil || string(b) != "beforeafter" {
		t.Fatalf("%q: %v", b, err)
	}
	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(path, 0700); err != nil {
		t.Fatal(err)
	}
	if f, err := openServiceLog(dir); err == nil {
		f.Close()
		t.Fatal("accepted directory in log location")
	}
}
