@echo off
rem Build BatteryIsland plugin (x64 + x86) and the diagnostic tool.
rem Requires Visual Studio "Desktop development with C++" workload.
rem Already inside a Native Tools prompt? Then vcvars is skipped.
rem
rem   build.bat        build both x64 and x86
rem   build.bat x64    build one architecture
setlocal

if /i "%~1"=="x64" goto :arch
if /i "%~1"=="x86" goto :arch

rem No argument: run each architecture in a clean child process, so the two
rem vcvars environments never contaminate each other.
cmd /c ""%~f0" x64" || exit /b 1
cmd /c ""%~f0" x86" || exit /b 1
echo.
echo Done:
echo   build\x64\BatteryIsland.dll    TrafficMonitor x64  (copy into its plugins folder)
echo   build\x86\BatteryIsland.dll    TrafficMonitor x86
echo   build\^<arch^>\battery-island-cli.exe  hardware diagnostics (--read / --dump)
exit /b 0

:arch
set "ARCH=%~1"
cd /d "%~dp0"

if defined INCLUDE if defined LIB goto :have_env

set "VSDIR="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :no_vs
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    if exist "%%i\VC\Auxiliary\Build\vcvarsall.bat" set "VSDIR=%%i"
)
if not defined VSDIR goto :no_vs
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" %ARCH% >nul || exit /b 1

:have_env
if not exist "build\%ARCH%\plugin" mkdir "build\%ARCH%\plugin"
if not exist "build\%ARCH%\cli" mkdir "build\%ARCH%\cli"

echo [%ARCH%] resources ...
rc /nologo /c 65001 /fo build\%ARCH%\plugin.res /i src src\plugin.rc
if errorlevel 1 exit /b 1

echo [%ARCH%] plugin ...
cl /nologo /LD /O2 /GL /Gy /MT /EHsc /W4 /utf-8 /std:c++17 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
   /Fo:build\%ARCH%\plugin\ /Fd:build\%ARCH%\plugin\ ^
   src\plugin.cpp src\hid.cpp src\settings.cpp src\options.cpp src\icon.cpp ^
   build\%ARCH%\plugin.res ^
   /Fe:build\%ARCH%\BatteryIsland.dll /link /LTCG /OPT:REF /OPT:ICF setupapi.lib hid.lib cfgmgr32.lib powrprof.lib shell32.lib user32.lib gdi32.lib
if errorlevel 1 exit /b 1

echo [%ARCH%] diagnostic tool ...
cl /nologo /O2 /GL /Gy /MT /EHsc /W4 /utf-8 /std:c++17 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
   /Fo:build\%ARCH%\cli\ /Fd:build\%ARCH%\cli\ ^
   src\diag.cpp src\hid.cpp src\settings.cpp ^
   /Fe:build\%ARCH%\battery-island-cli.exe /link /LTCG /OPT:REF /OPT:ICF setupapi.lib hid.lib user32.lib
if errorlevel 1 exit /b 1
exit /b 0

:no_vs
echo [ERROR] Visual Studio C++ toolchain not found.
echo         Install the "Desktop development with C++" workload,
echo         or run this script from a Native Tools Command Prompt.
exit /b 1
