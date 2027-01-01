<#
.SYNOPSIS
    Stages and packages all four .hack//IMOQ native Windows executables into
    reproducible, self-contained Inno Setup installers.
.DESCRIPTION
    Packages only:
      - Compiled Release binary (dothack-<game>-recomp.exe)
      - Bundled FFmpeg runtime DLLs staged by CMake
      - MSVC x64 CRT runtime DLLs (Microsoft.VC143.CRT)
      - Clean standalone Play.bat & Configure Display launchers
      - LICENSE, README.md, docs\LAUNCHING_AND_CLI.md
      - Empty game\<game>-pal\ placeholder instructions (no copyrighted ISOs or saves)
    Generates SHA256SUMS.txt and scans all installers for local/personal PII strings.
#>
[CmdletBinding()]
param(
    [string]$BuildDir = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'build\app'),
    [string]$OutDir   = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'dist\installers'),
    [string]$Version  = '',
    [string]$IsccPath = '',
    [string[]]$ExtraPiiPatterns = @(),
    [switch]$SkipPiiCheck
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$binDir   = Join-Path $BuildDir 'extern\PS2Recomp\ps2xRuntime'
$issFile  = Join-Path $PSScriptRoot 'dothack_installer.iss'

if (-not $Version) {
    $cmakeText = Get-Content -Path (Join-Path $repoRoot 'CMakeLists.txt') -Raw
    if ($cmakeText -notmatch '(?m)^\s*VERSION\s+(\d+\.\d+\.\d+)') {
        throw "No project version found in CMakeLists.txt. Pass -Version."
    }
    $Version = $Matches[1]
}
Write-Host ("Packaging version: v{0}" -f $Version) -ForegroundColor Cyan

if (-not (Test-Path $issFile)) {
    throw "Inno Setup script not found: $issFile"
}

if (-not $IsccPath) {
    $candidates = @(
        'C:\Program Files (x86)\Inno Setup 7\ISCC.exe',
        'C:\Program Files\Inno Setup 7\ISCC.exe',
        (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 7\ISCC.exe'),
        'C:\Program Files (x86)\Inno Setup 6\ISCC.exe',
        'C:\Program Files\Inno Setup 6\ISCC.exe',
        (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe')
    )
    $IsccPath = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $IsccPath -or -not (Test-Path $IsccPath)) {
    throw "Inno Setup ISCC.exe not found. Install Inno Setup 6 or pass -IsccPath."
}

# Locate MSVC x64 CRT runtime DLLs so installers work on clean Windows machines
$vcRedistRoots = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Redist\MSVC',
    'C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Redist\MSVC',
    'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Redist\MSVC'
)
$crtDir = $null
foreach ($root in $vcRedistRoots) {
    if (Test-Path $root) {
        $crtDir = Get-ChildItem -Path $root -Directory -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending |
            ForEach-Object { Join-Path $_.FullName 'x64\Microsoft.VC143.CRT' } |
            Where-Object { Test-Path $_ } |
            Select-Object -First 1
        if ($crtDir) { break }
    }
}
if (-not $crtDir) {
    throw "Could not locate Microsoft.VC143.CRT x64 redistributable DLLs."
}
$crtDlls = Get-ChildItem -Path $crtDir -Filter '*.dll' -File
Write-Host ("Using Inno Setup : {0}" -f $IsccPath) -ForegroundColor Cyan
Write-Host ("Using MSVC CRT   : {0} ({1} DLLs)" -f $crtDir, $crtDlls.Count) -ForegroundColor Cyan

$games = @(
    @{
        Key         = 'infection'
        Title       = '.hack//INFECTION'
        AppId       = '{{A7D2E410-1B61-4F31-9B10-000000000001}'
        Exe         = 'dothack-infection-recomp.exe'
        Elf         = 'HACK.01E'
        GameDirName = 'infection-pal'
        Serial      = 'SLES-52237'
        OutBaseName = 'dothack-infection-recomp-setup'
    },
    @{
        Key         = 'mutation'
        Title       = '.hack//MUTATION'
        AppId       = '{{A7D2E410-1B61-4F31-9B10-000000000002}'
        Exe         = 'dothack-mutation-recomp.exe'
        Elf         = 'HACK.02E'
        GameDirName = 'mutation-pal'
        Serial      = 'SLES-52467'
        OutBaseName = 'dothack-mutation-recomp-setup'
    },
    @{
        Key         = 'outbreak'
        Title       = '.hack//OUTBREAK'
        AppId       = '{{A7D2E410-1B61-4F31-9B10-000000000003}'
        Exe         = 'dothack-outbreak-recomp.exe'
        Elf         = 'HACK.03E'
        GameDirName = 'outbreak-pal'
        Serial      = 'SLES-52469'
        OutBaseName = 'dothack-outbreak-recomp-setup'
    },
    @{
        Key         = 'quarantine'
        Title       = '.hack//QUARANTINE'
        AppId       = '{{A7D2E410-1B61-4F31-9B10-000000000004}'
        Exe         = 'dothack-quarantine-recomp.exe'
        Elf         = 'HACK.04E'
        GameDirName = 'quarantine-pal'
        Serial      = 'SLES-52468'
        OutBaseName = 'dothack-quarantine-recomp-setup'
    }
)

$ffmpegDlls = Get-ChildItem -Path $binDir -Filter '*.dll' -File -ErrorAction SilentlyContinue
if (-not $ffmpegDlls -or $ffmpegDlls.Count -eq 0) {
    throw "No runtime DLLs found in $binDir. Build dothack_all first."
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$stageRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("dothack_stage_" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $stageRoot | Out-Null

try {
    $builtFiles = @()
    foreach ($g in $games) {
        $exeSrc = Join-Path $binDir $g.Exe
        if (-not (Test-Path $exeSrc)) {
            throw "Compiled binary missing: $exeSrc"
        }

        $stage = Join-Path $stageRoot $g.Key
        New-Item -ItemType Directory -Force -Path $stage | Out-Null
        New-Item -ItemType Directory -Force -Path (Join-Path $stage 'docs') | Out-Null
        New-Item -ItemType Directory -Force -Path (Join-Path $stage ("game\" + $g.GameDirName)) | Out-Null
        New-Item -ItemType Directory -Force -Path (Join-Path $stage 'game\mc0') | Out-Null

        Copy-Item -Path $exeSrc -Destination $stage -Force
        foreach ($dll in $ffmpegDlls) {
            Copy-Item -Path $dll.FullName -Destination $stage -Force
        }
        foreach ($dll in $crtDlls) {
            Copy-Item -Path $dll.FullName -Destination $stage -Force
        }

        Copy-Item -Path (Join-Path $repoRoot 'LICENSE') -Destination $stage -Force
        Copy-Item -Path (Join-Path $repoRoot 'README.md') -Destination $stage -Force
        if (Test-Path (Join-Path $repoRoot 'docs\LAUNCHING_AND_CLI.md')) {
            Copy-Item -Path (Join-Path $repoRoot 'docs\LAUNCHING_AND_CLI.md') -Destination (Join-Path $stage 'docs') -Force
        }
        $licensesSrc = Join-Path $repoRoot 'packaging\licenses'
        if (Test-Path $licensesSrc) {
            $licensesDst = Join-Path $stage 'licenses'
            New-Item -ItemType Directory -Force -Path $licensesDst | Out-Null
            Copy-Item -Path (Join-Path $licensesSrc '*.txt') -Destination $licensesDst -Force
            if (Test-Path (Join-Path $repoRoot 'extern\PS2Recomp\LICENSE')) {
                Copy-Item -Path (Join-Path $repoRoot 'extern\PS2Recomp\LICENSE') -Destination (Join-Path $licensesDst 'PS2Recomp.txt') -Force
            }
        }

        $placeText = @"
$($g.Title) ($($g.Serial)) - Game Assets Required
=========================================================

No copyrighted PlayStation 2 game files are distributed with this installer.

To play:
1. Extract your legally obtained $($g.Title) PAL ($($g.Serial)) disc image
   into this folder so that $($g.Elf) and the DATA\ folder sit directly here:
     game\$($g.GameDirName)\$($g.Elf)
     game\$($g.GameDirName)\DATA\...
2. (Optional) You may also place $($g.GameDirName).iso here for direct ISO streaming.
3. Launch Play.bat from the install folder, Start Menu, or Desktop shortcut.

Shared Memory Card (mc0):
  Save data is stored in game\mc0\ (or pass --mc0 <dir> to share one Memory Card
  across INFECTION -> MUTATION -> OUTBREAK -> QUARANTINE for Clear-Data conversion).
"@
        Set-Content -Path (Join-Path $stage ("game\" + $g.GameDirName + "\PLACE_GAME_FILES_HERE.txt")) -Value $placeText -Encoding ASCII

        $playBat = @"
@echo off
setlocal
cd /d "%~dp0"
set "EXE=%~dp0$($g.Exe)"
set "ELF=%~dp0game\$($g.GameDirName)\$($g.Elf)"

if not exist "%ELF%" (
    echo ============================================================================
    echo   $($g.Title) ^($($g.Serial)^) - Game Disc Files Needed
    echo ============================================================================
    echo   Could not find: "%ELF%"
    echo.
    echo   Please copy your legally obtained $($g.Title) PAL disc files into:
    echo     %~dp0game\$($g.GameDirName)\
    echo   so that $($g.Elf) sits inside that folder, then run Play.bat again.
    echo ============================================================================
    pause
    exit /b 1
)

echo Launching $($g.Title)...
echo   F1/Shift+F1 = Save/Load State   F2 = Settings Menu   F3 = Mute
echo   F4 = Fast-Forward   Ctrl+F4 = 60 FPS Interp   F11 = Fullscreen   F12 = Screenshot
"%EXE%" "%ELF%" %*
set "EXITCODE=%ERRORLEVEL%"
endlocal & exit /b %EXITCODE%
"@
        Set-Content -Path (Join-Path $stage 'Play.bat') -Value $playBat -Encoding ASCII

        $cfgPs1 = @"
`$ErrorActionPreference = 'Stop'
`$root = Split-Path -Parent `$MyInvocation.MyCommand.Path
`$exe  = Join-Path `$root '$($g.Exe)'
`$elf  = Join-Path `$root 'game\$($g.GameDirName)\$($g.Elf)'
if (-not (Test-Path `$elf)) {
    Write-Host "Missing game files: `$elf" -ForegroundColor Red
    Write-Host "Extract your $($g.Title) PAL ($($g.Serial)) disc files into: `$(Join-Path `$root 'game\$($g.GameDirName)')" -ForegroundColor Yellow
    Read-Host "Press Enter to exit"
    exit 1
}

`$monW = 0; `$monH = 0
try {
    Add-Type -AssemblyName System.Windows.Forms -ErrorAction Stop
    `$b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    if (`$b.Width -ge 640 -and `$b.Height -ge 480) { `$monW = [int]`$b.Width; `$monH = [int]`$b.Height }
} catch {}

Write-Host "`n  $($g.Title) - Display & Resolution Selector" -ForegroundColor Cyan
if (`$monW -gt 0) { Write-Host ("  Detected primary monitor: {0}x{1}" -f `$monW, `$monH) -ForegroundColor Gray }

Write-Host "`n1) Aspect Ratio: [1] 4:3  [2] 16:10  [3] 16:9  [4] 21:9  [5] Auto (default)" -ForegroundColor Yellow
`$a = switch ((Read-Host "Choice [1-5]").Trim()) { '1' {'4:3'} '2' {'16:10'} '3' {'16:9'} '4' {'21:9'} default {'auto'} }

`$res = if (`$monW -gt 0) { "{0}x{1}" -f `$monW, `$monH } else { "1920x1080" }
`$custom = (Read-Host "2) Output Resolution WxH (Enter for `$res)").Trim()
if (`$custom -match '^(\d+)[xX:](\d+)$') { `$res = "{0}x{1}" -f `$Matches[1], `$Matches[2] }

`$fs = if ((Read-Host "3) Display Mode: [1] Borderless Fullscreen (default)  [2] Windowed").Trim() -eq '2') { '--no-fullscreen' } else { '--fullscreen' }
`$sc = switch ((Read-Host "4) Internal GPU Render Scale [1-4] (default 3)").Trim()) { '1' {'1'} '2' {'2'} '4' {'4'} default {'3'} }

& `$exe `$elf --aspect `$a --resolution `$res `$fs --gs-scale `$sc --msaa 4 --aniso 16
exit `$LASTEXITCODE
"@
        Set-Content -Path (Join-Path $stage 'Configure Display.ps1') -Value $cfgPs1 -Encoding UTF8

        $cfgBat = @"
@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Configure Display.ps1"
"@
        Set-Content -Path (Join-Path $stage 'Configure Display.bat') -Value $cfgBat -Encoding ASCII

        Write-Host ("Building installer: {0}.exe ..." -f $g.OutBaseName) -ForegroundColor Yellow
        $isccArgs = @(
            ("/DGameKey={0}" -f $g.Key),
            ("/DGameTitle={0}" -f $g.Title),
            ("/DAppId={0}" -f $g.AppId),
            ("/DExeName={0}" -f $g.Exe),
            ("/DGameDirName={0}" -f $g.GameDirName),
            ("/DStageDir={0}" -f $stage),
            ("/DOutDir={0}" -f $OutDir),
            ("/DOutBaseName={0}" -f $g.OutBaseName),
            ("/DAppVersion={0}" -f $Version),
            '/Q',
            $issFile
        )
        & $IsccPath @isccArgs
        if ($LASTEXITCODE -ne 0) {
            throw "ISCC failed for $($g.Key) with exit code $LASTEXITCODE"
        }
        $outExe = Join-Path $OutDir ($g.OutBaseName + '.exe')
        $builtFiles += $outExe
    }

    # Generate SHA256SUMS.txt
    $sumLines = @()
    foreach ($f in $builtFiles) {
        $h = (Get-FileHash -Path $f -Algorithm SHA256).Hash.ToLowerInvariant()
        $sumLines += ("{0}  {1}" -f $h, (Split-Path -Leaf $f))
    }
    Set-Content -Path (Join-Path $OutDir 'SHA256SUMS.txt') -Value $sumLines -Encoding ASCII
    Write-Host ("Wrote SHA256SUMS.txt to {0}" -f $OutDir) -ForegroundColor Green

    if (-not $SkipPiiCheck) {
        Write-Host "Running binary PII scan on installers..." -ForegroundColor Cyan
        $regexPatterns = @('C:\\Users\\', 'C:/Users/', '[A-Z]:\\Users\\', '@live\.com', '@gmail\.com') + $ExtraPiiPatterns
        $hits = @()
        foreach ($f in $builtFiles) {
            $bytes = [System.IO.File]::ReadAllBytes($f)
            $ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
            $utf16 = [System.Text.Encoding]::Unicode.GetString($bytes)
            foreach ($pat in $regexPatterns) {
                if ([regex]::IsMatch($ascii, $pat, 'IgnoreCase') -or
                    [regex]::IsMatch($utf16, $pat, 'IgnoreCase')) {
                    $hits += ("{0}: matched /{1}/" -f (Split-Path -Leaf $f), $pat)
                }
            }
        }
        if ($hits.Count -gt 0) {
            throw ("PII check failed:`n" + ($hits -join "`n"))
        }
        Write-Host "Binary PII scan PASSED (0 matches across all 4 installers)." -ForegroundColor Green
    }
}
finally {
    if (Test-Path $stageRoot) {
        Remove-Item -Path $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
