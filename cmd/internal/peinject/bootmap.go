package peinject

import (
	"errors"
	"fmt"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

const (
	bootCowArmed     = "BootCowArmed"
	bootHotPackArmed = "BootHotPackArmed"
)

// Both maps share one boot-volume identity. Read flags and QWORDs strictly
// so a malformed value or access error cannot be mistaken for an unused map.
type bootParameters interface {
	number(name string, width int) (uint64, error)
	putFlag(name string, value uint32) error
	putQword(name string, value uint64) error
	putBinary(name string, value []byte) error
	flush() error
}

type bootMap struct {
	armed               string
	volumeBytes, serial uint64
	write               func(bootParameters) error // nil disarms only the named map
}

func publishBootMap(m bootMap) error {
	return withBootParameters(m.publish)
}

// Before removing an uninitialized or failed staging file, confirm that
// the registry cannot recover an earlier armed flag after a power cut.
func RequireUnarmedCow() error { return withBootParameters(requireUnarmedCow) }

func requireUnarmedCow(p bootParameters) error {
	armed, err := p.number(bootCowArmed, 4)
	if err != nil {
		return err
	}
	if armed != 0 {
		return fmt.Errorf("CoW recovery is armed. Preserve the current journal and its recorded location")
	}
	return p.flush()
}

func setBootFlag(p bootParameters, name string, value uint32) error {
	if err := p.putFlag(name, value); err != nil {
		return err
	}
	return p.flush()
}

func bootIdentity(p bootParameters) (uint64, uint64, error) {
	size, err := p.number("BootVolumeBytes", 8)
	if err != nil {
		return 0, 0, err
	}
	serial, err := p.number("BootNtfsSerial", 8)
	if err != nil {
		return 0, 0, err
	}
	if size == 0 || serial == 0 {
		return 0, 0, fmt.Errorf("missing identity of the armed boot volume")
	}
	return size, serial, nil
}

func (m bootMap) publish(p bootParameters) error {
	if m.armed != bootHotPackArmed && m.armed != bootCowArmed {
		return fmt.Errorf("unknown boot mapping")
	}
	// HotPack contains disposable hints. Invalidate its own flag even when
	// the volume has changed. Never change the shared identity or CoW here.
	if m.armed == bootHotPackArmed && m.write == nil {
		return setBootFlag(p, bootHotPackArmed, 0)
	}
	if m.volumeBytes == 0 || m.serial == 0 {
		return fmt.Errorf("missing NTFS boot-volume identity")
	}
	cow, err := p.number(bootCowArmed, 4)
	if err != nil {
		return err
	}
	if m.write == nil && cow == 0 {
		return p.flush()
	}
	hp, err := p.number(bootHotPackArmed, 4)
	if err != nil && m.write != nil {
		return err
	}
	if cow != 0 || hp != 0 {
		size, serial, err := bootIdentity(p)
		if err != nil {
			return err
		}
		if size != m.volumeBytes || serial != m.serial {
			if cow != 0 {
				return cowIdentityConflict(size, serial, m.volumeBytes, m.serial)
			}
			if m.armed != bootCowArmed {
				return fmt.Errorf("disarm the old HotPack before changing the boot volume")
			}
			// Do this durably before either shared identity QWORD changes.
			if err := setBootFlag(p, bootHotPackArmed, 0); err != nil {
				return err
			}
		}
	}
	if err := setBootFlag(p, m.armed, 0); err != nil || m.write == nil {
		return err
	}
	if err := p.putQword("BootVolumeBytes", m.volumeBytes); err != nil {
		return err
	}
	if err := p.putQword("BootNtfsSerial", m.serial); err != nil {
		return err
	}
	if err := m.write(p); err != nil {
		return err
	}
	if err := p.flush(); err != nil {
		return err
	}
	if err := setBootFlag(p, m.armed, 1); err != nil {
		return errors.Join(err, setBootFlag(p, m.armed, 0))
	}
	return nil
}

func ArmBootPhase0Cow(volumeBytes, ntfsSerial, offset, length uint64) error {
	ext := []ioctl.CowExtent{{StartByteOffset: offset, LengthBytes: length}}
	if err := ioctl.ValidateBootExtents(ext, volumeBytes, 1); err != nil {
		return err
	}
	m := bootMap{bootCowArmed, volumeBytes, ntfsSerial, func(p bootParameters) error {
		if err := p.putQword("BootCowOffset", offset); err != nil {
			return err
		}
		return p.putQword("BootCowLength", length)
	}}
	return withBootParameters(func(p bootParameters) error {
		if armed, err := p.number(bootCowArmed, 4); err != nil {
			return err
		} else if armed != 0 {
			return fmt.Errorf("existing CoW map must be checked and retired before replacement")
		}
		return m.publish(p)
	})
}

func DisarmBootPhase0CowForVolume(volumeBytes, serial uint64) error {
	if volumeBytes == 0 || serial == 0 {
		return fmt.Errorf("missing CoW volume identity")
	}
	return publishBootMap(bootMap{armed: bootCowArmed, volumeBytes: volumeBytes, serial: serial})
}

func ArmBootPhase0HotPack(volumeBytes, ntfsSerial, offset, length uint64) error {
	return ArmBootPhase0HotPackExtents(volumeBytes, ntfsSerial, []ioctl.CowExtent{{StartByteOffset: offset, LengthBytes: length}})
}

func hotPackBootMap(volumeBytes, ntfsSerial uint64, extents []ioctl.CowExtent) (bootMap, error) {
	raw, err := ioctl.EncodeBootHotPackMap(volumeBytes, ntfsSerial, extents)
	if err != nil {
		return bootMap{}, err
	}
	return bootMap{bootHotPackArmed, volumeBytes, ntfsSerial, func(p bootParameters) error {
		// Clear legacy offsets so older drivers cannot treat a partial map
		// as a complete, writable, single-extent boot image.
		if err := p.putQword("BootHotPackOffset", 0); err != nil {
			return err
		}
		if err := p.putQword("BootHotPackLength", 0); err != nil {
			return err
		}
		return p.putBinary("BootHotPackMap", raw)
	}}, nil
}

func ArmBootPhase0HotPackExtents(volumeBytes, ntfsSerial uint64, extents []ioctl.CowExtent) error {
	m, err := hotPackBootMap(volumeBytes, ntfsSerial, extents)
	if err != nil {
		return err
	}
	return publishBootMap(m)
}

func DisarmBootPhase0HotPackForVolume(volumeBytes, serial uint64) error {
	if volumeBytes == 0 || serial == 0 {
		return fmt.Errorf("missing HotPack volume identity")
	}
	return publishBootMap(bootMap{armed: bootHotPackArmed, volumeBytes: volumeBytes, serial: serial})
}

// Installer-only invalidation, when no target drive is mounted in this process.
func DisarmBootPhase0HotPack() error {
	return publishBootMap(bootMap{armed: bootHotPackArmed})
}
