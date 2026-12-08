//go:build !windows

package peinject

import "errors"

var errWinOnly = errors.New("offline/live Windows injection must be run on Windows or WinPE")

func AutoDetectWindowsTargets() []string            { return nil }
func InjectOffline(InjectOptions) (InjectReport, error)   { return InjectReport{}, errWinOnly }
func UninjectOffline(InjectOptions) (InjectReport, error) { return InjectReport{}, errWinOnly }
func InstallLive(InjectOptions) (InjectReport, error)     { return InjectReport{}, errWinOnly }
func UninstallLive(bool) (InjectReport, error)            { return InjectReport{}, errWinOnly }
