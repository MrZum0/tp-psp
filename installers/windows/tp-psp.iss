; Inno Setup 6 installer script for Twilight Princess PSP Porter (Windows x64)
; Compiled automatically by scripts/package-windows.ps1 when ISCC.exe is installed.

#define MyAppName "Twilight Princess PSP Porter"
#define MyAppVersion "0.8.1"
#define MyAppPublisher "tp-psp contributors"
#define MyAppURL "https://github.com/MrZum0/tp-psp"
#define MyAppExeName "tp-psp-gui.exe"

#ifndef StageDir
  #define StageDir "..\..\dist\windows\Twilight-Princess-PSP-Porter-windows-x64"
#endif

[Setup]
AppId={{8D7E5291-B154-4C94-9E71-3F8C65B40A21}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
DefaultDirName={autopf}\Twilight Princess PSP Porter
DefaultGroupName={#MyAppName}
LicenseFile={#StageDir}\docs\LICENSE
SetupIconFile={#StageDir}\tp-psp-porter.ico
UninstallDisplayIcon={app}\bin\{#MyAppExeName}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\..\dist\windows
OutputBaseFilename=Twilight-Princess-PSP-Porter-Windows-x64-Setup

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#StageDir}\bin\*"; DestDir: "{app}\bin"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#StageDir}\docs\*"; DestDir: "{app}\docs"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#StageDir}\tp-psp-porter.ico"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#StageDir}\README-WINDOWS.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#StageDir}\runtime\*"; DestDir: "{app}\runtime"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\bin\{#MyAppExeName}"; IconFilename: "{app}\tp-psp-porter.ico"
Name: "{group}\PSP Controls Guide"; Filename: "{app}\docs\CONTROLS.md"
Name: "{group}\{cm:UninstallProgram,{#MyAppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\bin\{#MyAppExeName}"; IconFilename: "{app}\tp-psp-porter.ico"; Tasks: desktopicon

[Run]
Filename: "{app}\bin\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent
