@echo off
setlocal
cd /d "%~dp0"
"%~dp0python\python.exe" -B "%~dp0asset_trace.py" %*
set "TRACE_RESULT=%ERRORLEVEL%"
echo.
pause
exit /b %TRACE_RESULT%
