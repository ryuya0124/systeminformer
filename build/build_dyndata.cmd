@echo off
setlocal EnableExtensions DisableDelayedExpansion
cd /d "%~dp0.." || exit /b 1

set "IsCI=false"
if "%SI_NO_PAUSE%"=="1" set "IsCI=true"
if /i "%CI%"=="true" set "IsCI=true"
if /i "%GITHUB_ACTIONS%"=="true" set "IsCI=true"
if /i "%TF_BUILD%"=="true" set "IsCI=true"

set "ExitCode=1"
if "%~1"=="" (
    echo Usage: build_dyndata.cmd [BUILD_OUTPUT_PATH]
    goto end
)

REM Force or missing manifest/output: delegate directly to CustomBuildTool.
set "Manifest=kphlib\kphdyn.xml"
if "%SI_FORCE_DYNDATA%"=="1" goto generate
if not exist "%Manifest%" goto generate
if exist "%Manifest%\" goto generate

REM Locale-independent timestamp check via xcopy /D /L (no writes).
for %%F in ("kphlib\kphdyn.c" "kphlib\include\kphdyn.h" "%~1\ksidyn.bin") do (
    if not exist "%%~F" goto generate
    if exist "%%~F\" goto generate
    set "Compared="
    for /f "delims=" %%L in ('xcopy /D /L /Y /H "%Manifest%" "%%~F" ^<nul 2^>nul ^& if not errorlevel 2 echo OK') do (
        if /i "%%~nxL"=="kphdyn.xml" goto generate
        if "%%L"=="OK" set "Compared=1"
    )
    if not defined Compared goto generate
)

REM Outputs are up-to-date: skip generation without spawning PowerShell.
exit /b 0

:generate
set "CustomBuildTool=tools\CustomBuildTool\bin\Release\%PROCESSOR_ARCHITECTURE%\CustomBuildTool.exe"
if not exist "%CustomBuildTool%" (
    echo CustomBuildTool.exe not found. Run build\build_init.cmd first.
    goto end
)
"%CustomBuildTool%" -dyndata "%~1"
set "ExitCode=%errorlevel%"

:end
if /i "%IsCI%"=="false" call :PauseIfInteractive
endlocal & exit /b %ExitCode%

:PauseIfInteractive
REM Pause only when stdin is attached to an interactive console.
set "STDIN_REDIRECTED=False"
for /f %%i in ('powershell -NoProfile -Command "[Console]::IsInputRedirected"') do set "STDIN_REDIRECTED=%%i"
if /i not "%STDIN_REDIRECTED%"=="True" pause
exit /b 0
