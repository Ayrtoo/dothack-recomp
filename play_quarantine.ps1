[CmdletBinding()]
param(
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

$script = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'play_dothack.ps1'
& $script -Game quarantine @PSBoundParameters
exit $LASTEXITCODE
