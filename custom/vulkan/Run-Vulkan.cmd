@echo off
setlocal
if "%~1"=="" (
    echo Usage: Run-Vulkan.cmd "C:\path\to\copied-vulkan-profile"
    echo See VULKAN-EXPERIMENTAL.txt before starting.
    exit /b 2
)
if not exist "%~1\openmw.cfg" (
    echo No openmw.cfg found in the copied profile: "%~1"
    exit /b 2
)
set "OPENMW_VK_TEST_PROFILE=%~f1"
powershell.exe -NoProfile -Command "$cfg = Join-Path $env:OPENMW_VK_TEST_PROFILE 'openmw.cfg'; if (Select-String -LiteralPath $cfg -Pattern '^\s*config\s*=' -Quiet) { Write-Error 'The copied openmw.cfg still includes another config directory. Resolve its config= entries into the copied profile before testing; otherwise settings could be written outside it.'; exit 2 }"
if errorlevel 1 exit /b 2
cd /d "%~dp0"
"%~dp0openmw.exe" --replace config --config "%OPENMW_VK_TEST_PROFILE%" --user-data "%OPENMW_VK_TEST_PROFILE%\userdata" --resources "%~dp0resources" --renderer "vulkan 1.3"
exit /b %errorlevel%
