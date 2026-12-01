@echo off
setlocal
if "%~1"=="" (
  echo Usage: Run-Asset-Audit.cmd "F:\Modding\OpenMW-Vulkan-Profile"
  echo Supply the folder containing the openmw.cfg you want to audit.
  pause
  exit /b 2
)
set "AUDIT_PROFILE=%~f1"
cd /d "%~dp0"
if not exist "%AUDIT_PROFILE%\openmw.cfg" (
  echo No openmw.cfg found in the supplied profile folder.
  pause
  exit /b 2
)
"%~dp0openmw-asset-audit.exe" --replace config --config "%AUDIT_PROFILE%" --resources "%~dp0resources" %2 %3 %4 %5 %6 %7 %8 %9
set "AUDIT_RESULT=%ERRORLEVEL%"
echo.
echo Audit exit code: %AUDIT_RESULT% ^(0: no scoped errors, 1: issues found, 2: incomplete, 3: cancelled^)
echo The report folder is printed above. The game was not started.
pause
exit /b %AUDIT_RESULT%
