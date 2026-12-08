<#
.SYNOPSIS
  Builds, catalogs, verifies, and test-signs anertia.sys (x64 WDM Boot-Start Volume Upper Filter)
  using official Microsoft.Windows.WDK.x64 NuGet + MSVC cl.exe / link.exe (zero VS WDK VSIX needed).
#>
param(
    [string]$OutDir = "dist\package",
    [string]$WdkPackagesDir = "packages",
    [string]$DriverVersion = "1.0.0.0",
    [string]$PfxPath = "",
    [string]$PfxPassword = ""
)

$ErrorActionPreference = "Stop"

$RootDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$OutAbs  = Join-Path $RootDir $OutDir
$ObjDir  = Join-Path $RootDir "build\obj_x64"
New-Item -ItemType Directory -Force -Path $OutAbs, $ObjDir | Out-Null

# 1. Locate MSVC x64 compiler & linker via vswhere
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found; run on Windows with Visual Studio Build Tools installed."
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "Visual Studio C++ x64 toolset not found."
}
$vcToolsRoot = Join-Path $vsPath "VC\Tools\MSVC"
$vcVerDir = Get-ChildItem $vcToolsRoot -Directory | Sort-Object Name -Descending | Select-Object -First 1
$clExe   = Join-Path $vcVerDir.FullName "bin\Hostx64\x64\cl.exe"
$linkExe = Join-Path $vcVerDir.FullName "bin\Hostx64\x64\link.exe"
$vcInc   = Join-Path $vcVerDir.FullName "include"
$vcLib   = Join-Path $vcVerDir.FullName "lib\x64"

Write-Host "Using MSVC: $clExe"

# 2. Locate WDK Include / Lib / Tools from NuGet packages (fallback to local Windows Kits)
$pkgAbs = Join-Path $RootDir $WdkPackagesDir
$kmIncDirs = @()
$sharedIncDirs = @()
$crtIncDirs = @()
$kmLibDirs = @()
$inf2catExe = $null
$infverifExe = $null
$signtoolExe = $null

if (Test-Path $pkgAbs) {
    $kmIncDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "km" -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName "ntddk.h") } | ForEach-Object { $_.FullName })
    $sharedIncDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "shared" -ErrorAction SilentlyContinue |
        ForEach-Object { $_.FullName })
    $crtIncDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "crt" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\km\\crt$" } | ForEach-Object { $_.FullName })
    $kmLibDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "x64" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\km\\x64$" } | ForEach-Object { $_.FullName })

    $inf2catCand = Get-ChildItem -Path $pkgAbs -Recurse -File -Filter "Inf2Cat.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($inf2catCand) { $inf2catExe = $inf2catCand.FullName }

    $infverifCand = Get-ChildItem -Path $pkgAbs -Recurse -File -Filter "infverif.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($infverifCand) { $infverifExe = $infverifCand.FullName }

    $signCand = Get-ChildItem -Path $pkgAbs -Recurse -File -Filter "signtool.exe" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\x64\\" } | Select-Object -First 1
    if ($signCand) { $signtoolExe = $signCand.FullName }
}

# Search Windows Kits for any fallback shared headers or SignTool
$winKits = "${env:ProgramFiles(x86)}\Windows Kits\10"
if ((@($sharedIncDirs | Where-Object { Test-Path (Join-Path $_ "ntdef.h") }).Count -eq 0) -and (Test-Path $winKits)) {
    $sc = Get-ChildItem -Path (Join-Path $winKits "Include") -Recurse -Directory -Filter "shared" -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName "ntdef.h") } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($sc) { $sharedIncDirs += $sc.FullName }
}
if (-not $signtoolExe -and (Test-Path $winKits)) {
    $st = Get-ChildItem -Path (Join-Path $winKits "bin") -Recurse -File -Filter "signtool.exe" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\x64\\" } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($st) { $signtoolExe = $st.FullName }
}

if ($kmIncDirs.Count -eq 0 -or $sharedIncDirs.Count -eq 0 -or $kmLibDirs.Count -eq 0) {
    throw "WDK headers/libs not found! kmInc=$($kmIncDirs -join ';') sharedInc=$($sharedIncDirs -join ';') kmLib=$($kmLibDirs -join ';')"
}

Write-Host "WDK KM Include     : $($kmIncDirs -join '; ')"
Write-Host "WDK Shared Include : $($sharedIncDirs -join '; ')"
Write-Host "WDK KM Lib x64     : $($kmLibDirs -join '; ')"
Write-Host "Inf2Cat            : $inf2catExe"
Write-Host "InfVerif           : $infverifExe"
Write-Host "SignTool           : $signtoolExe"

# 3. Compile portable C11 core + WDM Boot-Start driver sources (targeting Win10 1809+ & Win11 21H2-25H2!)
$sources = @(
    (Join-Path $RootDir "core\cache_core.c"),
    (Join-Path $RootDir "core\cow_log.c"),
    (Join-Path $RootDir "core\hotpack.c"),
    (Join-Path $RootDir "driver\disk_probe.c"),
    (Join-Path $RootDir "driver\io_path.c"),
    (Join-Path $RootDir "driver\mem_watch.c"),
    (Join-Path $RootDir "driver\ioctl_api.c"),
    (Join-Path $RootDir "driver\driver.c")
)

$cflags = @(
    "/nologo", "/c", "/kernel", "/W4", "/WX", "/O2", "/Oi", "/GS", "/sdl-",
    "/Zp8", "/Gy", "/Zi", "/Zl",
    "/D_AMD64_", "/DAMD64", "/DWINNT=1",
    "/D_WIN32_WINNT=0x0A00", "/DNTDDI_VERSION=0x0A000006", # Win10 1809 (RS5) minimum ABI -> runs on ALL Win10 1809+ & Win11!
    "/DPOOL_NX_OPTIN=1"
)
foreach ($d in $kmIncDirs)     { $cflags += "/I$d" }
foreach ($d in $sharedIncDirs) { $cflags += "/I$d" }
foreach ($d in $crtIncDirs)    { $cflags += "/I$d" }
$cflags += "/I$vcInc"

$objs = @()
foreach ($src in $sources) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj  = Join-Path $ObjDir "$name.obj"
    Write-Host "Compiling $name.c ..."
    & $clExe @cflags "/Fo$obj" "/Fd$(Join-Path $ObjDir 'anertia.pdb')" $src
    if ($LASTEXITCODE -ne 0) { throw "cl.exe failed on $src (exit $LASTEXITCODE)" }
    $objs += $obj
}

# 4. Link genuine native x64 Windows Kernel Driver (.sys) with /INTEGRITYCHECK (mandatory for Boot-Start x64!)
$sysOut = Join-Path $OutAbs "anertia.sys"
$pdbOut = Join-Path $OutAbs "anertia.pdb"
$lflags = @(
    "/nologo",
    "/DRIVER",
    "/SUBSYSTEM:NATIVE,10.00",
    "/MACHINE:X64",
    "/ENTRY:GsDriverEntry",
    "/INTEGRITYCHECK",
    "/NODEFAULTLIB",
    "/OPT:REF", "/OPT:ICF",
    "/RELEASE",
    "/MERGE:_TEXT=.text;_PAGE=PAGE",
    "/DEBUG:FULL",
    "/PDB:$pdbOut",
    "/OUT:$sysOut"
)
foreach ($d in $kmLibDirs) { $lflags += "/LIBPATH:$d" }
$lflags += @(
    "/LIBPATH:$vcLib",
    "ntoskrnl.lib",
    "hal.lib",
    "wdmsec.lib",
    "BufferOverflowFastFailK.lib"
)

Write-Host "Linking $sysOut ..."
& $linkExe @lflags @objs
if ($LASTEXITCODE -ne 0) { throw "link.exe failed (exit $LASTEXITCODE)" }

# 5. Stage INF with current date/version stamp
$infSrc = Join-Path $RootDir "driver\anertia.inf"
$infOut = Join-Path $OutAbs "anertia.inf"
$dateStamp = (Get-Date).ToUniversalTime().ToString("MM/dd/yyyy")
$infText = (Get-Content -Raw -Path $infSrc) -replace 'DriverVer\s*=\s*[^\r\n]+', "DriverVer   = $dateStamp,$DriverVersion"
Set-Content -Path $infOut -Value $infText -Encoding ASCII

# 6. Validate INF with Microsoft InfVerif (when present)
if ($infverifExe) {
    Write-Host "Validating INF with InfVerif ..."
    & $infverifExe /v $infOut
    if ($LASTEXITCODE -ne 0) {
        Write-Warning "InfVerif returned exit code $LASTEXITCODE (inspecting output above)"
    }
}

# 7. Generate Catalog File (anertia.cat) covering Win10 x64 & Win11 x64 via Inf2Cat
if ($inf2catExe) {
    Write-Host "Generating anertia.cat via Inf2Cat ..."
    & $inf2catExe "/driver:$OutAbs" "/os:10_X64" "/verbose"
    if ($LASTEXITCODE -ne 0) { throw "Inf2Cat.exe failed (exit $LASTEXITCODE)" }
} else {
    throw "Inf2Cat.exe not found in WDK NuGet package!"
}

# 8. Sign anertia.sys and anertia.cat (uses provided EV/OV PFX if configured, otherwise generates self-signed Test Cert)
$certOut = Join-Path $OutAbs "AnertiaTest.cer"
if ($PfxPath -and (Test-Path $PfxPath)) {
    Write-Host "Signing with provided certificate: $PfxPath"
    $signArgs = @("sign", "/v", "/fd", "SHA256", "/f", $PfxPath)
    if ($PfxPassword) { $signArgs += @("/p", $PfxPassword) }
    & $signtoolExe @signArgs $sysOut
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on anertia.sys" }
    & $signtoolExe @signArgs (Join-Path $OutAbs "anertia.cat")
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on anertia.cat" }
} else {
    Write-Host "Generating self-signed Test-Signing certificate (AnertiaTest.cer) ..."
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject "CN=Anertia Open-Source HDD Accelerator Test Cert" `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -CertStoreLocation "Cert:\CurrentUser\My" `
        -NotAfter (Get-Date).AddYears(5)

    Export-Certificate -Cert $cert -FilePath $certOut -Type CERT | Out-Null
    $thumb = $cert.Thumbprint
    Write-Host "Test Cert Thumbprint: $thumb"

    & $signtoolExe sign /v /s My /sha1 $thumb /fd SHA256 $sysOut
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on anertia.sys" }
    & $signtoolExe sign /v /s My /sha1 $thumb /fd SHA256 (Join-Path $OutAbs "anertia.cat")
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on anertia.cat" }
}

Write-Host "=== WDK BUILD & SIGN COMPLETE ==="
Get-ChildItem $OutAbs | Format-Table Name, Length
