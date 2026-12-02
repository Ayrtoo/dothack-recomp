@echo off
setlocal
set "ROOT=%~dp0"
set "EXE=%ROOT%build\app\extern\PS2Recomp\ps2xRuntime\dothack-quarantine-recomp.exe"
set "ELF=%ROOT%game\quarantine-pal\HACK.04E"

if not exist "%EXE%" (
    echo [ERROR] Native binary not found: "%EXE%"
    pause
    exit /b 1
)

echo ============================================================================
echo   .hack//QUARANTINE (PAL) - Native Windows Static Recompilation
echo ============================================================================
echo   Gamepad: Xbox/XInput ^& native PlayStation DualShock 4 / DualSense (+USB/BT rumble)
echo   Keyboard / Mouse:
echo     WASD        = Left Analog Stick (Move)
echo     I/J/K/L     = Right Analog Stick (Camera)  [or hold Right Mouse / press F5]
echo     Arrows      = D-Pad (Menus / Camera)
echo     X / Space   = Cross (Confirm / Attack)
echo     C           = Circle (Cancel / Back)
echo     Z           = Square (Skills / Submenu)
echo     V           = Triangle (Main Menu)
echo     Q / E       = L1 / R1 (Rotate Camera / Tabs)
echo     1 / 3       = L2 / R2
echo     Enter       = Start (Pause / Skip)
echo     RShift      = Select
echo   Hotkeys:
echo     F1/Shift+F1 = Quick Save / Quick Load State (Ctrl+1..5 Slot)
echo     F2 / F3     = Quick Settings Menu (3 tabs + Controls Remapper) / Mute Audio
echo     F4 / Hold ` = Fast-Forward (Ctrl+F4 = 60 FPS 3D Interpolation)
echo     F5 / F6     = Mouse Camera (or hold RMB) / Cycle MSAA (1x/2x/4x)
echo     F7 / F8     = Cycle Aspect (4:3/16:10/16:9/21:9/Auto) / GPU Scale (1x..4x)
echo     F9 / F10    = Cycle FPS Cap (60/90/120/144/Uncapped) / Filter (Sharp/Bilinear/Nearest)
echo     F11 / F12   = Toggle Borderless Fullscreen / Save Screenshot
echo   Optional CLI flags: --aspect 4:3^|16:10^|16:9^|21:9^|auto --hud-aspect 4:3^|stretch --resolution WxH --fullscreen --gs-scale 1..4 --msaa 1^|2^|4 --aniso 1^|2^|4^|8^|16 --filter sharp^|bilinear^|nearest --fps N --vsync --vsync-hz N
echo                       --frame-interp off^|60^|on^|auto --sharpness 0..100 --dither/--no-dither --gamma 0.8..1.3 --post-fx off^|crt^|vibrant --pause-unfocused/--no-pause-unfocused --fast-forward-speed 2^|3
echo                       --texture-pack DIR --dump-textures DIR --mc0 DIR --iso FILE --volume 0..100 --mute --mute-unfocused --control-preset classic^|kbm --deadzone 0.12 --no-rumble --mouse-camera
echo   Pre-launch display picker: powershell -ExecutionPolicy Bypass -File play_quarantine.ps1 -Configure
echo ============================================================================
echo.

"%EXE%" "%ELF%" %*
set "EXITCODE=%ERRORLEVEL%"
endlocal & exit /b %EXITCODE%
