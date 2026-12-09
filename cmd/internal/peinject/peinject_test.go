package peinject

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/binary"
	"math/big"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

func TestVolumeClassGUIDMatchesWindowsAndINF(t *testing.T) {
	const wantGUID = `{71A27CDD-812A-11D0-BEC7-08002BE2092F}`
	if VolumeClassGUID != wantGUID {
		t.Fatalf("VolumeClassGUID = %q, want %q (GUID_DEVCLASS_VOLUME)", VolumeClassGUID, wantGUID)
	}
	infPath := filepath.Join("..", "..", "..", "driver", "anertia.inf")
	if raw, err := os.ReadFile(infPath); err == nil {
		if !strings.Contains(strings.ToUpper(string(raw)), strings.ToUpper(VolumeClassGUID)) {
			t.Fatalf("driver/anertia.inf does not contain ClassGuid %s", VolumeClassGUID)
		}
	}
}

func TestMergeUpperFilters(t *testing.T) {
	got := MergeUpperFilters([]string{"volsnap", "rdyboost"}, "Anertia", true)
	want := []string{"volsnap", "rdyboost", "Anertia"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("add got %v, want %v", got, want)
	}

	// Idempotent dedup
	got2 := MergeUpperFilters([]string{"volsnap", "anertia", "fvevol"}, "Anertia", true)
	want2 := []string{"volsnap", "fvevol", "Anertia"}
	if !reflect.DeepEqual(got2, want2) {
		t.Fatalf("dedup got %v, want %v", got2, want2)
	}

	// Clean remove preserves all stock Windows volume filters!
	got3 := MergeUpperFilters(want2, "Anertia", false)
	want3 := []string{"volsnap", "fvevol"}
	if !reflect.DeepEqual(got3, want3) {
		t.Fatalf("remove got %v, want %v", got3, want3)
	}
}

func TestMultiSZRoundTrip(t *testing.T) {
	in := []string{"volsnap", "Anertia"}
	raw := EncodeMultiSZ(in)
	out := DecodeMultiSZ(raw)
	if !reflect.DeepEqual(out, in) {
		t.Fatalf("roundtrip got %v, want %v", out, in)
	}
}

func TestBuildWinCertBlob(t *testing.T) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "Anertia Test"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	blob, thumb, err := BuildWinCertBlob(der)
	if err != nil {
		t.Fatal(err)
	}
	if len(thumb) != 40 {
		t.Fatalf("thumbprint len = %d, want 40", len(thumb))
	}
	if gotProp := binary.LittleEndian.Uint32(blob[0:4]); gotProp != CertPropSHA1Hash {
		t.Fatalf("prop1 = %d, want %d", gotProp, CertPropSHA1Hash)
	}
	if gotLen := binary.LittleEndian.Uint32(blob[8:12]); gotLen != 20 {
		t.Fatalf("sha1 len = %d, want 20", gotLen)
	}
	if gotProp2 := binary.LittleEndian.Uint32(blob[32:36]); gotProp2 != CertPropCert {
		t.Fatalf("prop2 = %d, want %d", gotProp2, CertPropCert)
	}
	if gotDerLen := binary.LittleEndian.Uint32(blob[40:44]); int(gotDerLen) != len(der) {
		t.Fatalf("der len = %d, want %d", gotDerLen, len(der))
	}
}
