@echo off
chcp 65001 >nul
setlocal
echo ============================================================
echo   ANERTIA // Live Windows 10 / 11 Installer (Admin Required)
echo ============================================================
echo.
set "SCRIPT_DIR=%~dp0"
"%SCRIPT_DIR%anertia-ctl.exe" install-live --pkg-dir "%SCRIPT_DIR%"
echo.
pause
