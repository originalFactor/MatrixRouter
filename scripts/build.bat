@echo off
setlocal
set "ROOT=%~dp0.."

set "VSINSTALL="
if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
  set "VSINSTALL=%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools"
)
if not defined VSINSTALL (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VSINSTALL=%%i"
)
if not defined VSINSTALL (
  echo Could not locate Visual Studio Build Tools.
  exit /b 1
)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
  echo Failed to initialize MSVC environment.
  exit /b 1
)

set "PREFIX=%ROOT%\vcpkg_installed\x64-windows"
set "PREFIX_ARG="
if exist "%PREFIX%\share\drogon\DrogonConfig.cmake" set "PREFIX_ARG=-DCMAKE_PREFIX_PATH=%PREFIX%"

cmake -S "%ROOT%" -B "%ROOT%\build" -G Ninja -DCMAKE_BUILD_TYPE=Release %PREFIX_ARG%
if errorlevel 1 exit /b 1

cmake --build "%ROOT%\build" %*
exit /b %errorlevel%
