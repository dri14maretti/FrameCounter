@echo off
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (echo MSVC build tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

if not exist build mkdir build
rem Close the running copy: politely first (works when it runs as admin), then by force.
if exist build\FrameCounter.exe start "" /wait build\FrameCounter.exe /quit
taskkill /f /im FrameCounter.exe >nul 2>&1
rem The exe stays locked until the old process has fully exited: retry for up to ~10 s.
for /l %%i in (1,1,10) do if exist build\FrameCounter.exe (
    del /q build\FrameCounter.exe >nul 2>&1
    if exist build\FrameCounter.exe ping -n 2 127.0.0.1 >nul
)

rc /nologo /fo build\app.res src\app.rc || exit /b 1
cl /nologo /std:c++20 /utf-8 /W4 /O1 /GS- /GR- /EHs-c- /MT /DUNICODE /D_UNICODE ^
   src\main.cpp build\app.res /Fo:build\ /Fe:build\FrameCounter.exe ^
   /link /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF /MANIFEST:EMBED /MANIFESTINPUT:src\app.manifest ^
   kernel32.lib user32.lib gdi32.lib shell32.lib advapi32.lib
