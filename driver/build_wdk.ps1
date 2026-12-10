<#
.SYNOPSIS
  Builds, catalogs, verifies, and test-signs anertia.sys (x64 or ARM64 WDM Boot-Start Volume Upper Filter)
  using official Microsoft.Windows.WDK.{x64,arm64} NuGet + MSVC cl.exe / link.exe (zero VS WDK VSIX needed).
#>
param(
    [ValidateSet("x64", "arm64")]
    [string]$Arch = "x64",
    [string]$OutDir = "dist\package",
    [string]$WdkPackagesDir = "packages",
    [string]$DriverVersion = "1.2.2.0",
    [string]$PfxPath = "",
    [string]$PfxPassword = ""
)

$ErrorActionPreference = "Stop"
$Arch = $Arch.ToLowerInvariant()

$RootDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$OutAbs  = Join-Path $RootDir $OutDir
$ObjDir  = Join-Path $RootDir "build\obj_$Arch"
New-Item -ItemType Directory -Force -Path $OutAbs, $ObjDir | Out-Null

# 1. Locate MSVC compiler & linker for target $Arch via vswhere (auto-installs ARM64 VC tools if absent)
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found; run on Windows with Visual Studio Build Tools installed."
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    $vsPath = & $vswhere -latest -products * -property installationPath
}
if (-not $vsPath) {
    throw "Visual Studio installation not found."
}

$hostDirOrder = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { @("Hostarm64", "Hostx64") } else { @("Hostx64") }

function Resolve-MsvcToolset {
    param([string]$VsRoot, [string]$TargetArch, [string[]]$HostDirs)
    $toolsRoot = Join-Path $VsRoot "VC\Tools\MSVC"
    if (-not (Test-Path $toolsRoot)) { return $null }
    $verDirs = Get-ChildItem $toolsRoot -Directory | Sort-Object Name -Descending
    foreach ($vd in $verDirs) {
        $libDir = Join-Path $vd.FullName "lib\$TargetArch"
        if (-not (Test-Path $libDir)) { continue }
        foreach ($hd in $HostDirs) {
            $clCand   = Join-Path $vd.FullName "bin\$hd\$TargetArch\cl.exe"
            $linkCand = Join-Path $vd.FullName "bin\$hd\$TargetArch\link.exe"
            if ((Test-Path $clCand) -and (Test-Path $linkCand)) {
                return @{
                    VerDir  = $vd.FullName
                    ClExe   = $clCand
                    LinkExe = $linkCand
                    IncDir  = (Join-Path $vd.FullName "include")
                    LibDir  = $libDir
                }
            }
        }
    }
    return $null
}

$msvc = Resolve-MsvcToolset -VsRoot $vsPath -TargetArch $Arch -HostDirs $hostDirOrder
if (-not $msvc -and $Arch -eq "arm64") {
    $vsInstaller = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vs_installer.exe"
    if (Test-Path $vsInstaller) {
        Write-Host "MSVC ARM64 toolset not yet installed in $vsPath; installing Microsoft.VisualStudio.Component.VC.Tools.ARM64 ..."
        $proc = Start-Process -FilePath $vsInstaller -ArgumentList @(
            "modify",
            "--installPath", "`"$vsPath`"",
            "--add", "Microsoft.VisualStudio.Component.VC.Tools.ARM64",
            "--quiet", "--norestart", "--nocache"
        ) -Wait -PassThru
        if ($proc.ExitCode -ne 0 -and $proc.ExitCode -ne 3010) {
            throw "vs_installer.exe failed installing ARM64 VC tools (exit $($proc.ExitCode))"
        }
        $msvc = Resolve-MsvcToolset -VsRoot $vsPath -TargetArch $Arch -HostDirs $hostDirOrder
    }
}
if (-not $msvc) {
    throw "Visual Studio C++ $Arch toolset (cl.exe / link.exe / lib\$Arch) not found under $vsPath."
}

$clExe   = $msvc.ClExe
$linkExe = $msvc.LinkExe
$vcInc   = $msvc.IncDir
$vcLib   = $msvc.LibDir

Write-Host "Target Arch        : $Arch"
Write-Host "Using MSVC         : $clExe"

# 2. Locate WDK Include / Lib / Host Tools from NuGet packages (fallback to local Windows Kits)
$pkgAbs = Join-Path $RootDir $WdkPackagesDir
$kmIncDirs = @()
$sharedIncDirs = @()
$crtIncDirs = @()
$kmLibDirs = @()
$umLibDirs = @()
$inf2catExe = $null
$infverifExe = $null
$signtoolExe = $null
$hostToolArch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "x64" }

if (Test-Path $pkgAbs) {
    $kmIncDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "km" -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName "ntddk.h") } |
        Sort-Object @{ Expression = { if ($_.FullName -match "WDK\.$Arch\.") { 0 } else { 1 } } }, FullName |
        ForEach-Object { $_.FullName })

    $sharedIncDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "shared" -ErrorAction SilentlyContinue |
        Sort-Object @{ Expression = { if ($_.FullName -match "WDK\.$Arch\.") { 0 } else { 1 } } }, @{ Expression = { $_.FullName }; Descending = $true } |
        ForEach-Object { $_.FullName })

    $crtIncDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter "crt" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\km\\crt$" } |
        Sort-Object @{ Expression = { if ($_.FullName -match "WDK\.$Arch\.") { 0 } else { 1 } } }, FullName |
        ForEach-Object { $_.FullName })

    $kmLibDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter $Arch -ErrorAction SilentlyContinue |
        Where-Object {
            $_.FullName -match "\\km\\$Arch$" -and
            (Test-Path (Join-Path $_.FullName "ntoskrnl.lib"))
        } | Sort-Object FullName -Descending | ForEach-Object { $_.FullName })

    $umLibDirs = @(Get-ChildItem -Path $pkgAbs -Recurse -Directory -Filter $Arch -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\um\\$Arch$" } |
        Sort-Object FullName -Descending | ForEach-Object { $_.FullName })

    $inf2catCand = Get-ChildItem -Path $pkgAbs -Recurse -File -Filter "Inf2Cat.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($inf2catCand) { $inf2catExe = $inf2catCand.FullName }

    # Always pick host-runnable infverif.exe & signtool.exe (never ARM64 binary on an x64 build host!)
    $allInfVerif = @(Get-ChildItem -Path $pkgAbs -Recurse -File -Filter "infverif.exe" -ErrorAction SilentlyContinue)
    $infverifCand = $allInfVerif | Where-Object { $_.FullName -match "\\$hostToolArch\\" } | Sort-Object FullName -Descending | Select-Object -First 1
    if (-not $infverifCand -and $env:PROCESSOR_ARCHITECTURE -eq "ARM64") {
        $infverifCand = $allInfVerif | Where-Object { $_.FullName -match "\\x64\\|\\x86\\" } | Sort-Object FullName -Descending | Select-Object -First 1
    }
    if ($infverifCand) { $infverifExe = $infverifCand.FullName }

    $allSignTool = @(Get-ChildItem -Path $pkgAbs -Recurse -File -Filter "signtool.exe" -ErrorAction SilentlyContinue)
    $signCand = $allSignTool | Where-Object { $_.FullName -match "\\$hostToolArch\\" } | Sort-Object FullName -Descending | Select-Object -First 1
    if (-not $signCand) {
        $signCand = $allSignTool | Where-Object { $_.FullName -match "\\x64\\|\\x86\\" } | Sort-Object FullName -Descending | Select-Object -First 1
    }
    if ($signCand) { $signtoolExe = $signCand.FullName }
}

# Search Windows Kits for fallback headers / libs / SignTool / Inf2Cat
$winKits = "${env:ProgramFiles(x86)}\Windows Kits\10"
if (Test-Path $winKits) {
    if ($kmIncDirs.Count -eq 0) {
        $kc = Get-ChildItem -Path (Join-Path $winKits "Include") -Recurse -Directory -Filter "km" -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName "ntddk.h") } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($kc) { $kmIncDirs += $kc.FullName }
    }
    if ((@($sharedIncDirs | Where-Object { Test-Path (Join-Path $_ "ntdef.h") }).Count -eq 0)) {
        $sc = Get-ChildItem -Path (Join-Path $winKits "Include") -Recurse -Directory -Filter "shared" -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName "ntdef.h") } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($sc) { $sharedIncDirs += $sc.FullName }
    }
    if ($kmLibDirs.Count -eq 0) {
        $kl = Get-ChildItem -Path (Join-Path $winKits "Lib") -Recurse -Directory -Filter $Arch -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\km\\$Arch$" -and (Test-Path (Join-Path $_.FullName "ntoskrnl.lib")) } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($kl) { $kmLibDirs += $kl.FullName }
    }
    if ($umLibDirs.Count -eq 0) {
        $ul = Get-ChildItem -Path (Join-Path $winKits "Lib") -Recurse -Directory -Filter $Arch -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\um\\$Arch$" } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($ul) { $umLibDirs += $ul.FullName }
    }
    if (-not $inf2catExe) {
        $i2c = Get-ChildItem -Path (Join-Path $winKits "bin") -Recurse -File -Filter "Inf2Cat.exe" -ErrorAction SilentlyContinue |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($i2c) { $inf2catExe = $i2c.FullName }
    }
    if (-not $infverifExe -and (Test-Path (Join-Path $winKits "Tools"))) {
        $iv = Get-ChildItem -Path (Join-Path $winKits "Tools") -Recurse -File -Filter "infverif.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\$hostToolArch\\|\\x64\\" } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($iv) { $infverifExe = $iv.FullName }
    }
    if (-not $signtoolExe) {
        $st = Get-ChildItem -Path (Join-Path $winKits "bin") -Recurse -File -Filter "signtool.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\$hostToolArch\\|\\x64\\" } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($st) { $signtoolExe = $st.FullName }
    }
}

if ($kmIncDirs.Count -eq 0 -or $sharedIncDirs.Count -eq 0 -or $kmLibDirs.Count -eq 0) {
    throw "WDK headers/libs for $Arch not found! kmInc=$($kmIncDirs -join ';') sharedInc=$($sharedIncDirs -join ';') kmLib=$($kmLibDirs -join ';')"
}

$boffLib = if ($Arch -eq "arm64") { "BufferOverflowFastFailK.lib" } else { "BufferOverflowK.lib" }
foreach ($reqLib in @("ntoskrnl.lib", "hal.lib", "wdmsec.lib", $boffLib)) {
    $foundReq = @($kmLibDirs | Where-Object { Test-Path (Join-Path $_ $reqLib) })
    if ($foundReq.Count -eq 0) {
        throw "Required WDK $Arch kernel library '$reqLib' not found in $($kmLibDirs -join '; ')"
    }
}

Write-Host "WDK KM Include     : $($kmIncDirs -join '; ')"
Write-Host "WDK Shared Include : $($sharedIncDirs -join '; ')"
Write-Host "WDK KM Lib ($Arch) : $($kmLibDirs -join '; ')"
if ($umLibDirs.Count -gt 0) {
    Write-Host "SDK UM Lib ($Arch) : $($umLibDirs -join '; ')"
}
Write-Host "Inf2Cat            : $inf2catExe"
Write-Host "InfVerif           : $infverifExe"
Write-Host "SignTool           : $signtoolExe"

# 3. Compile portable C11 core + WDM Boot-Start driver sources
#    - x64  : NT 6.1 (Win7 SP1 .. Win11 26H1) with runtime RtlGetVersion NX opt-in in DriverEntry
#    - arm64: NT 10.0 (Win10/Win11 ARM64) with full NonPagedPoolNx + BufferOverflowFastFailK
$sources = @(
    (Join-Path $RootDir "core\cache_core.c"),
    (Join-Path $RootDir "core\ml_cache.c"),
    (Join-Path $RootDir "core\cow_log.c"),
    (Join-Path $RootDir "core\hotpack.c"),
    (Join-Path $RootDir "driver\disk_probe.c"),
    (Join-Path $RootDir "driver\io_path.c"),
    (Join-Path $RootDir "driver\mem_watch.c"),
    (Join-Path $RootDir "driver\ioctl_api.c"),
    (Join-Path $RootDir "driver\driver.c")
)

$archDefines = if ($Arch -eq "arm64") {
    @("/D_ARM64_", "/DARM64", "/DWINNT=1", "/D_WIN32_WINNT=0x0A00", "/DNTDDI_VERSION=0x0A000006", "/DPOOL_NX_OPTIN=1")
} else {
    @("/D_AMD64_", "/DAMD64", "/DWINNT=1", "/D_WIN32_WINNT=0x0601", "/DNTDDI_VERSION=0x06010000")
}

$cflags = @(
    "/nologo", "/c", "/kernel", "/W4", "/WX", "/O2", "/Oi", "/GS", "/sdl-",
    "/Zp8", "/Gy", "/Zi", "/Zl"
) + $archDefines
foreach ($d in $kmIncDirs)     { $cflags += "/I$d" }
foreach ($d in $sharedIncDirs) { $cflags += "/I$d" }
foreach ($d in $crtIncDirs)    { $cflags += "/I$d" }
$cflags += "/I$vcInc"

$objs = @()
$dumpbinExe = Join-Path (Split-Path $clExe) "dumpbin.exe"
if (-not (Test-Path $dumpbinExe)) {
    $dumpbinExe = Join-Path (Split-Path $linkExe) "dumpbin.exe"
}
if (-not (Test-Path $dumpbinExe)) {
    throw "dumpbin.exe not found next to cl.exe/link.exe; required for ml_cache.obj zero-FP/SIMD gate."
}

function Assert-ZeroFpSimdInObj {
    param(
        [string]$DumpbinPath,
        [string]$ObjPath,
        [string]$TargetArch
    )
    Write-Host "Auditing [$TargetArch] $ObjPath for 0 FP/SSE/AVX/NEON instructions via dumpbin /disasm ..."
    $lines = & $DumpbinPath /nologo /disasm $ObjPath
    if ($LASTEXITCODE -ne 0) {
        throw "dumpbin.exe /disasm failed on $ObjPath (exit $LASTEXITCODE)"
    }
    $insnCount = 0
    $skippedPoolWords = 0
    $violations = New-Object System.Collections.Generic.List[string]
    $isArm64 = ($TargetArch -eq "arm64")

    # Match genuine dumpbin instruction lines only (never symbol headers, hex addresses, or continuation bytes):
    #   x64  : "  0000000000000000: 48 85 C9           test        rcx,rcx"
    #   arm64: "  0000000000000000: B4000280  cbz         x0,0000000000000050"
    $insnRegex = '^\s+([0-9A-Fa-f]{8,16}):\s+(?:(?:[0-9A-Fa-f]{2}\s+)+|[0-9A-Fa-f]{8}\s+)([A-Za-z][A-Za-z0-9_.]*)(?:\s+(.*))?$'
    $x64BadOp = '^(?:fadd|fsub|fmul|fdiv|fild|fist|fld|fst|fstp|fxch|fucom|movss|movsd|movaps|movups|movapd|movupd|movdqa|movdqu|addss|addsd|subss|subsd|mulss|mulsd|divss|divsd|cvts|cvtt|ucomis|comis|pxor|por|pand|padd|psub|pmul|pshuf|punpck|pcmpeq|xorps|xorpd|vmov|vadd|vsub|vmul|vdiv|vpxor|vzeroupper)'
    $armBadOp = '^(?:fadd|fsub|fmul|fdiv|fmov|fcmp|fcvt|fmadd|fmsub|fnmadd|fnmsub|fsqrt|fabs|fneg|fmin|fmax|fcsel|scvtf|ucvtf|movi|dup|tbl|zip1|zip2|uzp1|uzp2|ld[1-4]|st[1-4])'
    $armBranchOp = '^(?:b(?:\.[a-z]{2}|eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?|bl|cbz|cbnz|tbz|tbnz)$'
    $armTermOp   = '^(?:ret|retab|retaa|b|br|brk|udf|hlt)$'

    $formatContext = {
        param([object[]]$AllLines, [int]$LineIdx)
        $lo = [Math]::Max(0, $LineIdx - 2)
        $hi = [Math]::Min($AllLines.Length - 1, $LineIdx + 2)
        $ctx = New-Object System.Collections.Generic.List[string]
        for ($k = $lo; $k -le $hi; $k++) {
            $mark = if ($k -eq $LineIdx) { ">>>" } else { "   " }
            $ctx.Add("$mark $($AllLines[$k].TrimEnd())")
        }
        return ($ctx -join "`n  ")
    }

    if ($isArm64) {
        # Partition dumpbin output into per-function COMDAT blocks so MSVC ARM64 .text$mn inline
        # literal pools (after ret/b or referenced by scalar ldr [xw]N,<addr>) are excluded via
        # exact CFG reachability while every genuine reachable FP/NEON instruction is strictly caught.
        $blocks = New-Object System.Collections.Generic.List[object]
        $curBlock = New-Object System.Collections.Generic.List[object]
        $prevAddr = [uint64]0
        $hasPrev = $false

        for ($li = 0; $li -lt $lines.Length; $li++) {
            $rawLine = $lines[$li]
            # Split on real function symbols (^[A-Za-z_]) or section headers, NEVER on MSVC local labels ($LN..., $CP...)
            if ($rawLine -match '^[A-Za-z_][^\s]*:$' -or $rawLine -match '^(?:SECTION HEADER|Summary|File Type:)') {
                if ($curBlock.Count -gt 0) {
                    $blocks.Add($curBlock)
                    $curBlock = New-Object System.Collections.Generic.List[object]
                    $hasPrev = $false
                }
                continue
            }
            if ($rawLine -notmatch $insnRegex) { continue }
            $addr = [System.Convert]::ToUInt64($Matches[1], 16)
            if ($hasPrev -and $addr -le $prevAddr) {
                $blocks.Add($curBlock)
                $curBlock = New-Object System.Collections.Generic.List[object]
            }
            $mnemonic = $Matches[2].ToLowerInvariant()
            $operands = if ($Matches[3]) { ($Matches[3] -replace ';.*$', '').Trim().ToLowerInvariant() } else { "" }
            $curBlock.Add([PSCustomObject]@{
                Addr     = $addr
                Mnemonic = $mnemonic
                Operands = $operands
                Raw      = $rawLine
                LineIdx  = $li
            })
            $prevAddr = $addr
            $hasPrev = $true
        }
        if ($curBlock.Count -gt 0) {
            $blocks.Add($curBlock)
        }

        foreach ($blk in $blocks) {
            $n = $blk.Count
            if ($n -eq 0) { continue }
            $addrToIdx = New-Object 'System.Collections.Generic.Dictionary[uint64,int]'
            $lastRetIdx = -1
            for ($i = 0; $i -lt $n; $i++) {
                $a = [uint64]$blk[$i].Addr
                if (-not $addrToIdx.ContainsKey($a)) {
                    $addrToIdx[$a] = $i
                }
                if ($blk[$i].Mnemonic -match '^(?:ret|retab|retaa)$') {
                    $lastRetIdx = $i
                }
            }

            $visited      = New-Object 'bool[]' $n
            $literalAddrs = New-Object 'System.Collections.Generic.HashSet[uint64]'
            $adrAddrs     = New-Object 'System.Collections.Generic.HashSet[uint64]'
            $queue        = New-Object 'System.Collections.Generic.Queue[int]'
            $visited[0] = $true
            $queue.Enqueue(0)

            while ($queue.Count -gt 0) {
                $idx = $queue.Dequeue()
                $ins = $blk[$idx]
                if ($literalAddrs.Contains([uint64]$ins.Addr)) { continue }

                $mn = $ins.Mnemonic
                $op = $ins.Operands

                # Track scalar integer PC-relative literal-pool loads (ldr xN/wN,<addr>, ldrsw xN,<addr>)
                # Never treat FP/NEON loads (ldr [qdsh]N,<addr>) as safe literal-pool references!
                if ($mn -eq "ldr" -or $mn -eq "ldrsw") {
                    if ($op -match '^([xw])\d+\s*,\s*(?:0x([0-9a-f]{1,16})|([0-9a-f]{8,16}))(?:\s|$)') {
                        $regKind = $Matches[1]
                        $hexTok  = if ($Matches[2]) { $Matches[2] } else { $Matches[3] }
                        $litAddr = [System.Convert]::ToUInt64($hexTok, 16)
                        [void]$literalAddrs.Add($litAddr)
                        if ($mn -eq "ldr" -and $regKind -eq "x" -and $litAddr -le ([uint64]::MaxValue - 4)) {
                            [void]$literalAddrs.Add([uint64]($litAddr + 4))
                        }
                    }
                } elseif ($mn -eq "adr" -or $mn -eq "adrp") {
                    if ($op -match '^[xw]\d+\s*,\s*(?:0x([0-9a-f]{1,16})|([0-9a-f]{8,16}))(?:\s|$)') {
                        $hexTok    = if ($Matches[1]) { $Matches[1] } else { $Matches[2] }
                        $adrTarget = [System.Convert]::ToUInt64($hexTok, 16)
                        [void]$adrAddrs.Add($adrTarget)
                    }
                }

                # Enqueue explicit intra-function branch targets
                if ($mn -match $armBranchOp -and $op -match '(?:^|,\s*)(?:0x([0-9a-f]{1,16})|([0-9a-f]{8,16}))(?:\s|$)') {
                    $hexTok = if ($Matches[1]) { $Matches[1] } else { $Matches[2] }
                    $tAddr = [System.Convert]::ToUInt64($hexTok, 16)
                    if ($addrToIdx.ContainsKey($tAddr)) {
                        $ti = $addrToIdx[$tAddr]
                        if (-not $visited[$ti]) {
                            $visited[$ti] = $true
                            $queue.Enqueue($ti)
                        }
                    }
                }

                # Enqueue fall-through instruction unless unconditional terminator
                $fallsThrough = ($mn -notmatch $armTermOp)
                if ($mn -eq "br" -and $adrAddrs.Count -gt 0 -and $lastRetIdx -gt $idx) {
                    # Switch dispatch in middle of function: continue auditing reachable case code after br
                    # unless the word immediately following br is an adr-referenced inline table entry.
                    if ($idx + 1 -lt $n -and -not $adrAddrs.Contains([uint64]$blk[$idx + 1].Addr)) {
                        $fallsThrough = $true
                    }
                }
                if ($fallsThrough -and ($idx + 1 -lt $n) -and -not $visited[$idx + 1]) {
                    $visited[$idx + 1] = $true
                    $queue.Enqueue($idx + 1)
                }
            }

            for ($i = 0; $i -lt $n; $i++) {
                $ins = $blk[$i]
                if (-not $visited[$i] -or $literalAddrs.Contains([uint64]$ins.Addr)) {
                    $skippedPoolWords++
                    continue
                }
                $insnCount++
                $mn = $ins.Mnemonic
                $op = $ins.Operands
                $bad = $false
                if ($mn -eq "ext" -or $mn -match $armBadOp) {
                    $bad = $true
                } elseif ($op) {
                    foreach ($tok in ($op -split '[\s,\[\]\(\)\{\}]+')) {
                        if (-not $tok -or $tok.StartsWith('#') -or $tok.StartsWith('0x')) { continue }
                        if ($tok -match '^(?:[qdsh]\d+|v\d+\.[0-9a-z]+)$') {
                            $bad = $true
                            break
                        }
                    }
                }
                if ($bad) {
                    $violations.Add((& $formatContext $lines $ins.LineIdx))
                }
            }
        }
    } else {
        for ($li = 0; $li -lt $lines.Length; $li++) {
            $rawLine = $lines[$li]
            if ($rawLine -notmatch $insnRegex) { continue }
            $mnemonic = $Matches[2].ToLowerInvariant()
            $operands = if ($Matches[3]) { ($Matches[3] -replace ';.*$', '').Trim().ToLowerInvariant() } else { "" }
            $insnCount++

            $bad = $false
            if ($mnemonic -match $x64BadOp) {
                $bad = $true
            } elseif ($operands) {
                if ($operands -match '(?:^|[\s,\[\]])st\([0-7]\)') {
                    $bad = $true
                } else {
                    foreach ($tok in ($operands -split '[\s,\[\]\(\)\{\}\+\-\*]+')) {
                        if (-not $tok -or $tok.StartsWith('0x')) { continue }
                        if ($tok -match '^(?:[xyz]mm\d+|mm[0-7])$') {
                            $bad = $true
                            break
                        }
                    }
                }
            }
            if ($bad) {
                $violations.Add((& $formatContext $lines $li))
            }
        }
    }

    if ($insnCount -lt 100) {
        throw "dumpbin /disasm audit parsed only $insnCount instructions from $ObjPath (expected > 100)"
    }
    if ($violations.Count -gt 0) {
        $sample = ($violations | Select-Object -First 10) -join "`n  ---`n  "
        throw "[$TargetArch] FORBIDDEN FP/SSE/AVX/NEON instruction(s) detected in $ObjPath ($($violations.Count) total):`n  $sample"
    }
    Write-Host "  [PASS] [$TargetArch] $ObjPath audited: $insnCount instructions ($skippedPoolWords literal-pool words skipped), 0 FP/SSE/AVX/NEON"
}

foreach ($src in $sources) {
    $name = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj  = Join-Path $ObjDir "$name.obj"
    Write-Host "Compiling [$Arch] $name.c ..."
    & $clExe @cflags "/Fo$obj" "/Fd$(Join-Path $ObjDir 'anertia.pdb')" $src
    if ($LASTEXITCODE -ne 0) { throw "cl.exe ($Arch) failed on $src (exit $LASTEXITCODE)" }
    if ($name -eq "ml_cache") {
        Assert-ZeroFpSimdInObj -DumpbinPath $dumpbinExe -ObjPath $obj -TargetArch $Arch
    }
    $objs += $obj
}

# 4. Link genuine native Windows Kernel Driver (.sys) with /INTEGRITYCHECK (mandatory for Boot-Start x64 & ARM64!)
$sysOut = Join-Path $OutAbs "anertia.sys"
$pdbOut = Join-Path $OutAbs "anertia.pdb"
$machineFlag = if ($Arch -eq "arm64") { "/MACHINE:ARM64" } else { "/MACHINE:X64" }
$subsysFlag  = if ($Arch -eq "arm64") { "/SUBSYSTEM:NATIVE,10.00" } else { "/SUBSYSTEM:NATIVE,6.01" }

$lflags = @(
    "/nologo",
    "/DRIVER",
    $subsysFlag,
    $machineFlag,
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
$lflags += "/LIBPATH:$vcLib"
foreach ($d in $umLibDirs) { $lflags += "/LIBPATH:$d" }

$lflags += @(
    "ntoskrnl.lib",
    "hal.lib",
    "wdmsec.lib",
    $boffLib
)

# Official WDK WindowsDriver.arm64.props links arm64rt.lib for ARM64 kernel-mode drivers (__security_push_cookie / intrinsics)
if ($Arch -eq "arm64") {
    $arm64RtFound = @(@($kmLibDirs) + @($vcLib) + @($umLibDirs) | Where-Object { Test-Path (Join-Path $_ "arm64rt.lib") })
    if ($arm64RtFound.Count -gt 0) {
        $lflags += "arm64rt.lib"
    }
}

Write-Host "Linking [$Arch] $sysOut ..."
& $linkExe @lflags @objs
if ($LASTEXITCODE -ne 0) { throw "link.exe ($Arch) failed (exit $LASTEXITCODE)" }

# 4.5 Verify PE Subsystem Version + Win7 SP1 x64 Binary Compatibility Gate (0 ExAllocatePool2, 0 int 29h / __fastfail)
{
    $sysBytes = [System.IO.File]::ReadAllBytes($sysOut)
    $peOff = [BitConverter]::ToInt32($sysBytes, 0x3C)
    $optOff = $peOff + 24
    $subsysMaj = [BitConverter]::ToUInt16($sysBytes, $optOff + 48)
    $subsysMin = [BitConverter]::ToUInt16($sysBytes, $optOff + 50)
    $subsys    = [BitConverter]::ToUInt16($sysBytes, $optOff + 68)
    $dllChar   = [BitConverter]::ToUInt16($sysBytes, $optOff + 70)
    $expMaj = if ($Arch -eq "arm64") { 10 } else { 6 }
    $expMin = if ($Arch -eq "arm64") { 0 } else { 1 }
    if ($subsys -ne 1 -or (($dllChar -band 0x0080) -eq 0) -or $subsysMaj -ne $expMaj -or $subsysMin -ne $expMin) {
        throw "[$Arch] PE header check failed on $sysOut`: Subsystem=$subsys Ver=$subsysMaj.$subsysMin (expected 1 / $expMaj.$expMin) DllChar=0x$($dllChar.ToString('X4'))"
    }
    Write-Host ("  [PASS] [$Arch] PE header verified: Subsystem=NATIVE ({0}.{1:D2}), FORCE_INTEGRITY=True" -f $subsysMaj, $subsysMin)

    if ($Arch -eq "x64") {
        $impLines = & $dumpbinExe /nologo /imports $sysOut
        if ($LASTEXITCODE -ne 0) { throw "dumpbin /imports failed on $sysOut (exit $LASTEXITCODE)" }
        $badImp = @($impLines | Where-Object { $_ -match '\bExAllocatePool2\b|\bExDefaultNonPagedPoolType\b' })
        if ($badImp.Count -gt 0) {
            throw "[x64] Win7-incompatible kernel import(s) detected in $sysOut`:`n$($badImp -join "`n")"
        }
        $disLines = & $dumpbinExe /nologo /disasm $sysOut
        if ($LASTEXITCODE -ne 0) { throw "dumpbin /disasm failed on $sysOut (exit $LASTEXITCODE)" }
        $fastFailHits = @($disLines | Where-Object { $_ -match '^\s+[0-9A-Fa-f]{8,16}:\s+(?:[0-9A-Fa-f]{2}\s+)+int\s+29h\b' })
        if ($fastFailHits.Count -gt 0) {
            throw "[x64] Win7-incompatible int 29h (__fastfail) detected in $sysOut ($($fastFailHits.Count) hit(s)):`n$(($fastFailHits | Select-Object -First 5) -join "`n")"
        }
        Write-Host "  [PASS] [x64] Win7 SP1 binary audit passed: 0 ExAllocatePool2 imports, 0 int 29h (__fastfail) instructions"
    }
}

# 5. Stage INF with current UTC date/version stamp
$infSrc = Join-Path $RootDir "driver\anertia.inf"
$infOut = Join-Path $OutAbs "anertia.inf"
$dateStamp = (Get-Date).ToUniversalTime().ToString("MM/dd/yyyy", [System.Globalization.CultureInfo]::InvariantCulture)
$infText = (Get-Content -Raw -Path $infSrc) -replace 'DriverVer\s*=\s*[^\r\n]+', "DriverVer   = $dateStamp,$DriverVersion"
Set-Content -Path $infOut -Value $infText -Encoding ASCII

# 6. Validate INF with Microsoft InfVerif (hard gate)
if ($infverifExe) {
    Write-Host "Validating INF with InfVerif ..."
    & $infverifExe /v $infOut
    if ($LASTEXITCODE -ne 0) {
        throw "InfVerif failed on $infOut (exit $LASTEXITCODE)"
    }
} else {
    throw "infverif.exe not found in WDK NuGet package or Windows Kits!"
}

# 7. Generate Catalog File (anertia.cat) via Inf2Cat for target architecture
if ($inf2catExe) {
    if ($Arch -eq "arm64") {
        $arm64OsTokens = @("10_VB_ARM64", "10_RS3_ARM64")
        $catGenerated = $false
        foreach ($osTok in $arm64OsTokens) {
            Write-Host "Generating ARM64 anertia.cat via Inf2Cat (/os:$osTok) ..."
            & $inf2catExe "/driver:$OutAbs" "/os:$osTok" "/verbose"
            if ($LASTEXITCODE -eq 0) {
                $catGenerated = $true
                break
            }
            Write-Warning "Inf2Cat /os:$osTok exited with code $LASTEXITCODE; trying next ARM64 OS token ..."
        }
        if (-not $catGenerated) {
            Write-Host "Querying Inf2Cat /? to list supported ARM64 OS tokens:"
            & $inf2catExe /?
            throw "Inf2Cat.exe failed for ARM64 across tokens: $($arm64OsTokens -join ', ')"
        }
    } else {
        $x64OsTokens = @("7_X64,6_3_X64,10_X64", "6_3_X64,10_X64", "10_X64")
        $catGenerated = $false
        foreach ($osTok in $x64OsTokens) {
            Write-Host "Generating x64 anertia.cat via Inf2Cat (/os:$osTok) ..."
            & $inf2catExe "/driver:$OutAbs" "/os:$osTok" "/verbose"
            if ($LASTEXITCODE -eq 0) {
                $catGenerated = $true
                break
            }
            Write-Warning "Inf2Cat /os:$osTok exited with code $LASTEXITCODE; trying next x64 OS token ..."
        }
        if (-not $catGenerated) {
            throw "Inf2Cat.exe failed for x64 across tokens: $($x64OsTokens -join ', ')"
        }
    }
} else {
    throw "Inf2Cat.exe not found in WDK NuGet package!"
}

# 8. Sign anertia.sys and anertia.cat (uses provided EV/OV PFX if configured, otherwise generates self-signed Test Cert)
$certOut = Join-Path $OutAbs "AnertiaTest.cer"
if ($PfxPath -and (Test-Path $PfxPath)) {
    Write-Host "Signing [$Arch] with provided certificate: $PfxPath"
    $signArgs = @("sign", "/v", "/fd", "SHA256", "/f", $PfxPath)
    if ($PfxPassword) { $signArgs += @("/p", $PfxPassword) }
    & $signtoolExe @signArgs $sysOut
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on $sysOut" }
    & $signtoolExe @signArgs (Join-Path $OutAbs "anertia.cat")
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on anertia.cat" }
} else {
    Write-Host "Generating self-signed Test-Signing certificate ($certOut) ..."
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject "CN=Anertia Test Root CA" `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -CertStoreLocation "Cert:\CurrentUser\My" `
        -NotAfter (Get-Date).AddYears(5)

    Export-Certificate -Cert $cert -FilePath $certOut -Type CERT | Out-Null
    $thumb = $cert.Thumbprint
    Write-Host "Test Cert Thumbprint ($Arch): $thumb"

    & $signtoolExe sign /v /s My /sha1 $thumb /fd SHA256 $sysOut
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on $sysOut" }
    & $signtoolExe sign /v /s My /sha1 $thumb /fd SHA256 (Join-Path $OutAbs "anertia.cat")
    if ($LASTEXITCODE -ne 0) { throw "SignTool failed on anertia.cat" }
}

Write-Host "=== WDK BUILD & SIGN COMPLETE [$Arch] ==="
Get-ChildItem $OutAbs | Format-Table Name, Length
