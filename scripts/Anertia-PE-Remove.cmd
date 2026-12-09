@echo off
chcp 65001 >nul
setlocal
echo ============================================================
echo   ANERTIA // WinPE Offline Uninjector (Clean Rollback)
echo ============================================================
echo.
set "SCRIPT_DIR=%~dp0"
if "%~1"=="" (
    "%SCRIPT_DIR%anertia-ctl.exe" uninject --disable-testsigning
) else (
    "%SCRIPT_DIR%anertia-ctl.exe" uninject --target "%~1" --disable-testsigning
)
echo.
pause
