@echo off
setlocal
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

set "DLL=%~dp0CrossLinkASIO.dll"
if not exist "%DLL%" set "DLL=%~dp0..\build\CrossLinkASIO.dll"
if exist "%DLL%" (
    "%SystemRoot%\System32\regsvr32.exe" /u /s "%DLL%"
    echo [OK] CrossLink Virtual ASIO unregistered.
) else (
    reg delete "HKLM\SOFTWARE\ASIO\CrossLink Virtual ASIO" /f >nul 2>&1
    reg delete "HKLM\SOFTWARE\Classes\CLSID\{9C4E2A1B-7D3F-4E8A-B15C-2D8E4F6A7B90}" /f >nul 2>&1
    echo [OK] CrossLink Virtual ASIO registry keys cleaned.
)
pause
