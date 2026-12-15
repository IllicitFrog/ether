; Inno Setup script for the Ether tray client. Built by the tray-windows CI
; job, which passes /DEtherVersion=<cmake project version>; EtherSource
; defaults to the bundle windeployqt staged next to the build tree.

; Relative paths here resolve against THIS file's directory; CI passes
; absolute /D defines instead (Inno has no notion of a working directory).
#ifndef EtherSource
#define EtherSource "..\..\..\build\ci-release\apps\ether-tray\dist\ether-tray"
#endif
#ifndef EtherOutput
#define EtherOutput "..\..\..\build\ci-release\apps\ether-tray\installer"
#endif
#ifndef EtherVersion
#define EtherVersion "0.1.0"
#endif

[Setup]
AppId={{127F78D1-62FF-4179-9793-B3441806B4EB}
AppName=Ether Tray
AppVersion={#EtherVersion}
AppPublisher=Ether
DefaultDirName={autopf}\Ether Tray
DefaultGroupName=Ether Tray
UninstallDisplayIcon={app}\ether_tray.exe
OutputDir={#EtherOutput}
OutputBaseFilename=Ether-Tray-Setup-{#EtherVersion}-x64
SetupIconFile=ether.ico
WizardStyle=modern
PrivilegesRequired=lowest
ArchitecturesInstallIn64BitMode=x64compatible
Compression=lzma/max
SolidCompression=yes

[Tasks]
Name: desktopicon; Description: {cm:CreateDesktopIcon}; GroupDescription: {cm:AdditionalIcons}; Flags: unchecked

[Files]
Source: "{#EtherSource}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion

[Icons]
Name: "{group}\Ether Tray"; Filename: "{app}\ether_tray.exe"
Name: "{autodesktop}\Ether Tray"; Filename: "{app}\ether_tray.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\ether_tray.exe"; Description: {cm:LaunchProgram,Ether Tray}; Flags: nowait postinstall skipifsilent
