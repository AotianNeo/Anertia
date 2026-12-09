//go:build !windows

package bench

import (
	"errors"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func Run(*ioctl.Client, Config, func(string)) (Report, error) {
	return Report{}, errors.New("Anertia FILE_FLAG_NO_BUFFERING kernel benchmark is only available on Windows")
}
