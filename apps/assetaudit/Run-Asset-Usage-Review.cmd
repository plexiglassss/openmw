@echo off
setlocal
cd /d "%~dp0"
"%~dp0python\python.exe" -B "%~dp0asset_usage_wizard.py" %*
set "USAGE_RESULT=%ERRORLEVEL%"
echo.
pause
exit /b %USAGE_RESULT%
