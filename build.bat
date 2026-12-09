@echo off
rem Build the native app and core tests with MSVC.
rem   build.bat [x64^|arm64]     (default x64; arm64 = Surface Pro with Snapdragon)
setlocal
set ARCH=%~1
if "%ARCH%"=="" set ARCH=x64
set VCARCH=x64
if /i "%ARCH%"=="arm64" set VCARCH=x64_arm64

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
set "NEED=Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
if /i "%ARCH%"=="arm64" set "NEED=Microsoft.VisualStudio.Component.VC.Tools.ARM64"
"%VSWHERE%" -latest -products * -requires %NEED% -property installationPath > "%TEMP%\argile_vs.txt"
set /p VSDIR=<"%TEMP%\argile_vs.txt"
if not defined VSDIR ( echo Visual Studio with C++ tools not found & exit /b 1 )
rem the default toolset may lack ARM64 libraries: use the newest one that has them
set "VCVER="
if /i "%ARCH%"=="arm64" for /d %%d in ("%VSDIR%\VC\Tools\MSVC\*") do if exist "%%d\lib\arm64\libcpmt.lib" set "VCVER=-vcvars_ver=%%~nxd"
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" %VCARCH% %VCVER% >nul || exit /b 1

set OUT=build\%ARCH%
if not exist %OUT%\obj mkdir %OUT%\obj
set FLAGS=/nologo /O2 /Oi /fp:fast /std:c++17 /EHsc /MT /DNDEBUG /W3 /Icore /Fo%OUT%\obj\

cl %FLAGS% /c core\argile.cpp || exit /b 1
cl %FLAGS% core\test.cpp %OUT%\obj\argile.obj /Fe%OUT%\argile_test.exe || exit /b 1
rc /nologo /i native /fo %OUT%\obj\app.res native\app.rc || exit /b 1
cl %FLAGS% native\app.cpp %OUT%\obj\argile.obj %OUT%\obj\app.res /Fe%OUT%\Argile.exe /link /SUBSYSTEM:WINDOWS || exit /b 1
echo built %OUT%
