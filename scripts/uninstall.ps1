<#
.SYNOPSIS
  Anertia v1.3.0 — Live Windows 7 SP1 / 8.1 / 10 / 11 Uninstaller (Administrator Required)
#>
param(
    [switch]$DisableTestSigning,
    [switch]$Force
)
$ErrorActionPreference = "Stop"
$scriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
$ctl = Join-Path $scriptDir "anertia-ctl.exe"
$argsList = @("uninstall-live")
if ($Force) { $argsList += "--force" }
if ($DisableTestSigning) { $argsList += "--disable-testsigning" }
& $ctl @argsList
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
