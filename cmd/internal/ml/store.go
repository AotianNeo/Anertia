package ml

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

const (
	// ModelStoreFileName is the persisted ML model + Markov state filename under C:\ProgramData\Anertia\.
	ModelStoreFileName = "ml_model.bin"

	storeMagic         = uint32(0x314C4D41) // 'AML1'
	storeFormatVersion = uint32(1)
	storeHeaderSize    = 32
	storeMaxFileBytes  = 12 * 1024 * 1024 // 12 MiB hard read cap

	storeFlagHasGBDT   = uint32(1 << 0)
	storeFlagHasMarkov = uint32(1 << 1)
)

// ModelStorePathForVolume returns the distinct persisted ML state file path for vol under dataDir:
//   - Primary OS/SystemBoot volume: <dataDir>/ml_model.bin
//   - Additional active HDD partitions / secondary disks: <dataDir>/ml_model_d<disk>_p<part>.bin
//
// Keeping paths distinct prevents concurrent multi-volume controllers from clobbering each other.
func ModelStorePathForVolume(dataDir string, vol ioctl.VolumeInfo, isPrimaryOS bool) string {
	if isPrimaryOS {
		return filepath.Join(dataDir, ModelStoreFileName)
	}
	return filepath.Join(dataDir, fmt.Sprintf("ml_model_d%d_p%d.bin", vol.DiskNumber, vol.PartitionNumber))
}

var storeCRC32CTable = crc32.MakeTable(crc32.Castagnoli)

// SavedStateMetadata captures header info returned when loading persisted ML state.
type SavedStateMetadata struct {
	SavedAt       time.Time
	HasGBDT       bool
	HasMarkov     bool
	GBDTByteLen   uint32
	MarkovByteLen uint32
}

// SaveState atomically persists the GBDT model blob and/or Markov transition graph to path
// with Castagnoli CRC32C integrity protection and SYSTEM/Administrators-only Windows ACLs.
func SaveState(path string, model *ioctl.MLModelBlob, markov *MarkovPrefetcher) error {
	if path == "" {
		return errors.New("empty ML model store path")
	}
	var flags uint32
	var gbdtBytes []byte
	if model != nil {
		if err := ioctl.ValidateMLModelBlob(model); err != nil {
			return fmt.Errorf("cannot persist invalid GBDT model: %w", err)
		}
		gbdtBytes = ioctl.MarshalMLModelBlob(model)
		flags |= storeFlagHasGBDT
	}

	var markovBytes []byte
	if markov != nil {
		mb, err := markov.MarshalBinary()
		if err != nil {
			return fmt.Errorf("failed to marshal Markov graph: %w", err)
		}
		if len(mb) > 0 {
			markovBytes = mb
			flags |= storeFlagHasMarkov
		}
	}

	totalLen := storeHeaderSize + len(gbdtBytes) + len(markovBytes)
	if totalLen > storeMaxFileBytes {
		return fmt.Errorf("persisted ML state %d bytes exceeds max %d bytes", totalLen, storeMaxFileBytes)
	}

	buf := make([]byte, totalLen)
	binary.LittleEndian.PutUint32(buf[0:4], storeMagic)
	binary.LittleEndian.PutUint32(buf[4:8], storeFormatVersion)
	// buf[8:12] = CRC32C (zero while hashing)
	binary.LittleEndian.PutUint32(buf[12:16], flags)
	binary.LittleEndian.PutUint64(buf[16:24], uint64(time.Now().Unix()))
	binary.LittleEndian.PutUint32(buf[24:28], uint32(len(gbdtBytes)))
	binary.LittleEndian.PutUint32(buf[28:32], uint32(len(markovBytes)))

	off := storeHeaderSize
	copy(buf[off:off+len(gbdtBytes)], gbdtBytes)
	off += len(gbdtBytes)
	copy(buf[off:off+len(markovBytes)], markovBytes)

	crc := crc32.Checksum(buf, storeCRC32CTable)
	binary.LittleEndian.PutUint32(buf[8:12], crc)

	dir := filepath.Dir(path)
	if err := ioctl.EnsurePrivateStateDir(dir); err != nil {
		return fmt.Errorf("protect ML directory %s: %w", dir, err)
	}

	// Same-directory, exclusive temporary file. A stale temp after power loss
	// cannot be mistaken for a committed snapshot or reused by another writer.
	f, err := os.CreateTemp(dir, filepath.Base(path)+".tmp.*")
	if err != nil {
		return fmt.Errorf("create temp ML store for %s failed: %w", path, err)
	}
	tmpPath := f.Name()
	if _, err := f.Write(buf); err != nil {
		_ = f.Close()
		_ = os.Remove(tmpPath)
		return fmt.Errorf("write temp ML store %s failed: %w", tmpPath, err)
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmpPath)
		return fmt.Errorf("sync temp ML store %s failed: %w", tmpPath, err)
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmpPath)
		return fmt.Errorf("close temp ML store %s failed: %w", tmpPath, err)
	}

	// Lock down ACL BEFORE atomic rename so there is zero window with relaxed permissions.
	if err := ioctl.LockdownStateFile(tmpPath); err != nil {
		_ = os.Remove(tmpPath)
		return fmt.Errorf("protect temporary ML state: %w", err)
	}
	if err := os.Rename(tmpPath, path); err != nil {
		_ = os.Remove(tmpPath)
		return fmt.Errorf("atomic rename %s -> %s failed: %w", tmpPath, path, err)
	}
	return nil
}

// LoadState reads and CRC32C-verifies ml_model.bin, loading any persisted Markov graph
// into markov (if non-nil) and returning any validated GBDT model blob (or nil if absent).
func LoadState(path string, markov *MarkovPrefetcher) (*ioctl.MLModelBlob, SavedStateMetadata, error) {
	st, err := os.Lstat(path)
	if err != nil {
		return nil, SavedStateMetadata{}, err
	}
	if !st.Mode().IsRegular() {
		return nil, SavedStateMetadata{}, fmt.Errorf("expected a regular ML state file")
	}
	if err := ioctl.LockdownStateFile(path); err != nil {
		return nil, SavedStateMetadata{}, fmt.Errorf("protect existing ML state: %w", err)
	}
	if st.Size() < storeHeaderSize || st.Size() > storeMaxFileBytes {
		return nil, SavedStateMetadata{}, fmt.Errorf("invalid ML store file size %d", st.Size())
	}
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, SavedStateMetadata{}, err
	}
	if len(data) < storeHeaderSize {
		return nil, SavedStateMetadata{}, errors.New("ML store truncated")
	}

	magic := binary.LittleEndian.Uint32(data[0:4])
	if magic != storeMagic {
		return nil, SavedStateMetadata{}, fmt.Errorf("bad ML store magic 0x%08x (want 0x%08x)", magic, storeMagic)
	}
	ver := binary.LittleEndian.Uint32(data[4:8])
	if ver != storeFormatVersion {
		return nil, SavedStateMetadata{}, fmt.Errorf("unsupported ML store format version %d", ver)
	}
	wantCRC := binary.LittleEndian.Uint32(data[8:12])
	// Verify Castagnoli CRC32C with header bytes [8..12) zeroed
	crcCopy := make([]byte, len(data))
	copy(crcCopy, data)
	crcCopy[8], crcCopy[9], crcCopy[10], crcCopy[11] = 0, 0, 0, 0
	gotCRC := crc32.Checksum(crcCopy, storeCRC32CTable)
	if gotCRC != wantCRC {
		return nil, SavedStateMetadata{}, fmt.Errorf("ML store CRC32C mismatch: got 0x%08x, want 0x%08x", gotCRC, wantCRC)
	}

	flags := binary.LittleEndian.Uint32(data[12:16])
	savedSec := int64(binary.LittleEndian.Uint64(data[16:24]))
	gbdtLen := binary.LittleEndian.Uint32(data[24:28])
	markovLen := binary.LittleEndian.Uint32(data[28:32])

	if uint64(storeHeaderSize)+uint64(gbdtLen)+uint64(markovLen) != uint64(len(data)) {
		return nil, SavedStateMetadata{}, errors.New("ML store section length mismatch")
	}

	meta := SavedStateMetadata{
		SavedAt:       time.Unix(savedSec, 0),
		HasGBDT:       (flags & storeFlagHasGBDT) != 0,
		HasMarkov:     (flags & storeFlagHasMarkov) != 0,
		GBDTByteLen:   gbdtLen,
		MarkovByteLen: markovLen,
	}

	off := storeHeaderSize
	var loadedModel *ioctl.MLModelBlob
	if meta.HasGBDT {
		if gbdtLen != ioctl.MLModelBlobByteSize {
			return nil, meta, fmt.Errorf("invalid persisted GBDT length %d", gbdtLen)
		}
		blob, err := ioctl.UnmarshalMLModelBlob(data[off : off+int(gbdtLen)])
		if err != nil {
			return nil, meta, fmt.Errorf("corrupt persisted GBDT blob: %w", err)
		}
		loadedModel = &blob
	}
	off += int(gbdtLen)

	if meta.HasMarkov && markov != nil && markovLen > 0 {
		if err := markov.UnmarshalBinary(data[off : off+int(markovLen)]); err != nil {
			return nil, meta, fmt.Errorf("corrupt persisted Markov graph: %w", err)
		}
	}

	return loadedModel, meta, nil
}
