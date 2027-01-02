#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif
#ifndef AppFileVersion
  #define AppFileVersion "0.1.0.0"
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
AppVerName=Noctara {#AppVersion}
VersionInfoVersion={#AppFileVersion}
VersionInfoTextVersion={#AppVersion}
AppPublisher=Noctara
AppPublisherURL=https://github.com/p4nika19/noctara
DefaultDirName={autopf}\Noctara
DefaultGroupName=Noctara
AllowNoIcons=yes
UsePreviousAppDir=yes
UsePreviousGroup=yes
UsePreviousTasks=yes
UsePreviousPrivileges=yes
DisableWelcomePage=no
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=force
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=no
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

; Remove stale binaries, Qt plugins, and QML assets on in-place upgrade without ever touching
; user config/cache/state under %APPDATA%\Noctara or %LOCALAPPDATA%\Noctara.
[InstallDelete]
Type: files; Name: "{app}\noctara.exe"
Type: files; Name: "{app}\*.dll"
Type: files; Name: "{app}\qt.conf"
Type: filesandordirs; Name: "{app}\qml"
Type: filesandordirs; Name: "{app}\tls"
Type: filesandordirs; Name: "{app}\translations"
Type: filesandordirs; Name: "{app}\platforms"
Type: filesandordirs; Name: "{app}\imageformats"
Type: filesandordirs; Name: "{app}\iconengines"
Type: filesandordirs; Name: "{app}\multimedia"
Type: filesandordirs; Name: "{app}\networkinformation"
Type: filesandordirs; Name: "{app}\styles"
Type: filesandordirs; Name: "{app}\generic"
Type: filesandordirs; Name: "{app}\sqldrivers"
Type: filesandordirs; Name: "{app}\position"

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion replacesameversion restartreplace recursesubdirs createallsubdirs

[Icons]
Name: "{group}\Noctara"; Filename: "{app}\noctara.exe"
Name: "{group}\{cm:UninstallProgram,Noctara}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Noctara"; Filename: "{app}\noctara.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\noctara.exe"; Description: "{cm:LaunchProgram,Noctara}"; Flags: nowait postinstall skipifsilent

[Code]
const
  UninstallSubKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{8F6C6A4E-5F2B-4E1C-9B2A-2D4E7B8C1F30}_is1';

function GetOppositeRootKey(): Integer;
begin
  if IsAdminInstallMode then
    Result := HKEY_CURRENT_USER
  else
    Result := HKEY_LOCAL_MACHINE;
end;

procedure StopRunningNoctara();
var
  ResultCode: Integer;
begin
  // Noctara's close-to-tray intercepts WM_CLOSE, so Restart Manager alone can leave noctara.exe
  // alive in the tray holding write locks on binaries/DLLs. Terminate noctara.exe and any child
  // processes right before replacing files so over-the-top upgrades always succeed cleanly.
  if Exec(ExpandConstant('{sys}\taskkill.exe'), '/IM noctara.exe /T /F', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 0) then
    Sleep(300);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  OtherUninstall: String;
  OtherUninstExe: String;
  OtherDir: String;
  OtherRoot: Integer;
  ResultCode: Integer;
begin
  Result := '';

  // Guard against dual-scope shadow installs (HKLM Program Files vs HKCU LocalAppData) where
  // existing Start Menu / Desktop / Taskbar shortcuts could keep launching an older copy.
  OtherRoot := GetOppositeRootKey();
  if RegQueryStringValue(OtherRoot, UninstallSubKey, 'UninstallString', OtherUninstall) then
  begin
    OtherUninstExe := RemoveQuotes(OtherUninstall);
    if FileExists(OtherUninstExe) then
    begin
      OtherDir := '';
      RegQueryStringValue(OtherRoot, UninstallSubKey, 'InstallLocation', OtherDir);
      if not IsAdminInstallMode then
      begin
        // Non-elevated per-user install while a valid All-Users install exists: abort cleanly and
        // prompt the user to choose "Install for all users" so the existing copy updates in place.
        if ActiveLanguage = 'russian' then
          Result := 'Noctara уже установлена для всех пользователей (' + OtherDir + ').' + #13#10 +
                    'Перезапустите установщик и выберите «Установить для всех пользователей», чтобы обновить существующую установку.'
        else
          Result := 'Noctara is already installed for all users (' + OtherDir + ').' + #13#10 +
                    'Please re-run the installer and choose "Install for all users" to update the existing installation.';
        Exit;
      end;
      StopRunningNoctara();
      // Elevated All-Users install: silently clean up any previous per-user shadow install.
      Exec(OtherUninstExe, '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    end;
  end;

  StopRunningNoctara();
end;
