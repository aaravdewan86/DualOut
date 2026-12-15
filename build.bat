@echo off
setlocal
rem Builds build\DualOut.exe with MSVC (cl.exe). Run from any prompt; a VS developer prompt is not required.

cd /d "%~dp0"

where cl >nul 2>nul
if not errorlevel 1 goto have_cl

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" goto have_vswhere
echo ERROR: cl.exe not found and Visual Studio / Build Tools is not installed.
exit /b 1

:have_vswhere
pushd "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
for /f "delims=" %%i in ('.\vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath') do set "VSDIR=%%i"
popd
if defined VSDIR goto have_vsdir
echo ERROR: MSVC C++ x64 tools not found. Install "Desktop development with C++".
exit /b 1

:have_vsdir
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

:have_cl
if not exist build mkdir build

rc /nologo /I res /fo build\DualOut.res res\DualOut.rc
if errorlevel 1 exit /b 1

cl /nologo /std:c++17 /EHsc /O1 /GL /MT /W4 /utf-8 /DUNICODE /D_UNICODE ^
   /Fo:build\ /Fe:build\DualOut.exe ^
   src\main.cpp src\audio.cpp src\config.cpp build\DualOut.res ^
   /link /SUBSYSTEM:WINDOWS /MANIFEST:NO /OPT:REF /OPT:ICF /LTCG ^
   ole32.lib uuid.lib user32.lib gdi32.lib comctl32.lib shell32.lib advapi32.lib
if errorlevel 1 exit /b 1

echo.
for %%f in (build\DualOut.exe) do echo Built %%~ff  (%%~zf bytes)
endlocal
