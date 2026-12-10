<#
.SYNOPSIS
  Anertia v1.2.2 — Live Windows 7 SP1 / 8.1 / 10 / 11 PowerShell Installer (Administrator Required)
#>
param(
    [ValidateSet("auto", "aggressive", "safe-desktop")]
    [string]$PowerMode = "auto",
    [switch]$ForceAllDisks,
    [switch]$CacheNonSystemDisks
)
$ErrorActionPreference = "Stop"
$scriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
$ctl = Join-Path $scriptDir "anertia-ctl.exe"
$argsList = @("install-live", "--pkg-dir", $scriptDir, "--power-mode", $PowerMode)
if ($ForceAllDisks)       { $argsList += "--force-all-disks" }
if ($CacheNonSystemDisks) { $argsList += "--cache-non-system-disks" }
& $ctl @argsList
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
