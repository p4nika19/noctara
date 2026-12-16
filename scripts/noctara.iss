#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif
#ifndef StageDir
  #define StageDir "..\build\dist\Noctara"
#endif
#ifndef OutDir
  #define OutDir "..\build\dist"
#endif

[Setup]
AppId={{8F6C6A4E-5F2B-4E1C-9B2A-2D4E7B8C1F30}
AppName=Noctara
AppVersion={#AppVersion}
AppPublisher=Noctara
AppPublisherURL=https://github.com/p4nika19/noctara
DefaultDirName={autopf}\Noctara
DefaultGroupName=Noctara
AllowNoIcons=yes
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutDir}
OutputBaseFilename=Noctara-{#AppVersion}-windows-x64-setup
SetupIconFile=..\resources\app\noctara.ico
UninstallDisplayIcon={app}\noctara.exe
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "russian"; MessagesFile: "compiler:Languages\Russian.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\Noctara"; Filename: "{app}\noctara.exe"
Name: "{group}\{cm:UninstallProgram,Noctara}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Noctara"; Filename: "{app}\noctara.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\noctara.exe"; Description: "{cm:LaunchProgram,Noctara}"; Flags: nowait postinstall skipifsilent
