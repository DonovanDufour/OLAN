@echo off
rem Compile OblivionLAN.dll with the same options as the original build (b.cmd of November 2026):
rem   cl /nologo /EHsc /std:c++20 /W3 /LD /DOBLIVION /I<xOBSE>\obse /I<xOBSE> OblivionLAN.cpp Ws2_32.lib
rem Needs:
rem  - the MSVC compiler (Visual Studio or Build Tools, "Desktop development with C++");
rem  - the Windows SDK: the installed one, or else the NuGet packages Microsoft.Windows.SDK.CPP and
rem    Microsoft.Windows.SDK.CPP.x86 unpacked in WINSDK_NUGET (default %USERPROFILE%\OLAN_outils\winsdk_nuget,
rem    one folder per package, named after the package in lower case);
rem  - the xOBSE source (https://github.com/llde/xOBSE) in XOBSE (default ..\xOBSE-master).
rem Usage: compiler.cmd            -> builds OblivionLAN.cpp
rem        compiler.cmd other.cpp  -> builds that file instead
setlocal EnableDelayedExpansion
cd /d "%~dp0"
rem No compiler telemetry (vctip.exe stays running after the build otherwise)
set "VSCMD_SKIP_SENDTELEMETRY=1"
if "%XOBSE%"=="" set "XOBSE=%~dp0..\xOBSE-master"
if "%WINSDK_NUGET%"=="" set "WINSDK_NUGET=%USERPROFILE%\OLAN_outils\winsdk_nuget"
set "SRC=%~1"
if "%SRC%"=="" set "SRC=OblivionLAN.cpp"

if not exist "%XOBSE%\obse\obse\PluginAPI.h" (
  echo xOBSE source not found in "%XOBSE%".
  echo Unpack https://github.com/llde/xOBSE there, or set XOBSE=^<folder^> before running this file.
  exit /b 1
)

rem ---- Visual Studio installation (-all: also one whose last update did not finish)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do (
  if exist "%%i\VC\Tools\MSVC" set "VSDIR=%%i"
)
if not defined VSDIR (
  for /d %%y in ("%ProgramFiles%\Microsoft Visual Studio\*" "%ProgramFiles(x86)%\Microsoft Visual Studio\*") do (
    for /d %%e in ("%%~y\*") do if exist "%%~e\VC\Tools\MSVC" set "VSDIR=%%~e"
  )
)
if not defined VSDIR (
  echo No Visual Studio with the C++ tools found.
  echo Visual Studio Installer ^> Modify ^> tick "Desktop development with C++".
  exit /b 1
)

rem ---- Windows SDK: installed, else the NuGet packages
set "SDKOK="
for /d %%v in ("%ProgramFiles(x86)%\Windows Kits\10\Include\*") do if exist "%%~v\um\winsock2.h" set "SDKOK=1"
if defined SDKOK (
  call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul
  echo Windows SDK: installed one
) else (
  set "SDKI="
  for /d %%v in ("%WINSDK_NUGET%\microsoft.windows.sdk.cpp\c\Include\*") do set "SDKI=%%~v"
  set "SDKL=%WINSDK_NUGET%\microsoft.windows.sdk.cpp.x86\c"
  if not defined SDKI (
    echo The Windows SDK is not installed and the NuGet copy is not in "%WINSDK_NUGET%".
    exit /b 1
  )
  if not exist "!SDKL!\um\x86\kernel32.lib" if not exist "!SDKL!\um\x86\Kernel32.Lib" (
    echo The 32-bit Windows SDK libraries are missing in "!SDKL!".
    exit /b 1
  )
  set "MSVC="
  for /d %%m in ("%VSDIR%\VC\Tools\MSVC\*") do if exist "%%~m\bin\Hostx64\x86\cl.exe" set "MSVC=%%~m"
  if not defined MSVC (
    echo No 32-bit MSVC compiler found in "%VSDIR%".
    exit /b 1
  )
  set "PATH=!MSVC!\bin\Hostx64\x86;!MSVC!\bin\Hostx64\x64;%PATH%"
  set "INCLUDE=!MSVC!\include;!SDKI!\ucrt;!SDKI!\um;!SDKI!\shared"
  set "LIB=!MSVC!\lib\x86;!SDKL!\ucrt\x86;!SDKL!\um\x86"
  echo Windows SDK: NuGet copy in "%WINSDK_NUGET%", compiler !MSVC!
)

if not exist build mkdir build
cl /nologo /EHsc /std:c++20 /W3 /LD /DOBLIVION /I"%XOBSE%\obse" /I"%XOBSE%" "%SRC%" Ws2_32.lib /Fo"build\\" /Fe"build\OblivionLAN.dll"
if errorlevel 1 (
  echo.
  echo BUILD FAILED
  exit /b 1
)
echo.
echo Built: %~dp0build\OblivionLAN.dll
