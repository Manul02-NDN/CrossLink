@echo off
setlocal
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo Requesting Administrator privileges to register CrossLink Virtual ASIO driver...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

set "DLL=%~dp0CrossLinkASIO.dll"
if not exist "%DLL%" set "DLL=%~dp0..\build\CrossLinkASIO.dll"
if not exist "%DLL%" (
    echo [ERROR] CrossLinkASIO.dll not found next to this script or in ..\build\
    pause
    exit /b 1
)

echo Registering CrossLink Virtual ASIO (64 In / 64 Out): "%DLL%"
"%SystemRoot%\System32\regsvr32.exe" /s "%DLL%"
if %errorlevel% neq 0 (
    echo [ERROR] regsvr32 failed with exit code %errorlevel%.
    pause
    exit /b %errorlevel%
)

reg query "HKLM\SOFTWARE\ASIO\CrossLink Virtual ASIO" >nul 2>&1
if %errorlevel% equ 0 (
    echo [OK] CrossLink Virtual ASIO registered successfully! Restart your DAW to see it in ASIO devices.
) else (
    echo [WARN] Registration finished, verify HKLM\SOFTWARE\ASIO\CrossLink Virtual ASIO.
)
pause
