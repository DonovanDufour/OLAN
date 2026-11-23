@echo off
rem Compile OblivionLAN.dll with the same options as the original build (b.cmd of November 2026):
rem   cl /nologo /EHsc /std:c++20 /W3 /LD /DOBLIVION /I<xOBSE>\obse /I<xOBSE> OblivionLAN.cpp Ws2_32.lib
rem Needs: Visual Studio (or its Build Tools) with "Desktop development with C++",
rem and the xOBSE source (https://github.com/llde/xOBSE) unpacked so that XOBSE below
rem contains the folder obse\obse\PluginAPI.h.
rem Usage: compiler.cmd            -> builds OblivionLAN.cpp
rem        compiler.cmd other.cpp  -> builds that file instead
setlocal
cd /d "%~dp0"
if "%XOBSE%"=="" set "XOBSE=%~dp0..\xOBSE-master"
set "SRC=%~1"
if "%SRC%"=="" set "SRC=OblivionLAN.cpp"

if not exist "%XOBSE%\obse\obse\PluginAPI.h" (
  echo xOBSE source not found in "%XOBSE%".
  echo Unpack https://github.com/llde/xOBSE there, or set XOBSE=^<folder^> before running this file.
  exit /b 1
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VCVARS="
rem -all: also accept an installation whose last update did not finish (the compiler is often still there)
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do (
  if exist "%%i\VC\Auxiliary\Build\vcvarsall.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvarsall.bat"
)
if not defined VCVARS (
  echo No Visual Studio with the C++ tools found.
  echo Visual Studio Installer ^> Modify ^> tick "Desktop development with C++".
  exit /b 1
)
call "%VCVARS%" x86 >nul

if not exist build mkdir build
cl /nologo /EHsc /std:c++20 /W3 /LD /DOBLIVION /I"%XOBSE%\obse" /I"%XOBSE%" "%SRC%" Ws2_32.lib /Fo"build\\" /Fe"build\OblivionLAN.dll"
if errorlevel 1 (
  echo.
  echo BUILD FAILED
  exit /b 1
)
echo.
echo Built: %~dp0build\OblivionLAN.dll
