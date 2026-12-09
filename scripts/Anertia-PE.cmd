@echo off
chcp 65001 >nul
setlocal
echo ============================================================
echo   ANERTIA // WinPE Offline Injector (Win10 / Win11 x64+ARM64)
echo   Run right after applying install.wim / install.esd in PE!
echo ============================================================
echo.
set "SCRIPT_DIR=%~dp0"
if "%~1"=="" (
    echo Auto-detecting offline Windows installation on C:..Z: ...
    "%SCRIPT_DIR%anertia-ctl.exe" inject --pkg-dir "%SCRIPT_DIR%"
) else (
    echo Injecting Anertia into target Windows volume %~1 ...
    "%SCRIPT_DIR%anertia-ctl.exe" inject --target "%~1" --pkg-dir "%SCRIPT_DIR%"
)
echo.
if errorlevel 1 (
    echo [FAILED] Injection encountered an error. Check the message above.
) else (
    echo [OK] Ready! Reboot out of WinPE to start Windows with Anertia active.
)
pause
