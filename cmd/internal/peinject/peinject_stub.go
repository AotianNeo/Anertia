//go:build !windows

package peinject

import (
	"errors"
)

var errWinOnly = errors.New("offline/live Windows injection must be run on Windows or WinPE")

func AutoDetectWindowsTargets() []string                           { return nil }
func InjectOffline(InjectOptions) (InjectReport, error)            { return InjectReport{}, errWinOnly }
func UninjectOffline(InjectOptions) (InjectReport, error)          { return InjectReport{}, errWinOnly }
func InstallLive(InjectOptions) (InjectReport, error)              { return InjectReport{}, errWinOnly }
func UninstallLive(bool) (InjectReport, error)                     { return InjectReport{}, errWinOnly }
func UninstallLiveWithOptions(InjectOptions) (InjectReport, error) { return InjectReport{}, errWinOnly }
func SetPowerPolicyMode(uint32) error                              { return errWinOnly }
func GetPowerPolicyMode() (uint32, error)                          { return PowerPolicyAuto, errWinOnly }
func SetSimulatePowerTier(uint32) error                            { return errWinOnly }
func withBootParameters(func(bootParameters) error) error          { return errWinOnly }
