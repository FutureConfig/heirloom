@echo off
rem Builds build\heirloom.exe: one portable exe, static CRT, nothing to install.
rem Needs the MSVC C++ build tools, 14.52 or later (VS 2026 or its Build Tools), and the Windows SDK, 10.0.28000 or later.
rem   build.cmd          the app
rem   build.cmd probe    also the crprobe.exe diagnostic
rem   build.cmd dev      the app as heirloom-dev.exe (leaves a running heirloom.exe alone)
rem   build.cmd release  the app, then build\heirloom-<version>-win-x64.zip (exe, README, LICENCE)
rem A full build also writes build\heirloom.exe.sha256: a release carries it beside heirloom.exe for updates.
setlocal
cd /d "%~dp0"

if defined VSCMD_VER goto :build
set "VCVARS="
set "VSINST=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
if not exist "%VSINST%\vswhere.exe" goto :novswhere
pushd "%VSINST%"
for /f "usebackq delims=" %%i in (`.\vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
popd
:novswhere
if not defined VCVARS set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" goto :notools
call "%VCVARS%" >nul 2>&1 || exit /b 1
goto :build

:notools
echo Could not find vcvars64.bat - install the MSVC C++ build tools.
exit /b 1

:oldtools
echo This needs MSVC 14.52 and the Windows SDK 10.0.28000, or later. Found: %TOOLS%
exit /b 1

:build
rem An older compiler only warns that it doesn't know /std:c++23, and then fails on the code.
set "TOOLS=MSVC %VCToolsVersion%, Windows SDK %WindowsSDKVersion:\=%"
if "%VCToolsVersion%" LSS "14.52" goto :oldtools
if "%WindowsSDKVersion%" LSS "10.0.28000" goto :oldtools
echo == %TOOLS%
if not exist build mkdir build
if not exist build\obj mkdir build\obj
set CFLAGS=/nologo /std:c++23 /utf-8 /EHsc /O2 /MT /W3 /MP /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /Fobuild\obj\ /Fdbuild\obj\
set CORE=src\util.cpp src\plist.cpp src\ios.cpp src\photos.cpp src\iphone.cpp src\demo.cpp src\meta.cpp src\image.cpp src\source.cpp src\library.cpp src\mac.cpp src\exporter.cpp
set LIBS=ole32.lib oleaut32.lib uuid.lib propsys.lib PortableDeviceGuids.lib windowscodecs.lib shlwapi.lib shell32.lib ^
  bcrypt.lib ntdll.lib winhttp.lib version.lib winsqlite3.lib user32.lib gdi32.lib advapi32.lib dnsapi.lib ws2_32.lib comdlg32.lib

if "%1"=="probe" (
  echo == crprobe
  cl %CFLAGS% tools\probe.cpp %CORE% /Fe:build\crprobe.exe /link /SUBSYSTEM:CONSOLE %LIBS% || exit /b 1
)

set OUT=build\heirloom.exe
if "%1"=="dev" set OUT=build\heirloom-dev.exe
if not exist src\app.cpp exit /b 0

echo == app
rc /nologo /fo build\obj\app.res src\app.rc || exit /b 1
cl %CFLAGS% src\app.cpp src\ui.cpp src\video.cpp src\update.cpp src\telemetry.cpp src\usage.cpp %CORE% build\obj\app.res /Fe:%OUT% ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:NO %LIBS% d3d11.lib dxgi.lib d2d1.lib dwrite.lib dwmapi.lib dcomp.lib dxguid.lib ^
  mfplat.lib mf.lib mfuuid.lib || exit /b 1
rem The checksum an update checks the download against; a release carries it beside heirloom.exe.
if not "%1"=="dev" powershell -NoProfile -Command "$h = (Get-FileHash -Algorithm SHA256 -LiteralPath '%OUT%').Hash.ToLower(); [IO.File]::WriteAllText('%OUT%.sha256', $h + '  heirloom.exe' + [char]10)" || exit /b 1
echo == done: %OUT%
if not "%1"=="release" exit /b 0

rem The version is the one in src\version.h, so the zip, the exe and the About dialog agree.
for /f "tokens=3" %%v in ('findstr /b /c:"#define HEIRLOOM_VERSION " src\version.h') do set VER=%%~v
if not defined VER (echo Could not read the version from src\version.h & exit /b 1)
set ZIP=build\heirloom-%VER%-win-x64.zip
if exist build\release rmdir /s /q build\release
mkdir build\release
copy /y %OUT% build\release\heirloom.exe >nul || exit /b 1
copy /y README.md build\release\README.md >nul || exit /b 1
copy /y LICENSE build\release\LICENSE.txt >nul || exit /b 1
if exist %ZIP% del %ZIP%
powershell -NoProfile -Command "Compress-Archive -Path 'build\release\*' -DestinationPath '%ZIP%'" || exit /b 1
echo == release: %ZIP%
