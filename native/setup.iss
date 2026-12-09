; Argile installer, built with Inno Setup 6.3 or newer (https://jrsoftware.org/isinfo.php).
; One setup exe for both Windows x64 and ARM64. Build both apps first, then the installer:
;   build.bat x64 && build.bat arm64
;   "%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" native\setup.iss    -> build\ArgileSetup-0.0.1.exe
#define AppVersion "0.0.1"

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
; Asks "install for me only" (no admin) or "for all users" (admin).
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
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

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "..\build\arm64\Argile.exe"; DestDir: "{app}"; Check: IsArm64; Flags: ignoreversion
Source: "..\build\x64\Argile.exe"; DestDir: "{app}"; Check: not IsArm64; Flags: ignoreversion

[Icons]
Name: "{group}\Argile"; Filename: "{app}\Argile.exe"
Name: "{group}\{cm:UninstallProgram,Argile}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Argile"; Filename: "{app}\Argile.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\Argile.exe"; Description: "{cm:LaunchProgram,Argile}"; Flags: nowait postinstall skipifsilent
