<#
.SYNOPSIS
  Anertia v1.1.0 — WinPE / Offline Windows Image Injector
#>
param(
    [string]$Target = "",
    [ValidateSet("auto", "aggressive", "safe-desktop")]
    [string]$PowerMode = "auto",
    [switch]$ForceAllDisks,
    [switch]$CacheNonSystemDisks
)
$ErrorActionPreference = "Stop"
$ctl = Join-Path $PSScriptRoot "anertia-ctl.exe"
$argsList = @("inject", "--pkg-dir", $PSScriptRoot, "--power-mode", $PowerMode)
if ($Target)              { $argsList += @("--target", $Target) }
if ($ForceAllDisks)       { $argsList += "--force-all-disks" }
if ($CacheNonSystemDisks) { $argsList += "--cache-non-system-disks" }
& $ctl @argsList
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
