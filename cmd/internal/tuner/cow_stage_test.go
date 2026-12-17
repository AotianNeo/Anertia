package tuner

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestCowPublicationFailureMatrix(t *testing.T) {
	original := []byte("existing journal identity")
	fail := errors.New("injected failure")
	for _, existing := range []bool{false, true} {
		for _, fault := range []string{"fragmented", "lock", "prepare", "authorize", "attach", "map", "success"} {
			t.Run(fmt.Sprintf("existing=%v/%s", existing, fault), func(t *testing.T) {
				dir := t.TempDir()
				path := filepath.Join(dir, CowFileName)
				var old os.FileInfo
				if existing {
					if err := os.WriteFile(path, original, 0600); err != nil {
						t.Fatal(err)
					}
					var err error
					old, err = os.Stat(path)
					if err != nil || !sameRegularFile(path, old) {
						t.Fatalf("stat original: %v", err)
					}
				}
				assertOriginal := func() {
					got, err := os.ReadFile(path)
					if existing {
						if err != nil || !bytes.Equal(got, original) || !sameRegularFile(path, old) {
							t.Fatalf("lost original: %v", err)
						}
					} else if !os.IsNotExist(err) {
						t.Fatalf("unexpected live journal: %v", err)
					}
				}
				var stage string
				prepared, authorized, attached := false, false, false
				checkStage := func(p string) {
					f, err := os.Open(p)
					if err != nil {
						t.Fatal(err)
					}
					defer f.Close()
					var header [24]byte
					if _, err := io.ReadFull(f, header[:]); err != nil {
						t.Fatal(err)
					}
					if string(header[:8]) != "ANESTG01" || binary.LittleEndian.Uint64(header[8:]) == 0 || binary.LittleEndian.Uint64(header[16:]) != 8<<20 {
						t.Fatalf("bad marker: %x", header)
					}
					if st, err := f.Stat(); err != nil || st.Size() != 8<<20 {
						t.Fatalf("bad staging size: %v", err)
					}
				}
				out, err := publishCowStage(path, old, 8, cowStageOps{
					prepare: func(p string) (ioctl.OuterTrackMetrics, error) {
						stage = p
						if filepath.Dir(p) != dir || p == path {
							t.Fatal("unexpected stage path")
						}
						assertOriginal()
						checkStage(p)
						if fault == "fragmented" || fault == "lock" || fault == "prepare" {
							return ioctl.OuterTrackMetrics{}, fail
						}
						prepared = true
						return ioctl.OuterTrackMetrics{Relocated: true}, nil
					},
					authorize: func() error {
						if !prepared {
							t.Fatal("premature authorization")
						}
						assertOriginal()
						if fault == "authorize" {
							return fail
						}
						authorized = true
						return nil
					},
					attach: func() (*ioctl.LockedClusterFile, error) {
						if !authorized {
							t.Fatal("premature attachment")
						}
						attached = true
						checkStage(path)
						if fault == "attach" {
							return nil, fail
						}
						if fault == "map" {
							return nil, errMapUncertain
						}
						return &ioctl.LockedClusterFile{}, nil
					},
				})
				count := 0
				switch fault {
				case "success":
					if err != nil || !attached || out == nil || !out.Metrics.Relocated {
						t.Fatalf("attach failed: %v", err)
					}
					checkStage(path)
					count = 1
				case "map":
					if !errors.Is(err, errMapUncertain) {
						t.Fatal(err)
					}
					checkStage(path)
					count = 1
					if existing {
						if !sameRegularFile(stage+".old", old) {
							t.Fatal("uncertain registry flush lost backup")
						}
						count++
					}
				default:
					if !errors.Is(err, fail) || attached != (fault == "attach") {
						t.Fatalf("unexpected outcome: %v", err)
					}
					assertOriginal()
					if existing {
						count = 1
					}
				}
				if files, err := os.ReadDir(dir); err != nil || len(files) != count {
					t.Fatalf("unaccounted files %v: %v", files, err)
				}
			})
		}
	}
}

func TestCowPublishCannotClobberRacingCreator(t *testing.T) {
	path := filepath.Join(t.TempDir(), CowFileName)
	_, err := publishCowStage(path, nil, 8, cowStageOps{
		prepare:   func(string) (ioctl.OuterTrackMetrics, error) { return ioctl.OuterTrackMetrics{}, nil },
		authorize: func() error { return os.WriteFile(path, []byte("racing journal"), 0600) },
		attach:    func() (*ioctl.LockedClusterFile, error) { t.Fatal("unexpected attachment"); return nil, nil },
	})
	if err == nil {
		t.Fatal("overwrote concurrent creator")
	}
	got, err := os.ReadFile(path)
	if err != nil || string(got) != "racing journal" {
		t.Fatal("lost racing journal")
	}
}

func TestCowBlankRecoveryChecksAllBytesAndMap(t *testing.T) {
	path := filepath.Join(t.TempDir(), CowFileName)
	unarmed := func() error { return nil }
	armed := errors.New("recovery mapping exists")
	for _, size := range []int{0, 4096, (1 << 20) + 4096} {
		data := make([]byte, size)
		if err := os.WriteFile(path, data, 0600); err != nil {
			t.Fatal(err)
		}
		if err := confirmBlankCow(path, func() error { return armed }); !errors.Is(err, armed) {
			t.Fatal("armed journal accepted")
		}
		if err := confirmBlankCow(path, unarmed); err != nil {
			t.Fatalf("rejected proven blank %d: %v", size, err)
		}
		if size > 0 {
			data[size-1] = 1
			if err := os.WriteFile(path, data, 0600); err != nil {
				t.Fatal(err)
			}
			if err := confirmBlankCow(path, unarmed); err == nil {
				t.Fatal("accepted nonzero tail")
			}
		}
	}
}
