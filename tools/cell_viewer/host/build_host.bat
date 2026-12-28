@echo off
setlocal

:: Builds the cell viewer host (x64) into tools\cell_viewer\host\out\. It
:: compiles the plugin's config.cpp and includes the plugin's light headers and
:: generated tables, so a table or ini-default change needs only this build.
::
:: Usage: tools\cell_viewer\host\build_host.bat

set "HERE=%~dp0"
for %%G in ("%HERE%..\..\..") do set "ROOT=%%~fG\"
set "OUT=%HERE%out"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" ( echo ERROR: vswhere.exe not found & exit /b 1 )
set "VS="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if "%VS%"=="" ( echo ERROR: no Visual Studio with the C++ x64 tools & exit /b 1 )
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>&1
if errorlevel 1 ( echo ERROR: vcvarsall.bat failed & exit /b 1 )

mkdir "%OUT%" 2>nul

cl /nologo /std:c++17 /W4 /WX /EHsc /MT /O2 /utf-8 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
    /I"%HERE%shim" /I"%ROOT%src" /I"%ROOT%extern" ^
    /Fo"%OUT%\\" /Fe"%OUT%\cellview_host.exe" ^
    "%HERE%cellview_host.cpp" "%ROOT%src\config.cpp" ^
    /link user32.lib ole32.lib windowscodecs.lib
if errorlevel 1 (
    echo === host build FAILED ===
    exit /b 1
)
exit /b 0
