; Argile installer, built with Inno Setup 6.3 or newer (https://jrsoftware.org/isinfo.php).
; One setup exe for both Windows x64 and ARM64. Build both apps first, then the installer:
;   build.bat x64 && build.bat arm64
;   "%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" native\setup.iss    -> build\ArgileSetup-<version>.exe
; The version comes from version.h, shared with the app.
#include "version.h"
#define AppVersion ARGILE_VERSION

[Setup]
; AppId identifies the app for upgrades and uninstall: never change it.
AppId={{35163645-A7D0-46EA-BEBA-DB03971C38E8}
AppName=Argile
AppVersion={#AppVersion}
AppVerName=Argile {#AppVersion}
AppPublisher=SunlayGGX
AppPublisherURL=https://github.com/SunlayGGX/argile
AppSupportURL=https://github.com/SunlayGGX/argile/issues
AppUpdatesURL=https://sunlayggx.github.io/argile/
DefaultDirName={autopf}\Argile
DefaultGroupName=Argile
AllowNoIcons=yes
DisableWelcomePage=no
; Asks "install for me only" (no admin) or "for all users" (admin), on updates too.
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
UsePreviousPrivileges=no
ArchitecturesAllowed=x64compatible or arm64
ArchitecturesInstallIn64BitMode=x64compatible or arm64
MinVersion=10.0
WizardStyle=modern dynamic
; Icon and wizard art come from native/icon/make.py.
SetupIconFile=icon\argile.ico
WizardImageFile=icon\wizard.png
WizardSmallImageFile=icon\wizard-small.png
LicenseFile=..\LICENSE
Compression=lzma2
SolidCompression=yes
OutputDir=..\build
OutputBaseFilename=ArgileSetup-{#AppVersion}
UninstallDisplayIcon={app}\Argile.exe
UninstallDisplayName=Argile
VersionInfoVersion={#AppVersion}
; refresh Explorer after the .argile association changes
ChangesAssociations=yes

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "assoc"; Description: "Open .argile project files with Argile"; GroupDescription: "File types:"

[Files]
Source: "..\build\arm64\Argile.exe"; DestDir: "{app}"; Check: IsArm64; Flags: ignoreversion
Source: "..\build\x64\Argile.exe"; DestDir: "{app}"; Check: not IsArm64; Flags: ignoreversion

[Icons]
Name: "{group}\Argile"; Filename: "{app}\Argile.exe"
Name: "{group}\{cm:UninstallProgram,Argile}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Argile"; Filename: "{app}\Argile.exe"; Tasks: desktopicon

[Registry]
; HKA: the current user's classes for a "me only" install, the machine's for "all users"
Root: HKA; Subkey: "Software\Classes\.argile"; ValueType: string; ValueName: ""; ValueData: "Argile.Project"; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Argile.Project"; ValueType: string; ValueName: ""; ValueData: "Argile sculpt"; Flags: uninsdeletekey; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Argile.Project\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\Argile.exe,0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Argile.Project\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\Argile.exe"" ""%1"""; Tasks: assoc
; Argile in the "Open with" list for OBJ files, without taking over their default program
Root: HKA; Subkey: "Software\Classes\Applications\Argile.exe"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Applications\Argile.exe\SupportedTypes"; ValueType: string; ValueName: ".obj"; ValueData: ""; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Applications\Argile.exe\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\Argile.exe"" ""%1"""; Flags: uninsdeletekey

[Run]
Filename: "{app}\Argile.exe"; Description: "{cm:LaunchProgram,Argile}"; Flags: nowait postinstall skipifsilent

[Code]
// AppId + "_is1": where Setup writes the uninstall entry
const UninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{35163645-A7D0-46EA-BEBA-DB03971C38E8}_is1';

// Switching between "me only" and "all users" would leave the old copy installed too: offer to remove it.
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Root, Code: Integer;
  Other, Uninstaller: String;
begin
  Result := '';
  if IsAdminInstallMode then begin Root := HKCU64; Other := 'for you only'; end
  else begin Root := HKLM64; Other := 'for all users'; end;
  if RegQueryStringValue(Root, UninstallKey, 'UninstallString', Uninstaller) and
     (SuppressibleMsgBox('Argile is also installed ' + Other + ' on this PC. Remove that copy?',
                         mbConfirmation, MB_YESNO, IDNO) = IDYES) then
    ShellExec('', RemoveQuotes(Uninstaller), '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART', '', SW_SHOW, ewWaitUntilTerminated, Code);
end;
