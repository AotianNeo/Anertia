package tuner

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// Never follow a pre-existing junction or resize a published file through
// a potentially shared handle. The caller checks identity again at publish.
func existingPrivateFile(path string) (os.FileInfo, error) {
	if err := ioctl.EnsurePrivateStateDir(filepath.Dir(path)); err != nil {
		return nil, err
	}
	st, err := os.Lstat(path)
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || !sameRegularFile(path, st) {
		return nil, fmt.Errorf("invalid state file %s", path)
	}
	if err := ioctl.LockdownStateFile(path); err != nil {
		return nil, err
	}
	return st, nil
}

// CreateTemp opens with O_CREATE | O_EXCL. All allocation, synchronization
// and optional placement checks finish before publishing the new file.
// No existing handle can see the contents of the fresh allocation.
func stagePrivateFile(path string, old os.FileInfo, write func(*os.File) error, prepare func(string) error) (err error) {
	f, err := os.CreateTemp(filepath.Dir(path), ".anertia-stage-*")
	if err != nil {
		return err
	}
	name := f.Name()
	info, err := f.Stat()
	if err != nil {
		return errors.Join(err, f.Close(), os.Remove(name))
	}
	defer func() {
		if sameRegularFile(name, info) {
			ioctl.ClearSystemHiddenAttrs(name)
			err = errors.Join(err, os.Remove(name))
		}
	}()
	if err = ioctl.LockdownStateFile(name); err == nil {
		err = write(f)
	}
	if err == nil {
		err = f.Sync()
	}
	if err = errors.Join(err, f.Close()); err != nil {
		return err
	}
	if prepare != nil {
		if err := prepare(name); err != nil {
			return err
		}
	}
	if !sameRegularFile(name, info) {
		return fmt.Errorf("temporary file %s changed during staging", name)
	}
	if old == nil {
		return installNew(name, path)
	}
	if !sameRegularFile(path, old) {
		return fmt.Errorf("original file %s changed during staging", path)
	}
	return os.Rename(name, path)
}

// EnsurePreallocatedFile creates an allocated backing file. Size 0 keeps
// any aligned container of at least the minimum size.
func EnsurePreallocatedFile(path string, sizeMB uint32) (bool, error) {
	return ensurePreallocatedFile(path, sizeMB, false)
}

func ensurePreallocatedFile(path string, sizeMB uint32, exclusive bool) (bool, error) {
	return ensurePreparedFile(path, sizeMB, exclusive, false, nil)
}

// EnsurePreallocatedFileAtLeast preserves larger aligned containers.
func EnsurePreallocatedFileAtLeast(path string, sizeMB uint32) (bool, error) {
	return ensurePreparedFile(path, max(sizeMB, MinBackingSizeMB), false, true, nil)
}

func ensurePreparedFile(path string, sizeMB uint32, exclusive, atLeast bool, prepare func(string) error) (bool, error) {
	st, err := existingPrivateFile(path)
	if err != nil {
		return false, err
	}
	if st != nil {
		if exclusive {
			return false, os.ErrExist
		}
		want := int64(max(sizeMB, MinBackingSizeMB)) << 20
		if st.Size()%4096 == 0 && (st.Size() == want || ((atLeast || sizeMB == 0) && st.Size() > want)) {
			return false, nil
		}
		if strings.EqualFold(filepath.Base(path), CowFileName) {
			return false, fmt.Errorf("existing CoW journal requires a verified clean replacement")
		}
	}
	if sizeMB == 0 {
		sizeMB = DefaultCowSizeMB
	}
	err = stagePrivateFile(path, st, func(f *os.File) error {
		return fillBackingFile(f, max(sizeMB, MinBackingSizeMB))
	}, prepare)
	return err == nil, err
}

// The file must be newly created, exclusively named and access-restricted.
// The allocation hint never changes valid-data length. Write every byte to
// avoid exposing previous disk contents even after errors or power loss.
func fillBackingFile(f *os.File, sizeMB uint32) error {
	wantBytes := int64(sizeMB) << 20
	_ = ioctl.PreallocateFileAllocationSize(f.Fd(), wantBytes)
	chunk := make([]byte, 1<<20)
	for i := uint32(0); i < sizeMB; i++ {
		if _, err := f.WriteAt(chunk, int64(i)<<20); err != nil {
			return fmt.Errorf("preallocate %s at %d MiB: %w", f.Name(), i, err)
		}
	}
	if st, err := f.Stat(); err != nil || st.Size() != wantBytes {
		return fmt.Errorf("verify allocation of %s (%d bytes): %v", f.Name(), wantBytes, err)
	}
	return nil
}
