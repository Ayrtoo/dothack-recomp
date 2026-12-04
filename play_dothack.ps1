[CmdletBinding()]
param(
    [ValidateSet('infection', 'mutation', 'outbreak', 'quarantine')]
    [string]$Game = 'infection',
    [ValidateScript({ $_ -eq $null -or $_ -eq 0 -or ($_ -ge 15 -and $_ -le 1000) })]
    [Nullable[int]]$Fps = $null,
    [switch]$Vsync,
    [switch]$NoVsync,
    [ValidateSet('', 'sharp', 'bilinear', 'nearest')]
    [string]$Filter = '',
    [ValidateSet('', 'off', '60', 'on', 'auto')]
    [string]$FrameInterp = '',
    [ValidateRange(0, 100)]
    [Nullable[int]]$Sharpness = $null,
    [switch]$Dither,
    [switch]$NoDither,
    [ValidateRange(0.8, 1.3)]
    [Nullable[double]]$Gamma = $null,
    [ValidateSet('', 'off', 'crt', 'vibrant')]
    [string]$PostFx = '',
    [switch]$PauseUnfocused,
    [switch]$NoPauseUnfocused,
    [ValidateScript({ $_ -eq $null -or $_ -eq 2 -or $_ -eq 3 })]
    [Nullable[int]]$FastForwardSpeed = $null,
    [ValidateSet('', 'auto', 'vulkan', 'cpu')]
    [string]$Gs = '',
    [ValidateRange(1, 4)]
    [Nullable[int]]$GsScale = $null,
    [ValidateScript({ $_ -eq $null -or $_ -eq 1 -or $_ -eq 2 -or $_ -eq 4 })]
    [Nullable[int]]$Msaa = $null,
    [switch]$Mipmaps,
    [switch]$NoMipmaps,
    [ValidateScript({ $_ -eq $null -or $_ -eq 1 -or $_ -eq 2 -or $_ -eq 4 -or $_ -eq 8 -or $_ -eq 16 })]
    [Nullable[int]]$Aniso = $null,
    [string]$TexturePack = '',
    [string]$DumpTextures = '',
    [string]$Mc0 = '',
    [string]$Iso = '',
    [ValidateSet('', '4:3', '16:10', '16:9', '21:9', 'auto')]
    [string]$Aspect = '',
    [ValidateSet('', '4:3', 'stretch')]
    [string]$HudAspect = '',
    [switch]$Fullscreen,
    [switch]$NoFullscreen,
    [Alias('WindowSize', 'Res')]
    [string]$Resolution = '',
    [Alias('SelectDisplay')]
    [switch]$Configure,
    [ValidateRange(30, 120)]
    [Nullable[int]]$VsyncHz = $null,
    [ValidateRange(0, 100)]
    [Nullable[int]]$Volume = $null,
    [switch]$Mute,
    [switch]$NoMute,
    [switch]$MuteUnfocused,
    [switch]$NoMuteUnfocused,
    [ValidateSet('', 'classic', 'kbm')]
    [string]$ControlPreset = '',
    [switch]$Rumble,
    [switch]$NoRumble,
    [switch]$MouseCamera,
    [switch]$NoMouseCamera,
    [ValidateRange(0.1, 5.0)]
    [Nullable[double]]$MouseSensitivity = $null,
    [switch]$MouseInvertY,
    [switch]$NoMouseInvertY,
    [ValidateRange(0.0, 0.5)]
    [Nullable[double]]$Deadzone = $null,
    [switch]$NoSaveSettings,
    [switch]$Turbo,
    [switch]$Profile,
    [switch]$Help
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path

$gameCatalog = @{
    infection  = @{ Title = '.hack//INFECTION (PAL)';  Exe = 'dothack-infection-recomp.exe';  Elf = 'game\infection-pal\HACK.01E' }
    mutation   = @{ Title = '.hack//MUTATION (PAL)';   Exe = 'dothack-mutation-recomp.exe';   Elf = 'game\mutation-pal\HACK.02E' }
    outbreak   = @{ Title = '.hack//OUTBREAK (PAL)';   Exe = 'dothack-outbreak-recomp.exe';   Elf = 'game\outbreak-pal\HACK.03E' }
    quarantine = @{ Title = '.hack//QUARANTINE (PAL)'; Exe = 'dothack-quarantine-recomp.exe'; Elf = 'game\quarantine-pal\HACK.04E' }
}

$info = $gameCatalog[$Game.ToLowerInvariant()]
$exe  = Join-Path $root (Join-Path 'build\app\extern\PS2Recomp\ps2xRuntime' $info.Exe)
$elf  = Join-Path $root $info.Elf

if (-not (Test-Path $exe)) {
    throw "Native binary not found for $($info.Title): $exe"
}

if ($Help) {
    & $exe --help
    exit $LASTEXITCODE
}

if ($Configure) {
    $monW = 0
    $monH = 0
    try {
        Add-Type -AssemblyName System.Windows.Forms -ErrorAction Stop
        $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
        if ($bounds.Width -ge 640 -and $bounds.Height -ge 480) {
            $monW = [int]$bounds.Width
            $monH = [int]$bounds.Height
        }
    } catch { }

    Write-Host ""
    Write-Host "============================================================================" -ForegroundColor Cyan
    Write-Host ("  {0} - Display & Resolution Selector" -f $info.Title) -ForegroundColor Cyan
    if ($monW -gt 0 -and $monH -gt 0) {
        Write-Host ("  Detected primary monitor: {0}x{1}" -f $monW, $monH) -ForegroundColor Gray
    }
    Write-Host "============================================================================" -ForegroundColor Cyan

    Write-Host "`n1) Select Aspect Ratio:" -ForegroundColor Yellow
    Write-Host "   [1] 4:3   (Original PS2)"
    Write-Host "   [2] 16:10 (Widescreen 16:10)"
    Write-Host "   [3] 16:9  (Widescreen 16:9)"
    Write-Host "   [4] 21:9  (Ultrawide 3440x1440)"
    Write-Host "   [5] Auto  (Match Window / Monitor)"
    $aspectChoice = Read-Host "Choose aspect ratio [1-5] (default 5: Auto)"
    switch ($aspectChoice.Trim()) {
        '1' { $Aspect = '4:3' }
        '2' { $Aspect = '16:10' }
        '3' { $Aspect = '16:9' }
        '4' { $Aspect = '21:9' }
        default { $Aspect = 'auto' }
    }

    $resPresets = @(
        @{ W = 1024; H = 768;  Tag = '4:3' },
        @{ W = 1280; H = 720;  Tag = '16:9' },
        @{ W = 1280; H = 800;  Tag = '16:10' },
        @{ W = 1280; H = 960;  Tag = '4:3' },
        @{ W = 1440; H = 1080; Tag = '4:3' },
        @{ W = 1600; H = 900;  Tag = '16:9' },
        @{ W = 1720; H = 720;  Tag = '21:9' },
        @{ W = 1920; H = 1080; Tag = '16:9' },
        @{ W = 1920; H = 1200; Tag = '16:10' },
        @{ W = 1920; H = 1440; Tag = '4:3' },
        @{ W = 2560; H = 1080; Tag = '21:9' },
        @{ W = 2560; H = 1440; Tag = '16:9' },
        @{ W = 2560; H = 1600; Tag = '16:10' },
        @{ W = 3440; H = 1440; Tag = '21:9' },
        @{ W = 3840; H = 2160; Tag = '16:9' }
    )
    if ($monW -gt 0 -and $monH -gt 0) {
        $hasNative = $false
        foreach ($p in $resPresets) {
            if ($p.W -eq $monW -and $p.H -eq $monH) { $hasNative = $true; break }
        }
        if (-not $hasNative) {
            $resPresets += @{ W = $monW; H = $monH; Tag = 'Native' }
        }
        $resPresets = @($resPresets | Where-Object { $_.W -le $monW -and $_.H -le $monH } | Sort-Object H, W)
    }

    Write-Host "`n2) Select Output Resolution:" -ForegroundColor Yellow
    for ($i = 0; $i -lt $resPresets.Count; $i++) {
        $p = $resPresets[$i]
        $nativeNote = if ($monW -gt 0 -and $p.W -eq $monW -and $p.H -eq $monH) { ' *Native*' } else { '' }
        Write-Host ("   [{0,2}] {1}x{2} ({3}){4}" -f ($i + 1), $p.W, $p.H, $p.Tag, $nativeNote)
    }
    Write-Host "   [ C] Enter custom WxH (e.g. 3440x1440)"
    $resChoice = (Read-Host ("Choose resolution [1-{0}/C] (Enter = keep/native)" -f $resPresets.Count)).Trim()
    if ($resChoice -match '^(?i)c$') {
        $customRes = (Read-Host "Enter resolution WxH (640..7680 x 480..4320)").Trim()
        if ($customRes -match '^(\d+)[xX:](\d+)$') {
            $Resolution = "{0}x{1}" -f $Matches[1], $Matches[2]
        }
    } elseif ($resChoice -match '^\d+$') {
        $idx = [int]$resChoice - 1
        if ($idx -ge 0 -and $idx -lt $resPresets.Count) {
            $Resolution = "{0}x{1}" -f $resPresets[$idx].W, $resPresets[$idx].H
        }
    } elseif ($monW -gt 0 -and $monH -gt 0) {
        $Resolution = "{0}x{1}" -f $monW, $monH
    }

    Write-Host "`n3) Select Display Mode:" -ForegroundColor Yellow
    Write-Host "   [1] Borderless Fullscreen"
    Write-Host "   [2] Windowed"
    $modeChoice = (Read-Host "Choose mode [1-2] (default 1: Borderless Fullscreen)").Trim()
    if ($modeChoice -eq '2') {
        $NoFullscreen = $true
        $Fullscreen = $false
    } else {
        $Fullscreen = $true
        $NoFullscreen = $false
    }

    Write-Host "`n4) Select Internal GPU Render Scale (Quality):" -ForegroundColor Yellow
    Write-Host "   [1] 1x (Original PS2 internal resolution)"
    Write-Host "   [2] 2x (Sharp & fast, recommended)"
    Write-Host "   [3] 3x (Ultra crisp for 1440p / 3440x1440)"
    Write-Host "   [4] 4x (Maximum clarity / 4K+)"
    $scaleChoice = (Read-Host "Choose internal scale [1-4] (default 3: 3x)").Trim()
    switch ($scaleChoice) {
        '1' { $GsScale = 1 }
        '2' { $GsScale = 2 }
        '4' { $GsScale = 4 }
        default { $GsScale = 3 }
    }

    if (-not $NoSaveSettings) {
        $settingsDir = Join-Path $env:LOCALAPPDATA 'dothack-recomp'
        $settingsPath = Join-Path $settingsDir 'settings.ini'
        $kv = [ordered]@{
            aspect = '4:3'
            hud_aspect = '4:3'
            gs_scale = '2'
            msaa = '4'
            mipmaps = '1'
            aniso = '16'
            filter = 'sharp'
            fps = '60'
            vsync = '1'
            vsync_hz = '60'
            fullscreen = '0'
            volume = '100'
            muted = '0'
            mute_unfocused = '0'
            control_preset = 'classic'
        }
        $controlsKv = [ordered]@{}
        if (Test-Path $settingsPath) {
            $curSec = ''
            foreach ($line in Get-Content $settingsPath) {
                $t = $line.Trim()
                if ($t -match '^\[([^\]]+)\]$') {
                    $curSec = $Matches[1].Trim().ToLowerInvariant()
                } elseif ($t -match '^([a-zA-Z0-9_]+)\s*=\s*(.+)$') {
                    $k = $Matches[1].ToLowerInvariant()
                    $v = $Matches[2].Trim()
                    if ($curSec -eq 'controls') {
                        $controlsKv[$k] = $v
                    } else {
                        $kv[$k] = $v
                    }
                }
            }
        }
        $kv['aspect'] = $Aspect
        $kv['gs_scale'] = "$GsScale"
        if ($null -ne $Msaa) { $kv['msaa'] = "$Msaa" }
        if ($null -ne $Aniso) { $kv['aniso'] = "$Aniso" }
        if ($HudAspect -ne '') { $kv['hud_aspect'] = $HudAspect }
        if ($TexturePack -ne '') { $kv['texture_pack'] = $TexturePack }
        if ($FrameInterp -ne '') { $kv['frame_interp'] = if ($FrameInterp -eq 'on') { '60' } else { $FrameInterp.ToLowerInvariant() } }
        if ($null -ne $Sharpness) { $kv['sharpness'] = "$Sharpness" }
        if ($NoDither) { $kv['dither'] = '0' }
        elseif ($Dither) { $kv['dither'] = '1' }
        if ($null -ne $Gamma) { $kv['gamma'] = [string]::Format([System.Globalization.CultureInfo]::InvariantCulture, '{0:0.00}', $Gamma) }
        if ($PostFx -ne '') { $kv['post_fx'] = $PostFx.ToLowerInvariant() }
        if ($NoPauseUnfocused) { $kv['pause_unfocused'] = '0' }
        elseif ($PauseUnfocused) { $kv['pause_unfocused'] = '1' }
        if ($null -ne $FastForwardSpeed) { $kv['fast_forward_speed'] = "$FastForwardSpeed" }
        if ($null -ne $Volume) { $kv['volume'] = "$Volume" }
        if ($ControlPreset -ne '') { $kv['control_preset'] = $ControlPreset }
        $kv['fullscreen'] = if ($Fullscreen) { '1' } else { '0' }
        if ($Resolution -ne '') { $kv['window_size'] = $Resolution }
        New-Item -ItemType Directory -Force -Path $settingsDir | Out-Null
        $lines = @('# dothack-recomp persistent settings (CLI flags override these values)', '[display]')
        foreach ($k in @('aspect','hud_aspect','gs_scale','msaa','mipmaps','aniso','filter','frame_interp','sharpness','dither','gamma','post_fx','pause_unfocused','fast_forward_speed','fps','vsync','vsync_hz','fullscreen','window_size','texture_pack')) {
            if ($kv.Contains($k) -and $kv[$k] -ne '') { $lines += ("{0}={1}" -f $k, $kv[$k]) }
        }
        $lines += @('', '[audio]')
        foreach ($k in @('volume','muted','mute_unfocused')) {
            if ($kv.Contains($k) -and $kv[$k] -ne '') { $lines += ("{0}={1}" -f $k, $kv[$k]) }
        }
        $lines += @('', '[input]')
        foreach ($k in @('control_preset','rumble','mouse_camera','mouse_sensitivity','mouse_invert_y','deadzone')) {
            if ($kv.Contains($k) -and $kv[$k] -ne '') { $lines += ("{0}={1}" -f $k, $kv[$k]) }
        }
        if ($controlsKv.Count -gt 0) {
            $lines += @('', '[controls]')
            foreach ($k in $controlsKv.Keys) {
                $lines += ("{0}={1}" -f $k, $controlsKv[$k])
            }
        }
        Set-Content -Path $settingsPath -Value $lines -Encoding ASCII
        Write-Host ("Saved display settings to {0}`n" -f $settingsPath) -ForegroundColor Green
    }
}

if ($Profile) {
    $env:DOTHACK_PROFILE = '1'
} else {
    Remove-Item Env:DOTHACK_PROFILE -ErrorAction SilentlyContinue
}
Remove-Item Env:DOTHACK_HEADLESS -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_TURBO -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_INPUT_SCRIPT -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MAX_FPS -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_VSYNC -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_DISPLAY_FILTER -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_FRAME_INTERP -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_SHARPNESS -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_DITHER -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_GAMMA -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_POST_FX -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_PAUSE_UNFOCUSED -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_FAST_FORWARD_SPEED -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_GS_BACKEND -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_GS_SCALE -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_GS_MSAA -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_VK_MIPMAPS -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_VK_ANISO -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_TEXTURE_PACK -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_DUMP_TEXTURES -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MC0_DIR -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_ISO_PATH -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_ASPECT -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_HUD_ASPECT -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_FULLSCREEN -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_WINDOW_SIZE -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_VSYNC_HZ -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_VOLUME -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MUTE -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MUTE_UNFOCUSED -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_CONTROL_PRESET -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_RUMBLE -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MOUSE_CAMERA -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MOUSE_SENSITIVITY -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_MOUSE_INVERT_Y -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_DEADZONE -ErrorAction SilentlyContinue
Remove-Item Env:DOTHACK_NO_SAVE_SETTINGS -ErrorAction SilentlyContinue

$launchArgs = @($elf)
if ($null -ne $Fps) { $launchArgs += @('--fps', "$Fps") }
if ($NoVsync) { $launchArgs += '--no-vsync' }
elseif ($Vsync) { $launchArgs += '--vsync' }
if ($Filter -ne '') { $launchArgs += @('--filter', $Filter) }
if ($FrameInterp -ne '') { $launchArgs += @('--frame-interp', $FrameInterp.ToLowerInvariant()) }
if ($null -ne $Sharpness) { $launchArgs += @('--sharpness', "$Sharpness") }
if ($NoDither) { $launchArgs += '--no-dither' }
elseif ($Dither) { $launchArgs += '--dither' }
if ($null -ne $Gamma) { $launchArgs += @('--gamma', [string]::Format([System.Globalization.CultureInfo]::InvariantCulture, '{0:0.00}', $Gamma)) }
if ($PostFx -ne '') { $launchArgs += @('--post-fx', $PostFx.ToLowerInvariant()) }
if ($NoPauseUnfocused) { $launchArgs += '--no-pause-unfocused' }
elseif ($PauseUnfocused) { $launchArgs += '--pause-unfocused' }
if ($null -ne $FastForwardSpeed) { $launchArgs += @('--fast-forward-speed', "$FastForwardSpeed") }
if ($Gs -ne '') { $launchArgs += @('--gs', $Gs) }
if ($null -ne $GsScale) { $launchArgs += @('--gs-scale', "$GsScale") }
if ($null -ne $Msaa) { $launchArgs += @('--msaa', "$Msaa") }
if ($NoMipmaps) { $launchArgs += '--no-mipmaps' }
elseif ($Mipmaps) { $launchArgs += '--mipmaps' }
if ($null -ne $Aniso) { $launchArgs += @('--aniso', "$Aniso") }
if ($TexturePack -ne '') { $launchArgs += @('--texture-pack', $TexturePack) }
if ($DumpTextures -ne '') { $launchArgs += @('--dump-textures', $DumpTextures) }
if ($Mc0 -ne '') { $launchArgs += @('--mc0', $Mc0) }
if ($Iso -ne '') { $launchArgs += @('--iso', $Iso) }
if ($Aspect -ne '') { $launchArgs += @('--aspect', $Aspect) }
if ($HudAspect -ne '') { $launchArgs += @('--hud-aspect', $HudAspect) }
if ($NoFullscreen) { $launchArgs += '--no-fullscreen' }
elseif ($Fullscreen) { $launchArgs += '--fullscreen' }
if ($Resolution -ne '') { $launchArgs += @('--resolution', $Resolution) }
if ($null -ne $VsyncHz) { $launchArgs += @('--vsync-hz', "$VsyncHz") }
if ($null -ne $Volume) { $launchArgs += @('--volume', "$Volume") }
if ($NoMute) { $launchArgs += '--no-mute' }
elseif ($Mute) { $launchArgs += '--mute' }
if ($NoMuteUnfocused) { $launchArgs += '--no-mute-unfocused' }
elseif ($MuteUnfocused) { $launchArgs += '--mute-unfocused' }
if ($ControlPreset -ne '') { $launchArgs += @('--control-preset', $ControlPreset) }
if ($NoRumble) { $launchArgs += '--no-rumble' }
elseif ($Rumble) { $launchArgs += '--rumble' }
if ($NoMouseCamera) { $launchArgs += '--no-mouse-camera' }
elseif ($MouseCamera) { $launchArgs += '--mouse-camera' }
if ($null -ne $MouseSensitivity) { $launchArgs += @('--mouse-sensitivity', ("{0:0.00}" -f $MouseSensitivity)) }
if ($NoMouseInvertY) { $launchArgs += '--no-mouse-invert-y' }
elseif ($MouseInvertY) { $launchArgs += '--mouse-invert-y' }
if ($null -ne $Deadzone) { $launchArgs += @('--deadzone', ("{0:0.00}" -f $Deadzone)) }
if ($NoSaveSettings) { $launchArgs += '--no-save-settings' }
if ($Turbo) { $launchArgs += '--turbo' }

Write-Host ("Launching {0} natively on Windows..." -f $info.Title) -ForegroundColor Cyan
Write-Host '  Controls: Xbox/XInput & native PlayStation DualShock 4 / DualSense (+USB/BT rumble) | Classic KB or Modern KB+M (-ControlPreset kbm: LMB=Attack, RMB=Orbit, Wheel=L1/R1, Tab=Map)' -ForegroundColor Gray
Write-Host '  Hotkeys : F1/Shift+F1=Quick Save/Load State (Ctrl+1..5 Slot), F2=Quick Settings Menu (3 tabs + Controls Remapper), F3=Mute Audio' -ForegroundColor Gray
Write-Host '            F4 (or hold `)=Fast-Forward (Ctrl+F4=60 FPS 3D Interpolation), F5..F11=Mouse Camera/MSAA/Aspect/Scale/FPS/Filter/Fullscreen, F12=Save Screenshot' -ForegroundColor Gray
& $exe @launchArgs
exit $LASTEXITCODE
