@echo off
setlocal

rem Locate Visual Studio instead of assuming a single edition/version path.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
)
if not defined VSDIR (
    echo Visual Studio with the MSVC x64 toolset was not found.
    echo Install the "Desktop development with C++" workload, then rerun this script.
    exit /b 1
)

call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1

rem The checked-in build directories are historical; build into a fresh one.
rem The build tree is always kept inside this project folder.
set "BUILD_DIR=%~dp0build-current"

cmake -S "%~dp0." -B "%BUILD_DIR%" -G "Visual Studio 18 2026" -A x64
if errorlevel 1 exit /b 1
cmake --build "%BUILD_DIR%" --config Release
