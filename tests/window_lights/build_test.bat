@echo off
setlocal

:: Builds and runs the window light test (x64). Output goes to
:: tests\window_lights\out\, never into the plugin's build.
::
:: Usage: tests\window_lights\build_test.bat [--no-run]

set "HERE=%~dp0"
for %%G in ("%HERE%..\..") do set "ROOT=%%~fG\"
set "OUT=%HERE%out"
set "RUN=1"
if /i "%~1"=="--no-run" set "RUN=0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" ( echo ERROR: vswhere.exe not found & exit /b 1 )
set "VS="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if "%VS%"=="" ( echo ERROR: no Visual Studio with the C++ x64 tools & exit /b 1 )
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>&1
if errorlevel 1 ( echo ERROR: vcvarsall.bat failed & exit /b 1 )

mkdir "%OUT%" 2>nul

cl /nologo /std:c++17 /W4 /WX /EHsc /MT /O2 /I"%ROOT%src" /I"%ROOT%extern" ^
    /Fo"%OUT%\\" /Fe"%OUT%\window_lights_test.exe" "%HERE%window_lights_test.cpp"
if errorlevel 1 goto :fail

if "%RUN%"=="0" exit /b 0
"%OUT%\window_lights_test.exe"
exit /b %errorlevel%

:fail
echo === test build FAILED ===
exit /b 1
