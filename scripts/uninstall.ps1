<#
.SYNOPSIS
  Anertia v1.1.0 — Live Windows 10/11 Uninstaller (Administrator Required)
#>
param(
    [switch]$DisableTestSigning
)
$ErrorActionPreference = "Stop"
$ctl = Join-Path $PSScriptRoot "anertia-ctl.exe"
$argsList = @("uninstall-live")
if ($DisableTestSigning) { $argsList += "--disable-testsigning" }
& $ctl @argsList
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
