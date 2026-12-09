package peinject

import (
	"crypto/sha1"
	"crypto/x509"
	"encoding/binary"
	"encoding/hex"
	"encoding/pem"
	"fmt"
	"strings"
)

const (
	VolumeClassGUID  = `{71A27CDD-812A-11D0-BEC7-08002BE2092F}`
	DriverService    = "Anertia"
	UserService      = "AnertiaSvc"
	DriverFileName   = "anertia.sys"
	InfFileName      = "anertia.inf"
	CatFileName      = "anertia.cat"
	CertFileName     = "AnertiaTest.cer"
	CtlExeName       = "anertia-ctl.exe"
	SvcExeName       = "anertia-svc.exe"
	CertPropSHA1Hash = uint32(3)
	CertPropCert     = uint32(32)
)

type InjectOptions struct {
	TargetRoot       string // e.g. "C:" (empty = auto-detect applied Windows image!)
	PackageDir       string // Directory containing anertia.sys, .inf, .cat, .cer, .exe
	SkipBCD          bool   // Skip bcdedit testsigning enable (set true if commercially EV/WHQL signed)
	SkipService      bool   // Only inject boot-start kernel driver without companion HotPack/CoW service
	SkipDism         bool   // Skip DISM /Add-Driver step and use direct offline hive registration only
	DeferWriteMs        uint32 // Default 15000 ms
	ForceAllDisks       bool   // Debug/VM flag: accelerate even non-rotational virtual disks on the system disk
	CacheNonSystemDisks bool   // Default false (0): strictly cache only partitions on SystemDiskNumber
	DisableTestSign     bool   // Used by Uninject: also turn off testsigning in BCD
}

type InjectReport struct {
	TargetRoot       string
	ControlSet       string
	DismApplied      bool
	CertThumbprint   string
	BCDPathsPatched  []string
	UpperFiltersNow  []string
	Warnings         []string
}

// MergeUpperFilters safely adds or removes filterName from a Windows REG_MULTI_SZ UpperFilters list,
// preserving all existing system volume filters (e.g. volsnap, fvevol, rdyboost) without duplication.
func MergeUpperFilters(existing []string, filterName string, add bool) []string {
	out := make([]string, 0, len(existing)+1)
	for _, s := range existing {
		trimmed := strings.TrimSpace(s)
		if trimmed == "" {
			continue
		}
		if strings.EqualFold(trimmed, filterName) {
			continue
		}
		out = append(out, trimmed)
	}
	if add {
		out = append(out, filterName)
	}
	return out
}

// ParseCertDER accepts either raw DER bytes or PEM-encoded certificate bytes and returns validated DER bytes.
func ParseCertDER(raw []byte) ([]byte, error) {
	if len(raw) == 0 {
		return nil, fmt.Errorf("empty certificate data")
	}
	der := raw
	if block, _ := pem.Decode(raw); block != nil {
		der = block.Bytes
	}
	if _, err := x509.ParseCertificate(der); err != nil {
		return nil, fmt.Errorf("invalid X.509 certificate: %w", err)
	}
	return der, nil
}

// BuildWinCertBlob encodes an X.509 certificate into Microsoft's serialized registry store Blob format
// used under HKLM\SOFTWARE\Microsoft\SystemCertificates\{ROOT,TrustedPublisher}\Certificates\<SHA1>\Blob.
func BuildWinCertBlob(rawCert []byte) (blob []byte, thumbprint string, err error) {
	der, err := ParseCertDER(rawCert)
	if err != nil {
		return nil, "", err
	}
	sum := sha1.Sum(der)
	thumbprint = strings.ToUpper(hex.EncodeToString(sum[:]))

	// Each serialized CryptoAPI property record is:
	//   uint32 PropID | uint32 Reserved(1) | uint32 DataLen | byte[DataLen]
	totalLen := (12 + len(sum)) + (12 + len(der))
	blob = make([]byte, 0, totalLen)

	var hdr [12]byte
	// Property 1: CERT_SHA1_HASH_PROP_ID (3)
	binary.LittleEndian.PutUint32(hdr[0:4], CertPropSHA1Hash)
	binary.LittleEndian.PutUint32(hdr[4:8], 1)
	binary.LittleEndian.PutUint32(hdr[8:12], uint32(len(sum)))
	blob = append(blob, hdr[:]...)
	blob = append(blob, sum[:]...)

	// Property 2: CERT_CERT_PROP_ID (32)
	binary.LittleEndian.PutUint32(hdr[0:4], CertPropCert)
	binary.LittleEndian.PutUint32(hdr[4:8], 1)
	binary.LittleEndian.PutUint32(hdr[8:12], uint32(len(der)))
	blob = append(blob, hdr[:]...)
	blob = append(blob, der...)

	return blob, thumbprint, nil
}

// EncodeMultiSZ encodes strings into Windows UTF-16LE REG_MULTI_SZ raw bytes (double NUL terminated).
func EncodeMultiSZ(items []string) []byte {
	var u16 []uint16
	for _, s := range items {
		if s == "" {
			continue
		}
		for _, r := range s {
			if r <= 0xFFFF {
				u16 = append(u16, uint16(r))
			}
		}
		u16 = append(u16, 0)
	}
	if len(u16) == 0 {
		u16 = append(u16, 0)
	}
	u16 = append(u16, 0)
	out := make([]byte, len(u16)*2)
	for i, v := range u16 {
		binary.LittleEndian.PutUint16(out[i*2:i*2+2], v)
	}
	return out
}

// DecodeMultiSZ decodes Windows UTF-16LE REG_MULTI_SZ raw bytes into Go strings.
func DecodeMultiSZ(raw []byte) []string {
	if len(raw) < 2 {
		return nil
	}
	var out []string
	var cur []rune
	for i := 0; i+1 < len(raw); i += 2 {
		ch := binary.LittleEndian.Uint16(raw[i : i+2])
		if ch == 0 {
			if len(cur) > 0 {
				out = append(out, string(cur))
				cur = cur[:0]
			}
		} else {
			cur = append(cur, rune(ch))
		}
	}
	if len(cur) > 0 {
		out = append(out, string(cur))
	}
	return out
}

// NormalizeDriveRoot cleans inputs like "c", "C:", "C:\" into "C:".
func NormalizeDriveRoot(raw string) string {
	s := strings.TrimSpace(raw)
	s = strings.TrimRight(s, `\/`)
	if len(s) == 1 {
		s += ":"
	}
	return strings.ToUpper(s)
}
