@echo off
rem Build the FF14 IME Fix solution for Launcher V3 (x64 Release).
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo [ERR] vswhere.exe not found. Install Visual Studio 2022 or Build Tools.
  exit /b 1
)
set "VSDIR="
for /f "usebackq tokens=*" %%i in (`call "%VSWHERE%" -latest -version "[17.0,18.0)" -products * -requires Microsoft.Component.MSBuild Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if "%VSDIR%"=="" (
  echo [ERR] Visual Studio 2022 with MSBuild and MSVC v143 x64/x86 was not found.
  exit /b 1
)
set "MSBUILD=%VSDIR%\MSBuild\Current\Bin\amd64\MSBuild.exe"
"%MSBUILD%" "%~dp0FF14IME_Fix.sln" -p:Configuration=Release -p:Platform=x64 -nr:false -v:m || exit /b 1
echo.
echo Done. Outputs in "%~dp0build\Release"
