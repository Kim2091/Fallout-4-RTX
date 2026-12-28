@echo off
setlocal

:: Usage: build.bat [--release-tag <tag>]
::   --release-tag 0.1.0-alpha1   the release this build reports in its logs, session.json and the
::                                reporter's version resource (default: dev)
set "RELEASE_TAG=dev"
:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="--release-tag" (
    set "RELEASE_TAG=%~2"
    shift
    shift
    goto :parse_args
)
echo ERROR: unknown argument %~1
exit /b 1
:args_done

echo === FO4RemixPlugin Build (release %RELEASE_TAG%) ===
echo.

:: Find cmake — prefer PATH, fall back to VS 2022 bundled location
where cmake >nul 2>&1
if %errorlevel% equ 0 (
    set "CMAKE=cmake"
) else (
    set "CMAKE=%ProgramFiles%\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if not exist "%CMAKE%" (
        echo ERROR: cmake not found. Install CMake or Visual Studio 2022.
        exit /b 1
    )
)

"%CMAKE%" -B build -G "Visual Studio 17 2022" -A x64 -DFO4RTX_RELEASE=%RELEASE_TAG%
if %errorlevel% neq 0 (
    echo.
    echo CMake configure FAILED
    exit /b 1
)

"%CMAKE%" --build build --config Release
if %errorlevel% neq 0 (
    echo.
    echo Build FAILED
    exit /b 1
)

echo.
echo Build succeeded: build\Release\FO4RemixPlugin.dll and build\Release\FO4RTX-Reporter.exe
