<#
.SYNOPSIS
    Packages all four .hack//IMOQ native Windows executables into one portable zip.
.DESCRIPTION
    For RecompLauncher, which doesn't run installers, and for players who prefer a plain folder.
    Packages only:
      - The four compiled Release binaries (dothack-<game>-recomp.exe)
      - dothack-recomp.exe (unpacks a PAL disc image and starts the chosen game)
      - Bundled FFmpeg runtime DLLs staged by CMake
      - MSVC x64 CRT runtime DLLs (Microsoft.VC143.CRT)
      - recomplauncher.json, LICENSE, README.md, docs\LAUNCHING_AND_CLI.md
      - licenses\ (third-party licenses and where their source is)
    Contains no game files or saves. Adds the zip to SHA256SUMS.txt in -OutDir and scans the
    packaged files for local/personal PII strings.
.EXAMPLE
    .\packaging\windows\build_zip.ps1 -OutDir dist\installers
#>
[CmdletBinding()]
param(
    [string]$BuildDir = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'build\app'),
    [string]$OutDir   = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'dist\installers'),
    [string]$Version  = '',
    [string[]]$ExtraPiiPatterns = @(),
    [switch]$SkipPiiCheck
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$binDir   = Join-Path $BuildDir 'extern\PS2Recomp\ps2xRuntime'

if (-not $Version) {
    $cmakeText = Get-Content -Path (Join-Path $repoRoot 'CMakeLists.txt') -Raw
    if ($cmakeText -notmatch '(?m)^\s*VERSION\s+(\d+\.\d+\.\d+)') {
        throw "No project version found in CMakeLists.txt. Pass -Version."
    }
    $Version = $Matches[1]
}
$baseName = "dothack-recomp-v$Version-windows-x64"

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

$exes = @(
    'dothack-recomp.exe',
    'dothack-infection-recomp.exe',
    'dothack-mutation-recomp.exe',
    'dothack-outbreak-recomp.exe',
    'dothack-quarantine-recomp.exe'
)
foreach ($exe in $exes) {
    if (-not (Test-Path (Join-Path $binDir $exe))) {
        throw "Compiled binary missing: $(Join-Path $binDir $exe). Build dothack_all first."
    }
}
$ffmpegDlls = Get-ChildItem -Path $binDir -Filter '*.dll' -File -ErrorAction SilentlyContinue
if (-not $ffmpegDlls) {
    throw "No runtime DLLs found in $binDir. Build dothack_all first."
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir    = (Resolve-Path $OutDir).ProviderPath
$zipPath   = Join-Path $OutDir ($baseName + '.zip')
$stageRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("dothack_stage_" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path (Join-Path $stageRoot 'docs') | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $stageRoot 'licenses') | Out-Null

try {
    foreach ($exe in $exes) {
        Copy-Item -Path (Join-Path $binDir $exe) -Destination $stageRoot -Force
    }
    foreach ($dll in $ffmpegDlls) {
        Copy-Item -Path $dll.FullName -Destination $stageRoot -Force
    }
    Copy-Item -Path (Join-Path $crtDir '*.dll') -Destination $stageRoot -Force

    foreach ($file in @('recomplauncher.json', 'LICENSE', 'README.md')) {
        Copy-Item -Path (Join-Path $repoRoot $file) -Destination $stageRoot -Force
    }
    Copy-Item -Path (Join-Path $repoRoot 'docs\LAUNCHING_AND_CLI.md') -Destination (Join-Path $stageRoot 'docs') -Force
    Copy-Item -Path (Join-Path $repoRoot 'packaging\licenses\*.txt') -Destination (Join-Path $stageRoot 'licenses') -Force
    Copy-Item -Path (Join-Path $repoRoot 'extern\PS2Recomp\LICENSE') -Destination (Join-Path $stageRoot 'licenses\PS2Recomp.txt') -Force

    if (-not $SkipPiiCheck) {
        Write-Host "Running PII scan on the packaged files..." -ForegroundColor Cyan
        $regexPatterns = @('C:\\Users\\', 'C:/Users/', '[A-Z]:\\Users\\', '@live\.com', '@gmail\.com') + $ExtraPiiPatterns
        $hits = @()
        # The license texts name their authors' public addresses.
        foreach ($f in (Get-ChildItem -Path $stageRoot -File -Recurse | Where-Object { $_.Directory.Name -ne 'licenses' })) {
            $bytes = [System.IO.File]::ReadAllBytes($f.FullName)
            $ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
            $utf16 = [System.Text.Encoding]::Unicode.GetString($bytes)
            foreach ($pat in $regexPatterns) {
                if ([regex]::IsMatch($ascii, $pat, 'IgnoreCase') -or
                    [regex]::IsMatch($utf16, $pat, 'IgnoreCase')) {
                    $hits += ("{0}: matched /{1}/" -f $f.Name, $pat)
                }
            }
        }
        if ($hits.Count -gt 0) {
            throw ("PII check failed:`n" + ($hits -join "`n"))
        }
        Write-Host "PII scan PASSED." -ForegroundColor Green
    }

    if (Test-Path $zipPath) {
        Remove-Item -Path $zipPath -Force
    }
    # Not Compress-Archive: in Windows PowerShell 5.1 it writes "docs\file" names, which only Windows reads
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $zip = [System.IO.Compression.ZipFile]::Open($zipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in (Get-ChildItem -Path $stageRoot -File -Recurse)) {
            $name = $f.FullName.Substring((Get-Item $stageRoot).FullName.Length + 1).Replace('\', '/')
            [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $f.FullName, $name)
        }
    }
    finally {
        $zip.Dispose()
    }

    # Add (or replace) this zip's line in SHA256SUMS.txt, keeping the installers' lines
    $sumFile  = Join-Path $OutDir 'SHA256SUMS.txt'
    $sumLines = @()
    if (Test-Path $sumFile) {
        $sumLines = @(Get-Content -Path $sumFile | Where-Object { $_ -and $_ -notlike "*  $baseName.zip" })
    }
    $sumLines += ("{0}  {1}" -f (Get-FileHash -Path $zipPath -Algorithm SHA256).Hash.ToLowerInvariant(), "$baseName.zip")
    Set-Content -Path $sumFile -Value $sumLines -Encoding ASCII
    Write-Host ("Wrote {0} and updated SHA256SUMS.txt" -f $zipPath) -ForegroundColor Green
}
finally {
    if (Test-Path $stageRoot) {
        Remove-Item -Path $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
