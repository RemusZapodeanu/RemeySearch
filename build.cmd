@echo off
rem Builds RemeySearch.exe with the Visual Studio C++ tools.
setlocal
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VS="
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio C++ tools not found.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
rem A running copy keeps the exe locked.
if exist RemeySearch.exe "%~dp0RemeySearch.exe" --quit
rc /nologo /fo build\app.res src\app.rc || exit /b 1
cl /nologo /utf-8 /std:c++17 /EHsc /W4 /O2 /GL /MT /DUNICODE /D_UNICODE /Fobuild\ src\main.cpp src\search.cpp src\media.cpp build\app.res /Fe:RemeySearch.exe /link /LTCG /SUBSYSTEM:WINDOWS /MANIFEST:NO user32.lib gdi32.lib shell32.lib ole32.lib uuid.lib shlwapi.lib shcore.lib dwmapi.lib d2d1.lib dwrite.lib windowscodecs.lib secur32.lib advapi32.lib || exit /b 1
