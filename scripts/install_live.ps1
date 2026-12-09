<#
.SYNOPSIS
  Anertia v1.1.0 — Live Windows 10/11 PowerShell Installer (Administrator Required)
#>
param(
    [ValidateSet("auto", "aggressive", "safe-desktop")]
    [string]$PowerMode = "auto",
    [switch]$ForceAllDisks,
    [switch]$CacheNonSystemDisks
)
$ErrorActionPreference = "Stop"
$ctl = Join-Path $PSScriptRoot "anertia-ctl.exe"
$argsList = @("install-live", "--pkg-dir", $PSScriptRoot, "--power-mode", $PowerMode)
if ($ForceAllDisks)       { $argsList += "--force-all-disks" }
if ($CacheNonSystemDisks) { $argsList += "--cache-non-system-disks" }
& $ctl @argsList
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
