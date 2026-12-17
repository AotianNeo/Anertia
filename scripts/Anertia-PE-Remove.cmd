@echo off
chcp 65001 >nul
setlocal
echo ============================================================
echo   ANERTIA // WinPE Offline Uninjector
echo ============================================================
echo.
set "SCRIPT_DIR=%~dp0"
if not "%~3"=="" goto usage
if /i "%~1"=="--force" (
    if not "%~2"=="" goto usage
    "%SCRIPT_DIR%anertia-ctl.exe" uninject --force
    goto done
)
if /i "%~2"=="--force" (
    if "%~1"=="" goto usage
    "%SCRIPT_DIR%anertia-ctl.exe" uninject --target "%~1" --force
    goto done
)
if not "%~2"=="" goto usage
if "%~1"=="" (
    "%SCRIPT_DIR%anertia-ctl.exe" uninject --disable-testsigning
) else (
    "%SCRIPT_DIR%anertia-ctl.exe" uninject --target "%~1" --disable-testsigning
)
:done
set "result=%ERRORLEVEL%"
echo.
pause
exit /b %result%
:usage
echo Usage: %~nx0 [C:] [--force]
echo --force removes registrations only. Preserve the volume first. Unreplayed writes may be lost.
exit /b 2
