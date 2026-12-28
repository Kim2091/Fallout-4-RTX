@echo off
setlocal

:: Builds and runs the HookChain test (x64). Output goes to
:: tests\hook_chain\out\, never into the plugin's build.
::
:: MinHook comes from the plugin's configure (build\_deps\minhook-src) when it
:: exists, otherwise it is cloned into out\minhook-src (BSD 2-Clause; its
:: LICENSE.txt comes with it).
::
:: Usage: tests\hook_chain\build_test.bat [--no-run]

set "HERE=%~dp0"
for %%G in ("%HERE%..\..") do set "ROOT=%%~fG\"
set "SRC=%ROOT%src"
set "OUT=%HERE%out"
set "RUN=1"
if /i "%~1"=="--no-run" set "RUN=0"

set "MH=%ROOT%build\_deps\minhook-src"
if not exist "%MH%\include\MinHook.h" set "MH=%OUT%\minhook-src"
if not exist "%MH%\include\MinHook.h" (
    git clone --depth 1 https://github.com/TsudaKageyu/minhook.git "%MH%"
    if errorlevel 1 ( echo ERROR: could not get MinHook & exit /b 1 )
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" ( echo ERROR: vswhere.exe not found & exit /b 1 )
set "VS="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if "%VS%"=="" ( echo ERROR: no Visual Studio with the C++ x64 tools & exit /b 1 )
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>&1
if errorlevel 1 ( echo ERROR: vcvarsall.bat failed & exit /b 1 )

mkdir "%OUT%" 2>nul

cl /nologo /c /W0 /O2 /MT /Fo"%OUT%\\" "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde64.c"
if errorlevel 1 goto :fail

:: test_log.h stands in for f4se_compat.h, which the plugin force-includes.
cl /nologo /std:c++17 /W4 /WX /EHsc /MT /O2 /FI"%HERE%test_log.h" /I"%SRC%" /I"%MH%\include" ^
    /Fo"%OUT%\\" /Fe"%OUT%\hook_chain_test.exe" ^
    "%HERE%hook_chain_test.cpp" "%SRC%\hook_chain.cpp" ^
    "%OUT%\buffer.obj" "%OUT%\hook.obj" "%OUT%\trampoline.obj" "%OUT%\hde64.obj"
if errorlevel 1 goto :fail

if "%RUN%"=="0" exit /b 0
"%OUT%\hook_chain_test.exe"
exit /b %errorlevel%

:fail
echo === test build FAILED ===
exit /b 1
