; Reproducible Windows Installer Script for .hack//IMOQ (dothack-recomp)
; Open-source & publicly auditable: packages only the compiled executable,
; required FFmpeg + MSVC CRT runtime DLLs, launchers, docs, and an empty
; game/<title>-pal placeholder folder (no copyrighted assets, no save files,
; no telemetry, and no personal/local paths).

#ifndef GameKey
  #error "GameKey must be defined via /DGameKey=..."
#endif
#ifndef GameTitle
  #error "GameTitle must be defined via /DGameTitle=..."
#endif
#ifndef AppId
  #error "AppId must be defined via /DAppId=..."
#endif
#ifndef ExeName
  #error "ExeName must be defined via /DExeName=..."
#endif
#ifndef GameDirName
  #error "GameDirName must be defined via /DGameDirName=..."
#endif
#ifndef StageDir
  #error "StageDir must be defined via /DStageDir=..."
#endif
#ifndef OutDir
  #error "OutDir must be defined via /DOutDir=..."
#endif
#ifndef OutBaseName
  #error "OutBaseName must be defined via /DOutBaseName=..."
#endif
#ifndef AppVersion
  #define AppVersion "0.2.2"
#endif

[Setup]
AppId={#AppId}
AppName={#GameTitle} (dothack-recomp)
AppVersion={#AppVersion}
AppVerName={#GameTitle} Native Recompilation v{#AppVersion}
AppPublisher=dothack-recomp Contributors
AppPublisherURL=https://github.com/Ayrtoo/dothack-recomp
AppSupportURL=https://github.com/Ayrtoo/dothack-recomp
AppUpdatesURL=https://github.com/Ayrtoo/dothack-recomp
DefaultDirName={autopf}\dothack-recomp\{#GameKey}
DefaultGroupName=dothack-recomp\{#GameTitle}
AllowNoIcons=yes
LicenseFile={#StageDir}\LICENSE
OutputDir={#OutDir}
OutputBaseFilename={#OutBaseName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UninstallDisplayIcon={app}\{#ExeName}
DisableProgramGroupPage=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\Play {#GameTitle}"; Filename: "{app}\Play.bat"; WorkingDir: "{app}"; IconFilename: "{app}\{#ExeName}"
Name: "{group}\Configure Display"; Filename: "{app}\Configure Display.bat"; WorkingDir: "{app}"; IconFilename: "{app}\{#ExeName}"
Name: "{group}\Game Files Folder"; Filename: "{app}\game\{#GameDirName}"
Name: "{group}\Uninstall {#GameTitle}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Play {#GameTitle}"; Filename: "{app}\Play.bat"; WorkingDir: "{app}"; IconFilename: "{app}\{#ExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\Play.bat"; Description: "Launch {#GameTitle} now (requires PAL disc files in game\{#GameDirName}\)"; WorkingDir: "{app}"; Flags: nowait postinstall skipifsilent unchecked
