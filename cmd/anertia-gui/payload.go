package main

import (
	"embed"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"

	"github.com/AotianNeo/Anertia/internal/peinject"
)

//go:embed payload/*
var embeddedPayloadFS embed.FS

// MinEmbeddedSysSize is the minimum size (16 KiB) distinguishing a real compiled
// signed anertia.sys kernel driver from a development placeholder.
const MinEmbeddedSysSize = 16 * 1024

// HasEmbeddedPayload reports whether a real signed anertia.sys (> 16 KiB)
// is embedded inside this Setup executable, along with its byte size.
func HasEmbeddedPayload() (bool, int64) {
	data, err := embeddedPayloadFS.ReadFile("payload/" + peinject.DriverFileName)
	if err != nil {
		return false, 0
	}
	sz := int64(len(data))
	return sz >= MinEmbeddedSysSize, sz
}

// ResolveOrUnpackPayload extracts the embedded signed payload (anertia.sys,
// anertia-ctl.exe, anertia-svc.exe, anertia.inf, AnertiaTest.cer) into a
// secure temporary directory, or falls back to loose sibling files next to the
// executable during development. Caller must invoke cleanup() when finished.
func ResolveOrUnpackPayload(installerMachine uint16) (pkgDir string, isEmbedded bool, cleanup func(), err error) {
	noop := func() {}
	if ok, _ := HasEmbeddedPayload(); ok {
		tmpDir, terr := os.MkdirTemp("", "anertia-setup-*")
		if terr != nil {
			return "", false, noop, fmt.Errorf("create secure temp dir: %w", terr)
		}
		cleanFn := func() {
			_ = os.RemoveAll(tmpDir)
		}

		entries, rerr := fs.ReadDir(embeddedPayloadFS, "payload")
		if rerr != nil {
			cleanFn()
			return "", false, noop, fmt.Errorf("read embedded payload dir: %w", rerr)
		}

		for _, ent := range entries {
			if ent.IsDir() {
				continue
			}
			name := ent.Name()
			if name == "stub.txt" || name == ".keep" {
				continue
			}
			raw, ferr := embeddedPayloadFS.ReadFile("payload/" + name)
			if ferr != nil {
				cleanFn()
				return "", false, noop, fmt.Errorf("read embedded %s: %w", name, ferr)
			}
			mode := os.FileMode(0o600)
			if filepath.Ext(name) == ".exe" || filepath.Ext(name) == ".sys" {
				mode = 0o700
			}
			outPath := filepath.Join(tmpDir, name)
			if werr := os.WriteFile(outPath, raw, mode); werr != nil {
				cleanFn()
				return "", false, noop, fmt.Errorf("unpack %s: %w", name, werr)
			}
		}

		// Normalize certificate filename if staged as anertia.cer instead of AnertiaTest.cer
		stdCert := filepath.Join(tmpDir, peinject.CertFileName)
		altCert := filepath.Join(tmpDir, "anertia.cer")
		if _, serr := os.Stat(stdCert); os.IsNotExist(serr) {
			if raw, aerr := os.ReadFile(altCert); aerr == nil {
				_ = os.WriteFile(stdCert, raw, 0o600)
			}
		}

		sysPath := filepath.Join(tmpDir, peinject.DriverFileName)
		mach, merr := DetectFilePEMachine(sysPath)
		if merr != nil {
			cleanFn()
			return "", false, noop, fmt.Errorf("validate embedded %s PE header: %w", peinject.DriverFileName, merr)
		}
		if installerMachine != 0 && mach != installerMachine {
			cleanFn()
			return "", false, noop, fmt.Errorf(
				"embedded %s architecture (%s) does not match Setup architecture (%s)",
				peinject.DriverFileName, FormatPEMachine(mach), FormatPEMachine(installerMachine),
			)
		}

		return tmpDir, true, cleanFn, nil
	}

	// Fallback: check loose package files next to executable
	exe, eerr := os.Executable()
	if eerr == nil {
		dir := filepath.Dir(exe)
		sysCand := filepath.Join(dir, peinject.DriverFileName)
		if st, serr := os.Stat(sysCand); serr == nil && st.Size() >= MinEmbeddedSysSize {
			return dir, false, noop, nil
		}
	}

	return "", false, noop, fmt.Errorf(
		"embedded signed driver payload (%s >= 16 KiB) not found, and no loose driver package files exist next to the executable",
		peinject.DriverFileName,
	)
}
