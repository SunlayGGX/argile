# Installs Argile for the current user: copies Argile.exe to %LOCALAPPDATA%\Programs\Argile and adds a Start menu entry.
# Run it from the folder that holds Argile.exe:  powershell -ExecutionPolicy Bypass -File install.ps1
param([string]$Exe = (Join-Path $PSScriptRoot 'Argile.exe'))
$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Exe)) { throw "Argile.exe not found next to this script ($Exe)" }
$dest = Join-Path $env:LOCALAPPDATA 'Programs\Argile'
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item $Exe $dest -Force
$link = (New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path ([Environment]::GetFolderPath('Programs')) 'Argile.lnk'))
$link.TargetPath = Join-Path $dest 'Argile.exe'
$link.WorkingDirectory = $dest
$link.Save()
"Installed to $dest. Start menu: Argile. To uninstall, delete that folder and the Argile Start menu entry."
