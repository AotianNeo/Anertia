//go:build !windows

package peinject

import "github.com/AotianNeo/Anertia/internal/ioctl"

func PersistPolicy(ioctl.PolicyRequest) error { return errWinOnly }
